/* Loads the OpenGL 3.3 core functions through SDL (gl_api.h). */
#include "gl_api.h"

#include <stdio.h>
#include <stdlib.h>

#include "port/log.h"

#define RH_GL_DEFINE(type, name) type rhgl_##name;
RH_GL_FUNCS(RH_GL_DEFINE)
#undef RH_GL_DEFINE

int GlApi_Load(void) {
    int ok = 1;
#define RH_GL_LOAD(type, name) \
    rhgl_##name = (type)SDL_GL_GetProcAddress("gl" #name); \
    if (rhgl_##name == NULL) { \
        Port_Log("OpenGL: gl%s missing\n", #name); \
        ok = 0; \
    }
    RH_GL_FUNCS(RH_GL_LOAD)
#undef RH_GL_LOAD
    return ok;
}

static unsigned Compile(const char *name, GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    const char *parts[2];
    parts[0] = "#version 330 core\n";
    parts[1] = src;
    glShaderSource(s, 2, parts, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        Port_Log("OpenGL: %s %s shader: %s\n", name, type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

unsigned GlApi_Program(const char *name, const char *vs, const char *fs, const char *const *attribs) {
    GLuint v = Compile(name, GL_VERTEX_SHADER, vs), f, p;
    GLint ok = 0;
    int i;
    if (!v) return 0;
    f = Compile(name, GL_FRAGMENT_SHADER, fs);
    if (!f) {
        glDeleteShader(v);
        return 0;
    }
    p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    for (i = 0; attribs && attribs[i]; i++) glBindAttribLocation(p, (GLuint)i, attribs[i]);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        Port_Log("OpenGL: %s program: %s\n", name, log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}
