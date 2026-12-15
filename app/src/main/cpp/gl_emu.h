#pragma once
#include <EGL/egl.h>
#include <cstdint>
#include <mutex>
#include <atomic>
#include <vector>
#include <chrono>

class GLEmu {
public:
    GLEmu();
    ~GLEmu();

    bool initContext(int width, int height);
    void readbackIfNeeded();
    void forceReadback();

    bool getFrame(uint8_t* out, int* w, int* h);

    int getWidth() const { return width_; }
    int getHeight() const { return height_; }

private:
    int width_ = 800, height_ = 480;
    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface surface_ = EGL_NO_SURFACE;

    std::mutex pixel_mutex_;
    std::vector<uint8_t> pixel_buffer_;
    std::atomic<bool> frame_ready_{false};
    std::chrono::steady_clock::time_point last_readback_;
    bool has_drawn_ = false;
};
