# Cross-compiles for Android on AArch64 with the NDK, which ANDROID_NDK_HOME or
# ANDROID_NDK_ROOT names: Clang, Bionic and the shared libc++, which bJIT, its embedder and
# their libraries then share. ANDROID_PLATFORM may raise the API level.
if(DEFINED ENV{ANDROID_NDK_HOME})
    set(BJIT_ANDROID_NDK "$ENV{ANDROID_NDK_HOME}")
elseif(DEFINED ENV{ANDROID_NDK_ROOT})
    set(BJIT_ANDROID_NDK "$ENV{ANDROID_NDK_ROOT}")
else()
    message(FATAL_ERROR "set ANDROID_NDK_HOME or ANDROID_NDK_ROOT to the Android NDK")
endif()

set(ANDROID_ABI arm64-v8a)
set(ANDROID_STL c++_shared)
if(NOT ANDROID_PLATFORM)
    set(ANDROID_PLATFORM android-31)
endif()
include("${BJIT_ANDROID_NDK}/build/cmake/android.toolchain.cmake")
