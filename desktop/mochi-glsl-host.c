/*
 * MochiOS GLSL Liquid Glass Host Runner (GPLv3)
 * Compiles, links, and executes GLSL shaders in /System/Library/Shaders/ on any Linux host
 * with OpenGL ES 3.0 + EGL (Mesa / KMS-GBM / headless pbuffer).
 *
 * Build (on EGL/GLES3 Linux host):
 *   gcc -std=gnu11 -O2 -Wall -Wextra -Werror desktop/mochi-glsl-host.c -lEGL -lGLESv2 -lm -o mochi-glsl-host
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long len = ftell(f);
    if (len <= 0 || len > 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)len, f) != (size_t)len) { free(buf); fclose(f); return NULL; }
    buf[len] = '\0';
    fclose(f);
    return buf;
}

static GLuint compile_shader(GLenum type, const char *path) {
    char *src = read_text_file(path);
    if (!src) {
        fprintf(stderr, "mochi-glsl-host: failed to read %s\n", path);
        return 0;
    }
    GLuint s = glCreateShader(type);
    const char *csrc = src;
    glShaderSource(s, 1, &csrc, NULL);
    glCompileShader(s);
    free(src);

    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "mochi-glsl-host: compile error in %s:\n%s\n", path, log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link_program(const char *vert_path, const char *frag_path) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vert_path);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, frag_path);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        fprintf(stderr, "mochi-glsl-host: link error (%s + %s):\n%s\n", vert_path, frag_path, log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

int main(int argc, char **argv) {
    const char *shader_dir = (argc > 1) ? argv[1] : "/System/Library/Shaders";
    const char *out_ppm    = (argc > 2) ? argv[2] : NULL;
    const int W = 1280, H = 720;

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
        fprintf(stderr, "mochi-glsl-host: EGL display unavailable (requires Mesa/EGL runtime)\n");
        return 1;
    }
    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint ncfg = 0;
    if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) {
        fprintf(stderr, "mochi-glsl-host: no OpenGL ES 3.0 EGLConfig found\n");
        eglTerminate(dpy);
        return 1;
    }
    const EGLint pb_attr[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)) {
        fprintf(stderr, "mochi-glsl-host: failed to activate GLES3 context\n");
        eglTerminate(dpy);
        return 1;
    }

    char p_vert[512], p_wall[512], p_blur[512], p_glass[512];
    snprintf(p_vert,  sizeof(p_vert),  "%.480s/quad.vert.glsl", shader_dir);
    snprintf(p_wall,  sizeof(p_wall),  "%.480s/wallpaper.frag.glsl", shader_dir);
    snprintf(p_blur,  sizeof(p_blur),  "%.480s/kawase_blur.frag.glsl", shader_dir);
    snprintf(p_glass, sizeof(p_glass), "%.480s/liquid_glass.frag.glsl", shader_dir);

    GLuint prog_wall  = link_program(p_vert, p_wall);
    GLuint prog_blur  = link_program(p_vert, p_blur);
    GLuint prog_glass = link_program(p_vert, p_glass);
    if (!prog_wall || !prog_blur || !prog_glass) {
        eglTerminate(dpy);
        return 2;
    }

    /* Fullscreen quad VAO/VBO */
    const float quad[16] = {
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 1.0f
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)(2 * sizeof(float)));

    /* Create offscreen textures/FBOs: 0=sharp wallpaper, 1=kawase ping, 2=kawase pong */
    GLuint tex[3] = {0}, fbo[3] = {0};
    glGenTextures(3, tex);
    glGenFramebuffers(3, fbo);
    for (int i = 0; i < 3; i++) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[i], 0);
    }

    /* Pass 1: Procedural Twilight Sakura wallpaper -> tex[0] */
    glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
    glViewport(0, 0, W, H);
    glUseProgram(prog_wall);
    glUniform2f(glGetUniformLocation(prog_wall, "u_resolution"), (float)W, (float)H);
    glUniform1f(glGetUniformLocation(prog_wall, "u_time"), 0.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    /* Pass 2: Dual-Kawase blur (downsample -> tex[1], upsample -> tex[2]) */
    glUseProgram(prog_blur);
    glUniform2f(glGetUniformLocation(prog_blur, "u_resolution"), (float)W, (float)H);
    glUniform2f(glGetUniformLocation(prog_blur, "u_texel_size"), 1.0f / (float)W, 1.0f / (float)H);
    glUniform1i(glGetUniformLocation(prog_blur, "u_source"), 0);

    glBindFramebuffer(GL_FRAMEBUFFER, fbo[1]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex[0]);
    glUniform1f(glGetUniformLocation(prog_blur, "u_offset"), 2.0f);
    glUniform1i(glGetUniformLocation(prog_blur, "u_pass_mode"), 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glBindFramebuffer(GL_FRAMEBUFFER, fbo[2]);
    glBindTexture(GL_TEXTURE_2D, tex[1]);
    glUniform1f(glGetUniformLocation(prog_blur, "u_offset"), 3.0f);
    glUniform1i(glGetUniformLocation(prog_blur, "u_pass_mode"), 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    /* Pass 3: Render wallpaper + Refractive Liquid Glass panel -> default pbuffer */
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, W, H);
    glUseProgram(prog_wall);
    glUniform2f(glGetUniformLocation(prog_wall, "u_resolution"), (float)W, (float)H);
    glUniform1f(glGetUniformLocation(prog_wall, "u_time"), 0.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(prog_glass);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, tex[0]);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, tex[2]);
    glUniform1i(glGetUniformLocation(prog_glass, "u_backdrop_sharp"), 0);
    glUniform1i(glGetUniformLocation(prog_glass, "u_backdrop_blur"), 1);
    glUniform2f(glGetUniformLocation(prog_glass, "u_resolution"), (float)W, (float)H);
    glUniform4f(glGetUniformLocation(prog_glass, "u_rect"), 240.0f, 140.0f, 800.0f, 420.0f);
    glUniform1f(glGetUniformLocation(prog_glass, "u_radius"), 22.0f);
    glUniform4f(glGetUniformLocation(prog_glass, "u_tint"), 0.14f, 0.10f, 0.21f, 0.56f);
    glUniform1f(glGetUniformLocation(prog_glass, "u_bevel_px"), 13.0f);
    glUniform1f(glGetUniformLocation(prog_glass, "u_refract_strength"), 9.5f);
    glUniform1f(glGetUniformLocation(prog_glass, "u_dispersion"), 2.4f);
    glUniform1f(glGetUniformLocation(prog_glass, "u_specular"), 0.34f);
    glUniform1f(glGetUniformLocation(prog_glass, "u_frost_grain"), 0.018f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFinish();

    if (out_ppm) {
        unsigned char *rgba = malloc((size_t)W * (size_t)H * 4);
        if (rgba) {
            glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            FILE *fp = fopen(out_ppm, "wb");
            if (fp) {
                fprintf(fp, "P6\n%d %d\n255\n", W, H);
                for (int y = H - 1; y >= 0; y--) {
                    for (int x = 0; x < W; x++) {
                        size_t idx = ((size_t)y * (size_t)W + (size_t)x) * 4;
                        fputc(rgba[idx + 0], fp);
                        fputc(rgba[idx + 1], fp);
                        fputc(rgba[idx + 2], fp);
                    }
                }
                fclose(fp);
            }
            free(rgba);
        }
    }

    printf("MOCHI_GLSL_HOST_OK %dx%d shaders=%s\n", W, H, shader_dir);
    eglTerminate(dpy);
    return 0;
}
