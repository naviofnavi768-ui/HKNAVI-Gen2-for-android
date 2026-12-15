#include "gl_emu.h"
#include "gles1_funcs.h"
#include <EGL/egl.h>
#include <android/log.h>
#include <cstring>

#define TAG "GLEmu"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

GLEmu::GLEmu() {}

GLEmu::~GLEmu() {
    auto dpy = (EGLDisplay)display_;
    if (dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surface_) eglDestroySurface(dpy, (EGLSurface)surface_);
        if (context_) eglDestroyContext(dpy, (EGLContext)context_);
    }
}

bool GLEmu::initContext(int width, int height) {
    width_ = width;
    height_ = height;
    pixel_buffer_.resize(width * height * 4);

    LOGI("Loading GLES1 functions...");
    if (!loadGLES1Functions()) {
        LOGE("Failed to load GLES1 functions - GL rendering disabled");
        return false;
    }

    LOGI("Creating EGL context...");
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) {
        LOGE("eglGetDisplay failed");
        return false;
    }

    EGLint major, minor;
    if (!eglInitialize(dpy, &major, &minor)) {
        LOGE("eglInitialize failed");
        return false;
    }
    LOGI("EGL %d.%d", major, minor);

    EGLint configAttribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 16, EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };

    EGLConfig config;
    EGLint numConfigs;
    if (!eglChooseConfig(dpy, configAttribs, &config, 1, &numConfigs) || numConfigs == 0) {
        LOGE("eglChooseConfig failed");
        return false;
    }

    EGLint pbufAttribs[] = { EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE };
    EGLSurface surf = eglCreatePbufferSurface(dpy, config, pbufAttribs);
    if (surf == EGL_NO_SURFACE) {
        LOGE("eglCreatePbufferSurface failed: 0x%X", eglGetError());
        return false;
    }

    EGLint ctxAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 1, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, ctxAttribs);
    if (ctx == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext failed: 0x%X", eglGetError());
        eglDestroySurface(dpy, surf);
        return false;
    }

    if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
        LOGE("eglMakeCurrent failed: 0x%X", eglGetError());
        eglDestroyContext(dpy, ctx);
        eglDestroySurface(dpy, surf);
        return false;
    }

    display_ = dpy;
    surface_ = surf;
    context_ = ctx;
    context_ready_ = true;

    LOGI("GL ES 1.1 context ready %dx%d", width, height);
    last_readback_ = std::chrono::steady_clock::now();
    return true;
}

void GLEmu::readbackIfNeeded() {
    if (!context_ready_) return;
    has_drawn_ = true;
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_readback_).count();
    if (elapsed < 30) return;
    forceReadback();
}

void GLEmu::forceReadback() {
    if (!context_ready_) return;
    p_glFinish();
    {
        std::lock_guard<std::mutex> lk(pixel_mutex_);
        p_glReadPixels(0, 0, width_, height_, 0x1908/*GL_RGBA*/, 0x1401/*GL_UNSIGNED_BYTE*/, pixel_buffer_.data());
    }
    frame_ready_.store(true, std::memory_order_release);
    last_readback_ = std::chrono::steady_clock::now();
    has_drawn_ = false;
}

bool GLEmu::getFrame(uint8_t* out, int* w, int* h) {
    if (!frame_ready_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(pixel_mutex_);
    *w = width_;
    *h = height_;
    memcpy(out, pixel_buffer_.data(), width_ * height_ * 4);
    frame_ready_.store(false, std::memory_order_release);
    return true;
}
