cmake_minimum_required(VERSION 3.22.1)
project("naviemu" LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Pre-create Boost::boost target — headers are copied into this directory by CI
set(BOOST_LOCAL_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
if(NOT TARGET Boost::boost)
    add_library(Boost::boost INTERFACE IMPORTED)
    set_target_properties(Boost::boost PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${BOOST_LOCAL_DIR}"
    )
endif()
set(Boost_FOUND TRUE CACHE BOOL "" FORCE)
set(Boost_INCLUDE_DIRS "${BOOST_LOCAL_DIR}" CACHE PATH "" FORCE)
set(Boost_VERSION_STRING "1.74.0" CACHE STRING "" FORCE)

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
    wince_window.cpp
    wince_text.cpp
    wince_search.cpp
    wince_crt.cpp
    wince_smooth.cpp
    wince_gdi.cpp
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
    z
)
