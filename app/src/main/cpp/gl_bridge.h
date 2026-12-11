#pragma once
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <cstdint>

class GLBridge {
public:
    GLBridge();
    ~GLBridge();

    bool init(int width, int height);
    void beginFrame();
    void endFrame();
    void renderFramebuffer(uint8_t* pixels, int w, int h);

    int getWidth() const { return width_; }
    int getHeight() const { return height_; }

private:
    int width_ = 800, height_ = 480;
    GLuint framebuffer_tex_ = 0;
    GLuint program_ = 0;
    GLuint vbo_ = 0;

    void initShaders();
};
