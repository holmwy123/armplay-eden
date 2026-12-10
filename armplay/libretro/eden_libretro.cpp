// SPDX-FileCopyrightText: Copyright 2026 ArmPlay
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Eden as a libretro core, made for ArmPlay.
//
// Based on suyu's libretro core (suyu-v0.0.4, src/libretro_core/retro_core.cpp, GPL-2.0-or-later):
// the core options, the button map onto InputCommon's VirtualGamepad and the boot order come from there.
//
// What is different from suyu's core: suyu rendered headless and copied every frame back to the CPU.
// Here Eden keeps its normal Android Vulkan path. It presents into an ANativeWindow that belongs to an
// AImageReader, and each retro_run draws the newest of those buffers (an AHardwareBuffer) into the
// frontend's GLES framebuffer through an EGLImage. No copy through the CPU, and Eden's renderer is unchanged.
//
// Eden runs on its own threads. When the frontend stops calling retro_run (ArmPlay's pause menu, or
// the app in the background) a watchdog pauses the emulated system, and the next retro_run resumes it.
//
// Audio goes straight to the device through Eden's own cubeb sink.
// Save states are not offered: Eden has none.

// Each of Eden's front ends compiles the Vulkan memory allocator once; this is the one for the core.
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"

#include <atomic>
#include <unistd.h>
#include <cctype>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <android/hardware_buffer.h>
#include <adrenotools/driver.h>
#include <dlfcn.h>
#include <android/log.h>
#include <android/native_window.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include "common/dynamic_library.h"
#include "common/frontend/emu_window.h"
#include "common/frontend/graphics_context.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/perf_stats.h"
#include "core/crypto/key_manager.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/am/am_types.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"

#include "armplay_sink.h"
#include "input_common/drivers/touch_screen.h"
#include "network/network.h"
#include "libretro.h"

// common/device_power_state.cpp reads these on Android; Eden's own app sets them from Java.
std::atomic<int> g_battery_percentage = {100};
std::atomic<bool> g_is_charging = {true};
std::atomic<bool> g_has_battery = {false};

#define ALOG(...) __android_log_print(ANDROID_LOG_INFO, "ArmPlayEden", __VA_ARGS__)

namespace {

retro_environment_t env_cb;
retro_video_refresh_t video_cb;
retro_audio_sample_batch_t audio_batch_cb;
retro_input_poll_t input_poll_cb;
retro_input_state_t input_state_cb;
retro_hw_render_callback hw_render{};

std::string system_dir;
std::string eden_dir;

// ---------------------------------------------------------------- the window Eden presents into

class ArmPlayContext final : public Core::Frontend::GraphicsContext {
public:
    explicit ArmPlayContext(std::shared_ptr<Common::DynamicLibrary> lib) : library(std::move(lib)) {}
    std::shared_ptr<Common::DynamicLibrary> GetDriverLibrary() override { return library; }

private:
    std::shared_ptr<Common::DynamicLibrary> library;
};

class ArmPlayWindow final : public Core::Frontend::EmuWindow {
public:
    ArmPlayWindow(ANativeWindow* surface, u32 width, u32 height,
                  std::shared_ptr<Common::DynamicLibrary> lib)
        : library(std::move(lib)) {
        window_info.type = Core::Frontend::WindowSystemType::Android;
        window_info.render_surface = surface;
        UpdateCurrentFramebufferLayout(width, height);
    }
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<ArmPlayContext>(library);
    }
    bool IsShown() const override { return true; }
    void OnFrameDisplayed() override { frames.fetch_add(1, std::memory_order_relaxed); }

    std::atomic<u64> frames{0};

private:
    std::shared_ptr<Common::DynamicLibrary> library;
};

// ---------------------------------------------------------------- emulator state

std::unique_ptr<Core::System> sys;
std::shared_ptr<FileSys::RealVfsFilesystem> vfs;
std::unique_ptr<FileSys::ManualContentProvider> manual_provider;
std::unique_ptr<InputCommon::InputSubsystem> input;
std::unique_ptr<ArmPlayWindow> window;
std::shared_ptr<Common::DynamicLibrary> vulkan;
bool loaded = false;
std::atomic<bool> exit_requested{false};

AImageReader* reader = nullptr;
u32 out_w = 1280, out_h = 720;
int num_players = 1;

// pause watchdog
std::mutex run_mutex;
std::atomic<int64_t> last_run_ms{0};
bool sys_paused = false;
std::thread watchdog;
std::atomic<bool> watchdog_stop{false};

// Eden's GPU thread waits for a free buffer before it draws a frame. Only retro_run hands buffers back, so when the frontend stops
// calling it (pause menu, closing) Eden would wait forever, and pausing or closing it would wait on Eden. While retro_run isn't
// coming, the drain thread takes Eden's frames and gives them straight back.
std::mutex reader_mutex;
std::thread drain;
std::atomic<bool> drain_stop{false};
std::atomic<bool> force_drain{false};

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ---------------------------------------------------------------- GLES side

GLuint prog = 0, vbo = 0, vao = 0, tex = 0;
std::string gl_notes;          // shader / link problems, for the status file
GLint linked = 0;
u32 probe[3] = {};             // pixels read back from the frontend's framebuffer after drawing (left, centre, right)
GLenum last_gl_error = 0;
EGLImageKHR egl_image = EGL_NO_IMAGE_KHR;
AImage* held = nullptr; // the image currently on screen; given back when a newer one arrives

// What ArmPlay's Party log shows: written to <system>/Eden/armplay.txt every few seconds
u64 frames_shown = 0, images_taken = 0, run_calls = 0;
int last_acquire = 0, import_fails = 0;
AHardwareBuffer_Desc last_desc{};
std::string status_path;
std::string extra_note;
std::string driver_note;
std::string memory_note;
void WriteStatus(const char* note = nullptr);
PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC pGetNativeClientBuffer = nullptr;
PFNEGLCREATEIMAGEKHRPROC pCreateImage = nullptr;
PFNEGLDESTROYIMAGEKHRPROC pDestroyImage = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC pImageTargetTexture = nullptr;

const char* kVs = R"(#version 300 es
layout(location = 0) in vec2 pos;
out vec2 uv;
void main() {
    uv = vec2((pos.x + 1.0) * 0.5, (1.0 - pos.y) * 0.5);
    gl_Position = vec4(pos, 0.0, 1.0);
})";

const char* kFs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
uniform samplerExternalOES img;
in vec2 uv;
out vec4 color;
void main() {
    color = vec4(texture(img, uv).rgb, 1.0);
})";

GLuint Compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        ALOG("shader error: %s", log);
        gl_notes += std::string("shader: ") + log + " ";
    }
    return s;
}

void ContextReset() {
    pGetNativeClientBuffer = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
        eglGetProcAddress("eglGetNativeClientBufferANDROID"));
    pCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    pDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    pImageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));

    prog = glCreateProgram();
    GLuint vs = Compile(GL_VERTEX_SHADER, kVs);
    GLuint fs = Compile(GL_FRAGMENT_SHADER, kFs);
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = {};
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        gl_notes += std::string("link: ") + log + " ";
    }
    glDeleteShader(vs);
    glDeleteShader(fs);

    const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glGenTextures(1, &tex);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);          // (the frontend draws from its own memory: a buffer left bound would break its picture)
    if (!(pGetNativeClientBuffer && pCreateImage && pImageTargetTexture)) WriteStatus("GL: image import calls missing");
    ALOG("GL ready (image import %s)", pGetNativeClientBuffer && pCreateImage && pImageTargetTexture ? "yes" : "MISSING");
}

void DropImage() {
    if (egl_image != EGL_NO_IMAGE_KHR && pDestroyImage) {
        pDestroyImage(eglGetCurrentDisplay(), egl_image);
    }
    egl_image = EGL_NO_IMAGE_KHR;
    if (held) {
        AImage_delete(held);
        held = nullptr;
    }
}

void ContextDestroy() {
    DropImage();
    if (tex) glDeleteTextures(1, &tex);
    if (vbo) glDeleteBuffers(1, &vbo);
    if (vao) glDeleteVertexArrays(1, &vao);
    if (prog) glDeleteProgram(prog);
    tex = vbo = prog = 0;
}

// Takes the newest finished frame from Eden (if there is one) and binds it to tex.
void TakeNewestFrame() {
    if (!reader || !pGetNativeClientBuffer || !pCreateImage || !pImageTargetTexture) return;
    AImage* img = nullptr;
    std::scoped_lock rlock(reader_mutex);
    last_acquire = AImageReader_acquireLatestImage(reader, &img);
    if (last_acquire != AMEDIA_OK || !img) return;
    AHardwareBuffer* ahb = nullptr;
    if (AImage_getHardwareBuffer(img, &ahb) != AMEDIA_OK || !ahb) {
        AImage_delete(img);
        return;
    }
    AHardwareBuffer_describe(ahb, &last_desc);
    images_taken++;
    const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR image = pCreateImage(eglGetCurrentDisplay(), EGL_NO_CONTEXT,
                                     EGL_NATIVE_BUFFER_ANDROID, pGetNativeClientBuffer(ahb), attrs);
    if (image == EGL_NO_IMAGE_KHR) {
        import_fails++;
        AImage_delete(img);
        return;
    }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    pImageTargetTexture(GL_TEXTURE_EXTERNAL_OES, image);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    DropImage();
    egl_image = image;
    held = img;
}

void Present() {
    TakeNewestFrame();
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(hw_render.get_current_framebuffer()));
    glViewport(0, 0, out_w, out_h);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (held && prog) {
        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        glUniform1i(glGetUniformLocation(prog, "img"), 0);
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        frames_shown++;
        if (frames_shown % 180 == 1) {
            // what actually landed in the frontend's picture: three pixels across the middle
            const GLint xs[3] = {GLint(out_w / 4), GLint(out_w / 2), GLint(out_w * 3 / 4)};
            for (int i = 0; i < 3; ++i) {
                u8 px[4] = {};
                glReadPixels(xs[i], out_h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
                probe[i] = (u32(px[0]) << 16) | (u32(px[1]) << 8) | px[2];
            }
            last_gl_error = glGetError();
        }
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        glUseProgram(0);
    }
    video_cb(RETRO_HW_FRAME_BUFFER_VALID, out_w, out_h, 0);
}

void WriteStatus(const char* note) {
    if (status_path.empty()) return;
    FILE* f = std::fopen(status_path.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "window %ux%u, frames from Eden %llu, images taken %llu, drawn %llu, retro_run %llu\n", out_w, out_h,
                 (unsigned long long)(window ? window->frames.load() : 0), (unsigned long long)images_taken,
                 (unsigned long long)frames_shown, (unsigned long long)run_calls);
    std::fprintf(f, "last image %ux%u format %u, last acquire result %d, import failures %d, paused %d\n", last_desc.width,
                 last_desc.height, last_desc.format, last_acquire, import_fails, sys_paused ? 1 : 0);
    if (sys && loaded) {
        const auto perf = sys->GetAndResetPerfStats();
        std::fprintf(f, "game fps %.1f, emulation speed %.0f%%\n", perf.average_game_fps, perf.emulation_speed * 100.0);
    }
    std::fprintf(f, "GL: program %s, error 0x%x, pixels drawn %06x %06x %06x %s\n", linked ? "linked" : "NOT linked",
                 last_gl_error, probe[0], probe[1], probe[2], gl_notes.c_str());
    if (!driver_note.empty()) std::fprintf(f, "%s\n", driver_note.c_str());
    if (!memory_note.empty()) std::fprintf(f, "%s\n", memory_note.c_str());
    if (!extra_note.empty()) std::fprintf(f, "%s\n", extra_note.c_str());
    if (note) std::fprintf(f, "%s\n", note);
    std::fclose(f);
}

// ---------------------------------------------------------------- options

const char* GetVar(const char* key) {
    retro_variable v{key, nullptr};
    if (env_cb && env_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value) return v.value;
    return nullptr;
}

bool Is(const char* key, const char* value) {
    const char* v = GetVar(key);
    return v && std::strcmp(v, value) == 0;
}

float ResolutionScale() {
    const char* v = GetVar("eden_resolution");
    if (!v) return 1.0f;
    const std::string s = v;
    if (s == "0.5x") return 0.5f;
    if (s == "0.75x") return 0.75f;
    if (s == "1.5x") return 1.5f;
    if (s == "2x") return 2.0f;
    if (s == "3x") return 3.0f;
    return 1.0f;
}

Settings::ResolutionSetup ResolutionSetting(float scale) {
    if (scale == 0.5f) return Settings::ResolutionSetup::Res1_2X;
    if (scale == 0.75f) return Settings::ResolutionSetup::Res3_4X;
    if (scale == 1.5f) return Settings::ResolutionSetup::Res3_2X;
    if (scale == 2.0f) return Settings::ResolutionSetup::Res2X;
    if (scale == 3.0f) return Settings::ResolutionSetup::Res3X;
    return Settings::ResolutionSetup::Res1X;
}

// Mario Kart 8 Deluxe widescreen (experimental): the phone's aspect ratio when the app turned it on, else 0 (see apply_patch.py, part 7).
// Eden's PatchManager reads it when it layers the game's romfs.
extern "C" double armplay_mk8d_ratio = 0.0;

void ApplyOptions() {
    {
        const char* wr = GetVar("eden_widescreen_ratio");
        const double r = wr ? std::atof(wr) : 0.0;
        armplay_mk8d_ratio = (r > 1.78 && r < 4.0) ? r : 0.0;
    }
    const bool docked = Is("eden_docked", "Docked");
    Settings::values.use_docked_mode.SetValue(docked ? Settings::ConsoleMode::Docked
                                                     : Settings::ConsoleMode::Handheld);
    const float scale = ResolutionScale();
    Settings::values.resolution_setup.SetValue(ResolutionSetting(scale));
    out_w = static_cast<u32>((docked ? 1920 : 1280) * scale);
    out_h = static_cast<u32>((docked ? 1080 : 720) * scale);

    const char* cpu = GetVar("eden_cpu_accuracy");
    Settings::values.cpu_accuracy.SetValue(
        cpu && std::strcmp(cpu, "Accurate") == 0 ? Settings::CpuAccuracy::Accurate
        : cpu && std::strcmp(cpu, "Unsafe") == 0 ? Settings::CpuAccuracy::Unsafe
                                                 : Settings::CpuAccuracy::Auto);
    Settings::values.gpu_accuracy.SetValue(Is("eden_gpu_accuracy", "High") ? Settings::GpuAccuracy::High
                                                                           : Settings::GpuAccuracy::Low);
    Settings::values.use_asynchronous_shaders.SetValue(!Is("eden_async_shaders", "OFF"));
    Settings::values.use_speed_limit.SetValue(!Is("eden_speed_limit", "OFF"));
    // Typing in games: the Switch's own keyboard from the firmware (default), or Eden's simple stand-in
    Settings::values.swkbd_applet_mode.SetValue(Is("eden_keyboard", "Simple") ? Settings::AppletMode::HLE : Settings::AppletMode::LLE);

    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
    Settings::values.vsync_mode.SetValue(Settings::VSyncMode::Fifo);
    Settings::values.use_disk_shader_cache.SetValue(true);
    // Sound: through ArmPlay (default), or straight to the device with Eden's own cubeb output
    if (Is("eden_audio", "Device")) {
        AudioCore::Sink::g_armplay_sink = nullptr;
        Settings::values.sink_id.SetValue(Settings::AudioEngine::Auto);
    } else {
        AudioCore::Sink::g_armplay_sink = [](std::string_view id) -> std::unique_ptr<AudioCore::Sink::Sink> {
            // Eden makes its output sink first, then one for the microphone: the frontend pulls from the first
            auto sink = std::make_unique<AudioCore::Sink::ArmPlaySink>(id);
            if (!AudioCore::Sink::ArmPlaySink::Instance()) AudioCore::Sink::ArmPlaySink::Instance() = sink.get();
            return sink;
        };
        Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    }

    // Player 1: handheld when undocked, a Pro Controller when docked. Players 2-4 (ArmPlay's party guests, eden_players): Pro Controllers
    const char* np = GetVar("eden_players");
    num_players = np ? std::clamp(std::atoi(np), 1, 4) : 1;
    auto& players = Settings::values.players.GetValue();
    for (size_t i = 0; i < players.size(); ++i) {
        players[i].connected = i < size_t(num_players);
        players[i].controller_type = (i == 0 && !docked) ? Settings::ControllerType::Handheld
                                                         : Settings::ControllerType::ProController;
        players[i].vibration_enabled = true;
    }
}

// ---------------------------------------------------------------- input

using VB = InputCommon::VirtualGamepad::VirtualButton;
using VS = InputCommon::VirtualGamepad::VirtualStick;
struct ButtonMap {
    unsigned retro;
    VB button;
};
constexpr ButtonMap kButtons[] = {
    {RETRO_DEVICE_ID_JOYPAD_A, VB::ButtonA},        {RETRO_DEVICE_ID_JOYPAD_B, VB::ButtonB},
    {RETRO_DEVICE_ID_JOYPAD_X, VB::ButtonX},        {RETRO_DEVICE_ID_JOYPAD_Y, VB::ButtonY},
    {RETRO_DEVICE_ID_JOYPAD_L, VB::TriggerL},       {RETRO_DEVICE_ID_JOYPAD_R, VB::TriggerR},
    {RETRO_DEVICE_ID_JOYPAD_L2, VB::TriggerZL},     {RETRO_DEVICE_ID_JOYPAD_R2, VB::TriggerZR},
    {RETRO_DEVICE_ID_JOYPAD_L3, VB::StickL},        {RETRO_DEVICE_ID_JOYPAD_R3, VB::StickR},
    {RETRO_DEVICE_ID_JOYPAD_START, VB::ButtonPlus}, {RETRO_DEVICE_ID_JOYPAD_SELECT, VB::ButtonMinus},
    {RETRO_DEVICE_ID_JOYPAD_UP, VB::ButtonUp},      {RETRO_DEVICE_ID_JOYPAD_DOWN, VB::ButtonDown},
    {RETRO_DEVICE_ID_JOYPAD_LEFT, VB::ButtonLeft},  {RETRO_DEVICE_ID_JOYPAD_RIGHT, VB::ButtonRight},
};
bool prev_buttons[4][32] = {};
retro_rumble_interface rumble_if{};
retro_sensor_interface sensor_if{};
u16 rumble_sent[4][2] = {};
int64_t motion_at_us = 0;

// The game's rumble, per player, to the frontend (strong motor: the low band, weak: the high band; player 1 also the handheld's)
void SendRumble(InputCommon::VirtualGamepad* pad) {
    if (!rumble_if.set_rumble_state) return;
    for (unsigned p = 0; p < unsigned(num_players); ++p) {
        float lo = pad->rumble_low[p], hi = pad->rumble_high[p];
        if (p == 0) { lo = std::max(lo, pad->rumble_low[8].load()); hi = std::max(hi, pad->rumble_high[8].load()); }
        const u16 strong = static_cast<u16>(std::clamp(lo, 0.0f, 1.0f) * 65535.0f);
        const u16 weak = static_cast<u16>(std::clamp(hi, 0.0f, 1.0f) * 65535.0f);
        if (strong != rumble_sent[p][0]) { rumble_sent[p][0] = strong; rumble_if.set_rumble_state(p, RETRO_RUMBLE_STRONG, strong); }
        if (weak != rumble_sent[p][1]) { rumble_sent[p][1] = weak; rumble_if.set_rumble_state(p, RETRO_RUMBLE_WEAK, weak); }
    }
}

// The phone's motion (ArmPlay hands it over already turned the way Eden's Android app does: accel in g, gyro as Eden takes it)
void SendMotion(InputCommon::VirtualGamepad* pad) {
    if (!sensor_if.get_sensor_input) return;
    const int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const u64 dt = motion_at_us ? u64(now - motion_at_us) : 16666;
    motion_at_us = now;
    float v[6];
    for (unsigned i = 0; i < 6; ++i) v[i] = sensor_if.get_sensor_input(0, RETRO_SENSOR_ACCELEROMETER_X + i);
    for (size_t port : {size_t(0), size_t(8)}) pad->SetMotionState(port, dt, v[3], v[4], v[5], v[0], v[1], v[2]);
}
bool touching = false;

void PollInput() {
    if (!input_state_cb || !input) return;
    auto* pad = input->GetVirtualGamepad();
    if (!pad) return;
    for (unsigned player = 0; player < unsigned(num_players); ++player) {
        // Eden's virtual gamepad: port = player; player 1 also on port 8, the handheld controller's
        auto send = [&](auto&& f) { f(size_t(player)); if (player == 0) f(size_t(8)); };
        for (const auto& m : kButtons) {
            const bool down = input_state_cb(player, RETRO_DEVICE_JOYPAD, 0, m.retro) != 0;
            const int id = static_cast<int>(m.button);
            if (down != prev_buttons[player][id]) {
                prev_buttons[player][id] = down;
                send([&](size_t port) { pad->SetButtonState(port, m.button, down); });
            }
        }
        auto axis = [&](unsigned index, unsigned id, float sign) {
            return input_state_cb(player, RETRO_DEVICE_ANALOG, index, id) * sign / 32767.0f;
        };
        const float lx = axis(RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, 1);
        const float ly = axis(RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, -1);
        const float rx = axis(RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X, 1);
        const float ry = axis(RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, -1);
        send([&](size_t port) {
            pad->SetStickPosition(port, VS::Left, lx, ly);
            pad->SetStickPosition(port, VS::Right, rx, ry);
        });
    }
    SendRumble(pad);
    SendMotion(pad);
    // The touch screen: the frontend's pointer (-0x7fff..0x7fff over the picture) as Eden's finger 0 (0..1)
    if (auto* ts = input->GetTouchScreen()) {
        const bool down = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) != 0;
        if (down) {
            const float x = std::clamp((input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X) + 32767) / 65534.0f, 0.0f, 1.0f);
            const float y = std::clamp((input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y) + 32767) / 65534.0f, 0.0f, 1.0f);
            if (touching) ts->TouchMoved(x, y, 0); else ts->TouchPressed(x, y, 0);
            touching = true;
        } else if (touching) {
            ts->TouchReleased(0);
            touching = false;
        }
    }
}

// ---------------------------------------------------------------- pause watchdog

void WatchdogLoop() {
    while (!watchdog_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::scoped_lock lock(run_mutex);
        if (loaded && !sys_paused && NowMs() - last_run_ms.load() > 300) {
            sys->Pause();
            sys_paused = true;
            ALOG("paused (frontend stopped running frames)");
        }
    }
}

void DrainLoop() {
    while (!drain_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
        if (!force_drain.load() && NowMs() - last_run_ms.load() < 100) continue;
        std::scoped_lock rlock(reader_mutex);
        if (!reader) continue;
        AImage* img = nullptr;
        while (AImageReader_acquireNextImage(reader, &img) == AMEDIA_OK && img) {
            AImage_delete(img);
            img = nullptr;
        }
    }
}

void CopyKeysIn() {
    // ArmPlay puts prod.keys / title.keys in <system>/Eden/keys, which is already Eden's KeysDir.
    // Also take them from <system>/keys or <system> itself if the user dropped them there.
    const auto keys_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::KeysDir);
    std::error_code ec;
    std::filesystem::create_directories(keys_dir, ec);
    for (const auto& from : {std::filesystem::path(system_dir) / "keys", std::filesystem::path(system_dir)}) {
        for (const char* name : {"prod.keys", "title.keys"}) {
            const auto src = from / name;
            const auto dst = keys_dir / name;
            if (std::filesystem::exists(src, ec) && !std::filesystem::exists(dst, ec)) {
                std::filesystem::copy_file(src, dst, ec);
                ALOG("copied %s into Eden's keys folder", name);
            }
        }
    }
}

} // namespace

extern "C" {

RETRO_API unsigned retro_api_version() {
    return RETRO_API_VERSION;
}

RETRO_API void retro_set_environment(retro_environment_t cb) {
    env_cb = cb;
    static const retro_variable vars[] = {
        {"eden_resolution", "Resolution; 1x|0.5x|0.75x|1.5x|2x|3x"},
        {"eden_docked", "Console mode; Handheld|Docked"},
        {"eden_gpu_accuracy", "GPU accuracy; Low|High"},
        {"eden_cpu_accuracy", "CPU accuracy; Auto|Accurate|Unsafe"},
        {"eden_async_shaders", "Build shaders in the background; ON|OFF"},
        {"eden_speed_limit", "Speed limit; ON|OFF"},
        {"eden_audio", "Sound; ArmPlay|Device"},
        {"eden_players", "Players; 1|2|3|4"},
        {"eden_keyboard", "Keyboard in games; Switch|Simple"},
        {nullptr, nullptr},
    };
    cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void*)vars);
    bool no_game = false;
    cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

RETRO_API void retro_get_system_info(retro_system_info* info) {
    std::memset(info, 0, sizeof(*info));
    info->library_name = "Eden";
    info->library_version = "armplay";
    info->valid_extensions = "nsp|xci|nca|nro|nso";
    info->need_fullpath = true;
    info->block_extract = true;
}

RETRO_API void retro_get_system_av_info(retro_system_av_info* info) {
    std::memset(info, 0, sizeof(*info));
    info->geometry.base_width = out_w;
    info->geometry.base_height = out_h;
    info->geometry.max_width = out_w;
    info->geometry.max_height = out_h;
    info->geometry.aspect_ratio = armplay_mk8d_ratio > 0.0 ? float(armplay_mk8d_ratio) : 16.0f / 9.0f;   // widescreen mod: the 16:9 frame is shown stretched to the phone
    info->timing.fps = 60.0;
    info->timing.sample_rate = 48000.0;
}

// Phones with 6 GB of memory or less: Eden's graphics caches get at most 30% of it (see apply_patch.py, part 6). 0 = no limit
extern "C" unsigned long long armplay_mem_cap = 0;

RETRO_API void retro_init() {
    {
        const unsigned long long total = (unsigned long long)sysconf(_SC_PHYS_PAGES) * (unsigned long long)sysconf(_SC_PAGESIZE);
        armplay_mem_cap = total && total <= 6656ULL * 1024 * 1024 ? total * 3 / 10 : 0;
    }
    const char* dir = nullptr;
    if (env_cb && env_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir) system_dir = dir;
    eden_dir = (std::filesystem::path(system_dir) / "Eden").string();
    std::error_code ec;
    std::filesystem::create_directories(eden_dir, ec);
    Common::FS::SetAppDirectory(eden_dir);
    status_path = (std::filesystem::path(eden_dir) / "armplay.txt").string();
    ALOG("Eden folder: %s", eden_dir.c_str());

    Common::Log::Initialize();
    Common::Log::Start();

    CopyKeysIn();
    Core::Crypto::KeyManager::Instance().ReloadKeys();

    Network::Init();          // the room member Eden's local wireless (LDN) and sockets go through
    sys = std::make_unique<Core::System>();
    sys->Initialize();
    input = std::make_unique<InputCommon::InputSubsystem>();
    input->Initialize();

    vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    sys->SetFilesystem(vfs);
    sys->GetUserChannel().clear();
    manual_provider = std::make_unique<FileSys::ManualContentProvider>();
    sys->SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    sys->RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, manual_provider.get());
    sys->GetFileSystemController().CreateFactories(*vfs);
}

RETRO_API void retro_deinit() {
    watchdog_stop = true;
    if (watchdog.joinable()) watchdog.join();
    input.reset();
    sys.reset();
    Network::Shutdown();
    Common::Log::Stop();
}

RETRO_API bool retro_load_game(const retro_game_info* game) {
    if (!game || !game->path || !sys) return false;
    ApplyOptions();

    hw_render.context_type = RETRO_HW_CONTEXT_OPENGLES3;
    hw_render.version_major = 3;
    hw_render.version_minor = 0;
    hw_render.context_reset = ContextReset;
    hw_render.context_destroy = ContextDestroy;
    hw_render.bottom_left_origin = true;
    hw_render.depth = false;
    hw_render.stencil = false;
    if (!env_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render)) {
        ALOG("the frontend has no GLES3 context");
        return false;
    }

    rumble_if = {};
    env_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble_if);
    sensor_if = {};
    if (env_cb(RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE, &sensor_if) && sensor_if.set_sensor_state) {
        sensor_if.set_sensor_state(0, RETRO_SENSOR_ACCELEROMETER_ENABLE, 60);
        sensor_if.set_sensor_state(0, RETRO_SENSOR_GYROSCOPE_ENABLE, 60);
    }

    // The window Eden presents into.
    if (AImageReader_newWithUsage(out_w, out_h, AIMAGE_FORMAT_RGBA_8888,
                                  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                      AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT,
                                  4, &reader) != AMEDIA_OK) {
        ALOG("could not make the image reader");
        return false;
    }
    ANativeWindow* surface = nullptr;
    AImageReader_getWindow(reader, &surface);

    // The graphics driver: the phone's own, or a Turnip build ArmPlay downloaded (eden_gpu_driver = the driver's .so), loaded with
    // libadrenotools like the Eden app does. Its hook libraries come in the core's zip and sit beside the core.
    void* driver = nullptr;
    driver_note = "driver: the phone's own";
    if (armplay_mem_cap) memory_note = "memory: graphics caches limited to " + std::to_string(armplay_mem_cap >> 20) + " MB (a phone with little memory)";
    if (const char* d = GetVar("eden_gpu_driver"); d && *d && std::filesystem::exists(d)) {
        Dl_info info{};
        dladdr(reinterpret_cast<void*>(&retro_load_game), &info);
        const std::string hook_dir = info.dli_fname ? std::filesystem::path(info.dli_fname).parent_path().string() + "/" : "";
        const std::filesystem::path dp(d);
        const std::string ddir = dp.parent_path().string() + "/";
        const std::string dname = dp.filename().string();
        driver = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, nullptr, hook_dir.c_str(), ddir.c_str(),
                                            dname.c_str(), nullptr, nullptr);
        driver_note = driver ? "driver: " + ddir + dname : "driver: " + std::string(d) + " didn't load (" + (dlerror() ? "dlopen error" : "?") +
                                                               "), using the phone's own";
        ALOG("%s", driver_note.c_str());
    }
    vulkan = driver ? std::make_shared<Common::DynamicLibrary>(driver) : std::make_shared<Common::DynamicLibrary>("libvulkan.so");
    if (!vulkan->IsOpen()) {
        ALOG("could not open libvulkan.so");
        return false;
    }
    window = std::make_unique<ArmPlayWindow>(surface, out_w, out_h, vulkan);

    sys->SetShuttingDown(false);
    sys->ApplySettings();
    Settings::LogSettings();
    sys->HIDCore().ReloadInputDevices();

    std::string path = game->path;
    Service::AM::FrontendAppletParameters params{};
    params.applet_id = Service::AM::AppletId::Application;
    params.launch_type = Service::AM::LaunchType::FrontendInitiated;
    // ArmPlay's "Switch home menu": a file ending .qlaunch starts the console's own home menu from the installed firmware instead
    const bool home = path.size() > 8 && path.compare(path.size() - 8, 8, ".qlaunch") == 0;
    if (home) {
        constexpr u64 qlaunch = static_cast<u64>(Service::AM::AppletProgramId::QLaunch);
        auto nand = sys->GetFileSystemController().GetSystemNANDContents();
        auto nca = nand ? nand->GetEntry(qlaunch, FileSys::ContentRecordType::Program) : nullptr;
        if (!nca) {
            WriteStatus("home menu: not in the installed firmware");
            return false;
        }
        sys->GetFrontendAppletHolder().SetCurrentAppletId(Service::AM::AppletId::QLaunch);
        path = nca->GetFullPath();
        params.program_id = qlaunch;
        params.applet_id = Service::AM::AppletId::QLaunch;
        params.applet_type = Service::AM::AppletType::LibraryApplet;
        params.launch_type = {};
        extra_note = "home menu from the firmware";
    } else if (const auto file = vfs->OpenFile(path, FileSys::OpenMode::Read)) {
        manual_provider->AddEntriesFromContainer(file);
        // Updates and DLC kept beside the game (.nsp / .xci in the same folder) are added for this game only
        u64 program_id = 0;
        auto loader = Loader::GetLoader(*sys, file);
        if (loader && loader->ReadProgramId(program_id) == Loader::ResultStatus::Success && program_id != 0) {
            const u64 base = program_id & ~u64{0xFFF};
            int added = 0, looked = 0;
            std::error_code ec;
            for (const auto& e : std::filesystem::directory_iterator(std::filesystem::path(path).parent_path(), ec)) {
                if (!e.is_regular_file(ec) || e.path().string() == path) continue;
                std::string ext = e.path().extension().string();
                for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (ext != ".nsp" && ext != ".xci") continue;
                looked++;
                if (const auto extra = vfs->OpenFile(e.path().string(), FileSys::OpenMode::Read)) {
                    if (manual_provider->AddEntriesFromContainer(extra, true, base)) added++;
                }
            }
            extra_note = "updates and DLC: looked in " + std::to_string(added) + " of " + std::to_string(looked) +
                         " .nsp/.xci files beside the game";
            ALOG("%s", extra_note.c_str());
        }
    }

    const auto result = sys->Load(*window, path, params);
    if (result != Core::SystemResultStatus::Success) {
        ALOG("Eden could not load the game (status %u)", static_cast<unsigned>(result));
        WriteStatus(("Eden could not load the game, status " + std::to_string(static_cast<unsigned>(result))).c_str());
        return false;
    }
    sys->GPU().Start();
    sys->GetCpuManager().OnGpuReady();
    sys->RegisterExitCallback([] { exit_requested = true; });

    if (Settings::values.use_disk_shader_cache.GetValue()) {
        sys->Renderer().ReadRasterizer()->LoadDiskResources(
            sys->GetApplicationProcessProgramID(), std::stop_token{},
            [](VideoCore::LoadCallbackStage, std::size_t, std::size_t) {});
    }

    {
        std::scoped_lock lock(run_mutex);
        last_run_ms = NowMs();
        void(sys->Run());
        sys_paused = false;
        loaded = true;
    }
    watchdog_stop = false;
    watchdog = std::thread(WatchdogLoop);
    drain_stop = false;
    force_drain = false;
    drain = std::thread(DrainLoop);
    ALOG("running %s at %ux%u", path.c_str(), out_w, out_h);
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info*, size_t) {
    return false;
}

RETRO_API void retro_unload_game() {
    force_drain = true;
    watchdog_stop = true;
    if (watchdog.joinable()) watchdog.join();
    WriteStatus("closing");
    std::scoped_lock lock(run_mutex);
    if (loaded) {
        if (sys_paused) void(sys->Run());
        sys->SetShuttingDown(true);
        sys->ShutdownMainProcess();
        loaded = false;
    }
    drain_stop = true;
    if (drain.joinable()) drain.join();
    window.reset();
    DropImage();
    if (reader) {
        AImageReader_delete(reader);
        reader = nullptr;
    }
}

RETRO_API void retro_run() {
    last_run_ms = NowMs();
    {
        std::scoped_lock lock(run_mutex);
        if (loaded && sys_paused) {
            void(sys->Run());
            sys_paused = false;
            ALOG("resumed");
        }
    }
    if (exit_requested.exchange(false)) {
        env_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
    }
    if (input_poll_cb) input_poll_cb();
    PollInput();
    Present();
    if (audio_batch_cb && loaded) {
        if (auto* sink = AudioCore::Sink::ArmPlaySink::Instance()) {
            static std::vector<s16> sound;
            sink->Pull(sound, 800);          // 48000 Hz / 60 frames
            audio_batch_cb(sound.data(), 800);
        }
    }
    if (++run_calls % 180 == 0) WriteStatus();
}

RETRO_API void retro_reset() {}
RETRO_API void retro_set_controller_port_device(unsigned, unsigned) {}
RETRO_API size_t retro_serialize_size() { return 0; }
RETRO_API bool retro_serialize(void*, size_t) { return false; }
RETRO_API bool retro_unserialize(const void*, size_t) { return false; }
RETRO_API void retro_cheat_reset() {}
RETRO_API void retro_cheat_set(unsigned, bool, const char*) {}
RETRO_API unsigned retro_get_region() { return RETRO_REGION_NTSC; }
RETRO_API void* retro_get_memory_data(unsigned) { return nullptr; }
RETRO_API size_t retro_get_memory_size(unsigned) { return 0; }

} // extern "C"
