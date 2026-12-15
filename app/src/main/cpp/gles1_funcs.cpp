#include "gles1_funcs.h"
#include <dlfcn.h>
#include <android/log.h>

#define TAG "GLES1"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define DEF_GL(name) PFN_##name p_##name = nullptr;

DEF_GL(glAlphaFunc) DEF_GL(glBindTexture) DEF_GL(glBlendFunc) DEF_GL(glClear)
DEF_GL(glClearColor) DEF_GL(glClearDepthf) DEF_GL(glColor4f) DEF_GL(glColor4ub)
DEF_GL(glColorPointer) DEF_GL(glDeleteTextures) DEF_GL(glDepthFunc) DEF_GL(glDepthMask)
DEF_GL(glDepthRangef) DEF_GL(glDisable) DEF_GL(glDisableClientState)
DEF_GL(glDrawArrays) DEF_GL(glDrawElements) DEF_GL(glEnable) DEF_GL(glEnableClientState)
DEF_GL(glFinish) DEF_GL(glFrustumf) DEF_GL(glGenTextures) DEF_GL(glGetError)
DEF_GL(glGetFloatv) DEF_GL(glGetIntegerv) DEF_GL(glGetString) DEF_GL(glHint)
DEF_GL(glLightfv) DEF_GL(glLoadIdentity) DEF_GL(glLoadMatrixf) DEF_GL(glMaterialf)
DEF_GL(glMaterialfv) DEF_GL(glMatrixMode) DEF_GL(glNormalPointer) DEF_GL(glOrthof)
DEF_GL(glPopMatrix) DEF_GL(glPushMatrix) DEF_GL(glRotatef) DEF_GL(glScalef)
DEF_GL(glScissor) DEF_GL(glShadeModel) DEF_GL(glStencilFunc) DEF_GL(glTexCoordPointer)
DEF_GL(glTexEnvf) DEF_GL(glTexEnvi) DEF_GL(glTexImage2D) DEF_GL(glTexParameterf)
DEF_GL(glTexParameteri) DEF_GL(glTexSubImage2D) DEF_GL(glTranslatef)
DEF_GL(glVertexPointer) DEF_GL(glViewport) DEF_GL(glPointSize) DEF_GL(glReadPixels)

#undef DEF_GL

bool loadGLES1Functions() {
    void* lib = dlopen("libGLESv1_CM.so", RTLD_NOW);
    if (!lib) {
        LOGE("Failed to dlopen libGLESv1_CM.so: %s", dlerror());
        return false;
    }

    #define LOAD(name) p_##name = (PFN_##name)dlsym(lib, #name); \
        if (!p_##name) { LOGE("dlsym failed: " #name); return false; }

    LOAD(glAlphaFunc) LOAD(glBindTexture) LOAD(glBlendFunc) LOAD(glClear)
    LOAD(glClearColor) LOAD(glClearDepthf) LOAD(glColor4f) LOAD(glColor4ub)
    LOAD(glColorPointer) LOAD(glDeleteTextures) LOAD(glDepthFunc) LOAD(glDepthMask)
    LOAD(glDepthRangef) LOAD(glDisable) LOAD(glDisableClientState)
    LOAD(glDrawArrays) LOAD(glDrawElements) LOAD(glEnable) LOAD(glEnableClientState)
    LOAD(glFinish) LOAD(glFrustumf) LOAD(glGenTextures) LOAD(glGetError)
    LOAD(glGetFloatv) LOAD(glGetIntegerv) LOAD(glGetString) LOAD(glHint)
    LOAD(glLightfv) LOAD(glLoadIdentity) LOAD(glLoadMatrixf) LOAD(glMaterialf)
    LOAD(glMaterialfv) LOAD(glMatrixMode) LOAD(glNormalPointer) LOAD(glOrthof)
    LOAD(glPopMatrix) LOAD(glPushMatrix) LOAD(glRotatef) LOAD(glScalef)
    LOAD(glScissor) LOAD(glShadeModel) LOAD(glStencilFunc) LOAD(glTexCoordPointer)
    LOAD(glTexEnvf) LOAD(glTexEnvi) LOAD(glTexImage2D) LOAD(glTexParameterf)
    LOAD(glTexParameteri) LOAD(glTexSubImage2D) LOAD(glTranslatef)
    LOAD(glVertexPointer) LOAD(glViewport) LOAD(glPointSize) LOAD(glReadPixels)

    #undef LOAD
    LOGI("All GLES1 functions loaded via dlsym");
    return true;
}
