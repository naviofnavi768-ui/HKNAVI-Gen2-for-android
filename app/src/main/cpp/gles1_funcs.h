#pragma once
#include <cstdint>
#include <dlfcn.h>
#include <android/log.h>

// OpenGL ES 1.1 type definitions (avoid including GLES/gl.h to prevent symbol conflicts with GLESv2)
typedef unsigned int GLenum1;
typedef unsigned int GLbitfield1;
typedef int GLint1;
typedef int GLsizei1;
typedef unsigned int GLuint1;
typedef float GLfloat1;
typedef float GLclampf1;
typedef unsigned char GLubyte1;
typedef unsigned char GLboolean1;
typedef void GLvoid1;

// GL ES 1.1 constants
#define GL1_VENDOR    0x1F00
#define GL1_RENDERER  0x1F01
#define GL1_VERSION   0x1F02
#define GL1_RGBA      0x1908
#define GL1_UNSIGNED_BYTE 0x1401

// Function pointer types
#define DECL_GL(ret, name, params) typedef ret (*PFN_##name) params; extern PFN_##name p_##name;

DECL_GL(void, glAlphaFunc, (GLenum1 func, GLclampf1 ref))
DECL_GL(void, glBindTexture, (GLenum1 target, GLuint1 texture))
DECL_GL(void, glBlendFunc, (GLenum1 sfactor, GLenum1 dfactor))
DECL_GL(void, glClear, (GLbitfield1 mask))
DECL_GL(void, glClearColor, (GLclampf1 r, GLclampf1 g, GLclampf1 b, GLclampf1 a))
DECL_GL(void, glClearDepthf, (GLclampf1 depth))
DECL_GL(void, glColor4f, (GLfloat1 r, GLfloat1 g, GLfloat1 b, GLfloat1 a))
DECL_GL(void, glColor4ub, (GLubyte1 r, GLubyte1 g, GLubyte1 b, GLubyte1 a))
DECL_GL(void, glColorPointer, (GLint1 size, GLenum1 type, GLsizei1 stride, const GLvoid1* ptr))
DECL_GL(void, glDeleteTextures, (GLsizei1 n, const GLuint1* tex))
DECL_GL(void, glDepthFunc, (GLenum1 func))
DECL_GL(void, glDepthMask, (GLboolean1 flag))
DECL_GL(void, glDepthRangef, (GLclampf1 n, GLclampf1 f))
DECL_GL(void, glDisable, (GLenum1 cap))
DECL_GL(void, glDisableClientState, (GLenum1 arr))
DECL_GL(void, glDrawArrays, (GLenum1 mode, GLint1 first, GLsizei1 count))
DECL_GL(void, glDrawElements, (GLenum1 mode, GLsizei1 count, GLenum1 type, const GLvoid1* idx))
DECL_GL(void, glEnable, (GLenum1 cap))
DECL_GL(void, glEnableClientState, (GLenum1 arr))
DECL_GL(void, glFinish, (void))
DECL_GL(void, glFrustumf, (GLfloat1 l, GLfloat1 r, GLfloat1 b, GLfloat1 t, GLfloat1 n, GLfloat1 f))
DECL_GL(void, glGenTextures, (GLsizei1 n, GLuint1* tex))
DECL_GL(GLenum1, glGetError, (void))
DECL_GL(void, glGetFloatv, (GLenum1 pname, GLfloat1* params))
DECL_GL(void, glGetIntegerv, (GLenum1 pname, GLint1* params))
DECL_GL(const GLubyte1*, glGetString, (GLenum1 name))
DECL_GL(void, glHint, (GLenum1 target, GLenum1 mode))
DECL_GL(void, glLightfv, (GLenum1 light, GLenum1 pname, const GLfloat1* params))
DECL_GL(void, glLoadIdentity, (void))
DECL_GL(void, glLoadMatrixf, (const GLfloat1* m))
DECL_GL(void, glMaterialf, (GLenum1 face, GLenum1 pname, GLfloat1 param))
DECL_GL(void, glMaterialfv, (GLenum1 face, GLenum1 pname, const GLfloat1* params))
DECL_GL(void, glMatrixMode, (GLenum1 mode))
DECL_GL(void, glNormalPointer, (GLenum1 type, GLsizei1 stride, const GLvoid1* ptr))
DECL_GL(void, glOrthof, (GLfloat1 l, GLfloat1 r, GLfloat1 b, GLfloat1 t, GLfloat1 n, GLfloat1 f))
DECL_GL(void, glPopMatrix, (void))
DECL_GL(void, glPushMatrix, (void))
DECL_GL(void, glRotatef, (GLfloat1 angle, GLfloat1 x, GLfloat1 y, GLfloat1 z))
DECL_GL(void, glScalef, (GLfloat1 x, GLfloat1 y, GLfloat1 z))
DECL_GL(void, glScissor, (GLint1 x, GLint1 y, GLsizei1 w, GLsizei1 h))
DECL_GL(void, glShadeModel, (GLenum1 mode))
DECL_GL(void, glStencilFunc, (GLenum1 func, GLint1 ref, GLuint1 mask))
DECL_GL(void, glTexCoordPointer, (GLint1 size, GLenum1 type, GLsizei1 stride, const GLvoid1* ptr))
DECL_GL(void, glTexEnvf, (GLenum1 target, GLenum1 pname, GLfloat1 param))
DECL_GL(void, glTexEnvi, (GLenum1 target, GLenum1 pname, GLint1 param))
DECL_GL(void, glTexImage2D, (GLenum1 target, GLint1 level, GLint1 ifmt, GLsizei1 w, GLsizei1 h, GLint1 border, GLenum1 fmt, GLenum1 type, const GLvoid1* data))
DECL_GL(void, glTexParameterf, (GLenum1 target, GLenum1 pname, GLfloat1 param))
DECL_GL(void, glTexParameteri, (GLenum1 target, GLenum1 pname, GLint1 param))
DECL_GL(void, glTexSubImage2D, (GLenum1 target, GLint1 level, GLint1 x, GLint1 y, GLsizei1 w, GLsizei1 h, GLenum1 fmt, GLenum1 type, const GLvoid1* data))
DECL_GL(void, glTranslatef, (GLfloat1 x, GLfloat1 y, GLfloat1 z))
DECL_GL(void, glVertexPointer, (GLint1 size, GLenum1 type, GLsizei1 stride, const GLvoid1* ptr))
DECL_GL(void, glViewport, (GLint1 x, GLint1 y, GLsizei1 w, GLsizei1 h))
DECL_GL(void, glPointSize, (GLfloat1 size))
DECL_GL(void, glReadPixels, (GLint1 x, GLint1 y, GLsizei1 w, GLsizei1 h, GLenum1 fmt, GLenum1 type, GLvoid1* data))

#undef DECL_GL

bool loadGLES1Functions();
