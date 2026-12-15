#include "gl_emu.h"
#include "gles1_funcs.h"
#include <android/log.h>
#include <cstring>

#define TAG "GLEmu"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

GLEmu::GLEmu() {}

GLEmu::~GLEmu() {
    if (display_ != EGL_NO_DISPLAY) {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
        if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
        // Do NOT call eglTerminate - it's shared with GLSurfaceView
    }
}

bool GLEmu::initContext(int width, int height) {
    width_ = width;
    height_ = height;
    pixel_buffer_.resize(width * height * 4);

    if (!loadGLES1Functions()) {
        LOGE("Failed to load GLES1 functions");
        return false;
    }

    display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display_ == EGL_NO_DISPLAY) {
        LOGE("eglGetDisplay failed");
        return false;
    }

    EGLint major, minor;
    if (!eglInitialize(display_, &major, &minor)) {
        LOGE("eglInitialize failed");
        return false;
    }
    LOGI("EGL %d.%d initialized", major, minor);

    EGLint configAttribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 16,
        EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };

    EGLConfig config;
    EGLint numConfigs;
    if (!eglChooseConfig(display_, configAttribs, &config, 1, &numConfigs) || numConfigs == 0) {
        LOGE("eglChooseConfig failed");
        return false;
    }

    EGLint pbufferAttribs[] = {
        EGL_WIDTH, width,
        EGL_HEIGHT, height,
        EGL_NONE
    };
    surface_ = eglCreatePbufferSurface(display_, config, pbufferAttribs);
    if (surface_ == EGL_NO_SURFACE) {
        LOGE("eglCreatePbufferSurface failed: 0x%X", eglGetError());
        return false;
    }

    EGLint contextAttribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 1,
        EGL_NONE
    };
    context_ = eglCreateContext(display_, config, EGL_NO_CONTEXT, contextAttribs);
    if (context_ == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext failed: 0x%X", eglGetError());
        return false;
    }

    if (!eglMakeCurrent(display_, surface_, surface_, context_)) {
        LOGE("eglMakeCurrent failed: 0x%X", eglGetError());
        return false;
    }

    const char* vendor = (const char*)p_glGetString(GL1_VENDOR);
    const char* renderer = (const char*)p_glGetString(GL1_RENDERER);
    const char* version = (const char*)p_glGetString(GL1_VERSION);
    LOGI("GL ES 1.1 context created: %dx%d", width, height);
    LOGI("GL_VENDOR: %s", vendor ? vendor : "(null)");
    LOGI("GL_RENDERER: %s", renderer ? renderer : "(null)");
    LOGI("GL_VERSION: %s", version ? version : "(null)");

    last_readback_ = std::chrono::steady_clock::now();
    return true;
}

void GLEmu::readbackIfNeeded() {
    has_drawn_ = true;
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_readback_).count();
    if (elapsed < 30) return;
    forceReadback();
}

void GLEmu::forceReadback() {
    p_glFinish();
    {
        std::lock_guard<std::mutex> lk(pixel_mutex_);
        p_glReadPixels(0, 0, width_, height_, GL1_RGBA, GL1_UNSIGNED_BYTE, pixel_buffer_.data());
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
