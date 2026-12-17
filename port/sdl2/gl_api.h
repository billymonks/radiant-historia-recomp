#ifndef PORT_SDL2_GL_API_H
#define PORT_SDL2_GL_API_H

/* The OpenGL 3.3 functions the PC backend uses, loaded through SDL once a context is current
 * (GlApi_Load). Each gl* name is a pointer here. */
#include <SDL.h>
#include <SDL_opengl.h>

/* GL 1.x entry points have no PFN types in glext.h */
typedef void (APIENTRY *RHPFN_Viewport)(GLint x, GLint y, GLsizei w, GLsizei h);
typedef void (APIENTRY *RHPFN_Scissor)(GLint x, GLint y, GLsizei w, GLsizei h);
typedef void (APIENTRY *RHPFN_Clear)(GLbitfield mask);
typedef void (APIENTRY *RHPFN_ClearColor)(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
typedef void (APIENTRY *RHPFN_ClearDepth)(GLdouble d);
typedef void (APIENTRY *RHPFN_ClearStencil)(GLint s);
typedef void (APIENTRY *RHPFN_Enable)(GLenum cap);
typedef void (APIENTRY *RHPFN_Disable)(GLenum cap);
typedef void (APIENTRY *RHPFN_DepthFunc)(GLenum func);
typedef void (APIENTRY *RHPFN_DepthMask)(GLboolean flag);
typedef void (APIENTRY *RHPFN_StencilFunc)(GLenum func, GLint ref, GLuint mask);
typedef void (APIENTRY *RHPFN_StencilOp)(GLenum sfail, GLenum dpfail, GLenum dppass);
typedef void (APIENTRY *RHPFN_StencilMask)(GLuint mask);
typedef void (APIENTRY *RHPFN_ColorMask)(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
typedef void (APIENTRY *RHPFN_PolygonMode)(GLenum face, GLenum mode);
typedef void (APIENTRY *RHPFN_GenTextures)(GLsizei n, GLuint *t);
typedef void (APIENTRY *RHPFN_DeleteTextures)(GLsizei n, const GLuint *t);
typedef void (APIENTRY *RHPFN_BindTexture)(GLenum target, GLuint t);
typedef void (APIENTRY *RHPFN_TexImage2D)(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt, GLenum type, const void *px);
typedef void (APIENTRY *RHPFN_TexSubImage2D)(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *px);
typedef void (APIENTRY *RHPFN_TexParameteri)(GLenum target, GLenum pname, GLint param);
typedef void (APIENTRY *RHPFN_PixelStorei)(GLenum pname, GLint param);
typedef void (APIENTRY *RHPFN_ReadPixels)(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *px);
typedef void (APIENTRY *RHPFN_ReadBuffer)(GLenum mode);
typedef void (APIENTRY *RHPFN_GetTexImage)(GLenum target, GLint level, GLenum fmt, GLenum type, void *px);
typedef void (APIENTRY *RHPFN_GetTexLevelParameteriv)(GLenum target, GLint level, GLenum pname, GLint *v);
typedef void (APIENTRY *RHPFN_DrawArrays)(GLenum mode, GLint first, GLsizei count);
typedef const GLubyte *(APIENTRY *RHPFN_GetString)(GLenum name);
typedef GLenum (APIENTRY *RHPFN_GetError)(void);
typedef void (APIENTRY *RHPFN_GetIntegerv)(GLenum pname, GLint *data);
typedef void (APIENTRY *RHPFN_Finish)(void);
typedef void (APIENTRY *RHPFN_Flush)(void);

#define RH_GL_FUNCS(X) \
    X(RHPFN_Viewport, Viewport) \
    X(RHPFN_Scissor, Scissor) \
    X(RHPFN_Clear, Clear) \
    X(RHPFN_ClearColor, ClearColor) \
    X(RHPFN_ClearDepth, ClearDepth) \
    X(RHPFN_ClearStencil, ClearStencil) \
    X(PFNGLCLEARBUFFERFVPROC, ClearBufferfv) \
    X(RHPFN_Enable, Enable) \
    X(RHPFN_Disable, Disable) \
    X(PFNGLENABLEIPROC, Enablei) \
    X(PFNGLDISABLEIPROC, Disablei) \
    X(PFNGLBLENDFUNCSEPARATEPROC, BlendFuncSeparate) \
    X(PFNGLBLENDEQUATIONSEPARATEPROC, BlendEquationSeparate) \
    X(RHPFN_DepthFunc, DepthFunc) \
    X(RHPFN_DepthMask, DepthMask) \
    X(RHPFN_StencilFunc, StencilFunc) \
    X(RHPFN_StencilOp, StencilOp) \
    X(RHPFN_StencilMask, StencilMask) \
    X(RHPFN_ColorMask, ColorMask) \
    X(PFNGLCOLORMASKIPROC, ColorMaski) \
    X(RHPFN_PolygonMode, PolygonMode) \
    X(RHPFN_GenTextures, GenTextures) \
    X(RHPFN_DeleteTextures, DeleteTextures) \
    X(RHPFN_BindTexture, BindTexture) \
    X(PFNGLACTIVETEXTUREPROC, ActiveTexture) \
    X(RHPFN_TexImage2D, TexImage2D) \
    X(RHPFN_TexSubImage2D, TexSubImage2D) \
    X(PFNGLTEXIMAGE2DMULTISAMPLEPROC, TexImage2DMultisample) \
    X(PFNGLSAMPLEMASKIPROC, SampleMaski) \
    X(RHPFN_TexParameteri, TexParameteri) \
    X(PFNGLGENERATEMIPMAPPROC, GenerateMipmap) \
    X(RHPFN_PixelStorei, PixelStorei) \
    X(RHPFN_ReadPixels, ReadPixels) \
    X(RHPFN_ReadBuffer, ReadBuffer) \
    X(RHPFN_GetTexImage, GetTexImage) \
    X(RHPFN_GetTexLevelParameteriv, GetTexLevelParameteriv) \
    X(PFNGLGENSAMPLERSPROC, GenSamplers) \
    X(PFNGLDELETESAMPLERSPROC, DeleteSamplers) \
    X(PFNGLBINDSAMPLERPROC, BindSampler) \
    X(PFNGLSAMPLERPARAMETERIPROC, SamplerParameteri) \
    X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers) \
    X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers) \
    X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer) \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D) \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus) \
    X(PFNGLDRAWBUFFERSPROC, DrawBuffers) \
    X(PFNGLBLITFRAMEBUFFERPROC, BlitFramebuffer) \
    X(PFNGLGENBUFFERSPROC, GenBuffers) \
    X(PFNGLDELETEBUFFERSPROC, DeleteBuffers) \
    X(PFNGLBINDBUFFERPROC, BindBuffer) \
    X(PFNGLBUFFERDATAPROC, BufferData) \
    X(PFNGLBUFFERSUBDATAPROC, BufferSubData) \
    X(PFNGLMAPBUFFERRANGEPROC, MapBufferRange) \
    X(PFNGLUNMAPBUFFERPROC, UnmapBuffer) \
    X(PFNGLGENVERTEXARRAYSPROC, GenVertexArrays) \
    X(PFNGLDELETEVERTEXARRAYSPROC, DeleteVertexArrays) \
    X(PFNGLBINDVERTEXARRAYPROC, BindVertexArray) \
    X(PFNGLVERTEXATTRIBPOINTERPROC, VertexAttribPointer) \
    X(PFNGLVERTEXATTRIBIPOINTERPROC, VertexAttribIPointer) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray) \
    X(PFNGLCREATESHADERPROC, CreateShader) \
    X(PFNGLSHADERSOURCEPROC, ShaderSource) \
    X(PFNGLCOMPILESHADERPROC, CompileShader) \
    X(PFNGLGETSHADERIVPROC, GetShaderiv) \
    X(PFNGLGETSHADERINFOLOGPROC, GetShaderInfoLog) \
    X(PFNGLDELETESHADERPROC, DeleteShader) \
    X(PFNGLCREATEPROGRAMPROC, CreateProgram) \
    X(PFNGLATTACHSHADERPROC, AttachShader) \
    X(PFNGLBINDATTRIBLOCATIONPROC, BindAttribLocation) \
    X(PFNGLBINDFRAGDATALOCATIONPROC, BindFragDataLocation) \
    X(PFNGLLINKPROGRAMPROC, LinkProgram) \
    X(PFNGLGETPROGRAMIVPROC, GetProgramiv) \
    X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog) \
    X(PFNGLDELETEPROGRAMPROC, DeleteProgram) \
    X(PFNGLUSEPROGRAMPROC, UseProgram) \
    X(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation) \
    X(PFNGLUNIFORM1IPROC, Uniform1i) \
    X(PFNGLUNIFORM2IPROC, Uniform2i) \
    X(PFNGLUNIFORM4IPROC, Uniform4i) \
    X(PFNGLUNIFORM1FPROC, Uniform1f) \
    X(PFNGLUNIFORM2FPROC, Uniform2f) \
    X(PFNGLUNIFORM4FPROC, Uniform4f) \
    X(PFNGLUNIFORM1IVPROC, Uniform1iv) \
    X(PFNGLUNIFORM4IVPROC, Uniform4iv) \
    X(PFNGLUNIFORM3FVPROC, Uniform3fv) \
    X(PFNGLUNIFORM4FVPROC, Uniform4fv) \
    X(RHPFN_DrawArrays, DrawArrays) \
    X(RHPFN_GetString, GetString) \
    X(RHPFN_GetError, GetError) \
    X(RHPFN_GetIntegerv, GetIntegerv) \
    X(RHPFN_Finish, Finish) \
    X(RHPFN_Flush, Flush)

#define RH_GL_DECLARE(type, name) extern type rhgl_##name;
RH_GL_FUNCS(RH_GL_DECLARE)
#undef RH_GL_DECLARE

/* Loads every function of the list from the current context. FALSE (and a log line) if one
 * is missing. */
int GlApi_Load(void);

#ifndef RH_GL_API_NO_MACROS
#define glViewport rhgl_Viewport
#define glScissor rhgl_Scissor
#define glClear rhgl_Clear
#define glClearColor rhgl_ClearColor
#define glClearDepth rhgl_ClearDepth
#define glClearStencil rhgl_ClearStencil
#define glClearBufferfv rhgl_ClearBufferfv
#define glEnable rhgl_Enable
#define glDisable rhgl_Disable
#define glEnablei rhgl_Enablei
#define glDisablei rhgl_Disablei
#define glBlendFuncSeparate rhgl_BlendFuncSeparate
#define glBlendEquationSeparate rhgl_BlendEquationSeparate
#define glDepthFunc rhgl_DepthFunc
#define glDepthMask rhgl_DepthMask
#define glStencilFunc rhgl_StencilFunc
#define glStencilOp rhgl_StencilOp
#define glStencilMask rhgl_StencilMask
#define glColorMask rhgl_ColorMask
#define glColorMaski rhgl_ColorMaski
#define glPolygonMode rhgl_PolygonMode
#define glGenTextures rhgl_GenTextures
#define glDeleteTextures rhgl_DeleteTextures
#define glBindTexture rhgl_BindTexture
#define glActiveTexture rhgl_ActiveTexture
#define glTexImage2D rhgl_TexImage2D
#define glTexImage2DMultisample rhgl_TexImage2DMultisample
#define glSampleMaski rhgl_SampleMaski
#define glTexSubImage2D rhgl_TexSubImage2D
#define glTexParameteri rhgl_TexParameteri
#define glGenerateMipmap rhgl_GenerateMipmap
#define glPixelStorei rhgl_PixelStorei
#define glReadPixels rhgl_ReadPixels
#define glReadBuffer rhgl_ReadBuffer
#define glGetTexImage rhgl_GetTexImage
#define glGetTexLevelParameteriv rhgl_GetTexLevelParameteriv
#define glGenSamplers rhgl_GenSamplers
#define glDeleteSamplers rhgl_DeleteSamplers
#define glBindSampler rhgl_BindSampler
#define glSamplerParameteri rhgl_SamplerParameteri
#define glGenFramebuffers rhgl_GenFramebuffers
#define glDeleteFramebuffers rhgl_DeleteFramebuffers
#define glBindFramebuffer rhgl_BindFramebuffer
#define glFramebufferTexture2D rhgl_FramebufferTexture2D
#define glCheckFramebufferStatus rhgl_CheckFramebufferStatus
#define glDrawBuffers rhgl_DrawBuffers
#define glBlitFramebuffer rhgl_BlitFramebuffer
#define glGenBuffers rhgl_GenBuffers
#define glDeleteBuffers rhgl_DeleteBuffers
#define glBindBuffer rhgl_BindBuffer
#define glBufferData rhgl_BufferData
#define glBufferSubData rhgl_BufferSubData
#define glMapBufferRange rhgl_MapBufferRange
#define glUnmapBuffer rhgl_UnmapBuffer
#define glGenVertexArrays rhgl_GenVertexArrays
#define glDeleteVertexArrays rhgl_DeleteVertexArrays
#define glBindVertexArray rhgl_BindVertexArray
#define glVertexAttribPointer rhgl_VertexAttribPointer
#define glVertexAttribIPointer rhgl_VertexAttribIPointer
#define glEnableVertexAttribArray rhgl_EnableVertexAttribArray
#define glCreateShader rhgl_CreateShader
#define glShaderSource rhgl_ShaderSource
#define glCompileShader rhgl_CompileShader
#define glGetShaderiv rhgl_GetShaderiv
#define glGetShaderInfoLog rhgl_GetShaderInfoLog
#define glDeleteShader rhgl_DeleteShader
#define glCreateProgram rhgl_CreateProgram
#define glAttachShader rhgl_AttachShader
#define glBindAttribLocation rhgl_BindAttribLocation
#define glBindFragDataLocation rhgl_BindFragDataLocation
#define glLinkProgram rhgl_LinkProgram
#define glGetProgramiv rhgl_GetProgramiv
#define glGetProgramInfoLog rhgl_GetProgramInfoLog
#define glDeleteProgram rhgl_DeleteProgram
#define glUseProgram rhgl_UseProgram
#define glGetUniformLocation rhgl_GetUniformLocation
#define glUniform1i rhgl_Uniform1i
#define glUniform2i rhgl_Uniform2i
#define glUniform4i rhgl_Uniform4i
#define glUniform1f rhgl_Uniform1f
#define glUniform2f rhgl_Uniform2f
#define glUniform4f rhgl_Uniform4f
#define glUniform1iv rhgl_Uniform1iv
#define glUniform4iv rhgl_Uniform4iv
#define glUniform4fv rhgl_Uniform4fv
#define glUniform3fv rhgl_Uniform3fv
#define glDrawArrays rhgl_DrawArrays
#define glGetString rhgl_GetString
#define glGetError rhgl_GetError
#define glGetIntegerv rhgl_GetIntegerv
#define glFinish rhgl_Finish
#define glFlush rhgl_Flush
#endif

/* Compiles and links a vertex and a fragment shader (GLSL 3.30 core); 0 and a log line on
 * failure. Attribute i is bound to attribs[i] (NULL-terminated, may be NULL). */
unsigned GlApi_Program(const char *name, const char *vs, const char *fs, const char *const *attribs);

#endif /* PORT_SDL2_GL_API_H */
