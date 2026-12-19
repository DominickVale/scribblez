// scribblez-menu: radial (pie) menu under the pen, opened by Super + Shift + pen press.
//
// The Scribblez OpenTabletDriver filter ("Scribblez: pen FX") sends "down" when a pen stroke starts
// while Super + Shift are held, and "up" when the pen lifts; it holds that stroke's pressure at 0,
// so the app under the pen only sees hovering. This daemon then shows the menu around the cursor
// (a wlr layer surface on the overlay layer: no input region, no keyboard focus, so it never takes
// focus or pen input from the app) and follows the cursor (Hyprland's j/cursorpos, once per frame,
// only while the menu is open). Dragging out through a slice runs it (commit = cross), or lifting
// over a slice (commit = release); lifting in the middle cancels.
// It also turns "drag-down" / "drag-up" (Super + pen) and "rclick-down" / "rclick-up" (pen button)
// into real left / right mouse buttons through ydotoold.
//
// Menu: ~/.config/scribblez/menu.conf, else DATADIR/scribblez/menu.conf (re-read when it changes).
// Colors: "colors" in ~/.config/scribblez/settings.json (dark | light | token file), read on open.
// Idle = one poll() on two fds, no timers.
//
// CLI: scribblez-menu            run the daemon (autostart)
//      scribblez-menu show [N] [SECONDS]   open at the cursor with slice N highlighted (screenshots)
//      scribblez-menu down|up|drag-down|drag-up|rclick-down|rclick-up   what the filter sends (tests)
#define _GNU_SOURCE
#include <cairo.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <cairo-ft.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <malloc.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#ifndef DATADIR
#define DATADIR "/usr/local/share"
#endif

#define MAX_ITEMS 12
#define MAX_MENUS 16
#define PAD 10

// ---- config --------------------------------------------------------------------------------

enum { ACT_EXEC, ACT_FLAG, ACT_KEY, ACT_SWITCH };

struct item {
    char label[48];
    char icon[16];
    int type;
    char arg[512];
    char state[512]; // file whose existence means "on" ("!" first = absence means on)
    char keys_on[128], keys_off[128]; // switch: shortcut when turning on / off
    bool on;
};

struct menu {
    char pattern[160]; // window class regex, "" = default
    regex_t re;
    bool has_re;
    struct item items[MAX_ITEMS];
    int n;
};

static struct {
    double radius, inner, gap;
    bool commit_cross;
    double commit_dist; // px from the centre where dragging out runs a slice (0 = auto)
    struct menu menus[MAX_MENUS];
    int nmenus;
    time_t mtime;
} cfg;

static char cfg_path[512], user_cfg[512], settings_path[512], home[256];

static void expand(const char *in, char *out, size_t n) {
    if (in[0] == '~' && (in[1] == '/' || in[1] == 0))
        snprintf(out, n, "%s%s", home, in + 1);
    else
        snprintf(out, n, "%s", in);
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

// "" escapes -> UTF-8 (private-use glyphs don't survive typing into shells / editors well)
static void unescape(const char *in, char *out, size_t n) {
    size_t o = 0;
    while (*in && o + 5 < n) {
        if (in[0] == '\\' && (in[1] == 'u' || in[1] == 'U')) {
            char *end;
            unsigned long cp = strtoul(in + 2, &end, 16);
            if (end > in + 2) {
                if (cp < 0x80) out[o++] = cp;
                else if (cp < 0x800) { out[o++] = 0xC0 | cp >> 6; out[o++] = 0x80 | (cp & 0x3F); }
                else if (cp < 0x10000) { out[o++] = 0xE0 | cp >> 12; out[o++] = 0x80 | (cp >> 6 & 0x3F); out[o++] = 0x80 | (cp & 0x3F); }
                else { out[o++] = 0xF0 | cp >> 18; out[o++] = 0x80 | (cp >> 12 & 0x3F); out[o++] = 0x80 | (cp >> 6 & 0x3F); out[o++] = 0x80 | (cp & 0x3F); }
                in = end;
                continue;
            }
        }
        out[o++] = *in++;
    }
    out[o] = 0;
}

static void free_menus(void) {
    for (int i = 0; i < cfg.nmenus; i++)
        if (cfg.menus[i].has_re) regfree(&cfg.menus[i].re);
    cfg.nmenus = 0;
}

static void load_config(void) {
    struct stat st;
    // the user's menu, else the shipped example
    snprintf(cfg_path, sizeof cfg_path, "%s", user_cfg);
    if (stat(user_cfg, &st) != 0) snprintf(cfg_path, sizeof cfg_path, "%s/scribblez/menu.conf", DATADIR);
    if (stat(cfg_path, &st) == 0 && st.st_mtime == cfg.mtime && cfg.nmenus) return;
    cfg.mtime = stat(cfg_path, &st) == 0 ? st.st_mtime : 0;
    free_menus();
    cfg.radius = 100; cfg.inner = 34; cfg.gap = 3; cfg.commit_cross = true; cfg.commit_dist = 0;
    FILE *f = fopen(cfg_path, "r");
    struct menu *m = NULL;
    char line[1024];
    while (f && fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        if (*s == '[') {
            char *e = strrchr(s, ']');
            if (!e || cfg.nmenus >= MAX_MENUS) { m = NULL; continue; }
            *e = 0;
            m = &cfg.menus[cfg.nmenus++];
            memset(m, 0, sizeof *m);
            char *name = trim(s + 1);
            if (!strncmp(name, "class", 5)) {
                snprintf(m->pattern, sizeof m->pattern, "%s", trim(name + 5));
                m->has_re = regcomp(&m->re, m->pattern, REG_EXTENDED | REG_NOSUB | REG_ICASE) == 0;
            }
            continue;
        }
        if (!strchr(s, '|')) { // setting: key = value  # comment
            char *hash = strchr(s, '#');
            if (hash) *hash = 0;
            char *eq = strchr(s, '=');
            if (!eq) continue;
            *eq = 0;
            char *k = trim(s), *v = trim(eq + 1);
            if (!strcmp(k, "radius")) cfg.radius = fmax(60, fmin(400, atof(v)));
            else if (!strcmp(k, "inner")) cfg.inner = fmax(20, fmin(200, atof(v)));
            else if (!strcmp(k, "gap")) cfg.gap = fmax(0, fmin(30, atof(v)));
            else if (!strcmp(k, "commit")) cfg.commit_cross = strcmp(v, "release") != 0;
            else if (!strcmp(k, "commit_distance")) cfg.commit_dist = fmax(0, atof(v));
            continue;
        }
        if (!m) { // items before any section go to [default]
            m = &cfg.menus[cfg.nmenus++];
            memset(m, 0, sizeof *m);
        }
        if (m->n >= MAX_ITEMS) continue;
        char *field[4] = {0};
        int nf = 0;
        for (char *p = s; nf < 4; nf++) {
            field[nf] = p;
            char *bar = strchr(p, '|');
            if (!bar) { nf++; break; }
            *bar = 0;
            p = bar + 1;
        }
        if (nf < 3) continue;
        struct item *it = &m->items[m->n];
        memset(it, 0, sizeof *it);
        snprintf(it->label, sizeof it->label, "%s", trim(field[0]));
        unescape(trim(field[1]), it->icon, sizeof it->icon);
        char *act = trim(field[2]);
        char *arg = act;
        while (*arg && !isspace((unsigned char)*arg)) arg++;
        if (*arg) *arg++ = 0;
        arg = trim(arg);
        if (!strcmp(act, "flag")) { it->type = ACT_FLAG; expand(arg, it->arg, sizeof it->arg); memcpy(it->state, it->arg, sizeof it->state); }
        else if (!strcmp(act, "key")) { it->type = ACT_KEY; snprintf(it->arg, sizeof it->arg, "%s", arg); }
        else if (!strcmp(act, "switch")) { // switch FILE ON-KEYS / OFF-KEYS
            char *sp = arg;
            while (*sp && !isspace((unsigned char)*sp)) sp++;
            if (*sp) *sp++ = 0;
            char *slash = strchr(sp, '/');
            if (!slash) continue;
            *slash = 0;
            it->type = ACT_SWITCH;
            expand(arg, it->arg, sizeof it->arg);
            memcpy(it->state, it->arg, sizeof it->state);
            snprintf(it->keys_on, sizeof it->keys_on, "%s", trim(sp));
            snprintf(it->keys_off, sizeof it->keys_off, "%s", trim(slash + 1));
        }
        else if (!strcmp(act, "exec")) { it->type = ACT_EXEC; snprintf(it->arg, sizeof it->arg, "%s", arg); }
        else continue;
        if (nf > 3) {
            char *st = trim(field[3]);
            if (!strncmp(st, "state", 5)) {
                st = trim(st + 5);
                bool neg = *st == '!';
                char path[480];
                expand(trim(st + neg), path, sizeof path);
                snprintf(it->state, sizeof it->state, "%s%s", neg ? "!" : "", path);
            }
        }
        m->n++;
    }
    if (f) fclose(f);
    if (cfg.inner > cfg.radius - 30) cfg.inner = cfg.radius - 30;
}

static struct menu *pick_menu(const char *klass) {
    struct menu *def = NULL;
    for (int i = 0; i < cfg.nmenus; i++) {
        struct menu *m = &cfg.menus[i];
        if (!m->pattern[0]) { if (!def) def = m; continue; }
        if (m->has_re && klass[0] && regexec(&m->re, klass, 0, NULL, 0) == 0 && m->n) return m;
    }
    return def;
}

// ---- colors (tokens: name: #rrggbb[aa];) ------------------------------------------------------------------

struct rgba { double r, g, b, a; };
static struct { struct rgba bg, fg, muted, accent, border, sel; } col;

static struct rgba hex(const char *h, struct rgba d) {
    unsigned v[4] = {0, 0, 0, 255};
    int n = strspn(h, "0123456789abcdefABCDEF");
    if (n != 6 && n != 8) return d;
    for (int i = 0; i < n / 2; i++) sscanf(h + i * 2, "%2x", &v[i]);
    return (struct rgba){v[0] / 255.0, v[1] / 255.0, v[2] / 255.0, v[3] / 255.0};
}

// "colors" of settings.json: dark | light | a token file (~ allowed). Tiny scan, no JSON library.
static void colors_setting(char *out, size_t n) {
    snprintf(out, n, "dark");
    FILE *f = fopen(settings_path, "r");
    if (!f) return;
    char buf[8192];
    size_t len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = 0;
    char *p = strstr(buf, "\"colors\"");
    if (!p || !(p = strchr(p + 8, ':'))) return;
    while (*++p && isspace((unsigned char)*p)) {}
    if (*p != '"') return;
    char *e = strchr(++p, '"');
    if (!e || e == p) return;
    *e = 0;
    expand(p, out, n);
}

static void load_colors(void) {
    char which[512];
    colors_setting(which, sizeof which);
    bool light = !strcmp(which, "light");
    col.bg = light ? (struct rgba){0.965, 0.965, 0.965, 0.97} : (struct rgba){0.078, 0.078, 0.078, 0.97};
    col.fg = light ? (struct rgba){0.11, 0.11, 0.11, 1} : (struct rgba){0.91, 0.91, 0.91, 1};
    col.muted = light ? (struct rgba){0.43, 0.43, 0.43, 1} : (struct rgba){0.55, 0.55, 0.55, 1};
    col.accent = light ? (struct rgba){0.659, 0.475, 0.043, 1} : (struct rgba){0.855, 0.647, 0.125, 1};
    col.border = (struct rgba){0.855, 0.647, 0.125, light ? 1 : 0.67};
    col.sel = (struct rgba){0.855, 0.647, 0.125, 0.2};
    FILE *f = strcmp(which, "dark") && !light ? fopen(which, "r") : NULL;
    char line[256];
    while (f && fgets(line, sizeof line, f)) {
        char name[64], val[32];
        if (sscanf(line, " %63[a-z-]: #%31[0-9a-fA-F]", name, val) != 2) continue;
        if (!strcmp(name, "bg")) col.bg = hex(val, col.bg);
        else if (!strcmp(name, "fg")) col.fg = hex(val, col.fg);
        else if (!strcmp(name, "muted")) col.muted = hex(val, col.muted);
        else if (!strcmp(name, "accent")) col.accent = hex(val, col.accent);
        else if (!strcmp(name, "border-color")) col.border = hex(val, col.border);
        else if (!strcmp(name, "selected-bg")) col.sel = hex(val, col.sel);
    }
    if (f) fclose(f);
}

static void set(cairo_t *cr, struct rgba c, double alpha) {
    cairo_set_source_rgba(cr, c.r, c.g, c.b, c.a * alpha);
}

// ---- Hyprland IPC --------------------------------------------------------------------------

static char hypr_sock[108];

static int hypr(const char *req, char *out, size_t n) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", hypr_sock);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0 || write(fd, req, strlen(req)) < 0) { close(fd); return -1; }
    size_t got = 0;
    ssize_t r;
    while (got + 1 < n && (r = read(fd, out + got, n - 1 - got)) > 0) got += r;
    out[got] = 0;
    close(fd);
    return (int)got;
}

static bool json_num(const char *s, const char *key, double *v) {
    char k[64];
    snprintf(k, sizeof k, "\"%s\":", key);
    const char *p = strstr(s, k);
    if (!p) return false;
    *v = strtod(p + strlen(k), NULL);
    return true;
}

static bool json_str(const char *s, const char *key, char *out, size_t n) {
    char k[64];
    snprintf(k, sizeof k, "\"%s\":", key);
    const char *p = strstr(s, k);
    if (!p || !(p = strchr(p + strlen(k), '"'))) return false;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < n) out[i++] = *p++;
    out[i] = 0;
    return true;
}

static bool cursor_pos(double *x, double *y) {
    char buf[256];
    return hypr("j/cursorpos", buf, sizeof buf) > 0 && json_num(buf, "x", x) && json_num(buf, "y", y);
}

struct mon { char name[64]; double x, y, w, h; };

// monitor under (x, y), logical coordinates
static bool monitor_at(double x, double y, struct mon *out) {
    static char buf[32768];
    if (hypr("j/monitors", buf, sizeof buf) <= 0) return false;
    // each monitor object starts with "id":
    for (char *p = strstr(buf, "\"id\":"); p; p = strstr(p + 5, "\"id\":")) {
        char *next = strstr(p + 5, "\"id\":");
        char save = 0;
        if (next) { save = *next; *next = 0; }
        struct mon m = {0};
        double w, h, s = 1, tr = 0;
        bool ok = json_str(p, "name", m.name, sizeof m.name) && json_num(p, "x", &m.x) && json_num(p, "y", &m.y)
                  && json_num(p, "width", &w) && json_num(p, "height", &h);
        json_num(p, "scale", &s);
        json_num(p, "transform", &tr);
        if (next) *next = save;
        if (!ok) continue;
        if (((int)tr) % 2) { double t = w; w = h; h = t; }
        m.w = w / (s > 0 ? s : 1);
        m.h = h / (s > 0 ? s : 1);
        if (x >= m.x && x < m.x + m.w && y >= m.y && y < m.y + m.h) { *out = m; return true; }
    }
    return false;
}

// ---- Wayland -------------------------------------------------------------------------------

struct output {
    struct wl_output *wl;
    uint32_t gname;
    char name[64];
    int scale;
    struct wl_list link;
};

struct buffer {
    struct wl_buffer *wl;
    void *data;
    size_t size;
    bool busy;
};

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wl_list outputs;

static struct {
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer;
    struct wl_callback *frame;
    struct buffer buf[2];
    bool configured;
    int w, h, scale;          // logical size
    double ox, oy;            // surface origin, global logical
    double cx, cy;            // menu centre, surface-local
    double px, py;            // pen, surface-local
    struct menu *menu;
    int hover, last_hover, forced;
    double t_open, t_hover, t_close;
    int committed;            // slice index that ran, -1 none
    bool open, closing, pen_down;
} ui = {.hover = -1, .last_hover = -1, .forced = -1, .committed = -1};

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void out_scale(void *d, struct wl_output *o, int32_t s) { ((struct output *)d)->scale = s; }
static void out_name(void *d, struct wl_output *o, const char *n) { snprintf(((struct output *)d)->name, 64, "%s", n); }
static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp,
                         const char *mk, const char *md, int32_t tr) {}
static void out_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {}
static void out_desc(void *d, struct wl_output *o, const char *s) {}
static void out_done(void *d, struct wl_output *o) {}
static const struct wl_output_listener output_listener = {
    .geometry = out_geometry, .mode = out_mode, .done = out_done, .scale = out_scale,
    .name = out_name, .description = out_desc,
};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    if (!strcmp(iface, wl_compositor_interface.name))
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name))
        layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, ver < 4 ? ver : 4);
    else if (!strcmp(iface, wl_output_interface.name)) {
        struct output *o = calloc(1, sizeof *o);
        o->gname = name;
        o->scale = 1;
        o->wl = wl_registry_bind(r, name, &wl_output_interface, ver < 4 ? ver : 4);
        wl_output_add_listener(o->wl, &output_listener, o);
        wl_list_insert(&outputs, &o->link);
    }
}

static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {
    struct output *o, *t;
    wl_list_for_each_safe(o, t, &outputs, link) if (o->gname == name) {
        wl_list_remove(&o->link);
        wl_output_destroy(o->wl);
        free(o);
    }
}

static const struct wl_registry_listener registry_listener = {reg_global, reg_remove};

static void buf_release(void *d, struct wl_buffer *b) { ((struct buffer *)d)->busy = false; }
static const struct wl_buffer_listener buffer_listener = {buf_release};

static bool make_buffer(struct buffer *b, int w, int h) {
    int stride = w * 4;
    b->size = (size_t)stride * h;
    int fd = memfd_create("scribblez-menu", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, b->size) < 0) { if (fd >= 0) close(fd); return false; }
    b->data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (b->data == MAP_FAILED) { close(fd); b->data = NULL; return false; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, b->size);
    b->wl = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_buffer_add_listener(b->wl, &buffer_listener, b);
    b->busy = false;
    return true;
}

static void free_buffer(struct buffer *b) {
    if (b->wl) wl_buffer_destroy(b->wl);
    if (b->data) munmap(b->data, b->size);
    memset(b, 0, sizeof *b);
}

// ---- drawing -------------------------------------------------------------------------------

static double clamp(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }
static double ease_out(double t) { t = clamp(t, 0, 1); return 1 - pow(1 - t, 3); }
static double ease_back(double t) { t = clamp(t, 0, 1); double c = 1.5; return 1 + (c + 1) * pow(t - 1, 3) + c * pow(t - 1, 2); }

static void sector(cairo_t *cr, double cx, double cy, double r0, double r1, double a0, double a1, double gap) {
    double g1 = gap / 2 / r1, g0 = gap / 2 / r0;
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r1, a0 + g1, a1 - g1);
    cairo_arc_negative(cr, cx, cy, r0, a1 - g0, a0 + g0);
    cairo_close_path(cr);
}

// Fonts straight from their files with FreeType (no fontconfig / Pango in the daemon: they kept the
// whole font database in memory, ~11 MB of heap). The paths come from one short-lived fc-match.
static FT_Library ft;
static cairo_font_face_t *face_text, *face_icon;

static cairo_font_face_t *load_face(const char *pattern, const char *fallback) {
    char cmd[256], path[512] = "";
    snprintf(cmd, sizeof cmd, "fc-match -f '%%{file}' '%s' 2>/dev/null", pattern);
    FILE *p = popen(cmd, "r");
    if (p) { if (!fgets(path, sizeof path, p)) path[0] = 0; pclose(p); }
    FT_Face f;
    if ((!path[0] || FT_New_Face(ft, path, 0, &f)) && FT_New_Face(ft, fallback, 0, &f)) return NULL;
    return cairo_ft_font_face_create_for_ft_face(f, 0);
}

static void text(cairo_t *cr, const char *s, cairo_font_face_t *face, double size, double x, double y,
                 struct rgba c, double alpha) {
    if (!face) return;
    // text always at the surface's own transform (only the buffer scale): every other transform
    // (the open animation scales the menu) would make cairo build and keep a new glyph cache
    cairo_user_to_device(cr, &x, &y);
    cairo_save(cr);
    cairo_identity_matrix(cr);
    cairo_scale(cr, ui.scale, ui.scale);
    x /= ui.scale;
    y /= ui.scale;
    cairo_set_font_face(cr, face);
    cairo_set_font_size(cr, size);
    cairo_text_extents_t te;
    cairo_text_extents(cr, s, &te);
    set(cr, c, alpha);
    cairo_move_to(cr, round(x - te.x_advance / 2), round(y - te.y_bearing - te.height / 2));
    cairo_show_text(cr, s);
    cairo_restore(cr);
}

// label with the portfolio's scramble: letters settle left to right after a slice is entered
static void scrambled(const char *in, char *out, size_t n, double age) {
    static const char glyphs[] = "ABCDEFGHJKLMNPQRSTUVWXYZ#%&*+=?/<>";
    size_t i = 0;
    for (; in[i] && i + 1 < n; i++) {
        unsigned char c = in[i];
        bool settled = age > 0.03 + 0.022 * i;
        out[i] = (settled || c == ' ' || c >= 0x80) ? c : glyphs[(rand() >> 3) % (sizeof glyphs - 1)];
    }
    out[i] = 0;
}

static void refresh_states(void) {
    for (int i = 0; i < ui.menu->n; i++) {
        struct item *it = &ui.menu->items[i];
        if (!it->state[0]) { it->on = false; continue; }
        bool neg = it->state[0] == '!';
        it->on = (access(it->state + neg, F_OK) == 0) != neg;
    }
}

static double commit_distance(void) {
    double d = cfg.commit_dist > 0 ? cfg.commit_dist : cfg.inner + 0.45 * (cfg.radius - cfg.inner);
    return fmax(cfg.inner + 8, d);
}

// returns true while something still animates
static bool draw(double t) {
    struct buffer *b = !ui.buf[0].busy ? &ui.buf[0] : !ui.buf[1].busy ? &ui.buf[1] : NULL;
    if (!b) return true;
    int s = ui.scale;
    cairo_surface_t *cs = cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_ARGB32, ui.w * s, ui.h * s, ui.w * s * 4);
    cairo_t *cr = cairo_create(cs);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, s, s);

    bool anim = false;
    double R = cfg.radius, r0 = cfg.inner, z = cfg.radius / 150;
    double open = ease_back((t - ui.t_open) / 0.22);
    double fade = ease_out((t - ui.t_open) / 0.12);
    if (t - ui.t_open < 0.5) anim = true;
    if (ui.closing) {
        double k = clamp((t - ui.t_close) / 0.16, 0, 1);
        fade *= 1 - ease_out(k);
        open = open * (1 + 0.08 * ease_out(k));
        anim = k < 1;
    }
    double cx = ui.cx, cy = ui.cy;
    int n = ui.menu->n;
    double slice = 2 * M_PI / n;
    double dx = ui.px - cx, dy = ui.py - cy, dist = hypot(dx, dy);

    cairo_translate(cr, cx, cy);
    cairo_scale(cr, 0.72 + 0.28 * open, 0.72 + 0.28 * open);
    cairo_translate(cr, -cx, -cy);

    for (int i = 0; i < n; i++) {
        struct item *it = &ui.menu->items[i];
        double a0 = -M_PI / 2 + (i - 0.5) * slice, a1 = a0 + slice, am = a0 + slice / 2;
        // staggered pop like the portfolio's slice backgrounds
        double sp = ease_back((t - ui.t_open - 0.018 * i) / 0.2);
        double rr0 = r0 + (1 - sp) * 18 * z, rr1 = R - (1 - sp) * 24 * z;
        if (sp < 1) anim = true;
        bool hl = i == ui.hover, done = i == ui.committed;
        sector(cr, cx, cy, rr0, rr1, a0, a1, cfg.gap);
        set(cr, col.bg, fade);
        cairo_fill_preserve(cr);
        if (hl || done) {
            set(cr, col.sel, fade * (done ? 2.0 : 0.9));
            cairo_fill_preserve(cr);
        }
        cairo_set_line_width(cr, 1);
        set(cr, hl ? col.accent : col.border, fade * (hl ? 0.9 : 0.55));
        cairo_stroke(cr);
        // progress: fills from the inner edge to the pen, a full slice = commit
        if (hl && !ui.closing && dist > rr0) {
            double reach = rr0 + (rr1 - rr0) * clamp((dist - rr0) / (commit_distance() - rr0), 0, 1);
            cairo_save(cr);
            sector(cr, cx, cy, rr0, rr1, a0, a1, cfg.gap);
            cairo_clip(cr);
            cairo_pattern_t *g = cairo_pattern_create_radial(cx, cy, rr0, cx, cy, reach);
            cairo_pattern_add_color_stop_rgba(g, 0, col.accent.r, col.accent.g, col.accent.b, 0.05 * fade);
            cairo_pattern_add_color_stop_rgba(g, 1, col.accent.r, col.accent.g, col.accent.b, 0.32 * fade);
            cairo_set_source(cr, g);
            cairo_new_path(cr);
            cairo_arc(cr, cx, cy, reach, a0, a1);
            cairo_arc_negative(cr, cx, cy, rr0, a1, a0);
            cairo_close_path(cr);
            cairo_fill(cr);
            cairo_pattern_destroy(g);
            cairo_restore(cr);
        }
        // "on" marker: gold arc along the outer edge
        if (it->on) {
            double g = (cfg.gap / 2 + 10 * z) / rr1;
            cairo_new_path(cr);
            cairo_arc(cr, cx, cy, rr1 - 5 * z, a0 + g, a1 - g);
            cairo_set_line_width(cr, fmax(1.5, 2.5 * z));
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            set(cr, col.accent, fade);
            cairo_stroke(cr);
        }
        double rm = (rr0 + rr1) / 2;
        double ix = cx + cos(am) * rm, iy = cy + sin(am) * rm;
        struct rgba ic = hl || done ? col.accent : it->on ? col.fg : col.fg;
        text(cr, it->icon, face_icon, fmax(12, 22 * z), ix, iy - 8 * z, ic, fade * (hl ? 1 : 0.9));
        char lab[48];
        double age = t - ui.t_hover;
        if (hl && age < 0.4) { scrambled(it->label, lab, sizeof lab, age); anim = true; }
        else snprintf(lab, sizeof lab, "%s", it->label);
        text(cr, lab, face_text, fmax(8.5, 11.5 * z), ix, iy + 14 * z, hl ? col.fg : col.muted, fade);
    }

    // hub + thumb (follows the pen, held inside the hub)
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r0 - cfg.gap, 0, 2 * M_PI);
    set(cr, col.bg, fade);
    cairo_fill_preserve(cr);
    cairo_set_line_width(cr, 1);
    set(cr, col.border, fade * 0.55);
    cairo_stroke(cr);
    double tr = r0 - cfg.gap - 11 * z, k = dist > tr ? tr / dist : 1;
    double tx = cx + dx * k, ty = cy + dy * k;
    if (ui.closing) { tx = cx; ty = cy; }
    cairo_new_path(cr);
    cairo_arc(cr, tx, ty, fmax(3.5, 6 * z), 0, 2 * M_PI);
    set(cr, col.accent, fade * (ui.hover >= 0 ? 1 : 0.75));
    cairo_fill(cr);

    cairo_destroy(cr);
    cairo_surface_destroy(cs);
    wl_surface_attach(ui.surface, b->wl, 0, 0);
    wl_surface_damage_buffer(ui.surface, 0, 0, ui.w * s, ui.h * s);
    b->busy = true;
    return anim;
}

// ---- actions -------------------------------------------------------------------------------

static void spawn(const char *cmd) {
    pid_t p = fork();
    if (p == 0) {
        setsid();
        signal(SIGCHLD, SIG_DFL);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}

static void touch(const char *path) {
    char dir[512], cmd[600];
    snprintf(dir, sizeof dir, "%s", path);
    char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0; snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir); system(cmd); }
    int fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);
}

// Shortcuts wait until no modifier is held on any keyboard (max 3 s): the menu runs a slice while
// Super + Shift are still down, and apps (Wine ones especially) then saw Shift+E / Ctrl+Shift+Z.
static void wait_modifiers_released(void) {
    int fds[64], n = 0;
    for (int i = 0; i < 64 && n < 64; i++) {
        char path[64];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long bits[KEY_MAX / (8 * sizeof(long)) + 1] = {0};
        // only devices that have a Shift key
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) < 0 ||
            !(bits[KEY_LEFTSHIFT / (8 * sizeof(long))] >> (KEY_LEFTSHIFT % (8 * sizeof(long))) & 1)) {
            close(fd);
            continue;
        }
        fds[n++] = fd;
    }
    static const int mods[] = {KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTSHIFT, KEY_RIGHTSHIFT, KEY_LEFTALT,
                               KEY_RIGHTALT, KEY_LEFTMETA, KEY_RIGHTMETA};
    for (int t = 0; t < 300 && n; t++) {
        bool held = false;
        for (int k = 0; k < n; k++) {
            unsigned char keys[KEY_MAX / 8 + 1] = {0};
            if (ioctl(fds[k], EVIOCGKEY(sizeof keys), keys) < 0) continue;
            for (size_t i = 0; i < sizeof mods / sizeof *mods; i++)
                if (keys[mods[i] / 8] & (1 << (mods[i] % 8))) held = true;
        }
        if (!held) break;
        usleep(10000);
    }
    for (int k = 0; k < n; k++) close(fds[k]);
    usleep(30000); // let the releases reach the app first
}

static void spawn_shortcut(const char *cmd) {
    pid_t p = fork();
    if (p == 0) {
        setsid();
        signal(SIGCHLD, SIG_DFL);
        wait_modifiers_released();
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}

// "CTRL SHIFT Z": last word = key, the rest = modifiers, to the focused window. Lua config:
// hl.dsp.send_shortcut, legacy hyprlang: sendshortcut (detected like hypr-theme does)
static void send_keys(const char *spec) {
    char mods[256] = "", key[64] = "", tmp[512], cmd[1400];
    snprintf(tmp, sizeof tmp, "%s", spec);
    char *t = trim(tmp);
    char *last = strrchr(t, ' ');
    if (last) { *last = 0; snprintf(key, sizeof key, "%s", last + 1); snprintf(mods, sizeof mods, "%s", trim(t)); }
    else snprintf(key, sizeof key, "%s", t);
    if (!key[0]) return;
    snprintf(cmd, sizeof cmd,
             "if hyprctl eval 'return 1' 2>&1 | grep -q 'only supported'; then "
             "hyprctl dispatch sendshortcut '%s,%s,'; else "
             "hyprctl dispatch 'hl.dsp.send_shortcut({mods=\"%s\", key=\"%s\"})'; fi >/dev/null",
             mods, key, mods, key);
    spawn_shortcut(cmd);
}

static void run_item(struct item *it) {
    switch (it->type) {
    case ACT_EXEC:
        spawn(it->arg);
        break;
    case ACT_FLAG:
        if (access(it->arg, F_OK) == 0) unlink(it->arg);
        else touch(it->arg);
        break;
    case ACT_KEY:
        send_keys(it->arg);
        break;
    case ACT_SWITCH:
        if (access(it->arg, F_OK) == 0) { unlink(it->arg); send_keys(it->keys_off); }
        else { touch(it->arg); send_keys(it->keys_on); }
        break;
    }
}

// ---- menu lifecycle ------------------------------------------------------------------------

static void request_frame(void);

static void destroy_surface(void) {
    if (ui.frame) { wl_callback_destroy(ui.frame); ui.frame = NULL; }
    if (ui.layer) { zwlr_layer_surface_v1_destroy(ui.layer); ui.layer = NULL; }
    if (ui.surface) { wl_surface_destroy(ui.surface); ui.surface = NULL; }
    free_buffer(&ui.buf[0]);
    free_buffer(&ui.buf[1]);
    ui.open = ui.closing = ui.configured = false;
    malloc_trim(0);
}

static void update_hover(void) {
    if (ui.forced >= 0) { ui.hover = ui.forced < ui.menu->n ? ui.forced : -1; }
    else {
        double gx, gy;
        if (cursor_pos(&gx, &gy)) { ui.px = gx - ui.ox; ui.py = gy - ui.oy; }
        double dx = ui.px - ui.cx, dy = ui.py - ui.cy, dist = hypot(dx, dy);
        int n = ui.menu->n;
        if (dist < cfg.inner) ui.hover = -1;
        else {
            double a = atan2(dy, dx) + M_PI / 2 + M_PI / n;
            a = fmod(a + 4 * M_PI, 2 * M_PI);
            ui.hover = (int)(a / (2 * M_PI / n)) % n;
        }
        if (cfg.commit_cross && ui.hover >= 0 && dist > commit_distance() && ui.committed < 0) {
            ui.committed = ui.hover;
            run_item(&ui.menu->items[ui.hover]);
            ui.closing = true;
            ui.t_close = now_s();
        }
    }
    if (ui.hover != ui.last_hover) {
        ui.t_hover = now_s();
        ui.last_hover = ui.hover;
    }
}

static void frame_done(void *d, struct wl_callback *cb, uint32_t time) {
    wl_callback_destroy(cb);
    ui.frame = NULL;
    if (!ui.open) return;
    double t = now_s();
    if (!ui.closing) update_hover();
    if (ui.closing && t - ui.t_close > 0.17) { destroy_surface(); return; }
    // safety: a lost "up" must not leave the menu up
    if (!ui.closing && ui.pen_down && t - ui.t_open > 20) { ui.closing = true; ui.t_close = t; }
    request_frame();
    draw(t);
    wl_surface_commit(ui.surface);
}

static const struct wl_callback_listener frame_listener = {frame_done};

static void request_frame(void) {
    if (ui.frame || !ui.surface) return;
    ui.frame = wl_surface_frame(ui.surface);
    wl_callback_add_listener(ui.frame, &frame_listener, NULL);
}

static void layer_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
    zwlr_layer_surface_v1_ack_configure(l, serial);
    if (ui.configured) return;
    ui.configured = true;
    int s = ui.scale;
    if (!make_buffer(&ui.buf[0], ui.w * s, ui.h * s) || !make_buffer(&ui.buf[1], ui.w * s, ui.h * s)) {
        destroy_surface();
        return;
    }
    wl_surface_set_buffer_scale(ui.surface, s);
    ui.t_open = now_s();
    ui.t_hover = ui.t_open;
    request_frame();
    draw(ui.t_open);
    wl_surface_commit(ui.surface);
}

static void layer_closed(void *d, struct zwlr_layer_surface_v1 *l) { destroy_surface(); }
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void open_menu(int forced) {
    if (ui.open) destroy_surface();
    load_config();
    double gx, gy;
    struct mon m;
    if (!cursor_pos(&gx, &gy) || !monitor_at(gx, gy, &m)) return;
    char buf[8192], klass[128] = "";
    if (hypr("j/activewindow", buf, sizeof buf) > 0) json_str(buf, "class", klass, sizeof klass);
    ui.menu = pick_menu(klass);
    if (!ui.menu || ui.menu->n == 0) return;
    load_colors();
    refresh_states();

    struct output *o, *out = NULL;
    wl_list_for_each(o, &outputs, link) if (!strcmp(o->name, m.name)) out = o;
    ui.scale = out ? (out->scale > 0 ? out->scale : 1) : 1;

    int size = (int)ceil(2 * (cfg.radius + PAD));
    ui.w = ui.h = size;
    // keep the surface on the monitor; the menu centre stays at the pen (clipped at the edge)
    double lx = clamp(gx - m.x - size / 2.0, 0, fmax(0, m.w - size));
    double ly = clamp(gy - m.y - size / 2.0, 0, fmax(0, m.h - size));
    ui.ox = m.x + lx;
    ui.oy = m.y + ly;
    ui.cx = gx - ui.ox;
    ui.cy = gy - ui.oy;
    ui.px = ui.cx;
    ui.py = ui.cy;
    ui.hover = ui.last_hover = -1;
    ui.forced = forced;
    ui.committed = -1;
    ui.closing = false;
    ui.pen_down = true;

    ui.surface = wl_compositor_create_surface(compositor);
    struct wl_region *empty = wl_compositor_create_region(compositor);
    wl_surface_set_input_region(ui.surface, empty);
    wl_region_destroy(empty);
    ui.layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, ui.surface, out ? out->wl : NULL,
                                                     ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "scribblez-menu");
    zwlr_layer_surface_v1_add_listener(ui.layer, &layer_listener, NULL);
    zwlr_layer_surface_v1_set_size(ui.layer, size, size);
    zwlr_layer_surface_v1_set_anchor(ui.layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_margin(ui.layer, (int)ly, 0, 0, (int)lx);
    zwlr_layer_surface_v1_set_exclusive_zone(ui.layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(ui.layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(ui.surface);
    ui.open = true;
}

static void pen_up(void) {
    ui.pen_down = false;
    if (!ui.open || ui.closing) return;
    if (ui.forced < 0) update_hover();
    if (!ui.closing && ui.hover >= 0 && ui.committed < 0 && ui.forced < 0) {
        ui.committed = ui.hover;
        run_item(&ui.menu->items[ui.hover]);
    }
    ui.closing = true;
    ui.t_close = now_s();
    request_frame();
    if (ui.configured) { draw(ui.t_close); wl_surface_commit(ui.surface); }
}

// ---- Super + pen = window drag ------------------------------------------------------------
// Hyprland's Super + left drag doesn't start from a pen tip, so the filter holds such a stroke back
// and sends "drag-down" / "drag-up"; this presses a real left button for that long through
// ydotoold (its socket takes struct input_event datagrams), and Hyprland drags as with a mouse.

static void ydotool_button(int code, int down) {
    char path[108];
    const char *env = getenv("YDOTOOL_SOCKET"), *run = getenv("XDG_RUNTIME_DIR");
    if (env) snprintf(path, sizeof path, "%s", env);
    else snprintf(path, sizeof path, "%s/.ydotool_socket", run ? run : "/tmp");
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    struct input_event ev[2] = {{.type = EV_KEY, .code = code, .value = down}, {.type = EV_SYN, .code = SYN_REPORT}};
    for (int i = 0; i < 2; i++)
        if (sendto(fd, &ev[i], sizeof ev[i], 0, (struct sockaddr *)&a, sizeof a) < 0) {
            fprintf(stderr, "scribblez-menu: ydotoold not reachable at %s\n", path);
            break;
        }
    close(fd);
}

// ---- main ----------------------------------------------------------------------------------

static void sock_path(char *out, size_t n) {
    const char *run = getenv("XDG_RUNTIME_DIR");
    char tmp[64];
    if (!run) { snprintf(tmp, sizeof tmp, "/run/user/%d", getuid()); run = tmp; }
    snprintf(out, n, "%s/scribblez-menu.sock", run);
}

static int send_msg(const char *msg) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    sock_path(a.sun_path, sizeof a.sun_path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int r = sendto(fd, msg, strlen(msg), 0, (struct sockaddr *)&a, sizeof a);
    close(fd);
    if (r < 0) { fprintf(stderr, "scribblez-menu: daemon not running\n"); return 1; }
    return 0;
}

static volatile sig_atomic_t quit;
static void on_term(int sig) { quit = 1; }

int main(int argc, char **argv) {
    if (argc > 1) {
        if (!strcmp(argv[1], "down") || !strcmp(argv[1], "up") || !strcmp(argv[1], "drag-down") ||
            !strcmp(argv[1], "drag-up"))
            return send_msg(argv[1]);
        if (!strcmp(argv[1], "show")) {
            char msg[64];
            snprintf(msg, sizeof msg, "show %s", argc > 2 ? argv[2] : "-1");
            if (send_msg(msg)) return 1;
            sleep(argc > 3 ? atoi(argv[3]) : 3);
            return send_msg("up");
        }
        fprintf(stderr, "usage: scribblez-menu [show [SLICE] [SECONDS]|down|up|drag-down|drag-up|rclick-down|rclick-up]\n");
        return 2;
    }

    snprintf(home, sizeof home, "%s", getenv("HOME") ? getenv("HOME") : "/tmp");
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char cfgdir[400];
    if (xdg && *xdg) snprintf(cfgdir, sizeof cfgdir, "%s/scribblez", xdg);
    else snprintf(cfgdir, sizeof cfgdir, "%s/.config/scribblez", home);
    snprintf(user_cfg, sizeof user_cfg, "%s/menu.conf", cfgdir);
    snprintf(settings_path, sizeof settings_path, "%s/settings.json", cfgdir);
    const char *run = getenv("XDG_RUNTIME_DIR"), *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!run || !sig) { fprintf(stderr, "scribblez-menu: needs XDG_RUNTIME_DIR and HYPRLAND_INSTANCE_SIGNATURE\n"); return 1; }
    snprintf(hypr_sock, sizeof hypr_sock, "%s/hypr/%s/.socket.sock", run, sig);

    // one instance
    char lock[300];
    snprintf(lock, sizeof lock, "%s/scribblez-menu.lock", run);
    int lfd = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lfd < 0 || flock(lfd, LOCK_EX | LOCK_NB) < 0) { fprintf(stderr, "scribblez-menu: already running\n"); return 0; }

    struct sockaddr_un a = {.sun_family = AF_UNIX};
    sock_path(a.sun_path, sizeof a.sun_path);
    unlink(a.sun_path);
    int sfd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (sfd < 0 || bind(sfd, (struct sockaddr *)&a, sizeof a) < 0) { perror("scribblez-menu: bind"); return 1; }

    struct sigaction sa = {.sa_handler = SIG_IGN, .sa_flags = SA_NOCLDWAIT};
    sigaction(SIGCHLD, &sa, NULL);
    struct sigaction st = {.sa_handler = on_term};
    sigaction(SIGTERM, &st, NULL);
    sigaction(SIGINT, &st, NULL);

    display = wl_display_connect(NULL);
    if (!display) { fprintf(stderr, "scribblez-menu: no Wayland display\n"); return 1; }
    wl_list_init(&outputs);
    struct wl_registry *reg = wl_display_get_registry(display);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    if (!compositor || !shm || !layer_shell) { fprintf(stderr, "scribblez-menu: compositor lacks layer shell\n"); return 1; }

    load_config();
    load_colors();
    FT_Init_FreeType(&ft);
    face_text = load_face("SF Pro Text:weight=medium", "/usr/share/fonts/TTF/DejaVuSans.ttf");
    face_icon = load_face("Symbols Nerd Font,UbuntuMono Nerd Font Propo:charset=f074", "/usr/share/fonts/TTF/DejaVuSans.ttf");

    struct pollfd pfd[2] = {{wl_display_get_fd(display), POLLIN, 0}, {sfd, POLLIN, 0}};
    while (!quit) {
        while (wl_display_prepare_read(display) != 0) wl_display_dispatch_pending(display);
        wl_display_flush(display);
        if (poll(pfd, 2, -1) < 0) {
            wl_display_cancel_read(display);
            if (errno == EINTR) continue;
            break;
        }
        if (pfd[0].revents & POLLIN) {
            if (wl_display_read_events(display) < 0) break;
        } else
            wl_display_cancel_read(display);
        if (pfd[0].revents & (POLLERR | POLLHUP)) break;
        wl_display_dispatch_pending(display);
        if (pfd[1].revents & POLLIN) {
            char msg[64];
            ssize_t r;
            while ((r = recv(sfd, msg, sizeof msg - 1, 0)) > 0) {
                msg[r] = 0;
                if (!strcmp(msg, "down")) open_menu(-1);
                else if (!strncmp(msg, "show", 4)) open_menu(atoi(msg + 4));
                else if (!strcmp(msg, "up")) pen_up();
                else if (!strcmp(msg, "drag-down")) ydotool_button(BTN_LEFT, 1);
                else if (!strcmp(msg, "drag-up")) ydotool_button(BTN_LEFT, 0);
                else if (!strcmp(msg, "rclick-down")) ydotool_button(BTN_RIGHT, 1); // pen button 2
                else if (!strcmp(msg, "rclick-up")) ydotool_button(BTN_RIGHT, 0);
            }
        }
    }
    destroy_surface();
    unlink(a.sun_path);
    return 0;
}
