#define _POSIX_C_SOURCE 200809L
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <cairo/cairo.h>
#include <ctype.h>
#include <dirent.h>
#include <drm_fourcc.h>
#include <gtk/gtk.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

#define BAR_H     66
#define MAX_ITEMS 128
#define ICON_PX   192

enum item_action { ACT_SPAWN, ACT_EXIT };

struct wheel_item {
    char id[128];
    char label[128];
    char cmd[512];
    char icon_name[256];
    GdkPixbuf *pixbuf;
    bool icon_tried;
    enum item_action action;
    int glyph;
    double rgb[3];
};

struct icon_entry {
    char stem[128];
    char png_path[512];
    int png_score;
    char svg_path[512];
    int svg_score;
};

static struct icon_entry *g_icons = NULL;
static size_t g_icon_count = 0;
static size_t g_icon_cap = 0;
static bool g_icons_indexed = false;

struct cairo_wlr_buf {
    struct wlr_buffer base;
    cairo_surface_t *surface;
    void *data;
    size_t stride;
};

static void cbuf_destroy(struct wlr_buffer *wbuf) {
    struct cairo_wlr_buf *b = wl_container_of(wbuf, b, base);
    cairo_surface_destroy(b->surface);
    free(b);
}

static bool cbuf_begin_ptr(struct wlr_buffer *wbuf, uint32_t flags,
                           void **data, uint32_t *format, size_t *stride) {
    (void)flags;
    struct cairo_wlr_buf *b = wl_container_of(wbuf, b, base);
    *data = b->data;
    *format = DRM_FORMAT_ARGB8888;
    *stride = b->stride;
    return true;
}

static void cbuf_end_ptr(struct wlr_buffer *wbuf) { (void)wbuf; }

static const struct wlr_buffer_impl cbuf_impl = {
    .destroy = cbuf_destroy,
    .begin_data_ptr_access = cbuf_begin_ptr,
    .end_data_ptr_access = cbuf_end_ptr,
};

static struct wlr_buffer *make_cairo_buffer(int w, int h, cairo_t **out_cr) {
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_surface_flush(surf);
    struct cairo_wlr_buf *b = calloc(1, sizeof(*b));
    wlr_buffer_init(&b->base, &cbuf_impl, w, h);
    b->surface = surf;
    b->data = cairo_image_surface_get_data(surf);
    b->stride = (size_t)cairo_image_surface_get_stride(surf);
    *out_cr = cairo_create(surf);
    return &b->base;
}

static int score_icon_path(const char *path) {
    int s = 100;
    if (strstr(path, "/apps/")) s += 80;
    if (strstr(path, "256")) s += 60;
    else if (strstr(path, "128")) s += 50;
    else if (strstr(path, "96")) s += 40;
    else if (strstr(path, "64")) s += 30;
    else if (strstr(path, "48")) s += 20;
    if (strstr(path, "Papirus") || strstr(path, "breeze") || strstr(path, "Adwaita")) s += 15;
    if (strstr(path, "symbolic")) s -= 200;
    return s;
}

static void index_icons_walk(const char *dir_path, int depth) {
    if (depth > 7) return;
    DIR *dir = opendir(dir_path);
    if (!dir) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *fn = ent->d_name;
        if (fn[0] == '.') continue;
        char full[512];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, fn);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            index_icons_walk(full, depth + 1);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        const char *dot = strrchr(fn, '.');
        if (!dot) continue;
        bool is_png = (strcmp(dot, ".png") == 0 || strcmp(dot, ".xpm") == 0);
        bool is_svg = (strcmp(dot, ".svg") == 0 || strcmp(dot, ".svgz") == 0);
        if (!is_png && !is_svg) continue;
        size_t slen = (size_t)(dot - fn);
        if (slen == 0 || slen >= 128) continue;
        char stem[128];
        memcpy(stem, fn, slen);
        stem[slen] = '\0';
        int sc = score_icon_path(full);
        struct icon_entry *found = NULL;
        for (size_t i = 0; i < g_icon_count; i++) {
            if (strcmp(g_icons[i].stem, stem) == 0) {
                found = &g_icons[i];
                break;
            }
        }
        if (!found) {
            if (g_icon_count == g_icon_cap) {
                size_t ncap = g_icon_cap ? g_icon_cap * 2 : 1024;
                struct icon_entry *tmp = realloc(g_icons, ncap * sizeof(*g_icons));
                if (!tmp) continue;
                g_icons = tmp;
                g_icon_cap = ncap;
            }
            found = &g_icons[g_icon_count++];
            memset(found, 0, sizeof(*found));
            snprintf(found->stem, sizeof(found->stem), "%s", stem);
            found->png_score = -9999;
            found->svg_score = -9999;
        }
        if (is_png && sc > found->png_score) {
            snprintf(found->png_path, sizeof(found->png_path), "%s", full);
            found->png_score = sc;
        } else if (is_svg && sc > found->svg_score) {
            snprintf(found->svg_path, sizeof(found->svg_path), "%s", full);
            found->svg_score = sc;
        }
    }
    closedir(dir);
}

static void ensure_icon_index(void) {
    if (g_icons_indexed) return;
    g_icons_indexed = true;
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char p[512];
        snprintf(p, sizeof(p), "%s/.local/share/icons", home);
        index_icons_walk(p, 0);
        snprintf(p, sizeof(p), "%s/.icons", home);
        index_icons_walk(p, 0);
        snprintf(p, sizeof(p), "%s/.local/share/flatpak/exports/share/icons", home);
        index_icons_walk(p, 0);
    }
    index_icons_walk("/usr/share/icons", 0);
    index_icons_walk("/usr/local/share/icons", 0);
    index_icons_walk("/usr/share/pixmaps", 0);
    index_icons_walk("/var/lib/flatpak/exports/share/icons", 0);
    index_icons_walk("/var/lib/snapd/desktop/icons", 0);
    wlr_log(WLR_INFO, "Indexed %zu unique app icons", g_icon_count);
}

static GdkPixbuf *get_item_icon(struct wheel_item *it) {
    if (it->icon_tried) return it->pixbuf;
    it->icon_tried = true;
    if (it->icon_name[0] == '\0') return NULL;
    if (it->icon_name[0] == '/') {
        it->pixbuf = gdk_pixbuf_new_from_file_at_scale(
            it->icon_name, ICON_PX, ICON_PX, TRUE, NULL);
        return it->pixbuf;
    }
    ensure_icon_index();
    char key[256];
    snprintf(key, sizeof(key), "%s", it->icon_name);
    char *dot = strrchr(key, '.');
    if (dot && (!strcmp(dot, ".png") || !strcmp(dot, ".svg") || !strcmp(dot, ".xpm")))
        *dot = '\0';
    for (size_t i = 0; i < g_icon_count; i++) {
        if (strcmp(g_icons[i].stem, key) == 0) {
            if (g_icons[i].png_path[0]) {
                it->pixbuf = gdk_pixbuf_new_from_file_at_scale(
                    g_icons[i].png_path, ICON_PX, ICON_PX, TRUE, NULL);
                if (it->pixbuf) return it->pixbuf;
            }
            if (g_icons[i].svg_path[0]) {
                it->pixbuf = gdk_pixbuf_new_from_file_at_scale(
                    g_icons[i].svg_path, ICON_PX, ICON_PX, TRUE, NULL);
                if (it->pixbuf) return it->pixbuf;
            }
            return NULL;
        }
    }
    return NULL;
}

static void draw_pixbuf_in_disc(cairo_t *cr, GdkPixbuf *pb,
                                double cx, double cy, double rad, double alpha) {
    int pw = gdk_pixbuf_get_width(pb);
    int ph = gdk_pixbuf_get_height(pb);
    if (pw <= 0 || ph <= 0) return;
    double target = rad * 1.18;
    double scale = fmin(target / (double)pw, target / (double)ph);
    double dw = pw * scale, dh = ph * scale;
    cairo_save(cr);
    cairo_arc(cr, cx, cy, rad * 0.94, 0, 2.0 * M_PI);
    cairo_clip(cr);
    cairo_translate(cr, cx - dw / 2.0, cy - dh / 2.0);
    cairo_scale(cr, scale, scale);
    gdk_cairo_set_source_pixbuf(cr, pb, 0, 0);
    cairo_paint_with_alpha(cr, alpha);
    cairo_restore(cr);
}

static void draw_label(cairo_t *cr, const char *text, const char *font_desc,
                       double x, double y, double r, double g, double b,
                       double a, int align) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string(font_desc);
    pango_layout_set_font_description(layout, desc);
    pango_font_description_free(desc);
    pango_layout_set_text(layout, text, -1);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);
    double dx = (align == 0) ? x - tw / 2.0 : (align > 0 ? x - tw : x);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_move_to(cr, dx, y - th / 2.0);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
}

static void draw_padlock(cairo_t *cr, double cx, double cy, double s) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.96);
    cairo_set_line_width(cr, fmax(2.0, s * 0.11));
    cairo_arc(cr, cx, cy - s * 0.16, s * 0.28, M_PI, 2.0 * M_PI);
    cairo_stroke(cr);
    cairo_rectangle(cr, cx - s * 0.36, cy - s * 0.12, s * 0.72, s * 0.56);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
    cairo_arc(cr, cx, cy + s * 0.10, s * 0.08, 0, 2.0 * M_PI);
    cairo_fill(cr);
    cairo_move_to(cr, cx - s * 0.05, cy + s * 0.14);
    cairo_line_to(cr, cx + s * 0.05, cy + s * 0.14);
    cairo_line_to(cr, cx + s * 0.09, cy + s * 0.30);
    cairo_line_to(cr, cx - s * 0.09, cy + s * 0.30);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void draw_fallback_glyph(cairo_t *cr, int glyph, double cx, double cy,
                                double rad, double alpha) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, alpha);
    cairo_set_line_width(cr, rad * 0.085);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    if (glyph == 4) {
        cairo_arc(cr, cx, cy + rad * 0.05, rad * 0.40,
                  -55 * M_PI / 180.0, 235 * M_PI / 180.0);
        cairo_stroke(cr);
        cairo_move_to(cr, cx, cy - rad * 0.48);
        cairo_line_to(cr, cx, cy - rad * 0.04);
        cairo_stroke(cr);
    } else {
        cairo_arc(cr, cx, cy, rad * 0.50, 0, 2.0 * M_PI);
        cairo_stroke(cr);
        draw_label(cr, "?", "Sans Bold 36", cx, cy, 1, 1, 1, alpha, 0);
    }
    cairo_restore(cr);
}

static void draw_arrow_button(cairo_t *cr, double cx, double cy, double r,
                              int dir, bool hovered) {
    cairo_save(cr);
    cairo_arc(cr, cx, cy, r, 0, 2.0 * M_PI);
    cairo_set_source_rgba(cr, hovered ? 0.14 : 0.04, hovered ? 0.16 : 0.04,
                          hovered ? 0.20 : 0.04, 0.92);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, hovered ? 1.0 : 0.88);
    cairo_set_line_width(cr, hovered ? 3.4 : 2.6);
    cairo_stroke(cr);
    double s = r * 0.48 * dir;
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.98);
    cairo_move_to(cr, cx - s, cy - r * 0.16);
    cairo_line_to(cr, cx + s * 0.1, cy - r * 0.16);
    cairo_line_to(cr, cx + s * 0.1, cy - r * 0.42);
    cairo_line_to(cr, cx + s, cy);
    cairo_line_to(cr, cx + s * 0.1, cy + r * 0.42);
    cairo_line_to(cr, cx + s * 0.1, cy + r * 0.16);
    cairo_line_to(cr, cx - s, cy + r * 0.16);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_restore(cr);
}

struct server {
    struct wl_display *display;
    struct wlr_backend *backend;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct wlr_scene *scene;
    struct wlr_scene_output_layout *scene_layout;
    struct wlr_output_layout *output_layout;
    struct wlr_seat *seat;
    struct wlr_cursor *cursor;
    struct wlr_xcursor_manager *cursor_mgr;
    struct wlr_xdg_shell *xdg_shell;
    struct wlr_scene_tree *bg_tree;
    struct wlr_scene_tree *win_tree;
    struct wlr_scene_tree *ui_tree;
    struct wlr_scene_buffer *home_buf;
    struct wlr_scene_buffer *bar_buf;
    struct wheel_item items[MAX_ITEMS];
    int item_count;
    int active_idx;
    double scroll_pos;
    int hover_arrow;
    bool showing_home;
    int width;
    int height;
    struct wl_event_source *anim_timer;
    struct wl_event_source *clock_timer;
    struct wl_list outputs;
    struct wl_list toplevels;
    struct wl_list keyboards;
    struct wl_list touches;
    struct wl_listener new_output;
    struct wl_listener new_toplevel;
    struct wl_listener new_input;
    struct wl_listener cursor_motion;
    struct wl_listener cursor_motion_abs;
    struct wl_listener cursor_button;
    struct wl_listener cursor_axis;
    struct wl_listener cursor_frame;
};

struct output {
    struct wl_list link;
    struct server *server;
    struct wlr_output *wlr_output;
    struct wl_listener frame;
    struct wl_listener destroy;
};

struct toplevel {
    struct wl_list link;
    struct server *server;
    struct wlr_xdg_toplevel *xdg_toplevel;
    struct wlr_scene_tree *scene_tree;
    struct wl_listener map;
    struct wl_listener unmap;
    struct wl_listener commit;
    struct wl_listener destroy;
};

struct touch_dev {
    struct wl_list link;
    struct server *server;
    struct wlr_touch *wlr_touch;
    int32_t active_id;
    double down_x;
    double down_y;
    double last_x;
    double last_y;
    bool swiped;
    struct wl_listener down;
    struct wl_listener motion;
    struct wl_listener up;
    struct wl_listener cancel;
    struct wl_listener destroy;
};

struct keyboard {
    struct wl_list link;
    struct server *server;
    struct wlr_keyboard *wlr_keyboard;
    struct wl_listener modifiers;
    struct wl_listener key;
    struct wl_listener destroy;
};

static void trim_ws(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

static void clean_exec(const char *raw, char *out, size_t out_sz) {
    size_t j = 0;
    for (size_t i = 0; raw[i] && j + 1 < out_sz; i++) {
        if (raw[i] == '%' && raw[i + 1]) {
            if (raw[i + 1] == '%') out[j++] = '%';
            i++;
            continue;
        }
        out[j++] = raw[i];
    }
    out[j] = '\0';
    trim_ws(out);
}

static int cmp_item(const void *a, const void *b) {
    const char *pa = ((const struct wheel_item *)a)->label;
    const char *pb = ((const struct wheel_item *)b)->label;
    while (*pa && *pb) {
        int ca = tolower((unsigned char)*pa++);
        int cb = tolower((unsigned char)*pb++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*pa) - tolower((unsigned char)*pb);
}

static void scan_desktop_dir(struct server *s, const char *dir_path) {
    DIR *dir = opendir(dir_path);
    if (!dir) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && s->item_count < MAX_ITEMS - 1) {
        const char *fn = ent->d_name;
        size_t len = strlen(fn);
        if (len < 9 || strcmp(fn + len - 8, ".desktop") != 0) continue;
        bool dup = false;
        for (int i = 0; i < s->item_count; i++)
            if (!strcmp(s->items[i].id, fn)) { dup = true; break; }
        if (dup) continue;
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dir_path, fn);
        FILE *fp = fopen(full, "r");
        if (!fp) continue;
        bool in_entry = false, hidden = false, is_app = false, term = false;
        char name[128] = {0}, exec_raw[512] = {0}, icon_raw[256] = {0}, line[1024];
        while (fgets(line, sizeof(line), fp)) {
            trim_ws(line);
            if (line[0] == '[') {
                if (in_entry) break;
                in_entry = !strcmp(line, "[Desktop Entry]");
                continue;
            }
            if (!in_entry) continue;
            if (!strncmp(line, "Type=", 5)) is_app = !strcmp(line + 5, "Application");
            else if (!strncmp(line, "NoDisplay=", 10) && !strcmp(line + 10, "true")) hidden = true;
            else if (!strncmp(line, "Hidden=", 7) && !strcmp(line + 7, "true")) hidden = true;
            else if (!strncmp(line, "Terminal=", 9) && !strcmp(line + 9, "true")) term = true;
            else if (!strncmp(line, "Name=", 5) && !name[0]) snprintf(name, sizeof(name), "%s", line + 5);
            else if (!strncmp(line, "Exec=", 5) && !exec_raw[0]) snprintf(exec_raw, sizeof(exec_raw), "%s", line + 5);
            else if (!strncmp(line, "Icon=", 5) && !icon_raw[0]) snprintf(icon_raw, sizeof(icon_raw), "%s", line + 5);
        }
        fclose(fp);
        if (!is_app || hidden || !name[0] || !exec_raw[0]) continue;
        char cleaned[480];
        clean_exec(exec_raw, cleaned, sizeof(cleaned));
        if (!cleaned[0]) continue;
        struct wheel_item *it = &s->items[s->item_count++];
        memset(it, 0, sizeof(*it));
        snprintf(it->id, sizeof(it->id), "%s", fn);
        snprintf(it->label, sizeof(it->label), "%s", name);
        snprintf(it->icon_name, sizeof(it->icon_name), "%s", icon_raw);
        if (term) snprintf(it->cmd, sizeof(it->cmd), "foot -e %s", cleaned);
        else snprintf(it->cmd, sizeof(it->cmd), "%s", cleaned);
        it->action = ACT_SPAWN;
    }
    closedir(dir);
}

static void init_items(struct server *s) {
    static const double palette[4][3] = {
        {0.03, 0.72, 0.80},
        {0.49, 0.24, 0.42},
        {0.66, 0.67, 0.08},
        {0.02, 0.02, 0.02},
    };
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char local_apps[512];
        snprintf(local_apps, sizeof(local_apps), "%s/.local/share/applications", home);
        scan_desktop_dir(s, local_apps);
    }
    scan_desktop_dir(s, "/usr/local/share/applications");
    scan_desktop_dir(s, "/usr/share/applications");
    if (s->item_count > 1)
        qsort(s->items, (size_t)s->item_count, sizeof(s->items[0]), cmp_item);
    for (int i = 0; i < s->item_count; i++) {
        memcpy(s->items[i].rgb, palette[i % 4], sizeof(palette[0]));
        s->items[i].glyph = i % 4;
    }
    struct wheel_item *ex = &s->items[s->item_count++];
    memset(ex, 0, sizeof(*ex));
    snprintf(ex->id, sizeof(ex->id), "__exit__");
    snprintf(ex->label, sizeof(ex->label), "Exit");
    ex->action = ACT_EXIT;
    ex->glyph = 4;
    ex->rgb[0] = 0.26; ex->rgb[1] = 0.28; ex->rgb[2] = 0.34;
    s->active_idx = (s->item_count > 2) ? 1 : 0;
    s->scroll_pos = (double)s->active_idx;
}

static void disc_geometry(const struct server *s, int idx,
                          double *ox, double *oy, double *orad, double *oalpha) {
    double w = s->width > 0 ? s->width : 1024;
    double h = s->height > 0 ? s->height : 768;
    double body_h = h - BAR_H;
    double off = idx - s->scroll_pos;
    double aoff = fabs(off);
    double base_r = fmin(w * 0.185, body_h * 0.28);
    double scale = fmax(0.46, 1.0 - 0.25 * aoff);
    *ox = w * 0.50 + ((off < 0) ? -1.0 : 1.0) * pow(aoff, 0.82) * base_r * 1.12;
    *oy = BAR_H + body_h * 0.42 + fmin(2.0, aoff) * (base_r * 0.08);
    *orad = base_r * scale;
    *oalpha = (aoff > 2.4) ? 0.0 : fmax(0.55, 1.0 - 0.12 * aoff);
}

static void arrow_geometry(const struct server *s, double *lx, double *rx,
                           double *ay, double *ar) {
    double w = s->width > 0 ? s->width : 1024;
    double h = s->height > 0 ? s->height : 768;
    double r = fmax(28.0, fmin(42.0, (h - BAR_H) * 0.062));
    *lx = w * 0.50 - r * 2.35;
    *rx = w * 0.50 + r * 2.35;
    *ay = h - r * 1.65;
    *ar = r;
}

static void render_bar(struct server *s) {
    int w = s->width > 0 ? s->width : 1024;
    cairo_t *cr = NULL;
    struct wlr_buffer *buf = make_cairo_buffer(w, BAR_H, &cr);
    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_source_rgb(cr, 0.94, 0.94, 0.94);
    cairo_rectangle(cr, 0, BAR_H - 2, w, 2);
    cairo_fill(cr);
    draw_padlock(cr, 48, BAR_H / 2.0 - 1, 28);
    time_t now = time(NULL);
    char tstr[32];
    strftime(tstr, sizeof(tstr), "%H:%M", localtime(&now));
    draw_label(cr, tstr, "Sans Bold 14", w - 26, BAR_H / 2.0 - 1, 0.98, 0.98, 0.98, 1.0, 1);
    cairo_destroy(cr);
    wlr_scene_buffer_set_buffer(s->bar_buf, buf);
    wlr_buffer_drop(buf);
}

static void render_home(struct server *s) {
    int w = s->width > 0 ? s->width : 1024;
    int h = s->height > 0 ? s->height : 768;
    cairo_t *cr = NULL;
    struct wlr_buffer *buf = make_cairo_buffer(w, h, &cr);
    cairo_pattern_t *vig = cairo_pattern_create_radial(
        w * 0.52, BAR_H + (h - BAR_H) * 0.45, w * 0.04,
        w * 0.50, BAR_H + (h - BAR_H) * 0.48, fmax(w, h) * 0.62);
    cairo_pattern_add_color_stop_rgb(vig, 0.0, 0.34, 0.34, 0.34);
    cairo_pattern_add_color_stop_rgb(vig, 0.65, 0.24, 0.24, 0.24);
    cairo_pattern_add_color_stop_rgb(vig, 1.0, 0.09, 0.09, 0.09);
    cairo_set_source(cr, vig);
    cairo_paint(cr);
    cairo_pattern_destroy(vig);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.035);
    cairo_set_line_width(cr, 8.0);
    for (int i = 0; i < 8; i++) {
        cairo_arc(cr, i * (w / 6.5), BAR_H + 14, 52 + (i % 3) * 14, 0, 2.0 * M_PI);
        cairo_stroke(cr);
        cairo_arc(cr, i * (w / 6.2) + 20, h - 12, 56 + ((i + 1) % 3) * 16, 0, 2.0 * M_PI);
        cairo_stroke(cr);
    }
    int start = s->active_idx - 3, end = s->active_idx + 3;
    if (start < 0) start = 0;
    if (end >= s->item_count) end = s->item_count - 1;
    int nvis = end - start + 1, order[16];
    for (int i = 0; i < nvis; i++) order[i] = start + i;
    for (int i = 0; i < nvis - 1; i++)
        for (int j = i + 1; j < nvis; j++)
            if (fabs(order[j] - s->scroll_pos) > fabs(order[i] - s->scroll_pos)) {
                int tmp = order[i]; order[i] = order[j]; order[j] = tmp;
            }
    for (int k = 0; k < nvis; k++) {
        int idx = order[k];
        double cx, cy, rad, alpha;
        disc_geometry(s, idx, &cx, &cy, &rad, &alpha);
        if (alpha <= 0.01) continue;
        struct wheel_item *it = &s->items[idx];
        cairo_arc(cr, cx, cy, rad, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, it->rgb[0], it->rgb[1], it->rgb[2], alpha);
        cairo_fill(cr);
        GdkPixbuf *pb = get_item_icon(it);
        if (pb) draw_pixbuf_in_disc(cr, pb, cx, cy, rad, alpha);
        else draw_fallback_glyph(cr, it->glyph, cx, cy, rad, alpha * 0.94);
    }
    double lx, rx, ay, ar;
    arrow_geometry(s, &lx, &rx, &ay, &ar);
    if (s->item_count > 0) {
        char cap[160];
        snprintf(cap, sizeof(cap), "%s  (%d/%d)",
                 s->items[s->active_idx].label, s->active_idx + 1, s->item_count);
        draw_label(cr, cap, "Sans Bold 15", w * 0.50, ay - ar - 24.0, 0.96, 0.96, 0.96, 0.94, 0);
    }
    draw_arrow_button(cr, lx, ay, ar, -1, s->hover_arrow == -1);
    draw_arrow_button(cr, rx, ay, ar, 1, s->hover_arrow == 1);
    cairo_destroy(cr);
    wlr_scene_buffer_set_buffer(s->home_buf, buf);
    wlr_buffer_drop(buf);
}

static void spawn_cmd(const char *cmd) {
    if (!cmd || !cmd[0]) return;
    if (fork() == 0) {
        setsid();
        execl("/bin/sh", "/bin/sh", "-c", cmd, (void *)NULL);
        _exit(127);
    }
}

static void step_carousel(struct server *s, int delta) {
    int next = s->active_idx + delta;
    if (next < 0) next = 0;
    if (next >= s->item_count) next = s->item_count - 1;
    if (next != s->active_idx) {
        s->active_idx = next;
        wl_event_source_timer_update(s->anim_timer, 16);
    }
}

static void launch_active(struct server *s) {
    const struct wheel_item *it = &s->items[s->active_idx];
    if (it->action == ACT_EXIT) wl_display_terminate(s->display);
    else spawn_cmd(it->cmd);
}

static void fit_toplevel(struct toplevel *tl) {
    struct server *s = tl->server;
    int ch = s->height - BAR_H;
    if (s->width > 0 && ch > 0) {
        wlr_scene_node_set_position(&tl->scene_tree->node, 0, BAR_H);
        wlr_xdg_toplevel_set_size(tl->xdg_toplevel, s->width, ch);
    }
}

static void show_home(struct server *s) {
    s->showing_home = true;
    wlr_scene_node_set_enabled(&s->win_tree->node, false);
    wlr_seat_keyboard_clear_focus(s->seat);
    render_home(s);
}

static void focus_toplevel(struct toplevel *tl) {
    if (!tl) return;
    struct server *s = tl->server;
    s->showing_home = false;
    wlr_scene_node_set_enabled(&s->win_tree->node, true);
    wlr_scene_node_raise_to_top(&tl->scene_tree->node);
    wlr_xdg_toplevel_set_activated(tl->xdg_toplevel, true);
    wl_list_remove(&tl->link);
    wl_list_insert(&s->toplevels, &tl->link);
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
    if (kb)
        wlr_seat_keyboard_notify_enter(
            s->seat, tl->xdg_toplevel->base->surface,
            kb->keycodes, kb->num_keycodes, &kb->modifiers);
}

static void cycle_toplevel(struct server *s) {
    if (wl_list_empty(&s->toplevels)) return;
    struct toplevel *t = (s->showing_home || wl_list_length(&s->toplevels) == 1)
        ? wl_container_of(s->toplevels.next, t, link)
        : wl_container_of(s->toplevels.prev, t, link);
    focus_toplevel(t);
}

static int hit_arrow(const struct server *s, double px, double py) {
    if (!s->showing_home) return 0;
    double lx, rx, ay, ar;
    arrow_geometry(s, &lx, &rx, &ay, &ar);
    if (hypot(px - lx, py - ay) <= ar + 4) return -1;
    if (hypot(px - rx, py - ay) <= ar + 4) return 1;
    return 0;
}

static int hit_disc(const struct server *s, double px, double py) {
    if (!s->showing_home) return -1;
    int start = s->active_idx - 3, end = s->active_idx + 3;
    if (start < 0) start = 0;
    if (end >= s->item_count) end = s->item_count - 1;
    int best = -1;
    double best_d = 1e9;
    for (int i = start; i <= end; i++) {
        double cx, cy, rad, alpha;
        disc_geometry(s, i, &cx, &cy, &rad, &alpha);
        if (alpha > 0.01 && hypot(px - cx, py - cy) <= rad &&
            fabs(i - s->scroll_pos) < best_d) {
            best_d = fabs(i - s->scroll_pos);
            best = i;
        }
    }
    return best;
}

static bool handle_press(struct server *s, double px, double py) {
    if (py <= BAR_H && px <= 96) { show_home(s); return true; }
    if (!s->showing_home) return false;
    int arr = hit_arrow(s, px, py);
    if (arr) { step_carousel(s, arr); return true; }
    int d = hit_disc(s, px, py);
    if (d >= 0) {
        if (d == s->active_idx) launch_active(s);
        else { s->active_idx = d; wl_event_source_timer_update(s->anim_timer, 16); }
        return true;
    }
    return false;
}

static void process_motion(struct server *s, uint32_t t) {
    wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
    int ha = hit_arrow(s, s->cursor->x, s->cursor->y);
    if (ha != s->hover_arrow) {
        s->hover_arrow = ha;
        if (s->showing_home) render_home(s);
    }
    if (!s->showing_home && s->cursor->y > BAR_H) {
        double sx = 0, sy = 0;
        struct wlr_scene_node *n =
            wlr_scene_node_at(&s->win_tree->node, s->cursor->x, s->cursor->y, &sx, &sy);
        if (n && n->type == WLR_SCENE_NODE_BUFFER) {
            struct wlr_scene_surface *ss =
                wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(n));
            if (ss) {
                wlr_seat_pointer_notify_enter(s->seat, ss->surface, sx, sy);
                wlr_seat_pointer_notify_motion(s->seat, t, sx, sy);
                return;
            }
        }
    }
    wlr_seat_pointer_clear_focus(s->seat);
}

static void on_cursor_motion(struct wl_listener *l, void *d) {
    struct server *s = wl_container_of(l, s, cursor_motion);
    struct wlr_pointer_motion_event *ev = d;
    wlr_cursor_move(s->cursor, &ev->pointer->base, ev->delta_x, ev->delta_y);
    process_motion(s, ev->time_msec);
}

static void on_cursor_motion_abs(struct wl_listener *l, void *d) {
    struct server *s = wl_container_of(l, s, cursor_motion_abs);
    struct wlr_pointer_motion_absolute_event *ev = d;
    wlr_cursor_warp_absolute(s->cursor, &ev->pointer->base, ev->x, ev->y);
    process_motion(s, ev->time_msec);
}

static void on_cursor_button(struct wl_listener *l, void *d) {
    struct server *s = wl_container_of(l, s, cursor_button);
    struct wlr_pointer_button_event *ev = d;
    if (ev->state == WL_POINTER_BUTTON_STATE_PRESSED &&
        handle_press(s, s->cursor->x, s->cursor->y))
        return;
    wlr_seat_pointer_notify_button(s->seat, ev->time_msec, ev->button, ev->state);
}

static void on_cursor_axis(struct wl_listener *l, void *d) {
    struct server *s = wl_container_of(l, s, cursor_axis);
    struct wlr_pointer_axis_event *ev = d;
    if (s->showing_home && ev->delta != 0.0) {
        step_carousel(s, ev->delta > 0 ? 1 : -1);
        return;
    }
    wlr_seat_pointer_notify_axis(s->seat, ev->time_msec, ev->orientation,
                                 ev->delta, ev->delta_discrete, ev->source,
                                 ev->relative_direction);
}

static void on_cursor_frame(struct wl_listener *l, void *d) {
    (void)d;
    struct server *s = wl_container_of(l, s, cursor_frame);
    wlr_seat_pointer_notify_frame(s->seat);
}

static void on_kb_modifiers(struct wl_listener *l, void *d) {
    (void)d;
    struct keyboard *kb = wl_container_of(l, kb, modifiers);
    wlr_seat_set_keyboard(kb->server->seat, kb->wlr_keyboard);
    wlr_seat_keyboard_notify_modifiers(kb->server->seat, &kb->wlr_keyboard->modifiers);
}

static void on_kb_key(struct wl_listener *l, void *d) {
    struct keyboard *kb = wl_container_of(l, kb, key);
    struct server *s = kb->server;
    struct wlr_keyboard_key_event *ev = d;
    const xkb_keysym_t *syms;
    int nsyms = xkb_state_key_get_syms(
        kb->wlr_keyboard->xkb_state, ev->keycode + 8, &syms);
    uint32_t mods = wlr_keyboard_get_modifiers(kb->wlr_keyboard);
    if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (mods & WLR_MODIFIER_ALT) {
            for (int i = 0; i < nsyms; i++) {
                if (syms[i] == XKB_KEY_Escape) { wl_display_terminate(s->display); return; }
                if (syms[i] == XKB_KEY_Tab) { cycle_toplevel(s); return; }
                if (syms[i] == XKB_KEY_h || syms[i] == XKB_KEY_H) { show_home(s); return; }
            }
        } else if (s->showing_home) {
            for (int i = 0; i < nsyms; i++) {
                if (syms[i] == XKB_KEY_Left) { step_carousel(s, -1); return; }
                if (syms[i] == XKB_KEY_Right) { step_carousel(s, 1); return; }
                if (syms[i] == XKB_KEY_Page_Up) { step_carousel(s, -5); return; }
                if (syms[i] == XKB_KEY_Page_Down) { step_carousel(s, 5); return; }
                if (syms[i] == XKB_KEY_Home) { step_carousel(s, -s->item_count); return; }
                if (syms[i] == XKB_KEY_End) { step_carousel(s, s->item_count); return; }
                if (syms[i] == XKB_KEY_Return) { launch_active(s); return; }
            }
        }
    }
    wlr_seat_set_keyboard(s->seat, kb->wlr_keyboard);
    wlr_seat_keyboard_notify_key(s->seat, ev->time_msec, ev->keycode, ev->state);
}

static void on_kb_destroy(struct wl_listener *l, void *d) {
    (void)d;
    struct keyboard *kb = wl_container_of(l, kb, destroy);
    wl_list_remove(&kb->modifiers.link);
    wl_list_remove(&kb->key.link);
    wl_list_remove(&kb->destroy.link);
    wl_list_remove(&kb->link);
    free(kb);
}

static void touch_to_px(const struct server *s, double nx, double ny,
                        double *px, double *py) {
    double w = s->width > 0 ? s->width : 1024;
    double h = s->height > 0 ? s->height : 768;
    *px = nx * w;
    *py = ny * h;
}

static struct wlr_surface *win_surface_at(struct server *s, double px, double py,
                                          double *sx, double *sy) {
    if (s->showing_home || py <= BAR_H) return NULL;
    struct wlr_scene_node *n =
        wlr_scene_node_at(&s->win_tree->node, px, py, sx, sy);
    if (n && n->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_surface *ss =
            wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(n));
        if (ss) return ss->surface;
    }
    return NULL;
}

static void on_touch_down(struct wl_listener *l, void *d) {
    struct touch_dev *td = wl_container_of(l, td, down);
    struct server *s = td->server;
    struct wlr_touch_down_event *ev = d;
    double px = 0, py = 0;
    touch_to_px(s, ev->x, ev->y, &px, &py);

    if (td->active_id == -1) {
        td->active_id = ev->touch_id;
        td->down_x = td->last_x = px;
        td->down_y = td->last_y = py;
        td->swiped = false;
    }

    if (py <= BAR_H && px <= 96) {
        show_home(s);
        return;
    }
    if (!s->showing_home) {
        double sx = 0, sy = 0;
        struct wlr_surface *surf = win_surface_at(s, px, py, &sx, &sy);
        if (surf) {
            wlr_seat_touch_notify_down(s->seat, surf, ev->time_msec,
                                       ev->touch_id, sx, sy);
        }
    }
}

static void on_touch_motion(struct wl_listener *l, void *d) {
    struct touch_dev *td = wl_container_of(l, td, motion);
    struct server *s = td->server;
    struct wlr_touch_motion_event *ev = d;
    double px = 0, py = 0;
    touch_to_px(s, ev->x, ev->y, &px, &py);

    if (ev->touch_id == td->active_id) {
        td->last_x = px;
        td->last_y = py;
        if (s->showing_home && fabs(px - td->down_x) > 48.0) {
            td->swiped = true;
        }
    }

    if (!s->showing_home) {
        double sx = 0, sy = 0;
        struct wlr_surface *surf = win_surface_at(s, px, py, &sx, &sy);
        if (surf) {
            wlr_seat_touch_notify_motion(s->seat, ev->time_msec,
                                         ev->touch_id, sx, sy);
        }
    }
}

static void on_touch_up(struct wl_listener *l, void *d) {
    struct touch_dev *td = wl_container_of(l, td, up);
    struct server *s = td->server;
    struct wlr_touch_up_event *ev = d;

    if (ev->touch_id == td->active_id) {
        if (s->showing_home) {
            double dx = td->last_x - td->down_x;
            if (td->swiped && fabs(dx) > 48.0) {
                step_carousel(s, dx < 0 ? 1 : -1);
            } else if (!(td->down_y <= BAR_H && td->down_x <= 96)) {
                handle_press(s, td->last_x, td->last_y);
            }
        }
        td->active_id = -1;
        td->swiped = false;
    }

    if (!s->showing_home) {
        wlr_seat_touch_notify_up(s->seat, ev->time_msec, ev->touch_id);
    }
}

static void on_touch_cancel(struct wl_listener *l, void *d) {
    struct touch_dev *td = wl_container_of(l, td, cancel);
    struct wlr_touch_cancel_event *ev = d;
    td->active_id = -1;
    td->swiped = false;
    if (!td->server->showing_home) {
        struct wlr_touch_point *pt =
            wlr_seat_touch_get_point(td->server->seat, ev->touch_id);
        if (pt && pt->client) {
            wlr_seat_touch_notify_cancel(td->server->seat, pt->client);
        }
    }
}

static void on_touch_destroy(struct wl_listener *l, void *d) {
    (void)d;
    struct touch_dev *td = wl_container_of(l, td, destroy);
    wl_list_remove(&td->down.link);
    wl_list_remove(&td->motion.link);
    wl_list_remove(&td->up.link);
    wl_list_remove(&td->cancel.link);
    wl_list_remove(&td->destroy.link);
    wl_list_remove(&td->link);
    free(td);
}

static void on_new_input(struct wl_listener *l, void *d) {
    struct server *s = wl_container_of(l, s, new_input);
    struct wlr_input_device *dev = d;
    if (dev->type == WLR_INPUT_DEVICE_POINTER) {
        wlr_cursor_attach_input_device(s->cursor, dev);
    } else if (dev->type == WLR_INPUT_DEVICE_TOUCH) {
        struct wlr_touch *wt = wlr_touch_from_input_device(dev);
        struct touch_dev *td = calloc(1, sizeof(*td));
        td->server = s;
        td->wlr_touch = wt;
        td->active_id = -1;
        td->down.notify = on_touch_down;
        wl_signal_add(&wt->events.down, &td->down);
        td->motion.notify = on_touch_motion;
        wl_signal_add(&wt->events.motion, &td->motion);
        td->up.notify = on_touch_up;
        wl_signal_add(&wt->events.up, &td->up);
        td->cancel.notify = on_touch_cancel;
        wl_signal_add(&wt->events.cancel, &td->cancel);
        td->destroy.notify = on_touch_destroy;
        wl_signal_add(&dev->events.destroy, &td->destroy);
        wl_list_insert(&s->touches, &td->link);
    } else if (dev->type == WLR_INPUT_DEVICE_KEYBOARD) {
        struct wlr_keyboard *wkb = wlr_keyboard_from_input_device(dev);
        struct keyboard *kb = calloc(1, sizeof(*kb));
        kb->server = s;
        kb->wlr_keyboard = wkb;
        struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        struct xkb_keymap *map = xkb_keymap_new_from_names(
            ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
        wlr_keyboard_set_keymap(wkb, map);
        xkb_keymap_unref(map);
        xkb_context_unref(ctx);
        wlr_keyboard_set_repeat_info(wkb, 25, 400);
        kb->modifiers.notify = on_kb_modifiers;
        wl_signal_add(&wkb->events.modifiers, &kb->modifiers);
        kb->key.notify = on_kb_key;
        wl_signal_add(&wkb->events.key, &kb->key);
        kb->destroy.notify = on_kb_destroy;
        wl_signal_add(&dev->events.destroy, &kb->destroy);
        wlr_seat_set_keyboard(s->seat, wkb);
        wl_list_insert(&s->keyboards, &kb->link);
    }
    uint32_t caps = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_TOUCH;
    if (!wl_list_empty(&s->keyboards)) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    wlr_seat_set_capabilities(s->seat, caps);
}

static void on_tl_map(struct wl_listener *l, void *d) {
    (void)d;
    struct toplevel *tl = wl_container_of(l, tl, map);
    wl_list_insert(&tl->server->toplevels, &tl->link);
    fit_toplevel(tl);
    focus_toplevel(tl);
}

static void on_tl_unmap(struct wl_listener *l, void *d) {
    (void)d;
    struct toplevel *tl = wl_container_of(l, tl, unmap);
    struct server *s = tl->server;
    wl_list_remove(&tl->link);
    if (wl_list_empty(&s->toplevels)) show_home(s);
    else {
        struct toplevel *next = wl_container_of(s->toplevels.next, next, link);
        focus_toplevel(next);
    }
}

static void on_tl_commit(struct wl_listener *l, void *d) {
    (void)d;
    struct toplevel *tl = wl_container_of(l, tl, commit);
    if (tl->xdg_toplevel->base->initial_commit) fit_toplevel(tl);
}

static void on_tl_destroy(struct wl_listener *l, void *d) {
    (void)d;
    struct toplevel *tl = wl_container_of(l, tl, destroy);
    wl_list_remove(&tl->map.link);
    wl_list_remove(&tl->unmap.link);
    wl_list_remove(&tl->commit.link);
    wl_list_remove(&tl->destroy.link);
    free(tl);
}

static void on_new_toplevel(struct wl_listener *l, void *d) {
    struct server *s = wl_container_of(l, s, new_toplevel);
    struct wlr_xdg_toplevel *xtl = d;
    struct toplevel *tl = calloc(1, sizeof(*tl));
    tl->server = s;
    tl->xdg_toplevel = xtl;
    tl->scene_tree = wlr_scene_xdg_surface_create(s->win_tree, xtl->base);
    tl->map.notify = on_tl_map;
    wl_signal_add(&xtl->base->surface->events.map, &tl->map);
    tl->unmap.notify = on_tl_unmap;
    wl_signal_add(&xtl->base->surface->events.unmap, &tl->unmap);
    tl->commit.notify = on_tl_commit;
    wl_signal_add(&xtl->base->surface->events.commit, &tl->commit);
    tl->destroy.notify = on_tl_destroy;
    wl_signal_add(&xtl->events.destroy, &tl->destroy);
}

static void on_output_frame(struct wl_listener *l, void *d) {
    (void)d;
    struct output *out = wl_container_of(l, out, frame);
    struct wlr_scene_output *so =
        wlr_scene_get_scene_output(out->server->scene, out->wlr_output);
    if (!so) return;
    wlr_scene_output_commit(so, NULL);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_scene_output_send_frame_done(so, &now);
}

static void on_output_destroy(struct wl_listener *l, void *d) {
    (void)d;
    struct output *out = wl_container_of(l, out, destroy);
    wl_list_remove(&out->frame.link);
    wl_list_remove(&out->destroy.link);
    wl_list_remove(&out->link);
    free(out);
}

static void on_new_output(struct wl_listener *l, void *d) {
    struct server *s = wl_container_of(l, s, new_output);
    struct wlr_output *wout = d;
    wlr_output_init_render(wout, s->allocator, s->renderer);
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_scale(&state, 1.0f);
    struct wlr_output_mode *mode = wlr_output_preferred_mode(wout);
    if (mode) wlr_output_state_set_mode(&state, mode);
    wlr_output_commit_state(wout, &state);
    wlr_output_state_finish(&state);
    int ew = 0, eh = 0;
    wlr_output_effective_resolution(wout, &ew, &eh);
    s->width = ew > 0 ? ew : 1024;
    s->height = eh > 0 ? eh : 768;
    render_home(s);
    render_bar(s);
    struct output *out = calloc(1, sizeof(*out));
    out->server = s;
    out->wlr_output = wout;
    out->frame.notify = on_output_frame;
    wl_signal_add(&wout->events.frame, &out->frame);
    out->destroy.notify = on_output_destroy;
    wl_signal_add(&wout->events.destroy, &out->destroy);
    wl_list_insert(&s->outputs, &out->link);
    struct wlr_output_layout_output *lo =
        wlr_output_layout_add_auto(s->output_layout, wout);
    struct wlr_scene_output *so = wlr_scene_output_create(s->scene, wout);
    wlr_scene_output_layout_add_output(s->scene_layout, lo, so);
}

static int on_anim_tick(void *d) {
    struct server *s = d;
    double diff = s->active_idx - s->scroll_pos;
    if (fabs(diff) < 0.004) {
        s->scroll_pos = s->active_idx;
        if (s->showing_home) render_home(s);
        return 0;
    }
    s->scroll_pos += diff * 0.22;
    if (s->showing_home) render_home(s);
    wl_event_source_timer_update(s->anim_timer, 16);
    return 0;
}

static int on_clock_tick(void *d) {
    struct server *s = d;
    render_bar(s);
    wl_event_source_timer_update(s->clock_timer, 5000);
    return 0;
}

int main(void) {
    wlr_log_init(WLR_INFO, NULL);
    struct server s = { .showing_home = true, .width = 1024, .height = 768 };
    wl_list_init(&s.outputs);
    wl_list_init(&s.toplevels);
    wl_list_init(&s.keyboards);
    wl_list_init(&s.touches);
    init_items(&s);
    s.display = wl_display_create();
    struct wl_event_loop *loop = wl_display_get_event_loop(s.display);
    s.backend = wlr_backend_autocreate(loop, NULL);
    s.renderer = wlr_renderer_autocreate(s.backend);
    wlr_renderer_init_wl_display(s.renderer, s.display);
    s.allocator = wlr_allocator_autocreate(s.backend, s.renderer);
    wlr_compositor_create(s.display, 5, s.renderer);
    wlr_subcompositor_create(s.display);
    wlr_data_device_manager_create(s.display);
    s.output_layout = wlr_output_layout_create(s.display);
    s.scene = wlr_scene_create();
    s.scene_layout = wlr_scene_attach_output_layout(s.scene, s.output_layout);
    s.bg_tree = wlr_scene_tree_create(&s.scene->tree);
    s.win_tree = wlr_scene_tree_create(&s.scene->tree);
    s.ui_tree = wlr_scene_tree_create(&s.scene->tree);
    s.home_buf = wlr_scene_buffer_create(s.bg_tree, NULL);
    s.bar_buf = wlr_scene_buffer_create(s.ui_tree, NULL);
    render_home(&s);
    render_bar(&s);
    s.cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(s.cursor, s.output_layout);
    s.cursor_mgr = wlr_xcursor_manager_create(NULL, 24);
    wlr_xcursor_manager_load(s.cursor_mgr, 1.0f);
    s.cursor_motion.notify = on_cursor_motion;
    wl_signal_add(&s.cursor->events.motion, &s.cursor_motion);
    s.cursor_motion_abs.notify = on_cursor_motion_abs;
    wl_signal_add(&s.cursor->events.motion_absolute, &s.cursor_motion_abs);
    s.cursor_button.notify = on_cursor_button;
    wl_signal_add(&s.cursor->events.button, &s.cursor_button);
    s.cursor_axis.notify = on_cursor_axis;
    wl_signal_add(&s.cursor->events.axis, &s.cursor_axis);
    s.cursor_frame.notify = on_cursor_frame;
    wl_signal_add(&s.cursor->events.frame, &s.cursor_frame);
    s.xdg_shell = wlr_xdg_shell_create(s.display, 3);
    s.new_toplevel.notify = on_new_toplevel;
    wl_signal_add(&s.xdg_shell->events.new_toplevel, &s.new_toplevel);
    s.new_output.notify = on_new_output;
    wl_signal_add(&s.backend->events.new_output, &s.new_output);
    s.seat = wlr_seat_create(s.display, "seat0");
    s.new_input.notify = on_new_input;
    wl_signal_add(&s.backend->events.new_input, &s.new_input);
    s.anim_timer = wl_event_loop_add_timer(loop, on_anim_tick, &s);
    s.clock_timer = wl_event_loop_add_timer(loop, on_clock_tick, &s);
    wl_event_source_timer_update(s.clock_timer, 5000);
    const char *socket = wl_display_add_socket_auto(s.display);
    if (!socket || !wlr_backend_start(s.backend)) {
        wl_display_destroy(s.display);
        return 1;
    }
    setenv("WAYLAND_DISPLAY", socket, true);
    wlr_log(WLR_INFO, "myipadde running on WAYLAND_DISPLAY=%s", socket);
    wl_display_run(s.display);
    wl_display_destroy(s.display);
    return 0;
}
