/*
 * MochiOS Native Framebuffer Desktop Environment (mochi-desktop)
 * Clean-room GPLv3 implementation for Linux /dev/fb0 + evdev + PTY.
 * Features:
 *   - Twilight Sakura frosted-glass compositor (menu bar, floating dock, shadows)
 *   - Draggable / stackable / maximizable windows with traffic-light controls
 *   - Real PTY Terminal (/usr/bin/bash --login) with ANSI 16/256/24-bit TrueColor
 *   - Live File Manager + Text Preview (/System, /usr/bin, /etc, /lib/firmware)
 *   - Live System & Firmware Monitor (/proc/meminfo, cpuinfo, uptime, firmware count)
 *   - Editable Notes Pad (/tmp/mochi-notes.txt) & Calculator
 *   - Spotlight Quick Launcher (Alt+Space / Super / Search icon)
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "font8x16.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#pragma GCC diagnostic pop

/* ─── Palette Tokens (Twilight Sakura Liquid Glass) ───────────────────────── */
#define COL_TEXT_HI     0xFFFCEEF5u
#define COL_TEXT_MID    0xFFC9B8D8u
#define COL_TEXT_DIM    0xFF8B7A9Eu
#define COL_SAKURA      0xFFF9A8C9u
#define COL_LAVENDER    0xFFC4A7E7u
#define COL_MINT        0xFF8FD8D2u
#define COL_CREAM       0xFFFEF3D5u
#define COL_WIN_BG      0xFF171321u
#define COL_TERM_BG     0xFF120F1Au
#define COL_PANEL_BG    0xFF211A2Eu
#define COL_BORDER      0xFF473A5Cu
#define COL_TRAFFIC_RED 0xFFFF5F56u
#define COL_TRAFFIC_YEL 0xFFFFBD2Eu
#define COL_TRAFFIC_GRN 0xFF27C93Fu

#define MENUBAR_H       30
#define TITLEBAR_H      30
#define DOCK_H          62
#define DOCK_MARGIN_B   12
#define FONT_W          8
#define FONT_H          16

/* ─── Framebuffer & Compositor State ──────────────────────────────────────── */
static int fb_fd = -1;
static int tty_fd = -1;
static struct fb_var_screeninfo vinfo;
static struct fb_fix_screeninfo finfo;
static uint8_t *fb_mem = NULL;
static size_t fb_size = 0;
static int fb_w = 0, fb_h = 0;
static uint32_t *backbuf = NULL;
static uint32_t *wallpaper = NULL;
static uint32_t *wallpaper_blur = NULL;

static int scissor_x0 = 0, scissor_y0 = 0, scissor_x1 = 0, scissor_y1 = 0;
static int clip_x0 = 0, clip_y0 = 0, clip_x1 = 0, clip_y1 = 0;
static int dirty_x0 = 0, dirty_y0 = 0, dirty_x1 = 0, dirty_y1 = 0;
static bool dirty_valid = false;
static int cur_drawn_x = -100, cur_drawn_y = -100;
static int last_dock_hover = -1;
static int last_menu_hover = -1;
static volatile sig_atomic_t g_running = 1;
static bool g_dirty = true;

/* ─── Input State ─────────────────────────────────────────────────────────── */
#define MAX_INPUT_FDS 16
typedef struct {
    int fd;
    bool is_kbd;
    bool is_mouse;
    bool has_abs;
    int abs_min_x, abs_max_x;
    int abs_min_y, abs_max_y;
    bool grabbed;
} InputDev;

static InputDev inputs[MAX_INPUT_FDS];
static int num_inputs = 0;
static int mice_fd = -1;

static int mouse_x = 400, mouse_y = 300;
static bool mouse_left = false;
static bool prev_mouse_left = false;
static bool mod_shift = false, mod_ctrl = false, mod_alt = false, mod_caps = false;

/* ─── App / Window Types ──────────────────────────────────────────────────── */
typedef enum {
    APP_TERMINAL = 0,
    APP_FILES    = 1,
    APP_SYSTEM   = 2,
    APP_NOTES    = 3,
    APP_CALC     = 4,
    APP_COUNT    = 5
} AppType;

typedef struct {
    AppType type;
    char title[64];
    int x, y, w, h;
    int saved_x, saved_y, saved_w, saved_h;
    bool open;
    bool minimized;
    bool maximized;
    int z_order;
} Window;

static Window wins[APP_COUNT];
static int focused_win = -1;
static int drag_win = -1;
static int drag_off_x = 0, drag_off_y = 0;
static bool apple_menu_open = false;
static bool spotlight_open = false;
static char spotlight_query[64] = "";
static int spotlight_sel = 0;

/* ─── Terminal Emulator State (Real PTY bash) ─────────────────────────────── */
#define TERM_MAX_COLS 120
#define TERM_MAX_ROWS 200
typedef struct {
    char ch;
    uint32_t fg;
    uint32_t bg;
} TermCell;

typedef struct {
    int master_fd;
    pid_t child_pid;
    int cols, rows;
    int cur_r, cur_c;
    int scroll_off;
    TermCell grid[TERM_MAX_ROWS][TERM_MAX_COLS];
    uint32_t cur_fg, cur_bg;
    int esc_state; /* 0=normal, 1=ESC, 2=CSI, 3=OSC */
    char esc_buf[96];
    int esc_len;
} Terminal;

static Terminal term = { .master_fd = -1, .child_pid = -1 };

/* ─── File Manager State ──────────────────────────────────────────────────── */
#define MAX_DIR_ENTRIES 256
typedef struct {
    char name[128];
    bool is_dir;
    bool is_link;
    off_t size;
} DirEntry;

static char fm_path[512] = "/";
static DirEntry fm_entries[MAX_DIR_ENTRIES];
static int fm_count = 0;
static int fm_scroll = 0;
static int fm_selected = -1;
static char fm_preview_name[128] = "";
static char fm_preview[8192] = "";

/* ─── System Monitor State ────────────────────────────────────────────────── */
typedef struct {
    unsigned long mem_total_kb;
    unsigned long mem_avail_kb;
    double uptime_sec;
    char loadavg[64];
    char cpu_model[128];
    char kernel_rel[256];
    char os_pretty[128];
    int fw_files;
    time_t last_refresh;
} SysStats;

static SysStats sys_stats;

/* ─── Notes & Calculator State ────────────────────────────────────────────── */
#define NOTES_MAX 4096
static char notes_buf[NOTES_MAX] =
    "MochiOS Desktop Notes\n"
    "---------------------\n"
    "- Click Dock icons below or press Alt+Space for Spotlight.\n"
    "- Terminal runs real /usr/bin/bash + fastfetch.\n"
    "- Files browses the live filesystem & /lib/firmware.\n"
    "- Press Ctrl+Alt+Backspace to exit to text shell.\n";
static int notes_len = 0;
static char notes_status[64] = "";

static char calc_disp[32] = "0";
static double calc_acc = 0.0;
static char calc_op = 0;
static bool calc_new = true;

/* ─── Signal Handler ──────────────────────────────────────────────────────── */
static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

/* ─── Pixel, Scissor & Dirty-Rect Helpers ─────────────────────────────────── */
static inline void mark_dirty_rect(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > fb_w) x1 = fb_w;
    if (y1 > fb_h) y1 = fb_h;
    if (x0 >= x1 || y0 >= y1) return;
    if (!dirty_valid) {
        dirty_x0 = x0; dirty_y0 = y0; dirty_x1 = x1; dirty_y1 = y1;
        dirty_valid = true;
    } else {
        if (x0 < dirty_x0) dirty_x0 = x0;
        if (y0 < dirty_y0) dirty_y0 = y0;
        if (x1 > dirty_x1) dirty_x1 = x1;
        if (y1 > dirty_y1) dirty_y1 = y1;
    }
}

static inline void mark_dirty_full(void) {
    dirty_x0 = 0; dirty_y0 = 0; dirty_x1 = fb_w; dirty_y1 = fb_h;
    dirty_valid = true;
    g_dirty = true;
}

static inline void reset_clip(void) {
    clip_x0 = scissor_x0; clip_y0 = scissor_y0;
    clip_x1 = scissor_x1; clip_y1 = scissor_y1;
}

static inline void set_clip(int x, int y, int w, int h) {
    clip_x0 = x < scissor_x0 ? scissor_x0 : x;
    clip_y0 = y < scissor_y0 ? scissor_y0 : y;
    clip_x1 = (x + w) > scissor_x1 ? scissor_x1 : (x + w);
    clip_y1 = (y + h) > scissor_y1 ? scissor_y1 : (y + h);
}

static inline uint32_t blend_rgb(uint32_t dst, uint32_t src, uint8_t a) {
    if (a == 255) return 0xFF000000u | (src & 0x00FFFFFFu);
    if (a == 0) return dst;
    uint32_t inv = 255u - a;
    uint32_t r = (((src >> 16) & 0xFFu) * a + ((dst >> 16) & 0xFFu) * inv) >> 8;
    uint32_t g = (((src >> 8) & 0xFFu) * a + ((dst >> 8) & 0xFFu) * inv) >> 8;
    uint32_t b = ((src & 0xFFu) * a + (dst & 0xFFu) * inv) >> 8;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static inline void put_px(int x, int y, uint32_t argb) {
    if (x < clip_x0 || x >= clip_x1 || y < clip_y0 || y >= clip_y1) return;
    uint8_t a = (uint8_t)(argb >> 24);
    uint32_t *p = &backbuf[y * fb_w + x];
    *p = blend_rgb(*p, argb, a);
}

static void fill_rect(int x, int y, int w, int h, uint32_t argb) {
    int x0 = x < clip_x0 ? clip_x0 : x;
    int y0 = y < clip_y0 ? clip_y0 : y;
    int x1 = (x + w) > clip_x1 ? clip_x1 : (x + w);
    int y1 = (y + h) > clip_y1 ? clip_y1 : (y + h);
    if (x0 >= x1 || y0 >= y1) return;
    uint8_t a = (uint8_t)(argb >> 24);
    if (a == 0) return;
    if (a == 255) {
        uint32_t rgb = 0xFF000000u | (argb & 0x00FFFFFFu);
        for (int py = y0; py < y1; py++) {
            uint32_t *row = &backbuf[py * fb_w];
            for (int px = x0; px < x1; px++) row[px] = rgb;
        }
    } else {
        uint32_t inv = 255u - a;
        uint32_t sr = ((argb >> 16) & 0xFFu) * a;
        uint32_t sg = ((argb >> 8) & 0xFFu) * a;
        uint32_t sb = (argb & 0xFFu) * a;
        for (int py = y0; py < y1; py++) {
            uint32_t *row = &backbuf[py * fb_w];
            for (int px = x0; px < x1; px++) {
                uint32_t d = row[px];
                uint32_t r = (sr + ((d >> 16) & 0xFFu) * inv) >> 8;
                uint32_t g = (sg + ((d >> 8) & 0xFFu) * inv) >> 8;
                uint32_t b = (sb + (d & 0xFFu) * inv) >> 8;
                row[px] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    }
}

static inline int rounded_row_inset(int py, int y, int h, int r) {
    if (r <= 0) return 0;
    if (r * 2 > h) r = h / 2;
    int dy = 0;
    if (py < y + r) dy = (y + r) - py;
    else if (py >= y + h - r) dy = py - (y + h - r - 1);
    else return 0;
    int r2 = r * r;
    int dy2 = dy * dy;
    if (dy2 >= r2) return r;
    int dx = r;
    while (dx > 0 && dx * dx + dy2 > r2) dx--;
    return r - dx;
}

static bool inside_rounded(int px, int py, int x, int y, int w, int h, int r) {
    if (px < x || px >= x + w || py < y || py >= y + h) return false;
    if (r <= 0) return true;
    int cx = -1, cy = -1;
    if (px < x + r && py < y + r) { cx = x + r; cy = y + r; }
    else if (px >= x + w - r && py < y + r) { cx = x + w - r - 1; cy = y + r; }
    else if (px < x + r && py >= y + h - r) { cx = x + r; cy = y + h - r - 1; }
    else if (px >= x + w - r && py >= y + h - r) { cx = x + w - r - 1; cy = y + h - r - 1; }
    if (cx < 0) return true;
    int dx = px - cx, dy = py - cy;
    return (dx * dx + dy * dy) <= (r * r);
}

static void fill_rounded_rect(int x, int y, int w, int h, int r, uint32_t argb) {
    int y0 = y < clip_y0 ? clip_y0 : y;
    int y1 = (y + h) > clip_y1 ? clip_y1 : (y + h);
    if (y0 >= y1 || w <= 0 || h <= 0) return;
    uint8_t a = (uint8_t)(argb >> 24);
    if (a == 0) return;
    if (a == 255) {
        uint32_t rgb = 0xFF000000u | (argb & 0x00FFFFFFu);
        for (int py = y0; py < y1; py++) {
            int ins = rounded_row_inset(py, y, h, r);
            int sx0 = x + ins;
            int sx1 = x + w - ins;
            if (sx0 < clip_x0) sx0 = clip_x0;
            if (sx1 > clip_x1) sx1 = clip_x1;
            if (sx0 >= sx1) continue;
            uint32_t *row = &backbuf[py * fb_w];
            for (int px = sx0; px < sx1; px++) row[px] = rgb;
        }
    } else {
        uint32_t inv = 255u - a;
        uint32_t sr = ((argb >> 16) & 0xFFu) * a;
        uint32_t sg = ((argb >> 8) & 0xFFu) * a;
        uint32_t sb = (argb & 0xFFu) * a;
        for (int py = y0; py < y1; py++) {
            int ins = rounded_row_inset(py, y, h, r);
            int sx0 = x + ins;
            int sx1 = x + w - ins;
            if (sx0 < clip_x0) sx0 = clip_x0;
            if (sx1 > clip_x1) sx1 = clip_x1;
            if (sx0 >= sx1) continue;
            uint32_t *row = &backbuf[py * fb_w];
            for (int px = sx0; px < sx1; px++) {
                uint32_t d = row[px];
                uint32_t rr = (sr + ((d >> 16) & 0xFFu) * inv) >> 8;
                uint32_t gg = (sg + ((d >> 8) & 0xFFu) * inv) >> 8;
                uint32_t bb = (sb + (d & 0xFFu) * inv) >> 8;
                row[px] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
            }
        }
    }
}

/* O(perimeter) rounded border: straight edges + 4 small r x r corner quads */
static void stroke_rounded_rect(int x, int y, int w, int h, int r, uint32_t argb) {
    if (w <= 0 || h <= 0) return;
    if (x + w <= clip_x0 || x >= clip_x1 || y + h <= clip_y0 || y >= clip_y1) return;
    if (r <= 0) {
        fill_rect(x, y, w, 1, argb);
        fill_rect(x, y + h - 1, w, 1, argb);
        fill_rect(x, y + 1, 1, h - 2, argb);
        fill_rect(x + w - 1, y + 1, 1, h - 2, argb);
        return;
    }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    fill_rect(x + r, y, w - 2 * r, 1, argb);
    fill_rect(x + r, y + h - 1, w - 2 * r, 1, argb);
    fill_rect(x, y + r, 1, h - 2 * r, argb);
    fill_rect(x + w - 1, y + r, 1, h - 2 * r, argb);

    uint8_t a = (uint8_t)(argb >> 24);
    int ir = r > 1 ? r - 1 : 0;
    int boxes[4][4] = {
        { x,         y,         x + r,     y + r },
        { x + w - r, y,         x + w,     y + r },
        { x,         y + h - r, x + r,     y + h },
        { x + w - r, y + h - r, x + w,     y + h }
    };
    for (int b = 0; b < 4; b++) {
        int bx0 = boxes[b][0] < clip_x0 ? clip_x0 : boxes[b][0];
        int by0 = boxes[b][1] < clip_y0 ? clip_y0 : boxes[b][1];
        int bx1 = boxes[b][2] > clip_x1 ? clip_x1 : boxes[b][2];
        int by1 = boxes[b][3] > clip_y1 ? clip_y1 : boxes[b][3];
        for (int py = by0; py < by1; py++) {
            uint32_t *row = &backbuf[py * fb_w];
            for (int px = bx0; px < bx1; px++) {
                if (inside_rounded(px, py, x, y, w, h, r) &&
                    !inside_rounded(px, py, x + 1, y + 1, w - 2, h - 2, ir)) {
                    row[px] = blend_rgb(row[px], argb, a);
                }
            }
        }
    }
}

/* Soft perimeter-only drop shadow (skips covered interior -> 30x faster) */
static void draw_shadow(int x, int y, int w, int h, int r, int spread) {
    (void)r;
    if (x + w + spread <= clip_x0 || x - spread >= clip_x1 ||
        y + h + spread + 4 <= clip_y0 || y >= clip_y1) return;
    for (int s = spread; s >= 2; s -= 3) {
        uint8_t alpha = (uint8_t)(18 * (spread - s + 3) / (spread + 3));
        uint32_t col = ((uint32_t)alpha << 24) | 0x0005030Au;
        int sx = x - s / 2;
        int sy = y + s / 2 + 2;
        int sw = w + s;
        int sh = h + s;
        int bot_y = y + h;
        if (sy + sh > bot_y) fill_rect(sx + 4, bot_y, sw - 8, (sy + sh) - bot_y, col);
        if (sx < x) fill_rect(sx, sy + 4, x - sx, bot_y - (sy + 4), col);
        int right_x = x + w;
        if (sx + sw > right_x) fill_rect(right_x, sy + 4, (sx + sw) - right_x, bot_y - (sy + 4), col);
    }
}

/* ─── GLSL Liquid Glass Shader Uniform State ──────────────────────────────── */
typedef struct {
    float bevel_px;
    float refract_strength;
    float dispersion;
    float specular;
    float frost_grain;
    float tint_scale;
    int   mode;       /* 0 = Liquid Glass, 1 = Crystal Glass, 2 = Frosted */
    bool  loaded_glsl;
} GlassShaderUniforms;

static GlassShaderUniforms glass_u = {
    13.0f, 9.5f, 2.4f, 0.34f, 0.018f, 0.88f, 0, false
};

static const char *glass_mode_pills[3] = { "Liquid", "Crystal", "Frosted" };

static const char *active_glass_name(void) {
    if (glass_u.mode == 1) return "Crystal Glass (GLSL)";
    if (glass_u.mode == 2) return "Frosted Glass (GLSL)";
    return "Liquid Glass (GLSL)";
}

static void apply_glass_preset(int mode) {
    glass_u.mode = mode;
    if (mode == 0) {
        glass_u.bevel_px = 13.0f; glass_u.refract_strength = 9.5f;
        glass_u.dispersion = 2.4f; glass_u.specular = 0.34f;
        glass_u.frost_grain = 0.018f; glass_u.tint_scale = 0.88f;
    } else if (mode == 1) {
        glass_u.bevel_px = 16.0f; glass_u.refract_strength = 14.0f;
        glass_u.dispersion = 3.8f; glass_u.specular = 0.46f;
        glass_u.frost_grain = 0.012f; glass_u.tint_scale = 0.68f;
    } else {
        glass_u.bevel_px = 6.0f; glass_u.refract_strength = 0.0f;
        glass_u.dispersion = 0.0f; glass_u.specular = 0.14f;
        glass_u.frost_grain = 0.014f; glass_u.tint_scale = 1.00f;
    }
    mark_dirty_full();
}

static void load_glass_shader_uniforms(void) {
    const char *paths[] = {
        "/System/Library/Shaders/liquid_glass.frag.glsl",
        "/usr/share/mochi-desktop/shaders/liquid_glass.frag.glsl",
        "desktop/shaders/liquid_glass.frag.glsl",
        NULL
    };
    FILE *f = NULL;
    for (int i = 0; paths[i]; i++) {
        f = fopen(paths[i], "r");
        if (f) break;
    }
    if (!f) return;

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *tag = strstr(line, "@uniform");
        if (!tag) continue;
        char uname[64];
        float val = 0.0f;
        if (sscanf(tag + 8, "%63s %f", uname, &val) == 2) {
            if (strcmp(uname, "u_bevel_px") == 0)              glass_u.bevel_px = val;
            else if (strcmp(uname, "u_refract_strength") == 0) glass_u.refract_strength = val;
            else if (strcmp(uname, "u_dispersion") == 0)       glass_u.dispersion = val;
            else if (strcmp(uname, "u_specular") == 0)         glass_u.specular = val;
            else if (strcmp(uname, "u_frost_grain") == 0)      glass_u.frost_grain = val;
            else if (strcmp(uname, "u_tint_scale") == 0)       glass_u.tint_scale = val;
        }
    }
    fclose(f);
    glass_u.loaded_glsl = true;
}

static inline int clamp_i(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Refractive Liquid Glass surface matching /System/Library/Shaders/liquid_glass.frag.glsl */
static void fill_frosted_rect(int x, int y, int w, int h, int r, uint32_t tint_argb) {
    int y0 = y < clip_y0 ? clip_y0 : y;
    int y1 = (y + h) > clip_y1 ? clip_y1 : (y + h);
    if (y0 >= y1 || w <= 0 || h <= 0) return;

    int raw_ta = (int)((tint_argb >> 24) & 0xFFu);
    int scaled_ta = clamp_i((int)((float)raw_ta * glass_u.tint_scale), 36, 245);
    uint32_t ta = (uint32_t)scaled_ta;
    uint32_t inv = 255u - ta;
    uint32_t sr = ((tint_argb >> 16) & 0xFFu) * ta;
    uint32_t sg = ((tint_argb >> 8) & 0xFFu) * ta;
    uint32_t sb = (tint_argb & 0xFFu) * ta;

    int bevel_i = (glass_u.mode == 2 || glass_u.bevel_px < 1.0f) ? 0 : (int)glass_u.bevel_px;
    float inv_bevel = bevel_i > 0 ? (1.0f / (float)bevel_i) : 0.0f;
    float refract = glass_u.refract_strength;
    float disp = glass_u.dispersion;
    float spec_k = glass_u.specular * 255.0f;
    int grain_amp = (int)(glass_u.frost_grain * 255.0f);

    for (int py = y0; py < y1; py++) {
        int ins = rounded_row_inset(py, y, h, r);
        int sx0 = x + ins;
        int sx1 = x + w - ins;
        if (sx0 < clip_x0) sx0 = clip_x0;
        if (sx1 > clip_x1) sx1 = clip_x1;
        if (sx0 >= sx1) continue;
        uint32_t *dst = &backbuf[py * fb_w];
        uint32_t *bsrc = &wallpaper_blur[py * fb_w];

        int dt = py - y;
        int db = (y + h - 1) - py;
        int dv = dt < db ? dt : db;
        bool row_in_bevel = (bevel_i > 0 && dv < bevel_i);

        for (int px = sx0; px < sx1; px++) {
            int dl = px - x;
            int dr = (x + w - 1) - px;
            int dh = dl < dr ? dl : dr;
            int d_edge = dh < dv ? dh : dv;

            if (bevel_i == 0 || (!row_in_bevel && dh >= bevel_i)) {
                /* Fast O(1) interior frosted glass path (~85% of pixels) */
                uint32_t bg = bsrc[px];
                int g = grain_amp > 0 ? ((((px * 73 ^ py * 179) & 7) - 3) * grain_amp) / 4 : 0;
                int rr = (int)((sr + ((bg >> 16) & 0xFFu) * inv) >> 8) + g;
                int gg = (int)((sg + ((bg >> 8) & 0xFFu) * inv) >> 8) + g;
                int bb = (int)((sb + (bg & 0xFFu) * inv) >> 8) + g;
                dst[px] = 0xFF000000u |
                          ((uint32_t)clamp_i(rr, 0, 255) << 16) |
                          ((uint32_t)clamp_i(gg, 0, 255) << 8) |
                          (uint32_t)clamp_i(bb, 0, 255);
                continue;
            }

            /* Optical bevel rim path: SDF normal + UV refraction + RGB chromatic dispersion + Fresnel specular */
            float nx = 0.0f, ny = 0.0f;
            if (r > 0 && ((dl < r && dt < r) || (dr < r && dt < r) || (dl < r && db < r) || (dr < r && db < r))) {
                int cx = (dl < r) ? (x + r) : (x + w - r - 1);
                int cy = (dt < r) ? (y + r) : (y + h - r - 1);
                float cdx = (float)(px - cx), cdy = (float)(py - cy);
                float clen = sqrtf(cdx * cdx + cdy * cdy);
                if (clen > 0.001f) { nx = cdx / clen; ny = cdy / clen; }
                int cd = r - (int)clen;
                if (cd < 0) cd = 0;
                d_edge = cd;
            } else {
                if (dl == d_edge) nx = -1.0f;
                else if (dr == d_edge) nx = 1.0f;
                if (dt == d_edge) ny = -1.0f;
                else if (db == d_edge) ny = 1.0f;
                if (nx != 0.0f && ny != 0.0f) { nx *= 0.7071f; ny *= 0.7071f; }
            }

            float bt = 1.0f - (float)d_edge * inv_bevel;
            if (bt < 0.0f) bt = 0.0f;
            float lens = bt * bt;

            int ox_g = -(int)(nx * lens * refract);
            int oy_g = -(int)(ny * lens * refract);
            int ox_d = -(int)(nx * lens * disp);
            int oy_d = -(int)(ny * lens * disp);

            int xr = clamp_i(px + ox_g + ox_d, 0, fb_w - 1);
            int yr = clamp_i(py + oy_g + oy_d, 0, fb_h - 1);
            int xg = clamp_i(px + ox_g,        0, fb_w - 1);
            int yg = clamp_i(py + oy_g,        0, fb_h - 1);
            int xb = clamp_i(px + ox_g - ox_d, 0, fb_w - 1);
            int yb = clamp_i(py + oy_g - oy_d, 0, fb_h - 1);

            /* Blend blurred + sharp refracted backdrop (thick-glass rim clarity lift) */
            uint32_t sharp_w = (uint32_t)(lens * 96.0f);
            uint32_t blur_w  = 256u - sharp_w;
            uint32_t bg_r = ((((wallpaper_blur[yr * fb_w + xr] >> 16) & 0xFFu) * blur_w) +
                             (((wallpaper     [yr * fb_w + xr] >> 16) & 0xFFu) * sharp_w)) >> 8;
            uint32_t bg_g = ((((wallpaper_blur[yg * fb_w + xg] >>  8) & 0xFFu) * blur_w) +
                             (((wallpaper     [yg * fb_w + xg] >>  8) & 0xFFu) * sharp_w)) >> 8;
            uint32_t bg_b = (((wallpaper_blur [yb * fb_w + xb]        & 0xFFu) * blur_w) +
                             ((wallpaper      [yb * fb_w + xb]        & 0xFFu) * sharp_w)) >> 8;

            int rr = (int)((sr + bg_r * inv) >> 8);
            int gg = (int)((sg + bg_g * inv) >> 8);
            int bb = (int)((sb + bg_b * inv) >> 8);

            /* Directional top-left studio Fresnel specular sheen + warm bottom-right bounce */
            float ndotl = nx * (-0.55f) + ny * (-0.84f);
            float bounce = (ndotl < 0.0f) ? (-ndotl * 0.35f) : 0.0f;
            if (ndotl < 0.0f) ndotl = 0.0f;
            float fresnel = lens * bt * (0.35f + 0.65f * (ndotl + bounce)) * spec_k;
            rr += (int)fresnel;
            gg += (int)(fresnel * 0.90f);
            bb += (int)(fresnel * 0.96f);

            /* Crisp luminous inner hairline */
            if (d_edge <= 1) {
                float hl = (0.20f + 0.24f * ndotl) * 255.0f;
                rr += (int)hl;
                gg += (int)(hl * (0.72f + 0.24f * ndotl));
                bb += (int)(hl * (0.84f + 0.14f * ndotl));
            }

            dst[px] = 0xFF000000u |
                      ((uint32_t)clamp_i(rr, 0, 255) << 16) |
                      ((uint32_t)clamp_i(gg, 0, 255) << 8) |
                      (uint32_t)clamp_i(bb, 0, 255);
        }
    }
    /* Crisp outer glass edge */
    stroke_rounded_rect(x, y, w, h, r, (glass_u.mode == 1) ? 0x60FFE8F4u : 0x40FFDCEBu);
}

static void draw_circle(int cx, int cy, int r, uint32_t argb) {
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r2) put_px(cx + dx, cy + dy, argb);
        }
    }
}

static void draw_char_scaled(int x, int y, char c, uint32_t argb, int scale) {
    if (c < 32 || c > 126) c = ' ';
    const uint8_t *glyph = mochi_font8x16[(int)c - 32];
    for (int row = 0; row < FONT_H; row++) {
        uint8_t bits = glyph[row];
        if (!bits) continue;
        for (int col = 0; col < FONT_W; col++) {
            if (bits & (0x80u >> col)) {
                if (scale == 1) {
                    put_px(x + col, y + row, argb);
                } else {
                    fill_rect(x + col * scale, y + row * scale, scale, scale, argb);
                }
            }
        }
    }
}

static void draw_text_s(int x, int y, const char *s, uint32_t argb, int scale) {
    int cx = x;
    for (const char *p = s; *p; p++) {
        if (*p == '\n') { cx = x; y += FONT_H * scale; continue; }
        draw_char_scaled(cx, y, *p, argb, scale);
        cx += FONT_W * scale;
    }
}

/* ─── Anti-Aliased Cached TrueType System Font Engine ─────────────────────── */
#define UI_FONT_COUNT 4
#define UI_FONT_PX    16.0f

typedef struct {
    uint8_t *alpha;
    int w, h;
    int xoff, yoff;
    int advance;
} CachedGlyph;

typedef struct {
    char label[48];
    char pill[16];
    char path[256];
    bool is_alias;
    bool loaded;
    int ascent;
    int line_h;
    CachedGlyph glyphs[95]; /* ASCII 32..126 */
} UIFontSlot;

static UIFontSlot ui_fonts[UI_FONT_COUNT];
static int active_font = -1;

static bool file_exists_readable(const char *p) {
    return p && p[0] && access(p, R_OK) == 0;
}

static bool load_ui_font_slot(int idx) {
    if (idx < 0 || idx >= UI_FONT_COUNT) return false;
    UIFontSlot *slot = &ui_fonts[idx];
    if (slot->loaded) return true;
    if (!file_exists_readable(slot->path)) return false;

    FILE *f = fopen(slot->path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 32 * 1024 * 1024) { fclose(f); return false; }
    rewind(f);
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) { fclose(f); return false; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return false; }
    fclose(f);

    stbtt_fontinfo info;
    int offset = stbtt_GetFontOffsetForIndex(buf, 0);
    if (offset < 0 || !stbtt_InitFont(&info, buf, offset)) {
        free(buf);
        return false;
    }

    float scale = stbtt_ScaleForPixelHeight(&info, UI_FONT_PX);
    int raw_ascent = 0, raw_descent = 0, raw_gap = 0;
    stbtt_GetFontVMetrics(&info, &raw_ascent, &raw_descent, &raw_gap);
    slot->ascent = (int)floorf((float)raw_ascent * scale + 0.5f);
    slot->line_h = (int)floorf((float)(raw_ascent - raw_descent + raw_gap) * scale + 0.5f);
    if (slot->line_h < FONT_H) slot->line_h = FONT_H;

    for (int ch = 32; ch <= 126; ch++) {
        CachedGlyph *g = &slot->glyphs[ch - 32];
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&info, ch, &adv, &lsb);
        g->advance = (int)floorf((float)adv * scale + 0.5f);
        if (g->advance < 2) g->advance = 4;
        if (ch == ' ') {
            g->alpha = NULL; g->w = 0; g->h = 0; g->xoff = 0; g->yoff = 0;
            continue;
        }
        int gw = 0, gh = 0, xo = 0, yo = 0;
        uint8_t *bmp = stbtt_GetCodepointBitmap(&info, 0.0f, scale, ch, &gw, &gh, &xo, &yo);
        if (bmp && gw > 0 && gh > 0) {
            g->alpha = malloc((size_t)gw * (size_t)gh);
            if (g->alpha) {
                memcpy(g->alpha, bmp, (size_t)gw * (size_t)gh);
                g->w = gw; g->h = gh; g->xoff = xo; g->yoff = yo;
            }
        }
        if (bmp) stbtt_FreeBitmap(bmp, NULL);
    }

    free(buf);
    slot->loaded = true;
    return true;
}

static void init_ui_fonts(void) {
    memset(ui_fonts, 0, sizeof(ui_fonts));

    snprintf(ui_fonts[0].label, sizeof(ui_fonts[0].label), "Inter Variable");
    snprintf(ui_fonts[0].pill,  sizeof(ui_fonts[0].pill),  "Inter");
    snprintf(ui_fonts[0].path,  sizeof(ui_fonts[0].path),  "/System/Library/Fonts/Inter-Variable.ttf");

    snprintf(ui_fonts[1].label, sizeof(ui_fonts[1].label), "Google Sans");
    snprintf(ui_fonts[1].pill,  sizeof(ui_fonts[1].pill),  "Google");
    snprintf(ui_fonts[1].path,  sizeof(ui_fonts[1].path),  "/System/Library/Fonts/GoogleSans-Variable.ttf");

    snprintf(ui_fonts[2].label, sizeof(ui_fonts[2].label), "Noto Sans");
    snprintf(ui_fonts[2].pill,  sizeof(ui_fonts[2].pill),  "Noto");
    snprintf(ui_fonts[2].path,  sizeof(ui_fonts[2].path),  "/System/Library/Fonts/NotoSans-Variable.ttf");

    /* SF Pro: load user-supplied Apple SF Pro TTF if installed, else alias cleanly to Inter Variable */
    const char *sf_candidates[] = {
        "/System/Library/Fonts/Custom/SF-Pro.ttf",
        "/System/Library/Fonts/Custom/SF-Pro-Display-Regular.ttf",
        "/System/Library/Fonts/Custom/SF-Pro-Text-Regular.ttf",
        "/System/Library/Fonts/Custom/SFPro.ttf",
        "/System/Library/Fonts/SF-Pro.ttf",
        NULL
    };
    const char *sf_found = NULL;
    for (int i = 0; sf_candidates[i]; i++) {
        if (file_exists_readable(sf_candidates[i])) { sf_found = sf_candidates[i]; break; }
    }
    snprintf(ui_fonts[3].pill, sizeof(ui_fonts[3].pill), "SF Pro");
    if (sf_found) {
        snprintf(ui_fonts[3].label, sizeof(ui_fonts[3].label), "San Francisco (SF Pro)");
        snprintf(ui_fonts[3].path,  sizeof(ui_fonts[3].path),  "%.255s", sf_found);
        ui_fonts[3].is_alias = false;
    } else {
        snprintf(ui_fonts[3].label, sizeof(ui_fonts[3].label), "SF Pro (Inter alias)");
        snprintf(ui_fonts[3].path,  sizeof(ui_fonts[3].path),  "/System/Library/Fonts/Inter-Variable.ttf");
        ui_fonts[3].is_alias = true;
    }

    for (int i = 0; i < UI_FONT_COUNT; i++) {
        if (load_ui_font_slot(i)) {
            active_font = i;
            break;
        }
    }
}

static void select_ui_font(int idx) {
    if (idx < 0 || idx >= UI_FONT_COUNT) return;
    if (load_ui_font_slot(idx)) {
        active_font = idx;
        mark_dirty_full();
    }
}

static void free_ui_fonts(void) {
    for (int i = 0; i < UI_FONT_COUNT; i++) {
        for (int g = 0; g < 95; g++) {
            free(ui_fonts[i].glyphs[g].alpha);
            ui_fonts[i].glyphs[g].alpha = NULL;
        }
        ui_fonts[i].loaded = false;
    }
    active_font = -1;
}

static const char *active_font_name(void) {
    if (active_font >= 0 && active_font < UI_FONT_COUNT && ui_fonts[active_font].loaded) {
        return ui_fonts[active_font].label;
    }
    return "Bitmap 8x16";
}

static int ui_text_width(const char *s) {
    if (!s) return 0;
    if (active_font < 0 || !ui_fonts[active_font].loaded) {
        return (int)strlen(s) * FONT_W;
    }
    UIFontSlot *slot = &ui_fonts[active_font];
    int w = 0, max_w = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '\n') { if (w > max_w) max_w = w; w = 0; continue; }
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c > 126) c = ' ';
        w += slot->glyphs[c - 32].advance;
    }
    return w > max_w ? w : max_w;
}

static void draw_text(int x, int y, const char *s, uint32_t argb) {
    if (!s || !*s) return;
    if (active_font < 0 || !ui_fonts[active_font].loaded) {
        draw_text_s(x, y, s, argb, 1);
        return;
    }
    UIFontSlot *slot = &ui_fonts[active_font];
    uint32_t base_a = (argb >> 24) & 0xFFu;
    if (base_a == 0) return;
    uint32_t cr = (argb >> 16) & 0xFFu;
    uint32_t cg = (argb >> 8) & 0xFFu;
    uint32_t cb = argb & 0xFFu;

    int cx = x;
    int baseline = y + slot->ascent + 1;
    for (const char *p = s; *p; p++) {
        if (*p == '\n') {
            cx = x;
            baseline += slot->line_h;
            continue;
        }
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c > 126) c = ' ';
        CachedGlyph *g = &slot->glyphs[c - 32];
        if (g->alpha && g->w > 0 && g->h > 0) {
            int gx0 = cx + g->xoff;
            int gy0 = baseline + g->yoff;
            int sx0 = gx0 < clip_x0 ? (clip_x0 - gx0) : 0;
            int sy0 = gy0 < clip_y0 ? (clip_y0 - gy0) : 0;
            int sx1 = (gx0 + g->w > clip_x1) ? (clip_x1 - gx0) : g->w;
            int sy1 = (gy0 + g->h > clip_y1) ? (clip_y1 - gy0) : g->h;
            for (int row = sy0; row < sy1; row++) {
                uint32_t *dst = &backbuf[(gy0 + row) * fb_w + gx0];
                const uint8_t *arow = &g->alpha[row * g->w];
                for (int col = sx0; col < sx1; col++) {
                    uint32_t a = arow[col];
                    if (a == 0) continue;
                    if (base_a < 255) a = (a * base_a) >> 8;
                    if (a >= 254) {
                        dst[col] = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
                    } else {
                        uint32_t inv = 255u - a;
                        uint32_t d = dst[col];
                        uint32_t rr = (cr * a + ((d >> 16) & 0xFFu) * inv) >> 8;
                        uint32_t gg = (cg * a + ((d >> 8) & 0xFFu) * inv) >> 8;
                        uint32_t bb = (cb * a + (d & 0xFFu) * inv) >> 8;
                        dst[col] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
                    }
                }
            }
        }
        cx += g->advance;
    }
}

/* ─── Procedural Twilight Sakura Wallpaper ────────────────────────────────── */
static void render_wallpaper(void) {
    for (int y = 0; y < fb_h; y++) {
        float ny = (float)y / (float)(fb_h > 1 ? fb_h - 1 : 1);
        for (int x = 0; x < fb_w; x++) {
            float nx = (float)x / (float)(fb_w > 1 ? fb_w - 1 : 1);
            /* Base dusk silk gradient: midnight indigo -> warm plum -> twilight rose */
            float r = 18.0f + 34.0f * ny + 18.0f * sinf(nx * 3.14159f) * (1.0f - ny * 0.4f);
            float g = 14.0f + 19.0f * ny + 12.0f * (1.0f - nx) * ny;
            float b = 32.0f + 36.0f * (1.0f - ny * 0.5f) + 22.0f * nx * (1.0f - ny);

            /* Ambient sakura orb (upper-right) */
            float dx1 = nx - 0.78f, dy1 = ny - 0.26f;
            float d1 = expf(-(dx1 * dx1 * 7.0f + dy1 * dy1 * 12.0f));
            r += d1 * 145.0f; g += d1 * 62.0f; b += d1 * 96.0f;

            /* Soft lavender mist orb (left-center) */
            float dx2 = nx - 0.22f, dy2 = ny - 0.62f;
            float d2 = expf(-(dx2 * dx2 * 6.0f + dy2 * dy2 * 10.0f));
            r += d2 * 76.0f; g += d2 * 52.0f; b += d2 * 128.0f;

            /* Subtle mint horizon glow (bottom-right) */
            float dx3 = nx - 0.68f, dy3 = ny - 0.85f;
            float d3 = expf(-(dx3 * dx3 * 8.0f + dy3 * dy3 * 16.0f));
            r += d3 * 24.0f; g += d3 * 68.0f; b += d3 * 76.0f;

            /* Subtle silk wave ribbon */
            float wave = sinf(nx * 5.2f + ny * 2.1f) * 0.5f + 0.5f;
            float band = expf(-powf((ny - (0.48f + 0.10f * sinf(nx * 4.0f))), 2.0f) * 90.0f);
            r += band * wave * 44.0f;
            g += band * wave * 24.0f;
            b += band * wave * 40.0f;

            int ir = (int)r; if (ir > 255) ir = 255; if (ir < 0) ir = 0;
            int ig = (int)g; if (ig > 255) ig = 255; if (ig < 0) ig = 0;
            int ib = (int)b; if (ib > 255) ib = 255; if (ib < 0) ib = 0;
            wallpaper[y * fb_w + x] = 0xFF000000u | ((uint32_t)ir << 16) | ((uint32_t)ig << 8) | (uint32_t)ib;
        }
    }

    /* Precompute smooth separable radius-6 frosted wallpaper ONCE at boot */
    uint32_t *tmp = malloc((size_t)fb_w * (size_t)fb_h * sizeof(uint32_t));
    if (!tmp) {
        memcpy(wallpaper_blur, wallpaper, (size_t)fb_w * (size_t)fb_h * sizeof(uint32_t));
        return;
    }
    const int rad = 6;
    for (int y = 0; y < fb_h; y++) {
        uint32_t *src = &wallpaper[y * fb_w];
        uint32_t *dst = &tmp[y * fb_w];
        uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
        for (int k = 0; k <= rad && k < fb_w; k++) {
            uint32_t c = src[k];
            sr += (c >> 16) & 0xFFu; sg += (c >> 8) & 0xFFu; sb += c & 0xFFu; cnt++;
        }
        for (int x = 0; x < fb_w; x++) {
            dst[x] = 0xFF000000u | ((sr / cnt) << 16) | ((sg / cnt) << 8) | (sb / cnt);
            int add_x = x + rad + 1;
            int rem_x = x - rad;
            if (add_x < fb_w) {
                uint32_t c = src[add_x];
                sr += (c >> 16) & 0xFFu; sg += (c >> 8) & 0xFFu; sb += c & 0xFFu; cnt++;
            }
            if (rem_x >= 0) {
                uint32_t c = src[rem_x];
                sr -= (c >> 16) & 0xFFu; sg -= (c >> 8) & 0xFFu; sb -= c & 0xFFu; cnt--;
            }
        }
    }
    for (int x = 0; x < fb_w; x++) {
        uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
        for (int k = 0; k <= rad && k < fb_h; k++) {
            uint32_t c = tmp[k * fb_w + x];
            sr += (c >> 16) & 0xFFu; sg += (c >> 8) & 0xFFu; sb += c & 0xFFu; cnt++;
        }
        for (int y = 0; y < fb_h; y++) {
            wallpaper_blur[y * fb_w + x] = 0xFF000000u | ((sr / cnt) << 16) | ((sg / cnt) << 8) | (sb / cnt);
            int add_y = y + rad + 1;
            int rem_y = y - rad;
            if (add_y < fb_h) {
                uint32_t c = tmp[add_y * fb_w + x];
                sr += (c >> 16) & 0xFFu; sg += (c >> 8) & 0xFFu; sb += c & 0xFFu; cnt++;
            }
            if (rem_y >= 0) {
                uint32_t c = tmp[rem_y * fb_w + x];
                sr -= (c >> 16) & 0xFFu; sg -= (c >> 8) & 0xFFu; sb -= c & 0xFFu; cnt--;
            }
        }
    }
    free(tmp);
}

/* ─── Partial Dirty-Rect Blit & Direct Cursor Overlay -> Hardware FB ──────── */
static void fb_present_rect(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > fb_w) x1 = fb_w;
    if (y1 > fb_h) y1 = fb_h;
    if (x0 >= x1 || y0 >= y1) return;

    int stride = (int)finfo.line_length;
    int bpp = (int)vinfo.bits_per_pixel;
    int rw = x1 - x0;
    if (bpp == 32 && vinfo.red.offset == 16 && vinfo.green.offset == 8 && vinfo.blue.offset == 0) {
        for (int y = y0; y < y1; y++) {
            memcpy(fb_mem + (size_t)y * (size_t)stride + (size_t)x0 * 4,
                   &backbuf[y * fb_w + x0], (size_t)rw * 4);
        }
    } else if (bpp == 32) {
        int ro = (int)vinfo.red.offset, go = (int)vinfo.green.offset, bo = (int)vinfo.blue.offset;
        for (int y = y0; y < y1; y++) {
            uint32_t *dst = (uint32_t *)(fb_mem + (size_t)y * (size_t)stride);
            uint32_t *src = &backbuf[y * fb_w];
            for (int x = x0; x < x1; x++) {
                uint32_t c = src[x];
                dst[x] = (((c >> 16) & 0xFFu) << ro) | (((c >> 8) & 0xFFu) << go) | ((c & 0xFFu) << bo);
            }
        }
    } else if (bpp == 24) {
        for (int y = y0; y < y1; y++) {
            uint8_t *dst = fb_mem + (size_t)y * (size_t)stride;
            uint32_t *src = &backbuf[y * fb_w];
            for (int x = x0; x < x1; x++) {
                uint32_t c = src[x];
                dst[x * 3 + 0] = (uint8_t)(c & 0xFFu);
                dst[x * 3 + 1] = (uint8_t)((c >> 8) & 0xFFu);
                dst[x * 3 + 2] = (uint8_t)((c >> 16) & 0xFFu);
            }
        }
    } else if (bpp == 16) {
        for (int y = y0; y < y1; y++) {
            uint16_t *dst = (uint16_t *)(fb_mem + (size_t)y * (size_t)stride);
            uint32_t *src = &backbuf[y * fb_w];
            for (int x = x0; x < x1; x++) {
                uint32_t c = src[x];
                uint16_t r5 = (uint16_t)(((c >> 19) & 0x1Fu) << 11);
                uint16_t g6 = (uint16_t)(((c >> 10) & 0x3Fu) << 5);
                uint16_t b5 = (uint16_t)((c >> 3) & 0x1Fu);
                dst[x] = r5 | g6 | b5;
            }
        }
    }
}

static inline void fb_put_px_direct(int x, int y, uint32_t c) {
    if (x < 0 || x >= fb_w || y < 0 || y >= fb_h) return;
    int stride = (int)finfo.line_length;
    int bpp = (int)vinfo.bits_per_pixel;
    if (bpp == 32) {
        uint32_t *dst = (uint32_t *)(fb_mem + (size_t)y * (size_t)stride);
        if (vinfo.red.offset == 16 && vinfo.green.offset == 8 && vinfo.blue.offset == 0) {
            dst[x] = c;
        } else {
            dst[x] = (((c >> 16) & 0xFFu) << vinfo.red.offset) |
                     (((c >> 8) & 0xFFu) << vinfo.green.offset) |
                     ((c & 0xFFu) << vinfo.blue.offset);
        }
    } else if (bpp == 24) {
        uint8_t *dst = fb_mem + (size_t)y * (size_t)stride + x * 3;
        dst[0] = (uint8_t)(c & 0xFFu);
        dst[1] = (uint8_t)((c >> 8) & 0xFFu);
        dst[2] = (uint8_t)((c >> 16) & 0xFFu);
    } else if (bpp == 16) {
        uint16_t *dst = (uint16_t *)(fb_mem + (size_t)y * (size_t)stride);
        dst[x] = (uint16_t)((((c >> 19) & 0x1Fu) << 11) |
                            (((c >> 10) & 0x3Fu) << 5) |
                            ((c >> 3) & 0x1Fu));
    }
}

/* ─── System Stats Refresh ────────────────────────────────────────────────── */
static int count_firmware_files(const char *root) {
    int count = 0;
    DIR *d = opendir(root);
    if (!d) return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.' && (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0')))
            continue;
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", root, ent->d_name);
        struct stat st;
        if (lstat(path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) count += count_firmware_files(path);
            else if (S_ISREG(st.st_mode)) count++;
        }
    }
    closedir(d);
    return count;
}

static void refresh_sys_stats(bool init_static) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "MemTotal:", 9) == 0) sscanf(line + 9, "%lu", &sys_stats.mem_total_kb);
            else if (strncmp(line, "MemAvailable:", 13) == 0) sscanf(line + 13, "%lu", &sys_stats.mem_avail_kb);
        }
        fclose(f);
    }
    f = fopen("/proc/uptime", "r");
    if (f) {
        if (fscanf(f, "%lf", &sys_stats.uptime_sec) != 1) sys_stats.uptime_sec = 0;
        fclose(f);
    }
    f = fopen("/proc/loadavg", "r");
    if (f) {
        float l1 = 0, l5 = 0, l15 = 0;
        if (fscanf(f, "%f %f %f", &l1, &l5, &l15) == 3) {
            snprintf(sys_stats.loadavg, sizeof(sys_stats.loadavg), "%.2f %.2f %.2f", l1, l5, l15);
        }
        fclose(f);
    }
    if (init_static) {
        struct utsname u;
        if (uname(&u) == 0) {
            snprintf(sys_stats.kernel_rel, sizeof(sys_stats.kernel_rel), "%s %s (%s)", u.sysname, u.release, u.machine);
        } else {
            snprintf(sys_stats.kernel_rel, sizeof(sys_stats.kernel_rel), "Linux");
        }
        snprintf(sys_stats.cpu_model, sizeof(sys_stats.cpu_model), "x86 CPU");
        f = fopen("/proc/cpuinfo", "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "model name", 10) == 0) {
                    char *colon = strchr(line, ':');
                    if (colon) {
                        colon++;
                        while (*colon == ' ' || *colon == '\t') colon++;
                        char *nl = strchr(colon, '\n');
                        if (nl) *nl = '\0';
                        snprintf(sys_stats.cpu_model, sizeof(sys_stats.cpu_model), "%.120s", colon);
                        break;
                    }
                }
            }
            fclose(f);
        }
        snprintf(sys_stats.os_pretty, sizeof(sys_stats.os_pretty), "MochiOS");
        f = fopen("/etc/os-release", "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "PRETTY_NAME=", 12) == 0) {
                    char *p = line + 12;
                    if (*p == '"') p++;
                    char *end = strpbrk(p, "\"\r\n");
                    if (end) *end = '\0';
                    snprintf(sys_stats.os_pretty, sizeof(sys_stats.os_pretty), "%.120s", p);
                    break;
                }
            }
            fclose(f);
        }
        sys_stats.fw_files = count_firmware_files("/System/Library/Kernel/Firmware");
    }
    sys_stats.last_refresh = time(NULL);
}

/* ─── File Manager Logic ──────────────────────────────────────────────────── */
static int cmp_dir_entry(const void *a, const void *b) {
    const DirEntry *da = (const DirEntry *)a;
    const DirEntry *db = (const DirEntry *)b;
    if (strcmp(da->name, "..") == 0) return -1;
    if (strcmp(db->name, "..") == 0) return 1;
    if (da->is_dir != db->is_dir) return da->is_dir ? -1 : 1;
    return strcmp(da->name, db->name);
}

static void fm_load_dir(const char *path) {
    DIR *d = opendir(path);
    if (!d) return;
    snprintf(fm_path, sizeof(fm_path), "%.511s", path);
    fm_count = 0;
    fm_scroll = 0;
    fm_selected = -1;

    if (strcmp(fm_path, "/") != 0) {
        snprintf(fm_entries[fm_count].name, sizeof(fm_entries[0].name), "..");
        fm_entries[fm_count].is_dir = true;
        fm_entries[fm_count].is_link = false;
        fm_entries[fm_count].size = 0;
        fm_count++;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && fm_count < MAX_DIR_ENTRIES) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[1024];
        if (strcmp(fm_path, "/") == 0) snprintf(full, sizeof(full), "/%s", ent->d_name);
        else snprintf(full, sizeof(full), "%s/%s", fm_path, ent->d_name);

        struct stat lst, st;
        bool is_link = (lstat(full, &lst) == 0 && S_ISLNK(lst.st_mode));
        bool is_dir = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));
        snprintf(fm_entries[fm_count].name, sizeof(fm_entries[0].name), "%.127s", ent->d_name);
        fm_entries[fm_count].is_dir = is_dir;
        fm_entries[fm_count].is_link = is_link;
        fm_entries[fm_count].size = is_dir ? 0 : (stat(full, &st) == 0 ? st.st_size : 0);
        fm_count++;
    }
    closedir(d);
    if (fm_count > 1) qsort(fm_entries, (size_t)fm_count, sizeof(DirEntry), cmp_dir_entry);
    g_dirty = true;
}

static void fm_open_entry(int idx) {
    if (idx < 0 || idx >= fm_count) return;
    DirEntry *e = &fm_entries[idx];
    if (strcmp(e->name, "..") == 0) {
        char parent[512];
        snprintf(parent, sizeof(parent), "%.511s", fm_path);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) *slash = '\0';
        else snprintf(parent, sizeof(parent), "/");
        fm_load_dir(parent);
        return;
    }
    char full[1024];
    if (strcmp(fm_path, "/") == 0) snprintf(full, sizeof(full), "/%s", e->name);
    else snprintf(full, sizeof(full), "%s/%s", fm_path, e->name);

    if (e->is_dir) {
        fm_load_dir(full);
        return;
    }
    fm_selected = idx;
    snprintf(fm_preview_name, sizeof(fm_preview_name), "%.127s", e->name);
    FILE *f = fopen(full, "rb");
    if (!f) {
        snprintf(fm_preview, sizeof(fm_preview), "(Cannot open %s)", full);
    } else {
        size_t n = fread(fm_preview, 1, sizeof(fm_preview) - 1, f);
        fclose(f);
        fm_preview[n] = '\0';
        bool binary = false;
        for (size_t i = 0; i < n && i < 256; i++) {
            unsigned char c = (unsigned char)fm_preview[i];
            if (c == 0 || (c < 9 && c != '\t' && c != '\n' && c != '\r')) { binary = true; break; }
        }
        if (binary) {
            snprintf(fm_preview, sizeof(fm_preview), "Binary file (%lld bytes)\nPath: %s",
                     (long long)e->size, full);
        }
    }
    g_dirty = true;
}

/* ─── Terminal PTY & ANSI SGR Parser ──────────────────────────────────────── */
static const uint32_t ansi16[16] = {
    0xFF1A1525u, 0xFFF38BA8u, 0xFFA6E3A1u, 0xFFF9E2AFu,
    0xFF89B4FAu, 0xFFF5C2E7u, 0xFF94E2D5u, 0xFFE8DCEFu,
    0xFF5A4E70u, 0xFFFF7A9Cu, 0xFFB8F0B4u, 0xFFFFF0C2u,
    0xFFA6C8FFu, 0xFFFFC9E8u, 0xFFB0F2E8u, 0xFFFFFFFFu,
};

static uint32_t ansi256_color(int n) {
    if (n < 16) return ansi16[n < 0 ? 0 : n];
    if (n >= 232) {
        uint8_t v = (uint8_t)(8 + (n - 232) * 10);
        return 0xFF000000u | ((uint32_t)v << 16) | ((uint32_t)v << 8) | v;
    }
    int c = n - 16;
    int r = (c / 36) % 6, g = (c / 6) % 6, b = c % 6;
    uint8_t rv = r ? (uint8_t)(55 + r * 40) : 0;
    uint8_t gv = g ? (uint8_t)(55 + g * 40) : 0;
    uint8_t bv = b ? (uint8_t)(55 + b * 40) : 0;
    return 0xFF000000u | ((uint32_t)rv << 16) | ((uint32_t)gv << 8) | bv;
}

static void term_clear_row(int r) {
    for (int c = 0; c < TERM_MAX_COLS; c++) {
        term.grid[r][c].ch = ' ';
        term.grid[r][c].fg = COL_TEXT_HI;
        term.grid[r][c].bg = COL_TERM_BG;
    }
}

static void term_scroll_up(void) {
    memmove(&term.grid[0], &term.grid[1], sizeof(term.grid[0]) * (TERM_MAX_ROWS - 1));
    term_clear_row(TERM_MAX_ROWS - 1);
}

static void term_newline(void) {
    term.cur_c = 0;
    term.cur_r++;
    if (term.cur_r >= TERM_MAX_ROWS) {
        term_scroll_up();
        term.cur_r = TERM_MAX_ROWS - 1;
    }
    term.scroll_off = 0;
}

static void term_apply_sgr(const char *seq) {
    int params[16];
    int np = 0;
    if (*seq == '\0') {
        params[np++] = 0;
    } else {
        const char *p = seq;
        while (*p && np < 16) {
            if (*p == ';') { params[np++] = 0; p++; continue; }
            char *end = NULL;
            long v = strtol(p, &end, 10);
            params[np++] = (int)v;
            p = end;
            if (*p == ';') p++;
            else break;
        }
    }
    for (int i = 0; i < np; i++) {
        int code = params[i];
        if (code == 0) { term.cur_fg = COL_TEXT_HI; term.cur_bg = COL_TERM_BG; }
        else if (code >= 30 && code <= 37) term.cur_fg = ansi16[code - 30];
        else if (code >= 90 && code <= 97) term.cur_fg = ansi16[code - 90 + 8];
        else if (code == 39) term.cur_fg = COL_TEXT_HI;
        else if (code >= 40 && code <= 47) term.cur_bg = ansi16[code - 40];
        else if (code >= 100 && code <= 107) term.cur_bg = ansi16[code - 100 + 8];
        else if (code == 49) term.cur_bg = COL_TERM_BG;
        else if ((code == 38 || code == 48) && i + 1 < np) {
            bool is_fg = (code == 38);
            if (params[i + 1] == 5 && i + 2 < np) {
                uint32_t c = ansi256_color(params[i + 2]);
                if (is_fg) term.cur_fg = c; else term.cur_bg = c;
                i += 2;
            } else if (params[i + 1] == 2 && i + 4 < np) {
                uint32_t r = (uint32_t)(params[i + 2] & 0xFF);
                uint32_t g = (uint32_t)(params[i + 3] & 0xFF);
                uint32_t b = (uint32_t)(params[i + 4] & 0xFF);
                uint32_t c = 0xFF000000u | (r << 16) | (g << 8) | b;
                if (is_fg) term.cur_fg = c; else term.cur_bg = c;
                i += 4;
            }
        }
    }
}

static void term_feed_byte(unsigned char b) {
    if (term.esc_state == 0) {
        if (b == 0x1B) { term.esc_state = 1; term.esc_len = 0; return; }
        if (b == '\r') { term.cur_c = 0; return; }
        if (b == '\n') { term_newline(); return; }
        if (b == '\b' || b == 0x7F) { if (term.cur_c > 0) term.cur_c--; return; }
        if (b == '\t') {
            int next = (term.cur_c + 4) & ~3;
            while (term.cur_c < next && term.cur_c < term.cols) {
                term.grid[term.cur_r][term.cur_c].ch = ' ';
                term.cur_c++;
            }
            return;
        }
        if (b >= 32 && b <= 126) {
            if (term.cur_c >= term.cols) term_newline();
            term.grid[term.cur_r][term.cur_c].ch = (char)b;
            term.grid[term.cur_r][term.cur_c].fg = term.cur_fg;
            term.grid[term.cur_r][term.cur_c].bg = term.cur_bg;
            term.cur_c++;
        }
        return;
    }
    if (term.esc_state == 1) {
        if (b == '[') { term.esc_state = 2; term.esc_len = 0; }
        else if (b == ']') { term.esc_state = 3; term.esc_len = 0; }
        else { term.esc_state = 0; }
        return;
    }
    if (term.esc_state == 3) {
        if (b == 0x07 || b == '\\') term.esc_state = 0;
        return;
    }
    if (term.esc_state == 2) {
        if ((b >= '0' && b <= '9') || b == ';' || b == '?' || b == '>') {
            if (term.esc_len < (int)sizeof(term.esc_buf) - 1) term.esc_buf[term.esc_len++] = (char)b;
            return;
        }
        term.esc_buf[term.esc_len] = '\0';
        term.esc_state = 0;
        if (b == 'm') {
            term_apply_sgr(term.esc_buf);
        } else if (b == 'K') {
            for (int c = term.cur_c; c < TERM_MAX_COLS; c++) {
                term.grid[term.cur_r][c].ch = ' ';
                term.grid[term.cur_r][c].fg = COL_TEXT_HI;
                term.grid[term.cur_r][c].bg = COL_TERM_BG;
            }
        } else if (b == 'J' && strcmp(term.esc_buf, "2") == 0) {
            for (int r = 0; r < TERM_MAX_ROWS; r++) term_clear_row(r);
            term.cur_r = 0; term.cur_c = 0;
        } else if (b == 'H' || b == 'f') {
            int row = 1, col = 1;
            if (term.esc_len > 0) sscanf(term.esc_buf, "%d;%d", &row, &col);
            int top = term.cur_r >= term.rows ? term.cur_r - term.rows + 1 : 0;
            term.cur_r = top + (row > 0 ? row - 1 : 0);
            if (term.cur_r >= TERM_MAX_ROWS) term.cur_r = TERM_MAX_ROWS - 1;
            term.cur_c = col > 0 ? col - 1 : 0;
            if (term.cur_c >= term.cols) term.cur_c = term.cols - 1;
        } else if (b == 'C') {
            int n = term.esc_len > 0 ? atoi(term.esc_buf) : 1;
            if (n < 1) n = 1;
            term.cur_c += n;
            if (term.cur_c >= term.cols) term.cur_c = term.cols - 1;
        } else if (b == 'D') {
            int n = term.esc_len > 0 ? atoi(term.esc_buf) : 1;
            if (n < 1) n = 1;
            term.cur_c -= n;
            if (term.cur_c < 0) term.cur_c = 0;
        }
    }
}

static void term_update_winsize(void) {
    Window *w = &wins[APP_TERMINAL];
    int cols = (w->w - 20) / FONT_W;
    int rows = (w->h - TITLEBAR_H - 16) / FONT_H;
    if (cols < 20) cols = 20;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    if (rows < 5) rows = 5;
    if (rows > 60) rows = 60;
    term.cols = cols;
    term.rows = rows;
    if (term.master_fd >= 0) {
        struct winsize ws = { .ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols };
        ioctl(term.master_fd, TIOCSWINSZ, &ws);
    }
}

static void term_write(const char *s, size_t len) {
    if (term.master_fd >= 0 && len > 0) {
        if (write(term.master_fd, s, len) < 0) {
            /* Non-blocking PTY write is best-effort */
        }
    }
}

static void term_spawn(void) {
    for (int r = 0; r < TERM_MAX_ROWS; r++) term_clear_row(r);
    term.cur_r = 0; term.cur_c = 0; term.scroll_off = 0;
    term.cur_fg = COL_TEXT_HI; term.cur_bg = COL_TERM_BG;
    term.esc_state = 0;
    term_update_winsize();

    int mfd = posix_openpt(O_RDWR | O_NOCTTY);
    if (mfd < 0) return;
    if (grantpt(mfd) != 0 || unlockpt(mfd) != 0) { close(mfd); return; }
    char *sname = ptsname(mfd);
    if (!sname) { close(mfd); return; }

    pid_t pid = fork();
    if (pid == 0) {
        close(mfd);
        setsid();
        int sfd = open(sname, O_RDWR);
        if (sfd < 0) _exit(127);
        ioctl(sfd, TIOCSCTTY, 0);
        dup2(sfd, 0); dup2(sfd, 1); dup2(sfd, 2);
        if (sfd > 2) close(sfd);
        setenv("TERM", "xterm-256color", 1);
        setenv("PATH", "/usr/bin:/usr/sbin:/bin:/sbin", 1);
        setenv("HOME", "/root", 1);
        char *argv[] = { "/usr/bin/bash", "--login", NULL };
        execv(argv[0], argv);
        _exit(127);
    }
    if (pid < 0) { close(mfd); return; }
    fcntl(mfd, F_SETFL, O_NONBLOCK);
    term.master_fd = mfd;
    term.child_pid = pid;
    term_update_winsize();
    /* Run clean prompt + fastfetch automatically inside the desktop terminal */
    const char *init_cmd = "export PS1='[root@Mochi \\W]# '; printf '\\033[2J\\033[H'; fastfetch -l none\n";
    term_write(init_cmd, strlen(init_cmd));
}

/* ─── Window Manager Helpers ──────────────────────────────────────────────── */
static void focus_window(int idx) {
    if (idx < 0 || idx >= APP_COUNT) return;
    int max_z = 0;
    for (int i = 0; i < APP_COUNT; i++) {
        if (wins[i].z_order > max_z) max_z = wins[i].z_order;
    }
    wins[idx].open = true;
    wins[idx].minimized = false;
    wins[idx].z_order = max_z + 1;
    focused_win = idx;
    apple_menu_open = false;
    g_dirty = true;
}

static void toggle_maximize(int idx) {
    Window *w = &wins[idx];
    if (!w->maximized) {
        w->saved_x = w->x; w->saved_y = w->y; w->saved_w = w->w; w->saved_h = w->h;
        w->x = 12; w->y = MENUBAR_H + 8;
        w->w = fb_w - 24; w->h = fb_h - MENUBAR_H - DOCK_H - DOCK_MARGIN_B - 20;
        w->maximized = true;
    } else {
        w->x = w->saved_x; w->y = w->saved_y; w->w = w->saved_w; w->h = w->saved_h;
        w->maximized = false;
    }
    if (idx == APP_TERMINAL) term_update_winsize();
    g_dirty = true;
}

static void init_windows(void) {
    int tw = (fb_w * 56) / 100; if (tw > 740) tw = 740; if (tw < 460) tw = 460;
    int th = (fb_h * 64) / 100; if (th > 480) th = 480; if (th < 320) th = 320;

    wins[APP_TERMINAL] = (Window){ APP_TERMINAL, "Terminal - bash 5.3", 36, MENUBAR_H + 28, tw, th, 0,0,0,0, true, false, false, 2 };
    wins[APP_SYSTEM]   = (Window){ APP_SYSTEM,   "About MochiOS & System", 36 + tw + 22, MENUBAR_H + 28, fb_w - tw - 94, 476, 0,0,0,0, true, false, false, 1 };
    if (wins[APP_SYSTEM].w < 340) { wins[APP_SYSTEM].x = fb_w - 380; wins[APP_SYSTEM].w = 350; }
    wins[APP_FILES]    = (Window){ APP_FILES,    "Files - MochiOS", 110, MENUBAR_H + 56, 700, 440, 0,0,0,0, false, false, false, 0 };
    wins[APP_NOTES]    = (Window){ APP_NOTES,    "Notes - /tmp/mochi-notes.txt", 180, MENUBAR_H + 84, 520, 380, 0,0,0,0, false, false, false, 0 };
    wins[APP_CALC]     = (Window){ APP_CALC,     "Calculator", fb_w / 2 - 140, MENUBAR_H + 96, 280, 356, 0,0,0,0, false, false, false, 0 };

    focused_win = APP_TERMINAL;
    notes_len = (int)strlen(notes_buf);
}

/* ─── Calculator Logic ────────────────────────────────────────────────────── */
static void calc_press(const char *lbl) {
    if (strcmp(lbl, "C") == 0) {
        snprintf(calc_disp, sizeof(calc_disp), "0");
        calc_acc = 0.0; calc_op = 0; calc_new = true;
    } else if (strcmp(lbl, "<-") == 0) {
        size_t l = strlen(calc_disp);
        if (l > 1) calc_disp[l - 1] = '\0';
        else snprintf(calc_disp, sizeof(calc_disp), "0");
    } else if (lbl[0] == '+' || lbl[0] == '-' || lbl[0] == '*' || lbl[0] == '/') {
        calc_acc = atof(calc_disp);
        calc_op = lbl[0];
        calc_new = true;
    } else if (lbl[0] == '=') {
        double v = atof(calc_disp), res = v;
        if (calc_op == '+') res = calc_acc + v;
        else if (calc_op == '-') res = calc_acc - v;
        else if (calc_op == '*') res = calc_acc * v;
        else if (calc_op == '/') res = (fabs(v) > 1e-12) ? (calc_acc / v) : 0.0;
        snprintf(calc_disp, sizeof(calc_disp), "%.10g", res);
        calc_op = 0; calc_new = true;
    } else {
        if (calc_new || strcmp(calc_disp, "0") == 0) {
            if (lbl[0] == '.') snprintf(calc_disp, sizeof(calc_disp), "0.");
            else snprintf(calc_disp, sizeof(calc_disp), "%s", lbl);
            calc_new = false;
        } else if (strlen(calc_disp) < 18) {
            if (lbl[0] == '.' && strchr(calc_disp, '.')) return;
            strcat(calc_disp, lbl);
        }
    }
    g_dirty = true;
}

/* ─── Drawing Apps ────────────────────────────────────────────────────────── */
static void draw_terminal_body(Window *w) {
    int bx = w->x + 1, by = w->y + TITLEBAR_H, bw = w->w - 2, bh = w->h - TITLEBAR_H - 1;
    set_clip(bx + 8, by + 6, bw - 16, bh - 12);

    int vis_rows = (bh - 12) / FONT_H;
    if (vis_rows > TERM_MAX_ROWS) vis_rows = TERM_MAX_ROWS;
    int top_row = term.cur_r - vis_rows + 1 - term.scroll_off;
    if (top_row < 0) top_row = 0;

    for (int vr = 0; vr < vis_rows && (top_row + vr) < TERM_MAX_ROWS; vr++) {
        int r = top_row + vr;
        int py = by + 6 + vr * FONT_H;
        for (int c = 0; c < term.cols; c++) {
            TermCell *cell = &term.grid[r][c];
            int px = bx + 10 + c * FONT_W;
            if (px + FONT_W > bx + bw - 8) break;
            if (cell->bg != COL_TERM_BG) fill_rect(px, py, FONT_W, FONT_H, cell->bg);
            if (cell->ch > 32) draw_char_scaled(px, py, cell->ch, cell->fg, 1);
        }
    }
    /* Block cursor */
    if (focused_win == APP_TERMINAL && term.scroll_off == 0) {
        int cy = by + 6 + (term.cur_r - top_row) * FONT_H;
        int cx = bx + 10 + term.cur_c * FONT_W;
        if (cx + FONT_W <= bx + bw - 8 && cy >= by && cy + FONT_H <= by + bh) {
            fill_rect(cx, cy + 1, FONT_W, FONT_H - 2, 0xCCF9A8C9u);
        }
    }
    reset_clip();
}

static void draw_files_body(Window *w) {
    int bx = w->x + 1, by = w->y + TITLEBAR_H, bw = w->w - 2, bh = w->h - TITLEBAR_H - 1;
    set_clip(bx, by, bw, bh);

    /* Path breadcrumb bar */
    fill_rect(bx + 10, by + 8, bw - 20, 26, COL_PANEL_BG);
    stroke_rounded_rect(bx + 10, by + 8, bw - 20, 26, 6, COL_BORDER);
    draw_text(bx + 20, by + 13, fm_path, COL_SAKURA);

    /* Quick sidebar shortcuts */
    int list_x = bx + 10, list_y = by + 42, list_w = (bw * 44) / 100, list_h = bh - 52;
    fill_rounded_rect(list_x, list_y, list_w, list_h, 8, 0xFF14101Eu);
    stroke_rounded_rect(list_x, list_y, list_w, list_h, 8, 0x40FFFFFFu);

    int row_h = 22;
    int max_vis = (list_h - 10) / row_h;
    set_clip(list_x + 4, list_y + 4, list_w - 8, list_h - 8);
    for (int i = 0; i < max_vis && (fm_scroll + i) < fm_count; i++) {
        int idx = fm_scroll + i;
        DirEntry *e = &fm_entries[idx];
        int ry = list_y + 6 + i * row_h;
        if (idx == fm_selected) {
            fill_rounded_rect(list_x + 4, ry, list_w - 8, row_h - 2, 5, 0x55F9A8C9u);
        }
        uint32_t col = e->is_dir ? COL_LAVENDER : (e->is_link ? COL_MINT : COL_TEXT_HI);
        char label[64];
        snprintf(label, sizeof(label), "%s %.28s", e->is_dir ? "[D]" : "   ", e->name);
        draw_text(list_x + 10, ry + 3, label, col);
        if (!e->is_dir && e->size > 0) {
            char sz[24];
            if (e->size >= 1048576) snprintf(sz, sizeof(sz), "%.1fM", (double)e->size / 1048576.0);
            else if (e->size >= 1024) snprintf(sz, sizeof(sz), "%.1fK", (double)e->size / 1024.0);
            else snprintf(sz, sizeof(sz), "%ldB", (long)e->size);
            draw_text(list_x + list_w - 64, ry + 3, sz, COL_TEXT_DIM);
        }
    }

    /* Right preview pane */
    int pv_x = list_x + list_w + 10, pv_y = list_y, pv_w = bw - list_w - 30, pv_h = list_h;
    set_clip(bx, by, bw, bh);
    fill_rounded_rect(pv_x, pv_y, pv_w, pv_h, 8, 0xFF14101Eu);
    stroke_rounded_rect(pv_x, pv_y, pv_w, pv_h, 8, 0x40FFFFFFu);
    set_clip(pv_x + 10, pv_y + 8, pv_w - 20, pv_h - 16);
    if (fm_preview_name[0]) {
        draw_text(pv_x + 12, pv_y + 10, fm_preview_name, COL_SAKURA);
        fill_rect(pv_x + 10, pv_y + 30, pv_w - 20, 1, COL_BORDER);
        draw_text(pv_x + 12, pv_y + 38, fm_preview, COL_TEXT_MID);
    } else {
        draw_text(pv_x + 12, pv_y + 16, "Click a folder to open", COL_TEXT_DIM);
        draw_text(pv_x + 12, pv_y + 36, "or a file to preview.", COL_TEXT_DIM);
        draw_text(pv_x + 12, pv_y + 68, "Quick Paths:", COL_SAKURA);
        draw_text(pv_x + 12, pv_y + 92, " /etc/os-release", COL_MINT);
        draw_text(pv_x + 12, pv_y + 112, " /lib/firmware", COL_MINT);
        draw_text(pv_x + 12, pv_y + 132, " /usr/bin", COL_MINT);
    }
    reset_clip();
}

static void draw_system_body(Window *w) {
    int bx = w->x + 1, by = w->y + TITLEBAR_H, bw = w->w - 2, bh = w->h - TITLEBAR_H - 1;
    set_clip(bx + 14, by + 10, bw - 28, bh - 20);

    /* Sakura Mochi emblem + OS title */
    draw_circle(bx + 42, by + 40, 22, 0x40F9A8C9u);
    draw_circle(bx + 42, by + 40, 14, COL_SAKURA);
    draw_circle(bx + 37, by + 38, 2, 0xFF171321u);
    draw_circle(bx + 47, by + 38, 2, 0xFF171321u);
    draw_text(bx + 76, by + 20, sys_stats.os_pretty, COL_TEXT_HI);
    draw_text(bx + 76, by + 40, "Native Framebuffer Desktop", COL_SAKURA);

    int y = by + 76;
    char line[256];
    draw_text(bx + 18, y, "Kernel", COL_TEXT_DIM);
    draw_text(bx + 106, y, sys_stats.kernel_rel, COL_TEXT_HI);
    y += 24;

    draw_text(bx + 18, y, "CPU", COL_TEXT_DIM);
    draw_text(bx + 106, y, sys_stats.cpu_model, COL_TEXT_HI);
    y += 24;

    unsigned long used_kb = sys_stats.mem_total_kb > sys_stats.mem_avail_kb ?
                            (sys_stats.mem_total_kb - sys_stats.mem_avail_kb) : 0;
    int pct = sys_stats.mem_total_kb > 0 ? (int)((used_kb * 100) / sys_stats.mem_total_kb) : 0;
    snprintf(line, sizeof(line), "%lu MiB / %lu MiB (%d%%)", used_kb / 1024, sys_stats.mem_total_kb / 1024, pct);
    draw_text(bx + 18, y, "Memory", COL_TEXT_DIM);
    draw_text(bx + 106, y, line, COL_MINT);
    y += 22;

    /* Live RAM gauge bar */
    int bar_w = bw - 40;
    fill_rounded_rect(bx + 18, y, bar_w, 10, 5, COL_PANEL_BG);
    int fill_w = (bar_w * pct) / 100;
    if (fill_w < 8 && pct > 0) fill_w = 8;
    fill_rounded_rect(bx + 18, y, fill_w, 10, 5, COL_SAKURA);
    y += 24;

    int up_m = (int)(sys_stats.uptime_sec / 60.0);
    int up_s = (int)sys_stats.uptime_sec % 60;
    snprintf(line, sizeof(line), "%dm %02ds  (load %s)", up_m, up_s, sys_stats.loadavg);
    draw_text(bx + 18, y, "Uptime", COL_TEXT_DIM);
    draw_text(bx + 106, y, line, COL_TEXT_HI);
    y += 24;

    snprintf(line, sizeof(line), "%dx%d @ %dbpp (/dev/fb0)", fb_w, fb_h, (int)vinfo.bits_per_pixel);
    draw_text(bx + 18, y, "Display", COL_TEXT_DIM);
    draw_text(bx + 106, y, line, COL_CREAM);
    y += 24;

    snprintf(line, sizeof(line), "%d blobs (/lib/firmware)", sys_stats.fw_files);
    draw_text(bx + 18, y, "Firmware", COL_TEXT_DIM);
    draw_text(bx + 106, y, line, COL_LAVENDER);
    y += 24;

    /* Live System Font selector (Inter Variable, Google Sans, Noto Sans, SF Pro) */
    draw_text(bx + 18, y, "Font", COL_TEXT_DIM);
    draw_text(bx + 106, y, active_font_name(), COL_SAKURA);
    y += 24;

    int pw = (bw - 36 - 18) / UI_FONT_COUNT;
    for (int i = 0; i < UI_FONT_COUNT; i++) {
        int px = bx + 18 + i * (pw + 6);
        bool sel = (active_font == i);
        fill_rounded_rect(px, y, pw, 24, 6, sel ? COL_SAKURA : COL_PANEL_BG);
        if (!sel) stroke_rounded_rect(px, y, pw, 24, 6, COL_BORDER);
        int lw = ui_text_width(ui_fonts[i].pill);
        draw_text(px + (pw - lw) / 2, y + 4, ui_fonts[i].pill, sel ? 0xFF171321u : COL_TEXT_HI);
    }
    y += 32;

    /* Live GLSL Liquid Glass Shader mode switcher */
    draw_text(bx + 18, y, "Shader", COL_TEXT_DIM);
    draw_text(bx + 106, y, active_glass_name(), COL_MINT);
    y += 24;

    int gw = (bw - 36 - 12) / 3;
    for (int i = 0; i < 3; i++) {
        int gx = bx + 18 + i * (gw + 6);
        bool sel = (glass_u.mode == i);
        fill_rounded_rect(gx, y, gw, 24, 6, sel ? COL_MINT : COL_PANEL_BG);
        if (!sel) stroke_rounded_rect(gx, y, gw, 24, 6, COL_BORDER);
        int lw = ui_text_width(glass_mode_pills[i]);
        draw_text(gx + (gw - lw) / 2, y + 4, glass_mode_pills[i], sel ? 0xFF171321u : COL_TEXT_HI);
    }
    y += 36;

    /* Action buttons */
    fill_rounded_rect(bx + 18, y, 132, 30, 7, 0xFFE38BB2u);
    int ffw = ui_text_width("Run fastfetch");
    draw_text(bx + 18 + (132 - ffw) / 2, y + 7, "Run fastfetch", 0xFF171321u);

    fill_rounded_rect(bx + 158, y, 92, 30, 7, COL_PANEL_BG);
    stroke_rounded_rect(bx + 158, y, 92, 30, 7, COL_BORDER);
    int brw = ui_text_width("Browse /");
    draw_text(bx + 158 + (92 - brw) / 2, y + 7, "Browse /", COL_TEXT_HI);

    fill_rounded_rect(bx + 258, y, 92, 30, 7, COL_PANEL_BG);
    stroke_rounded_rect(bx + 258, y, 92, 30, 7, COL_BORDER);
    int shw = ui_text_width("Shaders");
    draw_text(bx + 258 + (92 - shw) / 2, y + 7, "Shaders", COL_MINT);

    reset_clip();
}

static void draw_notes_body(Window *w) {
    int bx = w->x + 1, by = w->y + TITLEBAR_H, bw = w->w - 2, bh = w->h - TITLEBAR_H - 1;
    set_clip(bx, by, bw, bh);

    /* Toolbar */
    fill_rect(bx + 10, by + 8, bw - 20, 28, COL_PANEL_BG);
    fill_rounded_rect(bx + 16, by + 11, 76, 22, 5, COL_SAKURA);
    draw_text(bx + 34, by + 14, "Save", 0xFF171321u);
    if (notes_status[0]) draw_text(bx + 106, by + 14, notes_status, COL_MINT);

    /* Text area */
    set_clip(bx + 14, by + 44, bw - 28, bh - 54);
    int cx = bx + 16, cy = by + 46;
    for (int i = 0; i < notes_len; i++) {
        char c = notes_buf[i];
        if (c == '\n') { cx = bx + 16; cy += FONT_H + 2; continue; }
        if (cx + FONT_W > bx + bw - 18) { cx = bx + 16; cy += FONT_H + 2; }
        draw_char_scaled(cx, cy, c, COL_CREAM, 1);
        cx += FONT_W;
    }
    if (focused_win == APP_NOTES) fill_rect(cx, cy, 2, FONT_H, COL_SAKURA);
    reset_clip();
}

static const char *calc_keys[5][4] = {
    { "C",  "<-", "/",  "*" },
    { "7",  "8",  "9",  "-" },
    { "4",  "5",  "6",  "+" },
    { "1",  "2",  "3",  "=" },
    { "0",  "0",  ".",  "=" },
};

static void draw_calc_body(Window *w) {
    int bx = w->x + 1, by = w->y + TITLEBAR_H, bw = w->w - 2, bh = w->h - TITLEBAR_H - 1;
    set_clip(bx, by, bw, bh);

    /* Display */
    fill_rounded_rect(bx + 12, by + 12, bw - 24, 48, 8, COL_TERM_BG);
    stroke_rounded_rect(bx + 12, by + 12, bw - 24, 48, 8, COL_BORDER);
    draw_text(bx + bw - 22 - ui_text_width(calc_disp), by + 28, calc_disp, COL_TEXT_HI);

    int gx = bx + 12, gy = by + 72, cw = (bw - 24 - 18) / 4, ch = 44;
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < 4; c++) {
            if (r == 4 && c == 1) continue;
            if (r == 4 && c == 3) continue;
            int kx = gx + c * (cw + 6);
            int ky = gy + r * (ch + 6);
            int kw = (r == 4 && c == 0) ? (cw * 2 + 6) : cw;
            int kh = (r == 3 && c == 3) ? (ch * 2 + 6) : ch;
            bool is_op = (c == 3 || (r == 0 && c >= 2));
            bool is_eq = (r == 3 && c == 3);
            uint32_t bg = is_eq ? COL_SAKURA : (is_op ? 0xFF35284Au : COL_PANEL_BG);
            uint32_t fg = is_eq ? 0xFF171321u : (is_op ? COL_SAKURA : COL_TEXT_HI);
            fill_rounded_rect(kx, ky, kw, kh, 8, bg);
            int tx = kx + (kw - ui_text_width(calc_keys[r][c])) / 2;
            int ty = ky + (kh - FONT_H) / 2;
            draw_text(tx, ty, calc_keys[r][c], fg);
        }
    }
    reset_clip();
}

static void draw_window(int idx) {
    Window *w = &wins[idx];
    if (!w->open || w->minimized) return;

    draw_shadow(w->x, w->y, w->w, w->h, 12, 12);
    /* Full translucent Liquid Glass window slab with refractive curved bevel rim */
    uint32_t win_tint = (w->type == APP_TERMINAL)
        ? ((focused_win == idx) ? 0xD2120E1Bu : 0xBA100C18u)
        : ((focused_win == idx) ? 0xC4191326u : 0xAC151020u);
    fill_frosted_rect(w->x, w->y, w->w, w->h, 12, win_tint);

    /* Subtle luminous glass title bar sheen + hairline separator */
    fill_rect(w->x + 12, w->y + 1, w->w - 24, TITLEBAR_H - 2,
              (focused_win == idx) ? 0x1EFFE4F2u : 0x10FFFFFFu);
    fill_rect(w->x + 1, w->y + TITLEBAR_H - 1, w->w - 2, 1, 0x2CFFDCEBu);

    /* Body */
    switch (w->type) {
        case APP_TERMINAL: draw_terminal_body(w); break;
        case APP_FILES:    draw_files_body(w);    break;
        case APP_SYSTEM:   draw_system_body(w);   break;
        case APP_NOTES:    draw_notes_body(w);    break;
        case APP_CALC:     draw_calc_body(w);     break;
        default: break;
    }

    /* Outer subtle border */
    stroke_rounded_rect(w->x, w->y, w->w, w->h, 12, (focused_win == idx) ? 0x62F9A8C9u : 0x34FFFFFFu);

    /* Traffic-light buttons */
    int ty = w->y + TITLEBAR_H / 2;
    draw_circle(w->x + 18, ty, 6, COL_TRAFFIC_RED);
    draw_circle(w->x + 38, ty, 6, COL_TRAFFIC_YEL);
    draw_circle(w->x + 58, ty, 6, COL_TRAFFIC_GRN);

    /* Centered window title */
    int tw = ui_text_width(w->title);
    int tx = w->x + (w->w - tw) / 2;
    if (tx < w->x + 76) tx = w->x + 76;
    set_clip(w->x + 74, w->y, w->w - 86, TITLEBAR_H);
    draw_text(tx, w->y + 7, w->title, (focused_win == idx) ? COL_TEXT_HI : COL_TEXT_DIM);
    reset_clip();
}

/* ─── Top Menu Bar & Floating Dock ────────────────────────────────────────── */
static void draw_menubar(void) {
    fill_frosted_rect(0, 0, fb_w, MENUBAR_H, 0, 0xB8181224u);

    /* Left: Mochi emblem + MochiOS */
    draw_circle(16, 15, 6, COL_SAKURA);
    draw_text(28, 7, "MochiOS", COL_TEXT_HI);

    const char *active_name = (focused_win >= 0 && wins[focused_win].open) ? wins[focused_win].title : "Desktop";
    char short_title[32];
    snprintf(short_title, sizeof(short_title), "%.24s", active_name);
    draw_text(104, 7, short_title, COL_SAKURA);

    /* Right: Live RAM + Search + Clock */
    time_t now = time(NULL);
    struct tm *tm_now = localtime(&now);
    char clk[32];
    if (tm_now) strftime(clk, sizeof(clk), "%H:%M:%S", tm_now);
    else snprintf(clk, sizeof(clk), "--:--");

    unsigned long used_mb = sys_stats.mem_total_kb > sys_stats.mem_avail_kb ?
                            (sys_stats.mem_total_kb - sys_stats.mem_avail_kb) / 1024 : 0;
    char status[96];
    snprintf(status, sizeof(status), "RAM %luM   Search   %s", used_mb, clk);
    int sx = fb_w - ui_text_width(status) - 14;
    draw_text(sx, 7, status, COL_TEXT_MID);

    /* Dropdown MochiOS menu */
    if (apple_menu_open) {
        int mx = 8, my = MENUBAR_H + 4, mw = 210, mh = 186;
        draw_shadow(mx, my, mw, mh, 10, 8);
        fill_frosted_rect(mx, my, mw, mh, 10, 0xE61F182Cu);
        const char *items[7] = {
            "About MochiOS",
            "Open Terminal",
            "Browse Files",
            "Notes",
            "Calculator",
            "Exit to Text Shell",
            "Reboot System"
        };
        for (int i = 0; i < 7; i++) {
            int iy = my + 8 + i * 24;
            if (mouse_x >= mx + 6 && mouse_x < mx + mw - 6 && mouse_y >= iy && mouse_y < iy + 22) {
                fill_rounded_rect(mx + 6, iy, mw - 12, 22, 5, 0x77F9A8C9u);
            }
            draw_text(mx + 16, iy + 3, items[i], (i >= 5) ? COL_SAKURA : COL_TEXT_HI);
        }
    }
}

static const char *dock_labels[6] = { "Terminal", "Files", "System", "Notes", "Calc", "Search" };
static const char *dock_glyphs[6] = { ">_", "[]", "Hz", "Aa", "+=", "??" };
static const uint32_t dock_colors[6] = {
    0xFF282038u, 0xFF4769A6u, 0xFF2C7A7Bu, 0xFF8C6D3Fu, 0xFF8B3E62u, 0xFF3E3554u
};

static void get_dock_rect(int *dx, int *dy, int *dw, int *dh) {
    int count = 6;
    *dw = count * 56 + 24;
    *dh = DOCK_H;
    *dx = (fb_w - *dw) / 2;
    *dy = fb_h - DOCK_H - DOCK_MARGIN_B;
}

static void draw_dock(void) {
    int dx, dy, dw, dh;
    get_dock_rect(&dx, &dy, &dw, &dh);
    draw_shadow(dx, dy, dw, dh, 18, 10);
    fill_frosted_rect(dx, dy, dw, dh, 18, 0xC820192Eu);

    for (int i = 0; i < 6; i++) {
        int ix = dx + 14 + i * 56;
        int iy = dy + 8;
        bool hover = (mouse_x >= ix && mouse_x < ix + 44 && mouse_y >= iy && mouse_y < iy + 44);
        int lift = hover ? -5 : 0;

        fill_rounded_rect(ix, iy + lift, 44, 44, 11, dock_colors[i]);
        stroke_rounded_rect(ix, iy + lift, 44, 44, 11, hover ? COL_SAKURA : 0x50FFFFFFu);
        int gw = ui_text_width(dock_glyphs[i]);
        draw_text(ix + (44 - gw) / 2, iy + lift + 14, dock_glyphs[i], COL_TEXT_HI);

        if (i < APP_COUNT && wins[i].open) {
            draw_circle(ix + 22, dy + dh - 5, 2, (focused_win == i) ? COL_SAKURA : COL_TEXT_MID);
        }
        if (hover) {
            int lw = ui_text_width(dock_labels[i]) + 16;
            int lx = ix + 22 - lw / 2;
            fill_rounded_rect(lx, dy - 28, lw, 22, 6, 0xE61A1426u);
            stroke_rounded_rect(lx, dy - 28, lw, 22, 6, 0x44FFDCEBu);
            draw_text(lx + 8, dy - 25, dock_labels[i], COL_TEXT_HI);
        }
    }
}

/* ─── Spotlight Overlay ───────────────────────────────────────────────────── */
static const char *spot_items[] = {
    "Terminal (bash 5.3)",
    "Files (Filesystem Browser)",
    "About MochiOS & System",
    "Notes Scratchpad",
    "Calculator",
    "Run fastfetch in Terminal",
    "Exit to Text Shell",
    "Reboot MochiOS"
};
#define SPOT_COUNT 8

static bool strcasestr_simple(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    size_t nl = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nl && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return true;
    }
    return false;
}

static void execute_spotlight_item(int id) {
    spotlight_open = false;
    spotlight_query[0] = '\0';
    spotlight_sel = 0;
    if (id >= 0 && id < APP_COUNT) {
        focus_window(id);
    } else if (id == 5) {
        focus_window(APP_TERMINAL);
        term_write("fastfetch\n", 10);
    } else if (id == 6) {
        g_running = 0;
    } else if (id == 7) {
        sync();
        reboot(RB_AUTOBOOT);
    }
    g_dirty = true;
}

static void draw_spotlight(void) {
    if (!spotlight_open) return;
    int sw = 460, sh = 290;
    int sx = (fb_w - sw) / 2, sy = MENUBAR_H + 84;
    draw_shadow(sx, sy, sw, sh, 14, 14);
    fill_frosted_rect(sx, sy, sw, sh, 14, 0xEB201930u);

    fill_rounded_rect(sx + 14, sy + 14, sw - 28, 36, 8, COL_TERM_BG);
    stroke_rounded_rect(sx + 14, sy + 14, sw - 28, 36, 8, COL_SAKURA);
    if (spotlight_query[0]) draw_text(sx + 24, sy + 24, spotlight_query, COL_TEXT_HI);
    else draw_text(sx + 24, sy + 24, "Spotlight Search (type app name...)", COL_TEXT_DIM);

    int shown = 0;
    for (int i = 0; i < SPOT_COUNT && shown < 8; i++) {
        if (!strcasestr_simple(spot_items[i], spotlight_query)) continue;
        int ry = sy + 62 + shown * 26;
        if (shown == spotlight_sel) fill_rounded_rect(sx + 14, ry, sw - 28, 24, 6, 0x66F9A8C9u);
        draw_text(sx + 24, ry + 4, spot_items[i], COL_TEXT_HI);
        shown++;
    }
}

/* ─── Crisp Arrow Mouse Cursor ────────────────────────────────────────────── */
static const char *cursor_art[16] = {
    "#...........",
    "##..........",
    "#@#.........",
    "#@@#........",
    "#@@@#.......",
    "#@@@@#......",
    "#@@@@@#.....",
    "#@@@@@@#....",
    "#@@@@@@@#...",
    "#@@@@@@@@#..",
    "#@@@@@#####.",
    "#@@#@@#.....",
    "#@#.#@@#....",
    "##..#@@#....",
    ".....#@@#...",
    "......##...."
};

static void draw_cursor_to_fb(int mx, int my) {
    for (int r = 0; r < 16; r++) {
        for (int c = 0; cursor_art[r][c]; c++) {
            char ch = cursor_art[r][c];
            if (ch == '#') fb_put_px_direct(mx + c, my + r, 0xFFFFFFFFu);
            else if (ch == '@') fb_put_px_direct(mx + c, my + r, 0xFF14101Eu);
        }
    }
}

static void update_cursor_only(void) {
    if (mouse_x == cur_drawn_x && mouse_y == cur_drawn_y) return;
    if (cur_drawn_x >= 0) {
        fb_present_rect(cur_drawn_x, cur_drawn_y, cur_drawn_x + 12, cur_drawn_y + 16);
    }
    draw_cursor_to_fb(mouse_x, mouse_y);
    cur_drawn_x = mouse_x;
    cur_drawn_y = mouse_y;
}

static inline bool rect_intersects(int ax0, int ay0, int ax1, int ay1,
                                   int bx0, int by0, int bx1, int by1) {
    return ax0 < bx1 && ax1 > bx0 && ay0 < by1 && ay1 > by0;
}

static int hover_dock_idx(int mx, int my) {
    int dx, dy, dw, dh;
    get_dock_rect(&dx, &dy, &dw, &dh);
    if (my < dy + 8 || my >= dy + 52) return -1;
    for (int i = 0; i < 6; i++) {
        int ix = dx + 14 + i * 56;
        if (mx >= ix && mx < ix + 44) return i;
    }
    return -1;
}

static int hover_menu_idx(int mx, int my) {
    if (!apple_menu_open) return -1;
    int rx = 8, ry = MENUBAR_H + 4, rw = 210, rh = 186;
    if (mx < rx + 6 || mx >= rx + rw - 6 || my < ry + 8 || my >= ry + rh) return -1;
    int idx = (my - (ry + 8)) / 24;
    return (idx >= 0 && idx < 7) ? idx : -1;
}

/* ─── Dirty-Rect Composited Render ────────────────────────────────────────── */
static void render_dirty(void) {
    if (g_dirty) mark_dirty_full();
    if (!dirty_valid) return;

    int rx0 = dirty_x0, ry0 = dirty_y0, rx1 = dirty_x1, ry1 = dirty_y1;
    dirty_valid = false;
    g_dirty = false;

    scissor_x0 = rx0; scissor_y0 = ry0; scissor_x1 = rx1; scissor_y1 = ry1;
    reset_clip();

    /* Restore wallpaper only inside the dirty rectangle */
    size_t row_bytes = (size_t)(rx1 - rx0) * sizeof(uint32_t);
    for (int y = ry0; y < ry1; y++) {
        memcpy(&backbuf[y * fb_w + rx0], &wallpaper[y * fb_w + rx0], row_bytes);
    }

    /* Sort open windows by z_order ascending, skipping non-intersecting windows */
    int order[APP_COUNT];
    for (int i = 0; i < APP_COUNT; i++) order[i] = i;
    for (int i = 0; i < APP_COUNT; i++) {
        for (int j = i + 1; j < APP_COUNT; j++) {
            if (wins[order[j]].z_order < wins[order[i]].z_order) {
                int tmp = order[i]; order[i] = order[j]; order[j] = tmp;
            }
        }
    }
    for (int i = 0; i < APP_COUNT; i++) {
        Window *w = &wins[order[i]];
        if (!w->open || w->minimized) continue;
        if (rect_intersects(w->x - 14, w->y - 6, w->x + w->w + 14, w->y + w->h + 18, rx0, ry0, rx1, ry1)) {
            draw_window(order[i]);
        }
    }

    int dx, dy, dw, dh;
    get_dock_rect(&dx, &dy, &dw, &dh);
    if (rect_intersects(dx - 64, dy - 36, dx + dw + 64, fb_h, rx0, ry0, rx1, ry1)) {
        draw_dock();
    }

    if (rect_intersects(0, 0, fb_w, apple_menu_open ? (MENUBAR_H + 200) : MENUBAR_H, rx0, ry0, rx1, ry1)) {
        draw_menubar();
    }

    if (spotlight_open) {
        int sw = 460, sh = 290, sx = (fb_w - sw) / 2, sy = MENUBAR_H + 84;
        if (rect_intersects(sx - 18, sy - 10, sx + sw + 18, sy + sh + 22, rx0, ry0, rx1, ry1)) {
            draw_spotlight();
        }
    }

    /* Restore old cursor unless 100% covered by dirty rect, blit dirty rect, then paint cursor */
    if (cur_drawn_x >= 0 &&
        !(cur_drawn_x >= rx0 && cur_drawn_y >= ry0 &&
          cur_drawn_x + 12 <= rx1 && cur_drawn_y + 16 <= ry1)) {
        fb_present_rect(cur_drawn_x, cur_drawn_y, cur_drawn_x + 12, cur_drawn_y + 16);
    }
    fb_present_rect(rx0, ry0, rx1, ry1);
    draw_cursor_to_fb(mouse_x, mouse_y);
    cur_drawn_x = mouse_x;
    cur_drawn_y = mouse_y;
}

static void render_frame(void) {
    mark_dirty_full();
    render_dirty();
}

/* ─── Mouse Click & Drag Handling ─────────────────────────────────────────── */
static int hit_top_window(int x, int y) {
    int best = -1, best_z = -1;
    for (int i = 0; i < APP_COUNT; i++) {
        Window *w = &wins[i];
        if (!w->open || w->minimized) continue;
        if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h) {
            if (w->z_order > best_z) { best_z = w->z_order; best = i; }
        }
    }
    return best;
}

static void handle_mouse_down(int x, int y) {
    /* 1. Apple/MochiOS dropdown menu */
    if (apple_menu_open) {
        int mx = 8, my = MENUBAR_H + 4, mw = 210, mh = 186;
        if (x >= mx && x < mx + mw && y >= my && y < my + mh) {
            int idx = (y - (my + 8)) / 24;
            apple_menu_open = false;
            if (idx == 0) focus_window(APP_SYSTEM);
            else if (idx == 1) focus_window(APP_TERMINAL);
            else if (idx == 2) focus_window(APP_FILES);
            else if (idx == 3) focus_window(APP_NOTES);
            else if (idx == 4) focus_window(APP_CALC);
            else if (idx == 5) g_running = 0;
            else if (idx == 6) { sync(); reboot(RB_AUTOBOOT); }
            g_dirty = true;
            return;
        }
        apple_menu_open = false;
        g_dirty = true;
    }

    /* 2. Spotlight overlay */
    if (spotlight_open) {
        int sw = 460, sh = 290, sx = (fb_w - sw) / 2, sy = MENUBAR_H + 84;
        if (x >= sx && x < sx + sw && y >= sy && y < sy + sh) {
            if (y >= sy + 62) {
                int row = (y - (sy + 62)) / 26;
                int shown = 0;
                for (int i = 0; i < SPOT_COUNT; i++) {
                    if (!strcasestr_simple(spot_items[i], spotlight_query)) continue;
                    if (shown == row) { execute_spotlight_item(i); return; }
                    shown++;
                }
            }
            return;
        }
        spotlight_open = false;
        g_dirty = true;
    }

    /* 3. Top menu bar */
    if (y < MENUBAR_H) {
        if (x < 96) { apple_menu_open = !apple_menu_open; g_dirty = true; return; }
        if (x > fb_w - 170 && x < fb_w - 90) { spotlight_open = !spotlight_open; g_dirty = true; return; }
        return;
    }

    /* 4. Dock */
    int dx, dy, dw, dh;
    get_dock_rect(&dx, &dy, &dw, &dh);
    if (x >= dx && x < dx + dw && y >= dy && y < dy + dh) {
        int i = (x - (dx + 14)) / 56;
        if (i >= 0 && i < APP_COUNT) {
            if (focused_win == i && wins[i].open && !wins[i].minimized) wins[i].minimized = true;
            else focus_window(i);
            g_dirty = true;
        } else if (i == 5) {
            spotlight_open = !spotlight_open;
            g_dirty = true;
        }
        return;
    }

    /* 5. Windows */
    int widx = hit_top_window(x, y);
    if (widx < 0) return;
    focus_window(widx);
    Window *w = &wins[widx];

    /* Title bar: traffic lights or drag */
    if (y < w->y + TITLEBAR_H) {
        int ty = w->y + TITLEBAR_H / 2;
        if (abs(x - (w->x + 18)) <= 8 && abs(y - ty) <= 8) { w->open = false; g_dirty = true; return; }
        if (abs(x - (w->x + 38)) <= 8 && abs(y - ty) <= 8) { w->minimized = true; g_dirty = true; return; }
        if (abs(x - (w->x + 58)) <= 8 && abs(y - ty) <= 8) { toggle_maximize(widx); return; }
        if (!w->maximized) {
            drag_win = widx;
            drag_off_x = x - w->x;
            drag_off_y = y - w->y;
        }
        return;
    }

    /* App-specific click handlers */
    int bx = w->x + 1, by = w->y + TITLEBAR_H, bw = w->w - 2, bh = w->h - TITLEBAR_H - 1;
    if (widx == APP_FILES) {
        int list_x = bx + 10, list_y = by + 42, list_w = (bw * 44) / 100, list_h = bh - 52;
        if (x >= list_x && x < list_x + list_w && y >= list_y + 6 && y < list_y + list_h) {
            int row = (y - (list_y + 6)) / 22;
            fm_open_entry(fm_scroll + row);
        }
    } else if (widx == APP_SYSTEM) {
        int pills_y = by + 76 + 24 * 6 + 22 + 24;
        if (y >= pills_y && y < pills_y + 24) {
            int pw = (bw - 36 - 18) / UI_FONT_COUNT;
            for (int i = 0; i < UI_FONT_COUNT; i++) {
                int px = bx + 18 + i * (pw + 6);
                if (x >= px && x < px + pw) {
                    select_ui_font(i);
                    return;
                }
            }
        }
        int glass_y = pills_y + 32 + 24;
        if (y >= glass_y && y < glass_y + 24) {
            int gw = (bw - 36 - 12) / 3;
            for (int i = 0; i < 3; i++) {
                int gx = bx + 18 + i * (gw + 6);
                if (x >= gx && x < gx + gw) {
                    apply_glass_preset(i);
                    return;
                }
            }
        }
        int btn_y = glass_y + 36;
        if (y >= btn_y && y < btn_y + 30) {
            if (x >= bx + 18 && x < bx + 150) {
                focus_window(APP_TERMINAL);
                term_write("fastfetch\n", 10);
            } else if (x >= bx + 158 && x < bx + 250) {
                fm_load_dir("/");
                focus_window(APP_FILES);
            } else if (x >= bx + 258 && x < bx + 350) {
                fm_load_dir("/System/Library/Shaders");
                focus_window(APP_FILES);
            }
        }
    } else if (widx == APP_NOTES) {
        if (x >= bx + 16 && x < bx + 92 && y >= by + 11 && y < by + 33) {
            FILE *f = fopen("/tmp/mochi-notes.txt", "w");
            if (f) {
                fwrite(notes_buf, 1, (size_t)notes_len, f);
                fclose(f);
                snprintf(notes_status, sizeof(notes_status), "Saved /tmp/mochi-notes.txt");
            } else {
                snprintf(notes_status, sizeof(notes_status), "Save failed");
            }
            g_dirty = true;
        }
    } else if (widx == APP_CALC) {
        int gx = bx + 12, gy = by + 72, cw = (bw - 24 - 18) / 4, ch = 44;
        for (int r = 0; r < 5; r++) {
            for (int c = 0; c < 4; c++) {
                if (r == 4 && (c == 1 || c == 3)) continue;
                int kx = gx + c * (cw + 6), ky = gy + r * (ch + 6);
                int kw = (r == 4 && c == 0) ? (cw * 2 + 6) : cw;
                int kh = (r == 3 && c == 3) ? (ch * 2 + 6) : ch;
                if (x >= kx && x < kx + kw && y >= ky && y < ky + kh) {
                    calc_press(calc_keys[r][c]);
                    return;
                }
            }
        }
    }
}

/* ─── Linux evdev Keycode -> ASCII ────────────────────────────────────────── */
static char keycode_to_ascii(int code, bool shift, bool caps) {
    static const char lower[128] = {
        [KEY_1]='1',[KEY_2]='2',[KEY_3]='3',[KEY_4]='4',[KEY_5]='5',
        [KEY_6]='6',[KEY_7]='7',[KEY_8]='8',[KEY_9]='9',[KEY_0]='0',
        [KEY_MINUS]='-',[KEY_EQUAL]='=',[KEY_Q]='q',[KEY_W]='w',[KEY_E]='e',
        [KEY_R]='r',[KEY_T]='t',[KEY_Y]='y',[KEY_U]='u',[KEY_I]='i',
        [KEY_O]='o',[KEY_P]='p',[KEY_LEFTBRACE]='[',[KEY_RIGHTBRACE]=']',
        [KEY_A]='a',[KEY_S]='s',[KEY_D]='d',[KEY_F]='f',[KEY_G]='g',
        [KEY_H]='h',[KEY_J]='j',[KEY_K]='k',[KEY_L]='l',[KEY_SEMICOLON]=';',
        [KEY_APOSTROPHE]='\'',[KEY_GRAVE]='`',[KEY_BACKSLASH]='\\',
        [KEY_Z]='z',[KEY_X]='x',[KEY_C]='c',[KEY_V]='v',[KEY_B]='b',
        [KEY_N]='n',[KEY_M]='m',[KEY_COMMA]=',',[KEY_DOT]='.',[KEY_SLASH]='/',
        [KEY_SPACE]=' ',
    };
    static const char upper[128] = {
        [KEY_1]='!',[KEY_2]='@',[KEY_3]='#',[KEY_4]='$',[KEY_5]='%',
        [KEY_6]='^',[KEY_7]='&',[KEY_8]='*',[KEY_9]='(',[KEY_0]=')',
        [KEY_MINUS]='_',[KEY_EQUAL]='+',[KEY_Q]='Q',[KEY_W]='W',[KEY_E]='E',
        [KEY_R]='R',[KEY_T]='T',[KEY_Y]='Y',[KEY_U]='U',[KEY_I]='I',
        [KEY_O]='O',[KEY_P]='P',[KEY_LEFTBRACE]='{',[KEY_RIGHTBRACE]='}',
        [KEY_A]='A',[KEY_S]='S',[KEY_D]='D',[KEY_F]='F',[KEY_G]='G',
        [KEY_H]='H',[KEY_J]='J',[KEY_K]='K',[KEY_L]='L',[KEY_SEMICOLON]=':',
        [KEY_APOSTROPHE]='"',[KEY_GRAVE]='~',[KEY_BACKSLASH]='|',
        [KEY_Z]='Z',[KEY_X]='X',[KEY_C]='C',[KEY_V]='V',[KEY_B]='B',
        [KEY_N]='N',[KEY_M]='M',[KEY_COMMA]='<',[KEY_DOT]='>',[KEY_SLASH]='?',
        [KEY_SPACE]=' ',
    };
    if (code < 0 || code >= 128) return 0;
    char ch = lower[code];
    if (!ch) return 0;
    if (ch >= 'a' && ch <= 'z') return (shift ^ caps) ? upper[code] : ch;
    return shift ? upper[code] : ch;
}

static void handle_key(int code, int value) {
    bool down = (value == 1 || value == 2);
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) { mod_shift = (value != 0); return; }
    if (code == KEY_LEFTCTRL  || code == KEY_RIGHTCTRL)  { mod_ctrl  = (value != 0); return; }
    if (code == KEY_LEFTALT   || code == KEY_RIGHTALT)   { mod_alt   = (value != 0); return; }
    if (code == KEY_CAPSLOCK && value == 1)              { mod_caps  = !mod_caps; return; }
    if (!down) return;

    /* Ctrl+Alt+Backspace -> clean exit to text shell */
    if (mod_ctrl && mod_alt && code == KEY_BACKSPACE) { g_running = 0; return; }
    /* Super or Alt+Space -> Spotlight */
    if ((code == KEY_LEFTMETA && value == 1) || (mod_alt && code == KEY_SPACE)) {
        spotlight_open = !spotlight_open;
        spotlight_sel = 0;
        g_dirty = true;
        return;
    }

    if (spotlight_open) {
        if (code == KEY_ESC) { spotlight_open = false; g_dirty = true; return; }
        if (code == KEY_DOWN) { spotlight_sel = (spotlight_sel + 1) % SPOT_COUNT; g_dirty = true; return; }
        if (code == KEY_UP) { spotlight_sel = (spotlight_sel + SPOT_COUNT - 1) % SPOT_COUNT; g_dirty = true; return; }
        if (code == KEY_ENTER) {
            int shown = 0;
            for (int i = 0; i < SPOT_COUNT; i++) {
                if (!strcasestr_simple(spot_items[i], spotlight_query)) continue;
                if (shown == spotlight_sel) { execute_spotlight_item(i); return; }
                shown++;
            }
            return;
        }
        if (code == KEY_BACKSPACE) {
            size_t l = strlen(spotlight_query);
            if (l > 0) spotlight_query[l - 1] = '\0';
            spotlight_sel = 0; g_dirty = true; return;
        }
        char ch = keycode_to_ascii(code, mod_shift, mod_caps);
        if (ch && strlen(spotlight_query) < sizeof(spotlight_query) - 1) {
            size_t l = strlen(spotlight_query);
            spotlight_query[l] = ch; spotlight_query[l + 1] = '\0';
            spotlight_sel = 0; g_dirty = true;
        }
        return;
    }

    if (focused_win == APP_TERMINAL) {
        if (code == KEY_ENTER) { term_write("\r", 1); return; }
        if (code == KEY_BACKSPACE) { term_write("\x7f", 1); return; }
        if (code == KEY_TAB) { term_write("\t", 1); return; }
        if (code == KEY_ESC) { term_write("\x1b", 1); return; }
        if (code == KEY_UP)    { term_write("\x1b[A", 3); return; }
        if (code == KEY_DOWN)  { term_write("\x1b[B", 3); return; }
        if (code == KEY_RIGHT) { term_write("\x1b[C", 3); return; }
        if (code == KEY_LEFT)  { term_write("\x1b[D", 3); return; }
        char ch = keycode_to_ascii(code, mod_shift, mod_caps);
        if (ch) {
            if (mod_ctrl && ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 1);
            else if (mod_ctrl && ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 1);
            term_write(&ch, 1);
        }
    } else if (focused_win == APP_NOTES) {
        if (code == KEY_BACKSPACE && notes_len > 0) { notes_buf[--notes_len] = '\0'; g_dirty = true; }
        else if (code == KEY_ENTER && notes_len < NOTES_MAX - 2) { notes_buf[notes_len++] = '\n'; notes_buf[notes_len] = '\0'; g_dirty = true; }
        else {
            char ch = keycode_to_ascii(code, mod_shift, mod_caps);
            if (ch && notes_len < NOTES_MAX - 2) { notes_buf[notes_len++] = ch; notes_buf[notes_len] = '\0'; g_dirty = true; }
        }
    } else if (focused_win == APP_CALC) {
        if (code == KEY_ENTER) calc_press("=");
        else if (code == KEY_BACKSPACE) calc_press("<-");
        else if (code == KEY_ESC) calc_press("C");
        else {
            char ch = keycode_to_ascii(code, mod_shift, mod_caps);
            if (ch && strchr("0123456789.+-*/=cC", ch)) {
                char s[2] = { (char)toupper((unsigned char)ch), '\0' };
                calc_press(s);
            }
        }
    }
}

/* ─── Input Device Discovery ──────────────────────────────────────────────── */
static bool has_bit(const unsigned long *bits, int bit) {
    return (bits[bit / (8 * (int)sizeof(long))] & (1UL << (bit % (8 * (int)sizeof(long))))) != 0;
}

static void init_inputs(void) {
    for (int i = 0; i < 16 && num_inputs < MAX_INPUT_FDS; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        unsigned long evbits[2] = {0};
        unsigned long keybits[(KEY_MAX / (8 * sizeof(long))) + 2] = {0};
        ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);

        bool is_kbd = has_bit(evbits, EV_KEY) && has_bit(keybits, KEY_A);
        bool is_mouse = (has_bit(evbits, EV_REL) || has_bit(evbits, EV_ABS)) && has_bit(keybits, BTN_LEFT);
        if (!is_kbd && !is_mouse) { close(fd); continue; }

        InputDev *dev = &inputs[num_inputs++];
        memset(dev, 0, sizeof(*dev));
        dev->fd = fd;
        dev->is_kbd = is_kbd;
        dev->is_mouse = is_mouse;
        if (has_bit(evbits, EV_ABS)) {
            struct input_absinfo ax, ay;
            if (ioctl(fd, EVIOCGABS(ABS_X), &ax) == 0 && ioctl(fd, EVIOCGABS(ABS_Y), &ay) == 0 && ax.maximum > ax.minimum) {
                dev->has_abs = true;
                dev->abs_min_x = ax.minimum; dev->abs_max_x = ax.maximum;
                dev->abs_min_y = ay.minimum; dev->abs_max_y = ay.maximum;
            }
        }
        if (is_kbd) {
            if (ioctl(fd, EVIOCGRAB, (void *)1) == 0) dev->grabbed = true;
        }
    }
    if (num_inputs == 0) {
        mice_fd = open("/dev/input/mice", O_RDONLY | O_NONBLOCK);
    }
}

static void cleanup_all(void) {
    for (int i = 0; i < num_inputs; i++) {
        if (inputs[i].grabbed) ioctl(inputs[i].fd, EVIOCGRAB, (void *)0);
        close(inputs[i].fd);
    }
    if (mice_fd >= 0) close(mice_fd);
    if (term.master_fd >= 0) close(term.master_fd);
    if (tty_fd >= 0) {
        ioctl(tty_fd, KDSETMODE, KD_TEXT);
        close(tty_fd);
    }
    if (fb_mem && fb_mem != MAP_FAILED) munmap(fb_mem, fb_size);
    if (fb_fd >= 0) close(fb_fd);
    free(backbuf);
    free(wallpaper);
    free(wallpaper_blur);
    free_ui_fonts();
}

static int open_real_fb(void) {
    char path[32];
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "/dev/fb%d", i);
        int fd = open(path, O_RDWR);
        if (fd < 0) continue;
        struct fb_fix_screeninfo fi;
        struct fb_var_screeninfo vi;
        if (ioctl(fd, FBIOGET_FSCREENINFO, &fi) == 0 &&
            ioctl(fd, FBIOGET_VSCREENINFO, &vi) == 0) {
            if (strcmp(fi.id, "Virtual FB") != 0 && vi.xres >= 640 && vi.yres >= 480) {
                finfo = fi;
                vinfo = vi;
                return fd;
            }
        }
        close(fd);
    }
    return -1;
}

/* ─── Main Loop ───────────────────────────────────────────────────────────── */
int main(void) {
    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);
    signal(SIGCHLD, SIG_IGN);

    fb_fd = open_real_fb();
    if (fb_fd < 0) {
        fprintf(stderr, "mochi-desktop: no real hardware framebuffer found on /dev/fb0..3\n");
        return 1;
    }

    fb_w = (int)vinfo.xres;
    fb_h = (int)vinfo.yres;
    fb_size = (size_t)finfo.smem_len;
    if (fb_size == 0) fb_size = (size_t)finfo.line_length * (size_t)fb_h;
    fb_mem = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb_mem == MAP_FAILED) {
        fprintf(stderr, "mochi-desktop: mmap framebuffer failed: %s\n", strerror(errno));
        close(fb_fd);
        return 1;
    }

    backbuf        = malloc((size_t)fb_w * (size_t)fb_h * sizeof(uint32_t));
    wallpaper      = malloc((size_t)fb_w * (size_t)fb_h * sizeof(uint32_t));
    wallpaper_blur = malloc((size_t)fb_w * (size_t)fb_h * sizeof(uint32_t));
    if (!backbuf || !wallpaper || !wallpaper_blur) { cleanup_all(); return 1; }

    tty_fd = open("/dev/tty0", O_RDWR);
    if (tty_fd >= 0) ioctl(tty_fd, KDSETMODE, KD_GRAPHICS);

    mouse_x = fb_w / 2;
    mouse_y = fb_h / 2;

    render_wallpaper();
    init_ui_fonts();
    load_glass_shader_uniforms();
    refresh_sys_stats(true);
    init_windows();
    fm_load_dir("/");
    term_spawn();
    init_inputs();

    render_frame();

    /* Announce ready status on serial/stdout for diagnostics & CI verification */
    printf("MOCHI_DESKTOP_READY %dx%d@%dbpp (%.16s) font=%s shader=%s\n",
           fb_w, fb_h, (int)vinfo.bits_per_pixel, finfo.id,
           active_font_name(),
           glass_u.loaded_glsl ? "liquid_glass.frag.glsl" : "builtin");
    fflush(stdout);

    struct pollfd pfds[MAX_INPUT_FDS + 2];
    while (g_running) {
        int nfds = 0;
        for (int i = 0; i < num_inputs; i++) {
            pfds[nfds].fd = inputs[i].fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        int term_pfd = -1;
        if (term.master_fd >= 0) {
            term_pfd = nfds;
            pfds[nfds].fd = term.master_fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        int mice_pfd = -1;
        if (mice_fd >= 0) {
            mice_pfd = nfds;
            pfds[nfds].fd = mice_fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }

        int ret = poll(pfds, (nfds_t)nfds, 100);
        if (ret > 0) {
            for (int i = 0; i < num_inputs; i++) {
                if (!(pfds[i].revents & POLLIN)) continue;
                struct input_event ev;
                while (read(inputs[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_REL) {
                        if (ev.code == REL_X) { mouse_x += ev.value; }
                        else if (ev.code == REL_Y) { mouse_y += ev.value; }
                        else if (ev.code == REL_WHEEL) {
                            if (focused_win == APP_FILES) {
                                fm_scroll -= ev.value * 2;
                                if (fm_scroll < 0) fm_scroll = 0;
                                if (fm_scroll >= fm_count) fm_scroll = fm_count > 0 ? fm_count - 1 : 0;
                                Window *fw = &wins[APP_FILES];
                                mark_dirty_rect(fw->x, fw->y, fw->x + fw->w, fw->y + fw->h);
                            } else if (focused_win == APP_TERMINAL) {
                                term.scroll_off += ev.value * 2;
                                if (term.scroll_off < 0) term.scroll_off = 0;
                                if (term.scroll_off > 120) term.scroll_off = 120;
                                Window *tw = &wins[APP_TERMINAL];
                                mark_dirty_rect(tw->x, tw->y, tw->x + tw->w, tw->y + tw->h);
                            }
                        }
                    } else if (ev.type == EV_ABS && inputs[i].has_abs) {
                        if (ev.code == ABS_X) {
                            mouse_x = (int)((long long)(ev.value - inputs[i].abs_min_x) * fb_w /
                                            (inputs[i].abs_max_x - inputs[i].abs_min_x));
                        } else if (ev.code == ABS_Y) {
                            mouse_y = (int)((long long)(ev.value - inputs[i].abs_min_y) * fb_h /
                                            (inputs[i].abs_max_y - inputs[i].abs_min_y));
                        }
                    } else if (ev.type == EV_KEY) {
                        if (ev.code == BTN_LEFT) {
                            mouse_left = (ev.value != 0);
                        } else if (inputs[i].is_kbd) {
                            handle_key(ev.code, ev.value);
                        }
                    }
                }
            }
            if (term_pfd >= 0 && (pfds[term_pfd].revents & POLLIN)) {
                unsigned char tbuf[2048];
                ssize_t n;
                bool got_pty = false;
                while ((n = read(term.master_fd, tbuf, sizeof(tbuf))) > 0) {
                    for (ssize_t k = 0; k < n; k++) term_feed_byte(tbuf[k]);
                    got_pty = true;
                }
                if (got_pty && wins[APP_TERMINAL].open && !wins[APP_TERMINAL].minimized) {
                    Window *tw = &wins[APP_TERMINAL];
                    mark_dirty_rect(tw->x, tw->y, tw->x + tw->w, tw->y + tw->h);
                }
            }
            if (mice_pfd >= 0 && (pfds[mice_pfd].revents & POLLIN)) {
                signed char pkt[3];
                while (read(mice_fd, pkt, 3) == 3) {
                    mouse_left = (pkt[0] & 1) != 0;
                    mouse_x += pkt[1];
                    mouse_y -= pkt[2];
                }
            }
        }

        if (mouse_x < 0) mouse_x = 0;
        if (mouse_y < 0) mouse_y = 0;
        if (mouse_x >= fb_w) mouse_x = fb_w - 1;
        if (mouse_y >= fb_h) mouse_y = fb_h - 1;

        if (mouse_left && !prev_mouse_left) {
            handle_mouse_down(mouse_x, mouse_y);
        } else if (!mouse_left && prev_mouse_left) {
            drag_win = -1;
        } else if (mouse_left && drag_win >= 0) {
            Window *dw = &wins[drag_win];
            int nx = mouse_x - drag_off_x;
            int ny = mouse_y - drag_off_y;
            if (ny < MENUBAR_H) ny = MENUBAR_H;
            if (nx != dw->x || ny != dw->y) {
                mark_dirty_rect(dw->x - 14, dw->y - 6, dw->x + dw->w + 14, dw->y + dw->h + 18);
                dw->x = nx;
                dw->y = ny;
                mark_dirty_rect(dw->x - 14, dw->y - 6, dw->x + dw->w + 14, dw->y + dw->h + 18);
            }
        }
        prev_mouse_left = mouse_left;

        /* Dock / dropdown hover updates only their small bounding rect */
        int new_dock = hover_dock_idx(mouse_x, mouse_y);
        if (new_dock != last_dock_hover) {
            int dx, dy, dw, dh;
            get_dock_rect(&dx, &dy, &dw, &dh);
            mark_dirty_rect(dx - 64, dy - 36, dx + dw + 64, fb_h);
            last_dock_hover = new_dock;
        }
        int new_menu = hover_menu_idx(mouse_x, mouse_y);
        if (new_menu != last_menu_hover) {
            mark_dirty_rect(6, MENUBAR_H, 226, MENUBAR_H + 196);
            last_menu_hover = new_menu;
        }

        /* 1s periodic tick refreshes ONLY menu bar + System Monitor window */
        time_t now = time(NULL);
        if (now != sys_stats.last_refresh) {
            refresh_sys_stats(false);
            mark_dirty_rect(0, 0, fb_w, MENUBAR_H);
            if (wins[APP_SYSTEM].open && !wins[APP_SYSTEM].minimized) {
                Window *sw = &wins[APP_SYSTEM];
                mark_dirty_rect(sw->x, sw->y, sw->x + sw->w, sw->y + sw->h);
            }
        }

        if (g_dirty || dirty_valid) render_dirty();
        else update_cursor_only();
    }

    cleanup_all();
    return 0;
}
