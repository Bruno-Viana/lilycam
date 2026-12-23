#include "gallery.h"
#include "ui.h"
#include "save.h"
#include "record.h"
#include "player.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <setjmp.h>
#include <math.h>
#include <jpeglib.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>

/* ---------- layout ---------- */
#define COLS 4
#define TW 216
#define TH 122
#define GAP 12
#define GX0 ((W - (COLS * TW + (COLS - 1) * GAP)) / 2)
#define GY0 92
#define GY1 500 /* grid is visible between GY0 and GY1 */
#define ROWH (TH + GAP)
#define MAX_ITEMS 2000
#define LONG_PRESS 30 /* frames */

typedef struct {
    char path[96];
    int video, secs, mark, tried;
    vita2d_texture *thumb;
} Item;

static Item *items;
static int n_items, cur, select_mode, marks;
static float scroll, scroll_to;
enum { GRID, VIEW, CONFIRM };
static int mode, confirm_from; /* the mode CONFIRM returns to */
static vita2d_texture *full;    /* the picture in VIEW */
static int full_for = -1;
static int toast;
static char toast_msg[64];
/* touch tracking: one finger, acted on at release (long press acts while held) */
static struct { int on, x0, y0, x, y, moved, frames, fired, wait_release; float scroll0; } t;


/* ---------- loading ---------- */
static int name_desc(const void *a, const void *b) {
    const char *x = strrchr(((const Item *)a)->path, '/'), *y = strrchr(((const Item *)b)->path, '/');
    return strcmp(y, x); /* LILY_YYYYMMDD_HHMMSS: newest first */
}

static int ends_with(const char *s, const char *ext) {
    size_t n = strlen(s), m = strlen(ext);
    return n > m && strcasecmp(s + n - m, ext) == 0;
}

/* an AVI's length from its main header (frame count x frame time) */
static int avi_secs(const char *path) {
    uint8_t h[56];
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return -1;
    int n = sceIoRead(fd, h, sizeof h);
    sceIoClose(fd);
    if (n < 52 || memcmp(h + 24, "avih", 4)) return -1;
    uint32_t us = h[32] | h[33] << 8 | h[34] << 16 | (uint32_t)h[35] << 24;
    uint32_t fr = h[48] | h[49] << 8 | h[50] << 16 | (uint32_t)h[51] << 24;
    return (int)((uint64_t)us * fr / 1000000u);
}

static void scan(const char *dir, const char *ext, int video) {
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;
    SceIoDirent e;
    while (n_items < MAX_ITEMS && sceIoDread(d, &e) > 0) {
        if (SCE_S_ISDIR(e.d_stat.st_mode) || !ends_with(e.d_name, ext) || e.d_name[0] == '.') continue;
        Item *it = &items[n_items];
        memset(it, 0, sizeof *it);
        if (snprintf(it->path, sizeof it->path, "%s/%s", dir, e.d_name) >= (int)sizeof it->path) continue;
        it->video = video;
        it->secs = video ? avi_secs(it->path) : 0;
        n_items++;
    }
    sceIoDclose(d);
}

/* a video's poster frame sits next to it: LILY_x.avi -> LILY_x.jpg */
static void poster_path(const Item *it, char *out, int n) {
    snprintf(out, n, "%s", it->path);
    if (it->video) { char *dot = strrchr(out, '.'); if (dot) strcpy(dot, ".jpg"); }
}

struct jerr { struct jpeg_error_mgr pub; jmp_buf jb; };
static void jerr_exit(j_common_ptr c) { longjmp(((struct jerr *)c->err)->jb, 1); }

/* small texture straight from the JPEG's DCT scaling: decodes ~16x fewer pixels */
static vita2d_texture *load_thumb(const char *path) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return NULL;
    int size = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    uint8_t *buf = size > 0 ? malloc(size) : NULL;
    if (!buf || sceIoRead(fd, buf, size) != size) { sceIoClose(fd); free(buf); return NULL; }
    sceIoClose(fd);

    struct jpeg_decompress_struct ci;
    struct jerr je;
    vita2d_texture *volatile tex = NULL;
    uint8_t *volatile row = NULL;
    ci.err = jpeg_std_error(&je.pub);
    je.pub.error_exit = jerr_exit;
    if (setjmp(je.jb)) {
        jpeg_destroy_decompress(&ci);
        free(buf); free(row);
        if (tex) vita2d_free_texture(tex);
        return NULL;
    }
    jpeg_create_decompress(&ci);
    jpeg_mem_src(&ci, buf, size);
    jpeg_read_header(&ci, TRUE);
    int big = ci.image_width > ci.image_height ? ci.image_width : ci.image_height, denom = 1;
    while (denom < 8 && big / (denom * 2) >= TW) denom *= 2;
    ci.scale_num = 1; ci.scale_denom = denom;
    ci.out_color_space = JCS_RGB;
    ci.dct_method = JDCT_IFAST;
    jpeg_start_decompress(&ci);
    int w = ci.output_width, h = ci.output_height;
    tex = vita2d_create_empty_texture(w, h);
    row = malloc(w * 3);
    if (!tex || !row) longjmp(je.jb, 1);
    vita2d_texture_set_filters(tex, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    uint32_t *d = vita2d_texture_get_datap(tex);
    int st = vita2d_texture_get_stride(tex) / 4;
    while (ci.output_scanline < ci.output_height) {
        int y = ci.output_scanline;
        JSAMPROW rp = row;
        jpeg_read_scanlines(&ci, &rp, 1);
        for (int x = 0; x < w; x++) d[y * st + x] = RGBA8(row[x * 3], row[x * 3 + 1], row[x * 3 + 2], 255);
    }
    jpeg_finish_decompress(&ci);
    jpeg_destroy_decompress(&ci);
    free(buf); free(row);
    return tex;
}

static void free_full(void) {
    if (full) { vita2d_wait_rendering_done(); vita2d_free_texture(full); full = NULL; }
    full_for = -1;
}

static void load_full(void) {
    if (full_for == cur) return;
    free_full();
    if (cur < 0 || cur >= n_items) return;
    char p[96];
    poster_path(&items[cur], p, sizeof p);
    full = vita2d_load_JPEG_file(p);
    if (full) vita2d_texture_set_filters(full, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    full_for = cur;
}

/* load up to two missing thumbnails near the view, free the ones far from it */
static void manage_thumbs(void) {
    int r0 = (int)(scroll / ROWH), r1 = (int)((scroll + (GY1 - GY0)) / ROWH);
    int loaded = 0, waited = 0;
    for (int i = 0; i < n_items; i++) {
        int r = i / COLS;
        Item *it = &items[i];
        if (r >= r0 - 1 && r <= r1 + 1) {
            if (!it->thumb && !it->tried && loaded < 2) {
                char p[96];
                poster_path(it, p, sizeof p);
                it->thumb = load_thumb(p);
                it->tried = 1;
                loaded++;
            }
        } else if (it->thumb && (r < r0 - 4 || r > r1 + 4)) {
            if (!waited) { vita2d_wait_rendering_done(); waited = 1; }
            vita2d_free_texture(it->thumb);
            it->thumb = NULL; it->tried = 0;
        }
    }
}

void gallery_open(void) {
    gallery_close();
    items = calloc(MAX_ITEMS, sizeof *items);
    if (!items) return;
    scan(SAVE_DIR, ".jpg", 0);
    scan(REC_DIR, ".avi", 1);
    qsort(items, n_items, sizeof *items, name_desc);
    cur = 0; select_mode = 0; marks = 0;
    scroll = scroll_to = 0;
    mode = GRID;
    toast = 0;
    /* a finger still on the screen (it may have opened the gallery) must lift first */
    memset(&t, 0, sizeof t);
    t.wait_release = 1;
}

void gallery_close(void) {
    player_close();
    free_full();
    if (items) {
        vita2d_wait_rendering_done();
        for (int i = 0; i < n_items; i++) if (items[i].thumb) vita2d_free_texture(items[i].thumb);
        free(items);
        items = NULL;
    }
    n_items = 0;
}

/* ---------- deleting ---------- */
static void delete_items(int only) {
    vita2d_wait_rendering_done();
    free_full();
    int out = 0, gone = 0, failed = 0;
    for (int i = 0; i < n_items; i++) {
        Item *it = &items[i];
        int del = only >= 0 ? i == only : it->mark;
        if (del) {
            if (sceIoRemove(it->path) >= 0) {
                if (it->video) { char p[96]; poster_path(it, p, sizeof p); sceIoRemove(p); }
                if (it->thumb) vita2d_free_texture(it->thumb);
                gone++;
                continue;
            }
            failed++;
        }
        it->mark = 0;
        items[out++] = *it;
    }
    n_items = out;
    marks = 0;
    select_mode = 0;
    if (cur >= n_items) cur = n_items - 1;
    if (cur < 0) cur = 0;
    if (failed) snprintf(toast_msg, sizeof toast_msg, "deleted %d  ·  %d couldn't be deleted", gone, failed);
    else snprintf(toast_msg, sizeof toast_msg, "deleted %d  ·  削除しました", gone);
    toast = 100;
}

static void set_mark(int i, int on) {
    if (i < 0 || i >= n_items || items[i].mark == on) return;
    items[i].mark = on;
    marks += on ? 1 : -1;
}

static void end_select(void) {
    for (int i = 0; i < n_items; i++) items[i].mark = 0;
    marks = 0;
    select_mode = 0;
}

static void ask_delete(void) {
    if (!n_items || (select_mode && !marks && mode == GRID)) return;
    confirm_from = mode;
    mode = CONFIRM;
}

/* ---------- top-bar buttons ---------- */
enum { P_SELECT, P_CAMERA, P_ALL, P_DELETE, P_CANCEL, P_BACK };
typedef struct { int id; float x, w; char label[24]; int hot; } Pill;
#define PILL_Y 22
#define PILL_H 34

static int pills(Pill *p) {
    int n = 0;
    if (mode == GRID && select_mode) {
        p[n++] = (Pill){P_ALL, 0, 0, "", 0};
        snprintf(p[n - 1].label, sizeof p[n - 1].label, marks == n_items ? "none" : "all");
        p[n++] = (Pill){P_DELETE, 0, 0, "", marks > 0};
        snprintf(p[n - 1].label, sizeof p[n - 1].label, "delete (%d)", marks);
        p[n++] = (Pill){P_CANCEL, 0, 0, "cancel", 0};
    } else if (mode == GRID || (mode == CONFIRM && confirm_from == GRID)) {
        if (n_items) p[n++] = (Pill){P_SELECT, 0, 0, "select", 0};
        p[n++] = (Pill){P_CAMERA, 0, 0, "camera", 0};
    } else {
        p[n++] = (Pill){P_DELETE, 0, 0, "delete", 1};
        p[n++] = (Pill){P_BACK, 0, 0, "back", 0};
    }
    float x = W - 26;
    for (int i = n - 1; i >= 0; i--) {
        p[i].w = vita2d_pgf_text_width(font, .72f, p[i].label) + 30;
        x -= p[i].w;
        p[i].x = x;
        x -= 10;
    }
    return n;
}

static void pill_action(int id) {
    if (id == P_SELECT) { select_mode = 1; }
    else if (id == P_ALL) { int on = marks != n_items; for (int i = 0; i < n_items; i++) set_mark(i, on); }
    else if (id == P_DELETE) ask_delete();
    else if (id == P_CANCEL) end_select();
    else if (id == P_BACK) { mode = GRID; free_full(); }
}

/* confirm dialog buttons */
#define DLG_W 540
#define DLG_H 196
#define DLG_X ((W - DLG_W) / 2)
#define DLG_Y ((H - DLG_H) / 2)
#define BTN_W 190
#define BTN_H 46
#define BTN_Y (DLG_Y + DLG_H - BTN_H - 22)
#define BTN_YES_X (W / 2 - BTN_W - 12)
#define BTN_NO_X (W / 2 + 12)

static int tile_at(int x, int y) {
    if (y < GY0 || y >= GY1) return -1;
    int cx = (x - GX0) / (TW + GAP), lx = (x - GX0) % (TW + GAP);
    float yy = y - GY0 + scroll;
    int r = (int)(yy / ROWH), ly = (int)yy % ROWH;
    if (x < GX0 || cx >= COLS || lx >= TW || ly >= TH) return -1;
    int i = r * COLS + cx;
    return i < n_items ? i : -1;
}

static void clamp_scroll(void) {
    int rows = (n_items + COLS - 1) / COLS;
    float max = rows * ROWH - GAP - (GY1 - GY0);
    if (max < 0) max = 0;
    if (scroll_to < 0) scroll_to = 0;
    if (scroll_to > max) scroll_to = max;
}

static void show_cursor(void) {
    float top = (cur / COLS) * ROWH, bot = top + TH;
    if (top < scroll_to) scroll_to = top;
    if (bot > scroll_to + (GY1 - GY0)) scroll_to = bot - (GY1 - GY0);
    clamp_scroll();
}

/* ---------- input ---------- */

static void start_player(void);

static void on_tap(int x, int y) {
    Pill p[4];
    int n = pills(p);
    if (mode == CONFIRM) {
        if (y >= BTN_Y && y <= BTN_Y + BTN_H) {
            if (x >= BTN_YES_X && x <= BTN_YES_X + BTN_W) { mode = confirm_from; delete_items(confirm_from == VIEW ? cur : (select_mode ? -1 : cur)); if (mode == VIEW && !n_items) mode = GRID; }
            else if (x >= BTN_NO_X && x <= BTN_NO_X + BTN_W) mode = confirm_from;
        }
        return;
    }
    for (int i = 0; i < n; i++)
        if (x >= p[i].x && x <= p[i].x + p[i].w && y >= PILL_Y - 4 && y <= PILL_Y + PILL_H + 4) { pill_action(p[i].id); return; }
    if (mode == VIEW && n_items && items[cur].video && hypotf(x - W / 2, y - H / 2) < 70) { start_player(); return; }
    if (mode == GRID) {
        int i = tile_at(x, y);
        if (i < 0) return;
        cur = i;
        if (select_mode) set_mark(i, !items[i].mark);
        else mode = VIEW;
    }
}

static void browse(int d) {
    if (n_items < 2) return;
    cur = (cur + d + n_items) % n_items;
}

/* returns 0 = back to camera */
static int handle_touch(const SceTouchData *td) {
    int down = td && td->reportNum > 0;
    if (t.wait_release) { if (!down) t.wait_release = 0; return 1; }
    if (down) {
        int x = td->report[0].x / 2, y = td->report[0].y / 2;
        if (!t.on) { memset(&t, 0, sizeof t); t.on = 1; t.x0 = t.x = x; t.y0 = t.y = y; t.scroll0 = scroll_to; }
        t.x = x; t.y = y; t.frames++;
        if (abs(x - t.x0) > 12 || abs(y - t.y0) > 12) t.moved = 1;
        if (mode == GRID && t.moved && abs(y - t.y0) > abs(x - t.x0)) {
            scroll_to = t.scroll0 - (y - t.y0);
            clamp_scroll();
            scroll = scroll_to;
        }
        if (mode == GRID && !t.moved && !t.fired && t.frames == LONG_PRESS) {
            int i = tile_at(t.x0, t.y0);
            if (i >= 0) { select_mode = 1; set_mark(i, 1); cur = i; t.fired = 1; }
        }
    } else if (t.on) {
        t.on = 0;
        int dx = t.x - t.x0, dy = t.y - t.y0;
        if (!t.moved && !t.fired) {
            Pill p[4];
            int n = pills(p);
            for (int i = 0; i < n; i++)
                if (p[i].id == P_CAMERA && t.x0 >= p[i].x && t.x0 <= p[i].x + p[i].w && t.y0 >= PILL_Y - 4 && t.y0 <= PILL_Y + PILL_H + 4 && mode == GRID)
                    return 0;
            on_tap(t.x0, t.y0);
        } else if (mode == VIEW && abs(dx) > 80 && abs(dx) > abs(dy) * 3 / 2) {
            browse(dx < 0 ? 1 : -1);
        }
    }
    return 1;
}

static void start_player(void) {
    if (cur < 0 || cur >= n_items || !items[cur].video) return;
    if (!player_open(items[cur].path)) {
        snprintf(toast_msg, sizeof toast_msg, "%s", player_error());
        toast = 150;
    }
}

int gallery_update(unsigned int pressed, const SceTouchData *td) {
    if (!items) return 0;
    if (player_active()) {
        if (!player_update(pressed, td)) {
            player_close();
            memset(&t, 0, sizeof t);
            t.wait_release = 1;
        }
        return 1;
    }
    if (toast > 0) toast--;

    if (mode == CONFIRM) {
        if (pressed & SCE_CTRL_CROSS) {
            mode = confirm_from;
            delete_items(confirm_from == VIEW ? cur : (select_mode ? -1 : cur));
            if (mode == VIEW && !n_items) mode = GRID;
        } else if (pressed & SCE_CTRL_CIRCLE) {
            mode = confirm_from;
        }
        handle_touch(td);
        return 1;
    }

    if (mode == VIEW) {
        if (pressed & (SCE_CTRL_RIGHT | SCE_CTRL_RTRIGGER)) browse(1);
        if (pressed & (SCE_CTRL_LEFT | SCE_CTRL_LTRIGGER)) browse(-1);
        if (pressed & SCE_CTRL_TRIANGLE) ask_delete();
        if ((pressed & SCE_CTRL_CROSS) && n_items && items[cur].video) start_player();
        else if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS)) { mode = GRID; free_full(); show_cursor(); }
        if (!handle_touch(td)) return 0;
        if (mode == VIEW) load_full();
        return 1;
    }

    /* GRID */
    if (n_items) {
        int c = cur;
        if (pressed & SCE_CTRL_RIGHT) c++;
        if (pressed & SCE_CTRL_LEFT) c--;
        if (pressed & SCE_CTRL_DOWN) c += COLS;
        if (pressed & SCE_CTRL_UP) c -= COLS;
        if (pressed & SCE_CTRL_RTRIGGER) c += COLS * 3;
        if (pressed & SCE_CTRL_LTRIGGER) c -= COLS * 3;
        if (c < 0) c = 0;
        if (c >= n_items) c = n_items - 1;
        if (c != cur) { cur = c; show_cursor(); }
        if (pressed & SCE_CTRL_CROSS) {
            if (select_mode) set_mark(cur, !items[cur].mark);
            else mode = VIEW;
        }
        if (pressed & SCE_CTRL_SQUARE) {
            if (!select_mode) { select_mode = 1; set_mark(cur, 1); }
            else set_mark(cur, !items[cur].mark);
        }
        if ((pressed & SCE_CTRL_SELECT) && select_mode) pill_action(P_ALL);
        if (pressed & SCE_CTRL_TRIANGLE) ask_delete();
    }
    if (pressed & SCE_CTRL_CIRCLE) {
        if (select_mode) end_select();
        else return 0;
    }
    if (!handle_touch(td)) return 0;
    scroll += (scroll_to - scroll) * .3f;
    if (fabsf(scroll_to - scroll) < .5f) scroll = scroll_to;
    if (mode == GRID) manage_thumbs();
    else load_full();
    return 1;
}

/* ---------- drawing ---------- */
static void play_tri(float x, float y, float s, unsigned int c) {
    for (float dy = -s; dy <= s; dy += 1.f) vita2d_draw_rectangle(x - s * .6f, y + dy, s * 1.6f * (1.f - fabsf(dy) / s), 1, c);
}

static void check(float x, float y, unsigned int c) {
    for (int k = 0; k < 3; k++) {
        vita2d_draw_line(x - 6, y + k - 1, x - 2, y + 4 + k - 1, c);
        vita2d_draw_line(x - 2, y + 4 + k - 1, x + 6, y - 5 + k - 1, c);
    }
}

static void draw_pills(void) {
    Pill p[4];
    int n = pills(p);
    for (int i = 0; i < n; i++) {
        unsigned int bg = p[i].hot ? RGBA8(255, 255, 255, 230) : RGBA8(40, 30, 90, 150);
        vita2d_draw_rectangle(p[i].x + PILL_H / 2, PILL_Y, p[i].w - PILL_H, PILL_H, bg);
        vita2d_draw_fill_circle(p[i].x + PILL_H / 2, PILL_Y + PILL_H / 2, PILL_H / 2, bg);
        vita2d_draw_fill_circle(p[i].x + p[i].w - PILL_H / 2, PILL_Y + PILL_H / 2, PILL_H / 2, bg);
        if (p[i].hot) vita2d_pgf_draw_text(font, p[i].x + p[i].w / 2 - vita2d_pgf_text_width(font, .72f, p[i].label) / 2, PILL_Y + 24, RGBA8(84, 74, 150, 255), .72f, p[i].label);
        else txt(p[i].x + p[i].w / 2, PILL_Y + 24, .72f, 245, p[i].label, 1);
    }
}

static void fmt_secs(char *b, int n, int s) {
    if (s < 0) snprintf(b, n, "video");
    else snprintf(b, n, "%d:%02d", s / 60, s % 60);
}

static void draw_grid(void) {
    char buf[96];
    vita2d_draw_rectangle(0, 0, W, H, RGBA8(14, 12, 28, 255));
    int r0 = (int)(scroll / ROWH), r1 = (int)((scroll + (GY1 - GY0)) / ROWH);
    for (int r = r0; r <= r1; r++)
        for (int c = 0; c < COLS; c++) {
            int i = r * COLS + c;
            if (i >= n_items) break;
            Item *it = &items[i];
            float x = GX0 + c * (TW + GAP), y = GY0 + r * ROWH - scroll;
            vita2d_draw_rectangle(x, y, TW, TH, RGBA8(32, 28, 58, 255));
            if (it->thumb) {
                float tw = vita2d_texture_get_width(it->thumb), th = vita2d_texture_get_height(it->thumb);
                float s = fminf(TW / tw, TH / th);
                vita2d_draw_texture_scale(it->thumb, x + (TW - tw * s) / 2, y + (TH - th * s) / 2, s, s);
            } else if (it->tried) {
                txt(x + TW / 2, y + TH / 2 + 6, .6f, 160, "can't open", 1);
            }
            if (it->video) {
                fmt_secs(buf, sizeof buf, it->secs);
                float bw = vita2d_pgf_text_width(font, .6f, buf) + 30;
                vita2d_draw_rectangle(x + 6, y + TH - 28, bw, 22, RGBA8(12, 10, 24, 170));
                play_tri(x + 16, y + TH - 17, 6, RGBA8(255, 255, 255, 240));
                txt(x + 26, y + TH - 11, .6f, 240, buf, 0);
            }
            if (select_mode) {
                float cx = x + TW - 18, cy = y + 18;
                if (it->mark) {
                    outline(x, y, TW, TH, 3, RGBA8(255, 255, 255, 255));
                    vita2d_draw_fill_circle(cx, cy, 12, RGBA8(255, 255, 255, 255));
                    check(cx, cy, RGBA8(84, 74, 150, 255));
                } else {
                    vita2d_draw_fill_circle(cx, cy, 12, RGBA8(12, 10, 24, 110));
                    ring(cx, cy, 12, 2, RGBA8(255, 255, 255, 230));
                }
            }
            if (i == cur && !t.on) outline(x, y, TW, TH, select_mode && it->mark ? 5 : 2, RGBA8(190, 200, 255, 230));
        }
    /* header + hint bars drawn over the scrolled grid */
    vita2d_draw_rectangle(0, 0, W, GY0 - 8, RGBA8(14, 12, 28, 245));
    vita2d_draw_rectangle(0, GY1 + 4, W, H - GY1 - 4, RGBA8(14, 12, 28, 245));
    txt(26, 30, .62f, 215, "lily cam " LILY_VERSION "  ·  りりい・かめら", 0);
    if (select_mode) snprintf(buf, sizeof buf, "%d selected", marks);
    else snprintf(buf, sizeof buf, "gallery");
    txt(26, 68, 1.2f, 255, buf, 0);
    if (!select_mode && n_items) {
        snprintf(buf, sizeof buf, "%d %s", n_items, n_items == 1 ? "item" : "items");
        txt(26 + vita2d_pgf_text_width(font, 1.2f, "gallery") + 14, 68, .7f, 200, buf, 0);
    }
    draw_pills();
    if (!n_items) txt(W / 2, H / 2, .95f, 235, "no photos yet  ·  まだ写真がありません", 1);
    const char *hint = select_mode
        ? "×  mark     SELECT  all     △  delete marked     ○  cancel"
        : "×  open     □  select     △  delete     ○  camera     hold a picture to select";
    txt(W / 2, 528, .66f, 220, hint, 1);
}

static void draw_view(void) {
    char buf[96];
    vita2d_draw_rectangle(0, 0, W, H, RGBA8(0, 0, 0, 255));
    Item *it = n_items ? &items[cur] : NULL;
    if (full) {
        float tw = vita2d_texture_get_width(full), th = vita2d_texture_get_height(full);
        float s = fminf(W / tw, H / th);
        vita2d_draw_texture_scale(full, (W - tw * s) / 2, (H - th * s) / 2, s, s);
    } else if (it) {
        txt(W / 2, H / 2, .9f, 230, it->video ? "no preview for this video" : "can't open this photo", 1);
    }
    if (it && it->video) {
        vita2d_draw_fill_circle(W / 2, H / 2, 40, RGBA8(12, 10, 24, 140));
        ring(W / 2, H / 2, 40, 2, RGBA8(255, 255, 255, 230));
        play_tri(W / 2 + 4, H / 2, 16, RGBA8(255, 255, 255, 240));
        char d[24];
        fmt_secs(d, sizeof d, it->secs);
        snprintf(buf, sizeof buf, "video  ·  %s  ·  ×  play", d);
        txt(W / 2, H / 2 + 76, .75f, 240, buf, 1);
    }
    vita2d_draw_rectangle(0, 0, W, 84, RGBA8(12, 10, 24, 120));
    vita2d_draw_rectangle(0, H - 40, W, 40, RGBA8(12, 10, 24, 120));
    if (it) {
        snprintf(buf, sizeof buf, "%d / %d", cur + 1, n_items);
        txt(26, 64, 1.1f, 255, buf, 0);
        const char *name = strrchr(it->path, '/');
        txt(26 + vita2d_pgf_text_width(font, 1.1f, buf) + 16, 64, .62f, 200, name ? name + 1 : it->path, 0);
    }
    draw_pills();
    txt(W / 2, 528, .68f, 230, it && it->video ? "×  play     ←  →  browse     △  delete     ○  back"
                                                : "←  →  browse     △  delete     ○  back", 1);
}

static void draw_confirm(void) {
    char buf[64];
    vita2d_draw_rectangle(0, 0, W, H, RGBA8(8, 6, 18, 150));
    vita2d_draw_rectangle(DLG_X, DLG_Y, DLG_W, DLG_H, RGBA8(36, 30, 72, 245));
    outline(DLG_X, DLG_Y, DLG_W, DLG_H, 1, RGBA8(255, 255, 255, 120));
    int n = confirm_from == GRID && select_mode ? marks : 1;
    const Item *it = &items[cur];
    if (n == 1 && !(confirm_from == GRID && select_mode)) snprintf(buf, sizeof buf, "delete this %s?", it->video ? "video" : "photo");
    else snprintf(buf, sizeof buf, "delete %d %s?", n, n == 1 ? "item" : "items");
    txt(W / 2, DLG_Y + 52, 1.1f, 255, buf, 1);
    txt(W / 2, DLG_Y + 86, .64f, 215, "can't be undone  ·  copies in the Photos app are kept", 1);
    vita2d_draw_rectangle(BTN_YES_X, BTN_Y, BTN_W, BTN_H, RGBA8(255, 255, 255, 235));
    vita2d_pgf_draw_text(font, BTN_YES_X + BTN_W / 2 - vita2d_pgf_text_width(font, .8f, "×  delete") / 2, BTN_Y + 31, RGBA8(84, 74, 150, 255), .8f, "×  delete");
    vita2d_draw_rectangle(BTN_NO_X, BTN_Y, BTN_W, BTN_H, RGBA8(255, 255, 255, 40));
    txt(BTN_NO_X + BTN_W / 2, BTN_Y + 31, .8f, 245, "○  keep", 1);
}

void gallery_draw(void) {
    if (!items) return;
    if (player_active()) {
        player_draw();
        if (toast > 0) toast = 0;
        return;
    }
    int base = mode == CONFIRM ? confirm_from : mode;
    if (base == VIEW) draw_view(); else draw_grid();
    if (mode == CONFIRM) draw_confirm();
    if (toast > 0) {
        int a = toast > 30 ? 255 : toast * 255 / 30;
        float w = vita2d_pgf_text_width(font, .8f, toast_msg) + 48;
        vita2d_draw_rectangle(W / 2 - w / 2, H / 2 - 24, w, 46, RGBA8(36, 30, 72, a * 220 / 255));
        txt(W / 2, H / 2 + 6, .8f, a, toast_msg, 1);
    }
}
