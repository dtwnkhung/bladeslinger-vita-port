#ifndef BLADESLINGER_EGL_SHIM_H
#define BLADESLINGER_EGL_SHIM_H

#include <vitaGL.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void egl_shim_ensure_vgl_init(void);
void egl_shim_boot_progress(float progress, const char *title, const char *subtitle);
void egl_shim_swap_buffers(void);
void egl_shim_toggle_hud(void);
int  egl_shim_get_hud(void);
void egl_shim_set_fps_cap(int fps);
int  egl_shim_get_fps_cap(void);
void egl_shim_invalidate_gl_state(void);

#define BS_SFP __attribute__((pcs("aapcs")))

/* GLES 2.0 / 1.1 wrappers exported to libunity.so (float-arg functions use pcs("aapcs")) */
void bs_glUseProgram(GLuint program);
void bs_glActiveTexture(GLenum texture);
void bs_glBindTexture(GLenum target, GLuint texture);
void bs_glEnable(GLenum cap);
void bs_glDisable(GLenum cap);
void bs_glDepthMask(GLboolean flag);
void bs_glDepthFunc(GLenum func);
void bs_glBlendFunc(GLenum sfactor, GLenum dfactor);
void bs_glBlendFuncSeparate(GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha);
void bs_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
void bs_glCullFace(GLenum mode);
void bs_glFrontFace(GLenum mode);
void bs_glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void bs_glScissor(GLint x, GLint y, GLsizei width, GLsizei height);
const GLubyte *bs_glGetString(GLenum name);
void bs_glGetIntegerv(GLenum pname, GLint *params);
void bs_glGetFloatv(GLenum pname, GLfloat *params);
void bs_glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length);
void bs_glCompileShader(GLuint shader);
GLuint bs_glCreateProgram(void);
void bs_glAttachShader(GLuint program, GLuint shader);
void bs_glDeleteProgram(GLuint program);
void bs_glDeleteShader(GLuint shader);
void bs_glDeleteTextures(GLsizei n, const GLuint *textures);
void bs_glBindBuffer(GLenum target, GLuint buffer);
void bs_glDeleteBuffers(GLsizei n, const GLuint *buffers);
void bs_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage);
void bs_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data);
void bs_glEnableVertexAttribArray(GLuint index);
void bs_glDisableVertexAttribArray(GLuint index);
void bs_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer);
void bs_glTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *pixels);
void bs_glCopyTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff, GLint x, GLint y, GLsizei w, GLsizei h);
void bs_glBindAttribLocation(GLuint program, GLuint index, const GLchar *name);
void bs_glLinkProgram(GLuint program);
void bs_glTexParameteri(GLenum target, GLenum pname, GLint param);
BS_SFP void bs_glTexParameterf(GLenum target, GLenum pname, GLfloat param);
BS_SFP void bs_glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a);
BS_SFP void bs_glClearDepthf(GLclampf d);
BS_SFP void bs_glDepthRangef(GLclampf n, GLclampf f);
BS_SFP void bs_glBlendColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a);
BS_SFP void bs_glLineWidth(GLfloat w);
BS_SFP void bs_glPolygonOffset(GLfloat factor, GLfloat units);
BS_SFP void bs_glSampleCoverage(GLclampf value, GLboolean invert);
BS_SFP void bs_glUniform1f(GLint loc, GLfloat v0);
BS_SFP void bs_glUniform2f(GLint loc, GLfloat v0, GLfloat v1);
BS_SFP void bs_glUniform3f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2);
BS_SFP void bs_glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
BS_SFP void bs_glVertexAttrib1f(GLuint idx, GLfloat v0);
BS_SFP void bs_glVertexAttrib2f(GLuint idx, GLfloat v0, GLfloat v1);
BS_SFP void bs_glVertexAttrib3f(GLuint idx, GLfloat v0, GLfloat v1, GLfloat v2);
BS_SFP void bs_glVertexAttrib4f(GLuint idx, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
BS_SFP void bs_glAlphaFunc(GLenum func, GLclampf ref);
BS_SFP void bs_glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
BS_SFP void bs_glFogf(GLenum pname, GLfloat param);
BS_SFP void bs_glMaterialf(GLenum face, GLenum pname, GLfloat param);
BS_SFP void bs_glTexEnvf(GLenum target, GLenum pname, GLfloat param);
void bs_glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                               GLsizei width, GLsizei height, GLint border,
                               GLsizei imageSize, const void *data);
void bs_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                     GLsizei width, GLsizei height, GLint border,
                     GLenum format, GLenum type, const void *pixels);
void bs_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices);
void bs_glDrawArrays(GLenum mode, GLint first, GLsizei count);
void bs_glGenFramebuffers(GLsizei n, GLuint *ids);
void bs_glDeleteFramebuffers(GLsizei n, const GLuint *ids);
void bs_glBindFramebuffer(GLenum target, GLuint fb);
void bs_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint tex, GLint level);
void bs_glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height);
void bs_glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb);
GLenum bs_glCheckFramebufferStatus(GLenum target);
void bs_glPixelStorei(GLenum pname, GLint param);
void bs_glGenerateMipmap(GLenum target);
void *bs_glMapBufferOES(GLenum target, GLenum access);
GLboolean bs_glUnmapBufferOES(GLenum target);
void bs_glGetFramebufferAttachmentParameterivOES(GLenum target, GLenum attachment, GLenum pname, GLint *params);
void bs_glGetShaderSource(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *source);
void bs_glGetUniformfv(GLuint program, GLint location, GLfloat *params);
void bs_glGetUniformiv(GLuint program, GLint location, GLint *params);
void bs_glGetVertexAttribiv(GLuint index, GLenum pname, GLint *params);
void bs_glGetVertexAttribPointerv(GLuint index, GLenum pname, void **pointer);
void bs_glFogx(GLenum pname, GLint param);
BS_SFP void bs_glLightf(GLenum light, GLenum pname, GLfloat param);
BS_SFP void bs_glLightModelf(GLenum pname, GLfloat param);
void *bs_eglGetProcAddress(const char *procname);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_EGL_SHIM_H
