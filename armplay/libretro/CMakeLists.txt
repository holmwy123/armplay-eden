# SPDX-FileCopyrightText: Copyright 2026 ArmPlay
# SPDX-License-Identifier: GPL-3.0-or-later

# android_settings.cpp: Eden's Android-only settings (video_core reads one of them), taken from its Android app as is
add_library(eden_libretro SHARED eden_libretro.cpp libretro.h ${CMAKE_CURRENT_SOURCE_DIR}/../android/app/src/main/jni/android_settings.cpp)
target_include_directories(eden_libretro PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../android/app/src/main/jni ${CMAKE_CURRENT_SOURCE_DIR}/../android/app/src/main)
target_link_libraries(eden_libretro PRIVATE audio_core common core input_common hid_core frontend_common video_core network)
target_link_libraries(eden_libretro PRIVATE ${FFmpeg_LIBRARIES} OpenSSL::SSL)
target_link_libraries(eden_libretro PRIVATE adrenotools android mediandk nativewindow EGL GLESv3 log)
set_target_properties(eden_libretro PROPERTIES PREFIX "lib" OUTPUT_NAME "eden_libretro_android")
# Only the libretro entry points are visible from outside.
target_link_options(eden_libretro PRIVATE "-Wl,-Bsymbolic" "-Wl,--exclude-libs,ALL" "-Wl,--gc-sections")
