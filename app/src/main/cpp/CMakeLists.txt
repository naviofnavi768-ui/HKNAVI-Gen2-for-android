cmake_minimum_required(VERSION 3.22.1)
project("naviemu" LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Boost headers for dynarmic (header-only, host path works for cross-compile)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(Boost_INCLUDE_DIR "/usr/include" CACHE PATH "" FORCE)
set(Boost_NO_SYSTEM_PATHS OFF CACHE BOOL "" FORCE)
set(BOOST_INCLUDEDIR "/usr/include" CACHE PATH "" FORCE)
include_directories(SYSTEM /usr/include)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -isystem /usr/include")

# Dynarmic - only A32 frontend needed
set(DYNARMIC_FRONTENDS "A32" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_FATAL_ERRORS OFF CACHE BOOL "" FORCE)
add_subdirectory(dynarmic)

add_library(naviemu SHARED
    naviemu_jni.cpp
    pe_loader.cpp
    wince_api.cpp
    vfs.cpp
    gps_bridge.cpp
    gl_bridge.cpp
    dynarmic_emu.cpp
)

target_include_directories(naviemu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/dynarmic/src
)

target_link_libraries(naviemu
    dynarmic
    android
    log
    EGL
    GLESv1_CM
    GLESv2
    OpenSLES
)
