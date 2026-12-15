cmake_minimum_required(VERSION 3.22.1)
project("naviemu")

add_library(naviemu SHARED
    naviemu_jni.cpp
    pe_loader.cpp
    wince_api.cpp
    vfs.cpp
    gps_bridge.cpp
    gl_bridge.cpp
    gl_emu.cpp
)

target_link_libraries(naviemu
    android
    log
    EGL
    GLESv1_CM
    GLESv2
    OpenSLES
)
