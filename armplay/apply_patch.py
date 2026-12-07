#!/usr/bin/env python3
"""Changes ArmPlay makes to Eden's source before building it as a libretro core.

Run from the root of an Eden checkout:  python3 <this repo>/armplay/apply_patch.py <this repo>
Each change fails loudly if the code it expects has moved, so an Eden update that breaks it shows up in the build.
"""
import pathlib, shutil, sys

ours = pathlib.Path(sys.argv[1]).resolve()
root = pathlib.Path('.').resolve()

def edit(rel, old, new, count=1):
    p = root / rel
    s = p.read_text()
    n = s.count(old)
    if n < count:
        sys.exit(f'apply_patch: {rel}: expected text not found:\n{old}')
    p.write_text(s.replace(old, new))
    print(f'patched {rel} ({n}x)')

# 1. Build the core instead of Eden's Android app library.
shutil.copytree(ours / 'armplay' / 'libretro', root / 'src' / 'armplay_libretro', dirs_exist_ok=True)
edit('src/CMakeLists.txt',
     'if (ANDROID)\n    add_subdirectory(android/app/src/main/jni)\n    target_include_directories(yuzu-android PRIVATE android/app/src/main)\nendif()',
     'if (ARMPLAY_LIBRETRO)\n    add_subdirectory(armplay_libretro)\nelseif (ANDROID)\n    add_subdirectory(android/app/src/main/jni)\n    target_include_directories(yuzu-android PRIVATE android/app/src/main)\nendif()')

# 2. Eden's Android controller driver talks to its Java side (vibration thread, device list) through JNI.
#    There is no Eden Java side inside ArmPlay, so leave that driver out; input comes in through the virtual gamepad.
edit('src/input_common/main.cpp', '#ifdef __ANDROID__', '#if defined(__ANDROID__) && !defined(ARMPLAY_LIBRETRO)', count=5)

# 3. Sound through the frontend: a hook in front of Eden's sink list (the core sets it and chooses the "null" engine)
edit('src/audio_core/sink/sink_details.cpp',
     'std::unique_ptr<Sink> CreateSinkFromID(Settings::AudioEngine sink_id, std::string_view device_id) {\n',
     '#ifdef ARMPLAY_LIBRETRO\nstd::unique_ptr<Sink> (*g_armplay_sink)(std::string_view) = nullptr;\n#endif\n\n'
     'std::unique_ptr<Sink> CreateSinkFromID(Settings::AudioEngine sink_id, std::string_view device_id) {\n'
     '#ifdef ARMPLAY_LIBRETRO\n    if (g_armplay_sink && sink_id == Settings::AudioEngine::Null) {\n        return g_armplay_sink(device_id);\n    }\n#endif\n')

# 4. Rumble: the virtual gamepad keeps what the game asks its motors for, per port, for the core to hand to the frontend
edit('src/input_common/drivers/virtual_gamepad.h',
     '#include "input_common/input_engine.h"\n',
     '#include <array>\n#include <atomic>\n#include "input_common/input_engine.h"\n')
edit('src/input_common/drivers/virtual_gamepad.h',
     'private:\n',
     '#ifdef ARMPLAY_LIBRETRO\n'
     '    Common::Input::DriverResult SetVibration(const PadIdentifier& identifier,\n'
     '                                             const Common::Input::VibrationStatus& vibration) override {\n'
     '        const auto p = identifier.port % rumble_low.size();\n'
     '        rumble_low[p] = vibration.low_amplitude;\n'
     '        rumble_high[p] = vibration.high_amplitude;\n'
     '        return Common::Input::DriverResult::Success;\n'
     '    }\n'
     '    bool IsVibrationEnabled(const PadIdentifier&) override {\n'
     '        return true;\n'
     '    }\n'
     '    std::array<std::atomic<float>, 10> rumble_low{}, rumble_high{};\n'
     '#endif\n\n'
     'private:\n')
