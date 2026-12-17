#include "gpu_gl.h"
#include "interp.h"
#include <SDL2/SDL.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <algorithm>

struct GpuVertex {
    float x, y;          /* PS1 screen coords relative to current draw clip */
    float u, v;          /* Texel coords (0..255) */
    float r, g, b, a;    /* Vertex color 0..1 */
    float tpage_x, tpage_y;
    float clut_x, clut_y;
    float mode;          /* 0 = untextured, 1 = 4bpp, 2 = 8bpp, 3 = 15bpp */
    float raw_tex;       /* 1 = raw texture (no color mod), 0 = modulated */
    float semi_trans;    /* 1 = semi-transparent */
    float tw_mask_x, tw_mask_y, tw_off_x, tw_off_y;
};

struct DrawBatch {
    GLenum prim_type;
    int blend_mode;   /* -1 = opaque, 0..3 = PS1 ABR modes */
    int first;
    int count;
};

static SDL_Window   *s_win = nullptr;
static SDL_GLContext s_gl  = nullptr;
static GLuint s_prog = 0;
static GLuint s_vram_prog = 0;
static GLuint s_vao = 0, s_vbo = 0;
static GLuint s_vram_tex = 0;
static GLuint s_fbo = 0, s_fbo_tex = 0;
static int s_fbo_w = 0, s_fbo_h = 0;

static int s_scale = 4;
static int s_headless = 0;
static int s_disp_mask = 0;
static u16 s_vram[1024 * 512];
static bool s_vram_dirty = true;
static bool s_vram_written_in_disp = false;

static PsxDrawEnv s_draw_env = {};
static PsxDispEnv s_disp_env = {};

/* GP0 dynamic state updated while walking OT */
static u16 s_cur_tpage = 0;
static int s_clip_x0 = 0, s_clip_y0 = 0, s_clip_x1 = 320, s_clip_y1 = 240;
static int s_ofs_x = 0, s_ofs_y = 0;
static int s_tw_mask_x = 0, s_tw_mask_y = 0, s_tw_off_x = 0, s_tw_off_y = 0;

static std::vector<GpuVertex> s_verts;
static std::vector<DrawBatch> s_batches;

static const char *VS_SRC = R"GLSL(
#version 330 core
layout(location=0) in vec2  a_pos;
layout(location=1) in vec2  a_uv;
layout(location=2) in vec4  a_col;
layout(location=3) in vec4  a_tpage_clut;
layout(location=4) in vec3  a_flags;
layout(location=5) in vec4  a_tw;

uniform vec2 u_clip_origin;
uniform vec2 u_clip_size;

out vec2 v_uv;
out vec4 v_col;
flat out vec4 v_tpage_clut;
flat out vec3 v_flags;
flat out vec4 v_tw;

void main() {
    vec2 p = (a_pos - u_clip_origin) / u_clip_size;
    gl_Position = vec4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    v_uv = a_uv;
    v_col = a_col;
    v_tpage_clut = a_tpage_clut;
    v_flags = a_flags;
    v_tw = a_tw;
}
)GLSL";

static const char *FS_SRC = R"GLSL(
#version 330 core
uniform usampler2D u_vram;
uniform int u_blend_mode;

in vec2 v_uv;
in vec4 v_col;
flat in vec4 v_tpage_clut;
flat in vec3 v_flags;
flat in vec4 v_tw;

out vec4 frag_col;

vec4 unpack_psx16(uint px) {
    float r = float(px & 31u) / 31.0;
    float g = float((px >> 5u) & 31u) / 31.0;
    float b = float((px >> 10u) & 31u) / 31.0;
    float stp = float((px >> 15u) & 1u);
    return vec4(r, g, b, stp);
}

void main() {
    int mode = int(v_flags.x + 0.5);
    float raw_tex = v_flags.y;
    float semi = v_flags.z;
    vec3 out_rgb = v_col.rgb;
    float stp = 1.0;

    if (mode > 0) {
        int iu = int(floor(v_uv.x)) & 255;
        int iv = int(floor(v_uv.y)) & 255;
        int mx = int(v_tw.x + 0.5);
        int my = int(v_tw.y + 0.5);
        int ox = int(v_tw.z + 0.5);
        int oy = int(v_tw.w + 0.5);
        iu = (iu & ~mx) | (ox & mx);
        iv = (iv & ~my) | (oy & my);

        int tpx = int(v_tpage_clut.x + 0.5);
        int tpy = int(v_tpage_clut.y + 0.5);
        int cx  = int(v_tpage_clut.z + 0.5);
        int cy  = int(v_tpage_clut.w + 0.5);

        uint px = 0u;
        if (mode == 1) {
            /* 4-bit CLUT */
            int vx = (tpx + (iu >> 2)) & 1023;
            int vy = (tpy + iv) & 511;
            uint word = texelFetch(u_vram, ivec2(vx, vy), 0).r;
            uint idx = (word >> uint((iu & 3) * 4)) & 15u;
            px = texelFetch(u_vram, ivec2((cx + int(idx)) & 1023, cy & 511), 0).r;
        } else if (mode == 2) {
            /* 8-bit CLUT */
            int vx = (tpx + (iu >> 1)) & 1023;
            int vy = (tpy + iv) & 511;
            uint word = texelFetch(u_vram, ivec2(vx, vy), 0).r;
            uint idx = (word >> uint((iu & 1) * 8)) & 255u;
            px = texelFetch(u_vram, ivec2((cx + int(idx)) & 1023, cy & 511), 0).r;
        } else {
            /* 15-bit direct */
            int vx = (tpx + iu) & 1023;
            int vy = (tpy + iv) & 511;
            px = texelFetch(u_vram, ivec2(vx, vy), 0).r;
        }
        if (px == 0u) discard;
        vec4 tc = unpack_psx16(px);
        stp = tc.a;
        if (raw_tex > 0.5) {
            out_rgb = tc.rgb;
        } else {
            out_rgb = clamp(tc.rgb * v_col.rgb * 2.0, 0.0, 1.0);
        }
    }

    float alpha = 1.0;
    if (semi > 0.5 && (mode == 0 || stp > 0.5)) {
        if (u_blend_mode == 0) alpha = 0.5;
        else if (u_blend_mode == 1) alpha = 1.0;
        else if (u_blend_mode == 2) alpha = 1.0;
        else if (u_blend_mode == 3) alpha = 0.25;
    }
    frag_col = vec4(out_rgb, alpha);
}
)GLSL";

static const char *VRAM_BLIT_VS = R"GLSL(
#version 330 core
out vec2 v_uv;
void main() {
    vec2 pos[4] = vec2[](vec2(-1,-1), vec2(1,-1), vec2(-1,1), vec2(1,1));
    vec2 uv[4]  = vec2[](vec2(0,1), vec2(1,1), vec2(0,0), vec2(1,0));
    gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0);
    v_uv = uv[gl_VertexID];
}
)GLSL";

static const char *VRAM_BLIT_FS = R"GLSL(
#version 330 core
uniform usampler2D u_vram;
uniform vec4 u_rect;
in vec2 v_uv;
out vec4 frag_col;
void main() {
    int vx = (int(u_rect.x + v_uv.x * u_rect.z)) & 1023;
    int vy = (int(u_rect.y + v_uv.y * u_rect.w)) & 511;
    uint px = texelFetch(u_vram, ivec2(vx, vy), 0).r;
    float r = float(px & 31u) / 31.0;
    float g = float((px >> 5u) & 31u) / 31.0;
    float b = float((px >> 10u) & 31u) / 31.0;
    frag_col = vec4(r, g, b, 1.0);
}
)GLSL";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[1024];
        glGetShaderInfoLog(s, sizeof(buf), nullptr, buf);
        fprintf(stderr, "[GPU] Shader error: %s\n", buf);
    }
    return s;
}

static GLuint link_prog(const char *vs, const char *fs) {
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
    GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}

static void ensure_fbo(int w, int h) {
    if (w <= 0) w = 320 * s_scale;
    if (h <= 0) h = 240 * s_scale;
    if (w == s_fbo_w && h == s_fbo_h && s_fbo) return;
    s_fbo_w = w;
    s_fbo_h = h;
    if (!s_fbo) glGenFramebuffers(1, &s_fbo);
    if (!s_fbo_tex) glGenTextures(1, &s_fbo_tex);
    glBindTexture(GL_TEXTURE_2D, s_fbo_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fbo_tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

int gpu_init(int scale, int target_fps, int headless) {
    (void)target_fps;
    s_scale = scale < 1 ? 1 : (scale > 8 ? 8 : scale);
    s_headless = headless;

    if (headless) {
        setenv("SDL_VIDEODRIVER", "offscreen", 0);
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "[GPU] SDL_Init failed: %s\n", SDL_GetError());
        return -1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;
    if (headless) flags |= SDL_WINDOW_HIDDEN;
    s_win = SDL_CreateWindow("Brave Fencer Musashi PC (120+ FPS)",
                             SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             320 * s_scale, 240 * s_scale, flags);
    if (!s_win) {
        fprintf(stderr, "[GPU] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return -1;
    }
    s_gl = SDL_GL_CreateContext(s_win);
    if (!s_gl) {
        fprintf(stderr, "[GPU] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return -1;
    }
    /* Disable VSync so we can pace cleanly at 120/144/240+ FPS */
    SDL_GL_SetSwapInterval(0);

    s_prog = link_prog(VS_SRC, FS_SRC);
    s_vram_prog = link_prog(VRAM_BLIT_VS, VRAM_BLIT_FS);

    glGenVertexArrays(1, &s_vao);
    glGenBuffers(1, &s_vbo);
    glBindVertexArray(s_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, x));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, u));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, r));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, tpage_x));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 3, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, mode));
    glEnableVertexAttribArray(5);
    glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, tw_mask_x));
    glBindVertexArray(0);

    glGenTextures(1, &s_vram_tex);
    glBindTexture(GL_TEXTURE_2D, s_vram_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R16UI, 1024, 512, 0, GL_RED_INTEGER, GL_UNSIGNED_SHORT, s_vram);

    s_disp_env.disp = {0, 0, 320, 240};
    s_draw_env.clip = {0, 0, 320, 240};
    ensure_fbo(320 * s_scale, 240 * s_scale);
    s_verts.reserve(65536);
    s_batches.reserve(4096);
    return 0;
}

void gpu_shutdown(void) {
    if (s_fbo_tex) glDeleteTextures(1, &s_fbo_tex);
    if (s_fbo) glDeleteFramebuffers(1, &s_fbo);
    if (s_vram_tex) glDeleteTextures(1, &s_vram_tex);
    if (s_vbo) glDeleteBuffers(1, &s_vbo);
    if (s_vao) glDeleteVertexArrays(1, &s_vao);
    if (s_prog) glDeleteProgram(s_prog);
    if (s_vram_prog) glDeleteProgram(s_vram_prog);
    if (s_gl) SDL_GL_DeleteContext(s_gl);
    if (s_win) SDL_DestroyWindow(s_win);
    SDL_Quit();
}

void gpu_reset(int mode) {
    (void)mode;
    s_verts.clear();
    s_batches.clear();
    s_cur_tpage = 0;
    s_tw_mask_x = s_tw_mask_y = s_tw_off_x = s_tw_off_y = 0;
}

void gpu_set_disp_mask(int mask) {
    s_disp_mask = mask;
}

void gpu_put_draw_env(const PsxDrawEnv *env) {
    s_draw_env = *env;
    s_clip_x0 = env->clip.x;
    s_clip_y0 = env->clip.y;
    s_clip_x1 = env->clip.x + env->clip.w;
    s_clip_y1 = env->clip.y + env->clip.h;
    s_ofs_x = env->ofs[0];
    s_ofs_y = env->ofs[1];
    s_cur_tpage = env->tpage;

    /* Start a fresh render pass for the new draw buffer */
    s_verts.clear();
    s_batches.clear();

    int rw = env->clip.w > 0 ? env->clip.w : 320;
    int rh = env->clip.h > 0 ? env->clip.h : 240;
    if (rh < 240 && s_disp_env.disp.h >= 240) rh = s_disp_env.disp.h;
    ensure_fbo(rw * s_scale, rh * s_scale);

    glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
    glViewport(0, 0, s_fbo_w, s_fbo_h);
    if (env->isbg) {
        glClearColor(env->r0 / 255.0f, env->g0 / 255.0f, env->b0 / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    } else if (s_vram_written_in_disp) {
        /* Blit current VRAM region into FBO as background */
        if (s_vram_dirty) {
            glBindTexture(GL_TEXTURE_2D, s_vram_tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1024, 512, GL_RED_INTEGER, GL_UNSIGNED_SHORT, s_vram);
            s_vram_dirty = false;
        }
        glDisable(GL_BLEND);
        glUseProgram(s_vram_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s_vram_tex);
        glUniform1i(glGetUniformLocation(s_vram_prog, "u_vram"), 0);
        glUniform4f(glGetUniformLocation(s_vram_prog, "u_rect"),
                    (float)env->clip.x, (float)env->clip.y, (float)rw, (float)rh);
        glBindVertexArray(s_vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void gpu_begin_frame_clear(void) {
    gpu_put_draw_env(&s_draw_env);
}

void gpu_put_disp_env(const PsxDispEnv *env) {
    s_disp_env = *env;
}

static inline u16 pack_rgb555(u8 r, u8 g, u8 b) {
    return (u16)(((r >> 3) & 31) | (((g >> 3) & 31) << 5) | (((b >> 3) & 31) << 10));
}

void gpu_clear_image(const PsxRect *rect, u8 r, u8 g, u8 b) {
    u16 col = pack_rgb555(r, g, b);
    for (int j = 0; j < rect->h; j++) {
        int vy = (rect->y + j) & 511;
        for (int i = 0; i < rect->w; i++) {
            int vx = (rect->x + i) & 1023;
            s_vram[vy * 1024 + vx] = col;
        }
    }
    s_vram_dirty = true;
}

void gpu_load_image(const PsxRect *rect, const u16 *src) {
    if (!src || rect->w <= 0 || rect->h <= 0) return;
    for (int j = 0; j < rect->h; j++) {
        int vy = (rect->y + j) & 511;
        for (int i = 0; i < rect->w; i++) {
            int vx = (rect->x + i) & 1023;
            s_vram[vy * 1024 + vx] = src[j * rect->w + i];
        }
    }
    s_vram_dirty = true;
    if (rect->x < 640 && rect->y < 480) s_vram_written_in_disp = true;
}

void gpu_store_image(const PsxRect *rect, u16 *dst) {
    if (!dst || rect->w <= 0 || rect->h <= 0) return;
    for (int j = 0; j < rect->h; j++) {
        int vy = (rect->y + j) & 511;
        for (int i = 0; i < rect->w; i++) {
            int vx = (rect->x + i) & 1023;
            dst[j * rect->w + i] = s_vram[vy * 1024 + vx];
        }
    }
}

void gpu_move_image(const PsxRect *src, int dst_x, int dst_y) {
    if (src->w <= 0 || src->h <= 0) return;
    std::vector<u16> tmp(src->w * src->h);
    gpu_store_image(src, tmp.data());
    PsxRect dr = {(s16)dst_x, (s16)dst_y, src->w, src->h};
    gpu_load_image(&dr, tmp.data());
}

static void push_batch_verts(GLenum prim_type, int blend_mode, const GpuVertex *v, int n) {
    if (s_batches.empty() || s_batches.back().prim_type != prim_type || s_batches.back().blend_mode != blend_mode) {
        s_batches.push_back({prim_type, blend_mode, (int)s_verts.size(), n});
    } else {
        s_batches.back().count += n;
    }
    s_verts.insert(s_verts.end(), v, v + n);
}

static inline GpuVertex make_vert(s16 sx, s16 sy, float u, float v, u32 rgbc, u16 tpage, u16 clut,
                                  int textured, int raw_tex, int semi) {
    GpuVertex gv = {};
    gv.x = (float)(sx + s_ofs_x);
    gv.y = (float)(sy + s_ofs_y);
    gv.u = u;
    gv.v = v;
    gv.r = (float)(rgbc & 0xFF) / 255.0f;
    gv.g = (float)((rgbc >> 8) & 0xFF) / 255.0f;
    gv.b = (float)((rgbc >> 16) & 0xFF) / 255.0f;
    gv.a = 1.0f;
    if (textured) {
        int tp = (tpage >> 7) & 3;
        gv.mode = (tp == 0) ? 1.0f : ((tp == 1) ? 2.0f : 3.0f);
        gv.tpage_x = (float)((tpage & 0xF) * 64);
        gv.tpage_y = (float)(((tpage >> 4) & 1) * 256);
        gv.clut_x  = (float)((clut & 0x3F) * 16);
        gv.clut_y  = (float)((clut >> 6) & 0x1FF);
    } else {
        gv.mode = 0.0f;
    }
    gv.raw_tex = raw_tex ? 1.0f : 0.0f;
    gv.semi_trans = semi ? 1.0f : 0.0f;
    gv.tw_mask_x = (float)s_tw_mask_x;
    gv.tw_mask_y = (float)s_tw_mask_y;
    gv.tw_off_x  = (float)s_tw_off_x;
    gv.tw_off_y  = (float)s_tw_off_y;
    return gv;
}

static void submit_gp0_packet(CpuCtx *ctx, u32 addr, int count) {
    if (count <= 0) return;
    u32 words[32];
    int n = count < 32 ? count : 32;
    for (int i = 0; i < n; i++) words[i] = mem_r32(ctx, addr + i * 4);

    int pos = 0;
    while (pos < n) {
        const u32 *w = words + pos;
        int rem = n - pos;
        u8 cmd = (u8)(w[0] >> 24);
        u8 grp = cmd >> 5;

        if (grp == 0) {
            if (cmd == 0x02 && rem >= 3) { // FillRect
                PsxRect r;
                r.x = (s16)(w[1] & 0xFFFF); r.y = (s16)(w[1] >> 16);
                r.w = (s16)(w[2] & 0xFFFF); r.h = (s16)(w[2] >> 16);
                gpu_clear_image(&r, (u8)w[0], (u8)(w[0] >> 8), (u8)(w[0] >> 16));
                pos += 3;
            } else {
                pos += 1;
            }
            continue;
        }

        if (grp == 1) { // Polygons (0x20..0x3F)
            int gouraud  = (cmd & 0x10) != 0;
            int quad     = (cmd & 0x08) != 0;
            int textured = (cmd & 0x04) != 0;
            int semi     = (cmd & 0x02) != 0;
            int raw_tex  = (cmd & 0x01) != 0;
            int nv = quad ? 4 : 3;

            u32 col[4];
            s16 vx[4], vy[4];
            u8  vu[4] = {}, vv[4] = {};
            u16 clut = 0, tpage = s_cur_tpage;

            int idx = 0;
            for (int i = 0; i < nv && idx < rem; i++) {
                col[i] = (i == 0 || gouraud) ? w[idx++] : col[0];
                if (idx >= rem) break;
                u32 xy = w[idx++];
                vx[i] = (s16)((s32)((xy & 0x7FFu) << 21) >> 21);
                vy[i] = (s16)((s32)(((xy >> 16) & 0x7FFu) << 21) >> 21);
                if (textured && idx < rem) {
                    u32 uv = w[idx++];
                    vu[i] = (u8)(uv & 0xFF);
                    vv[i] = (u8)((uv >> 8) & 0xFF);
                    if (i == 0) clut = (u16)(uv >> 16);
                    if (i == 1) { tpage = (u16)(uv >> 16); s_cur_tpage = tpage; }
                }
            }
            int bm = semi ? ((tpage >> 5) & 3) : -1;
            GpuVertex gv[6];
            gv[0] = make_vert(vx[0], vy[0], vu[0], vv[0], col[0], tpage, clut, textured, raw_tex, semi);
            gv[1] = make_vert(vx[1], vy[1], vu[1], vv[1], col[1], tpage, clut, textured, raw_tex, semi);
            gv[2] = make_vert(vx[2], vy[2], vu[2], vv[2], col[2], tpage, clut, textured, raw_tex, semi);
            if (!quad) {
                push_batch_verts(GL_TRIANGLES, bm, gv, 3);
            } else {
                gv[3] = gv[1];
                gv[4] = gv[2];
                gv[5] = make_vert(vx[3], vy[3], vu[3], vv[3], col[3], tpage, clut, textured, raw_tex, semi);
                push_batch_verts(GL_TRIANGLES, bm, gv, 6);
            }
            pos += (idx > 0 ? idx : rem);
            continue;
        }

        if (grp == 2) { // Lines (0x40..0x5F)
            int gouraud  = (cmd & 0x10) != 0;
            int polyline = (cmd & 0x08) != 0;
            int semi     = (cmd & 0x02) != 0;
            int bm = semi ? ((s_cur_tpage >> 5) & 3) : -1;

            if (!polyline && rem >= 3) {
                u32 c0 = w[0];
                s16 x0 = (s16)(w[1] & 0xFFFF), y0 = (s16)(w[1] >> 16);
                u32 c1 = (gouraud && rem >= 4) ? w[2] : c0;
                u32 xy1 = (gouraud && rem >= 4) ? w[3] : w[2];
                s16 x1 = (s16)(xy1 & 0xFFFF), y1 = (s16)(xy1 >> 16);
                GpuVertex lv[2] = {
                    make_vert(x0, y0, 0, 0, c0, 0, 0, 0, 0, semi),
                    make_vert(x1, y1, 0, 0, c1, 0, 0, 0, 0, semi),
                };
                push_batch_verts(GL_LINES, bm, lv, 2);
                pos += gouraud ? 4 : 3;
            } else {
                int idx = 0;
                u32 prev_c = w[idx++];
                u32 prev_xy = idx < rem ? w[idx++] : 0;
                while (idx < rem) {
                    if ((w[idx] & 0xF000F000u) == 0x50005000u) { idx++; break; }
                    u32 cur_c = gouraud ? w[idx++] : prev_c;
                    if (idx >= rem || (w[idx] & 0xF000F000u) == 0x50005000u) { if (idx < rem) idx++; break; }
                    u32 cur_xy = w[idx++];
                    GpuVertex lv[2] = {
                        make_vert((s16)(prev_xy & 0xFFFF), (s16)(prev_xy >> 16), 0, 0, prev_c, 0, 0, 0, 0, semi),
                        make_vert((s16)(cur_xy & 0xFFFF),  (s16)(cur_xy >> 16),  0, 0, cur_c,  0, 0, 0, 0, semi),
                    };
                    push_batch_verts(GL_LINES, bm, lv, 2);
                    prev_c = cur_c; prev_xy = cur_xy;
                }
                pos += idx;
            }
            continue;
        }

        if (grp == 3) { // Rectangles / Sprites (0x60..0x7F)
            int size_code = (cmd >> 3) & 3;
            int textured  = (cmd & 0x04) != 0;
            int semi      = (cmd & 0x02) != 0;
            int raw_tex   = (cmd & 0x01) != 0;

            if (rem < 2) { pos = n; break; }
            u32 col = w[0];
            s16 x = (s16)((s32)((w[1] & 0x7FFu) << 21) >> 21);
            s16 y = (s16)((s32)(((w[1] >> 16) & 0x7FFu) << 21) >> 21);
            int idx = 2;
            u8 u = 0, v = 0;
            u16 clut = 0;
            if (textured && idx < rem) {
                u32 uv = w[idx++];
                u = (u8)(uv & 0xFF);
                v = (u8)((uv >> 8) & 0xFF);
                clut = (u16)(uv >> 16);
            }
            s16 rw = 0, rh = 0;
            if (size_code == 0 && idx < rem) {
                u32 wh = w[idx++];
                rw = (s16)(wh & 0x3FF);
                rh = (s16)((wh >> 16) & 0x1FF);
            } else if (size_code == 1) { rw = 1; rh = 1; }
            else if (size_code == 2)   { rw = 8; rh = 8; }
            else                       { rw = 16; rh = 16; }

            int bm = semi ? ((s_cur_tpage >> 5) & 3) : -1;
            GpuVertex gv[6];
            gv[0] = make_vert(x,      y,      (float)u,        (float)v,        col, s_cur_tpage, clut, textured, raw_tex, semi);
            gv[1] = make_vert(x + rw, y,      (float)(u + rw), (float)v,        col, s_cur_tpage, clut, textured, raw_tex, semi);
            gv[2] = make_vert(x,      y + rh, (float)u,        (float)(v + rh), col, s_cur_tpage, clut, textured, raw_tex, semi);
            gv[3] = gv[1];
            gv[4] = gv[2];
            gv[5] = make_vert(x + rw, y + rh, (float)(u + rw), (float)(v + rh), col, s_cur_tpage, clut, textured, raw_tex, semi);
            push_batch_verts(GL_TRIANGLES, bm, gv, 6);
            pos += idx;
            continue;
        }

        if (grp == 7) { // Environment commands (0xE1..0xE6) — 1 word each!
            u32 ew = w[0];
            if (cmd == 0xE1) {
                s_cur_tpage = (u16)(ew & 0x3FFu);
            } else if (cmd == 0xE2) {
                s_tw_mask_x = (int)((ew & 0x1F) * 8);
                s_tw_mask_y = (int)(((ew >> 5) & 0x1F) * 8);
                s_tw_off_x  = (int)(((ew >> 10) & 0x1F) * 8);
                s_tw_off_y  = (int)(((ew >> 15) & 0x1F) * 8);
            } else if (cmd == 0xE3) {
                s_clip_x0 = (int)(ew & 0x3FF);
                s_clip_y0 = (int)((ew >> 10) & 0x3FF);
            } else if (cmd == 0xE4) {
                s_clip_x1 = (int)(ew & 0x3FF) + 1;
                s_clip_y1 = (int)((ew >> 10) & 0x3FF) + 1;
            } else if (cmd == 0xE5) {
                s_ofs_x = (s32)((ew & 0x7FFu) << 21) >> 21;
                s_ofs_y = (s32)(((ew >> 11) & 0x7FFu) << 21) >> 21;
            }
            pos += 1;
            continue;
        }

        /* Unknown/NOP GP0 word */
        pos += 1;
    }
}

static void flush_batches_to_fbo(void) {
    if (s_verts.empty()) return;

    if (s_vram_dirty) {
        glBindTexture(GL_TEXTURE_2D, s_vram_tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1024, 512, GL_RED_INTEGER, GL_UNSIGNED_SHORT, s_vram);
        s_vram_dirty = false;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
    glViewport(0, 0, s_fbo_w, s_fbo_h);

    glUseProgram(s_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_vram_tex);
    glUniform1i(glGetUniformLocation(s_prog, "u_vram"), 0);

    float clip_w = (float)(s_draw_env.clip.w > 0 ? s_draw_env.clip.w : 320);
    float clip_h = (float)(s_draw_env.clip.h > 0 ? s_draw_env.clip.h : 240);
    glUniform2f(glGetUniformLocation(s_prog, "u_clip_origin"),
                (float)s_draw_env.clip.x, (float)s_draw_env.clip.y);
    glUniform2f(glGetUniformLocation(s_prog, "u_clip_size"), clip_w, clip_h);

    GLint loc_bm = glGetUniformLocation(s_prog, "u_blend_mode");

    glBindVertexArray(s_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(s_verts.size() * sizeof(GpuVertex)), s_verts.data(), GL_STREAM_DRAW);

    for (const DrawBatch &b : s_batches) {
        if (b.blend_mode < 0) {
            glDisable(GL_BLEND);
            glUniform1i(loc_bm, -1);
        } else {
            glEnable(GL_BLEND);
            glUniform1i(loc_bm, b.blend_mode);
            if (b.blend_mode == 0) {
                glBlendEquation(GL_FUNC_ADD);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            } else if (b.blend_mode == 1) {
                glBlendEquation(GL_FUNC_ADD);
                glBlendFunc(GL_ONE, GL_ONE);
            } else if (b.blend_mode == 2) {
                glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
                glBlendFunc(GL_ONE, GL_ONE);
            } else {
                glBlendEquation(GL_FUNC_ADD);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE);
            }
        }
        glDrawArrays(b.prim_type, b.first, b.count);
    }

    glDisable(GL_BLEND);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_verts.clear();
    s_batches.clear();
}

void gpu_draw_prim(CpuCtx *ctx, u32 prim_addr) {
    u32 tag = mem_r32(ctx, prim_addr);
    int len = (int)(tag >> 24);
    if (len > 0) {
        submit_gp0_packet(ctx, prim_addr + 4, len);
        flush_batches_to_fbo();
    }
}

void gpu_draw_otag(CpuCtx *ctx, u32 ot_addr) {
    u32 cur = ot_addr & 0x00FFFFFFu;
    int guard = 0;
    while (cur != 0x00FFFFFFu && cur != 0 && guard < 131072) {
        u32 tag = mem_r32(ctx, 0x80000000u | cur);
        u32 next = tag & 0x00FFFFFFu;
        int len = (int)(tag >> 24);
        if (len > 0) {
            submit_gp0_packet(ctx, 0x80000000u | (cur + 4), len);
        }
        cur = next;
        guard++;
    }
    flush_batches_to_fbo();
}

void gpu_present_frame(double sim_hz, double render_fps, int interp_active) {
    int win_w = 1280, win_h = 960;
    SDL_GetWindowSize(s_win, &win_w, &win_h);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, win_w, win_h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    if (s_disp_mask) {
        /* Preserve 4:3 aspect ratio inside window */
        int dst_w = win_w, dst_h = win_h;
        if (win_w * 3 > win_h * 4) dst_w = (win_h * 4) / 3;
        else dst_h = (win_w * 3) / 4;
        int dst_x = (win_w - dst_w) / 2;
        int dst_y = (win_h - dst_h) / 2;

        glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, s_fbo_w, s_fbo_h,
                          dst_x, dst_y, dst_x + dst_w, dst_y + dst_h,
                          GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    SDL_GL_SwapWindow(s_win);

    static Uint64 last_title = 0;
    Uint64 now = SDL_GetTicks64();
    if (now - last_title >= 250) {
        last_title = now;
        char title[160];
        snprintf(title, sizeof(title),
                 "Brave Fencer Musashi PC | %.1f FPS (%.0fHz sim%s) | %dx%d",
                 render_fps, sim_hz, interp_active ? " + Interp" : "", s_fbo_w, s_fbo_h);
        SDL_SetWindowTitle(s_win, title);
    }
}

void gpu_poll_events(CpuCtx *ctx) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            ctx->quit_requested = 1;
        } else if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
            switch (ev.key.keysym.sym) {
            case SDLK_ESCAPE:
                ctx->quit_requested = 1;
                break;
            case SDLK_F1: {
                int cur = interp_get_target_fps();
                int next = (cur < 60) ? 60 : (cur < 120) ? 120 : (cur < 144) ? 144 : (cur < 240) ? 240 : 30;
                interp_set_target_fps(next);
                fprintf(stderr, "[INTERP] Target FPS switched to %d\n", next);
                break;
            }
            case SDLK_F2: {
                static int saved_fps = 120;
                int cur = interp_get_target_fps();
                if (cur > 30) { saved_fps = cur; interp_set_target_fps(30); }
                else { interp_set_target_fps(saved_fps); }
                fprintf(stderr, "[INTERP] Interpolation %s (%d FPS)\n",
                        interp_get_target_fps() > 30 ? "ON" : "OFF", interp_get_target_fps());
                break;
            }
            case SDLK_F12: {
                static int shot_idx = 0;
                char path[128];
                snprintf(path, sizeof(path), "port/screenshot_%04d.ppm", shot_idx++);
                if (gpu_save_screenshot(path) == 0) {
                    fprintf(stderr, "[GPU] Saved screenshot: %s\n", path);
                }
                break;
            }
            default:
                break;
            }
        }
    }
}

int gpu_save_screenshot(const char *path) {
    if (!s_fbo || s_fbo_w <= 0 || s_fbo_h <= 0) return -1;
    std::vector<u8> px(s_fbo_w * s_fbo_h * 3);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, s_fbo_w, s_fbo_h, GL_RGB, GL_UNSIGNED_BYTE, px.data());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);

    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", s_fbo_w, s_fbo_h);
    for (int y = s_fbo_h - 1; y >= 0; y--) {
        fwrite(px.data() + y * s_fbo_w * 3, 1, s_fbo_w * 3, f);
    }
    fclose(f);
    return 0;
}

u16 *gpu_get_vram(void) { return s_vram; }
const PsxDispEnv *gpu_get_disp_env(void) { return &s_disp_env; }
const PsxDrawEnv *gpu_get_draw_env(void) { return &s_draw_env; }
