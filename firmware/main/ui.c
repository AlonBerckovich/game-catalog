// GameDeck kiosk UI (LVGL 9.5, 1024x600, Hebrew RTL).
//
// Load on the ESP32-P4 is kept low by design:
//   - Only the cards of the current page exist (9 at most), and paging re-fills
//     them. The catalog size does not affect the number of LVGL objects.
//   - Covers are scaled, faded and corner-masked ONCE into RGB565 buffers when a
//     page is filled, so drawing a frame is a plain blit: no image transforms,
//     no opacity layers, no shadows.
//   - A new page fills one card per frame, which spreads the work and reads as a
//     soft cascade. Nothing else animates; the welcome screen steps every 4 s.
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"

#include "app.h"

LV_FONT_DECLARE(gd_font_14);
LV_FONT_DECLARE(gd_font_16);
LV_FONT_DECLARE(gd_font_20);
LV_FONT_DECLARE(gd_font_24);
LV_FONT_DECLARE(gd_font_32);
LV_FONT_DECLARE(gd_font_48);

volatile bool g_ui_catalog_dirty;
volatile bool g_ui_covers_dirty;
volatile bool g_ui_status_dirty;

static const char *TAG = "gd-ui";

#define C_BG        0x080B10
#define C_HEAD      0x0D131B
#define C_CARD      0x141B25
#define C_CTRL      0x1A2431
#define C_LINE      0x2B3A4D
#define C_TEXT      0xF8FAFC
#define C_MUTED     0x9FB0C3
#define C_RED       0xE60012
#define C_BLUE      0x0070D1
#define C_GREEN     0x22C55E
#define C_AMBER     0xFBBF24
#define C_INK       0x1A1203

// FontAwesome glyphs bundled in gd_font_16/20/24
#define I_SEARCH    "\xEF\x80\x82"
#define I_CLOSE     "\xEF\x80\x8D"
#define I_ZOOM      "\xEF\x80\x8E"
#define I_SYNC      "\xEF\x80\xA1"
#define I_TAG       "\xEF\x80\xAB"
#define I_UP        "\xEF\x81\xB7"
#define I_DOWN      "\xEF\x81\xB8"
#define I_SORT      "\xEF\x83\x9C"
#define I_BKSP      "\xEF\x95\x9A"
#define SHEKEL      "\xE2\x82\xAA"

#define HEAD_H      64
#define BAR_Y       70
#define BAR_H       48
#define GRID_X      78
#define GRID_Y      126
#define GRID_W      930
#define GRID_H      466
#define GRID_GAP    12
#define KB_Y        288
#define MAX_SLOTS   9
#define MAX_COVER   280
#define IDLE_RESET_MS   120000u
#define WELCOME_STEP_MS 4000u
// Prices sync every 60 minutes. A discount the site has not confirmed for two
// rounds is no longer shown as one.
#define SALE_FRESH_MS   (130u * 60u * 1000u)

typedef enum { VIEW_3X3 = 0, VIEW_2X3, VIEW_2X2, VIEW_MODE_COUNT } view_mode_t;

typedef struct {
    int cols, rows, w, h, cover;
} layout_t;

static const layout_t LAYOUTS[VIEW_MODE_COUNT] = {
    {3, 3, 302, 147, 147},
    {3, 2, 302, 227, 150},
    {2, 2, 459, 227, 227},
};

enum { TAB_SALE = -2, TAB_ALL = -1 };
#define TAB_COUNT (2 + GD_CONSOLE_COUNT)

typedef enum { SORT_CHEAP = 0, SORT_EXPENSIVE, SORT_NAME, SORT_COUNT } sort_t;
static const char *SORT_NAMES[SORT_COUNT] = {"מהזול ליקר", "מהיקר לזול", "לפי שם"};

#define BUDGET_COUNT 5
static const char *BUDGET_NAMES[BUDGET_COUNT] = {
    "כל המחירים", "עד " SHEKEL "50", SHEKEL "50 עד " SHEKEL "100",
    SHEKEL "100 עד " SHEKEL "200", "מעל " SHEKEL "200"};
static const int BUDGET_MIN[BUDGET_COUNT] = {0, 1, 51, 101, 201};
static const int BUDGET_MAX[BUDGET_COUNT] = {0, 50, 100, 200, 1000000};

// ---- state -------------------------------------------------------------------
static view_mode_t s_view = VIEW_3X3;
static int s_tab = TAB_ALL;
static sort_t s_sort = SORT_CHEAP;
static int s_budget;
static char s_query[24];
static bool s_search_open;      // search bar replaces the tabs
static bool s_kb_open;          // keyboard covers the two lower rows
static int s_page;
// Tables live in PSRAM: only ~116 KB of internal RAM exist until the scheduler
// runs, and ESP-Hosted takes nearly all of it. A few KB of statics stop the boot.
static int32_t *s_list;         // GD_MAX_GAMES ids, so a background re-sort is harmless
static int s_list_n;

// ---- baked cover -------------------------------------------------------------
typedef struct {
    lv_obj_t *img;
    lv_image_dsc_t dsc;
} bake_t;

typedef struct {
    lv_obj_t *card, *title, *price, *old, *chip, *chip_l, *off, *off_l, *ph;
    bake_t art;
    int32_t id;
    bool has_cover;
} slot_t;

static slot_t *s_slot;          // MAX_SLOTS
static uint16_t *s_card_px;     // shared by the cards of the current view
static uint16_t *s_over_px;     // shared by details / welcome (never both)
static uint16_t *s_back_px;     // four gradient rows, tiled behind the details
#define CARD_POOL_PX (459 * 227 * 4)    // the largest of the three layouts
#define OVER_POOL_PX (240 * 240 + 2 * 180 * 180 + 2 * 130 * 130)

// ---- widgets -----------------------------------------------------------------
static lv_obj_t *s_scr, *s_grid, *s_tabs, *s_searchbar, *s_query_l, *s_result_l;
static lv_obj_t *s_kb, *s_empty, *s_empty_l, *s_empty_btn;
static lv_obj_t *s_tab_btn[TAB_COUNT], *s_tab_l[TAB_COUNT];
static lv_obj_t *s_dot, *s_fresh_l, *s_warn;
static lv_obj_t *s_budget_btn, *s_budget_l, *s_sort_btn, *s_sort_l, *s_zoom_l, *s_search_btn;
static lv_obj_t *s_up, *s_down, *s_page_l, *s_pages_l, *s_track, *s_thumb;
static lv_obj_t *s_popup;

#define SIMILAR 5
static lv_obj_t *s_detail, *s_detail_stock, *s_desc_img, *s_desc_msg;
static int32_t s_detail_id;
static bake_t s_hero, s_sim[SIMILAR];
static lv_image_dsc_t s_back_dsc;
static bool s_hero_cover, s_desc_requested, s_desc_shown;
#define DESC_W 616
#define DESC_H 101
static lv_image_dsc_t s_desc_dsc;
static uint8_t *s_desc_a8;

#define WELCOME_N 5
#define WELCOME_POOL 12
static const int WEL_SIZE[WELCOME_N] = {130, 180, 240, 180, 130};
static const int WEL_LIGHT[WELCOME_N] = {110, 180, 256, 180, 110};
static lv_obj_t *s_welcome, *s_wel_back, *s_wel_title, *s_wel_price, *s_wel_old, *s_wel_off, *s_wel_off_l, *s_wel_count;
static bake_t s_wel[WELCOME_N];
static int32_t s_wel_pool[WELCOME_POOL], s_wel_id[WELCOME_N];
static int s_wel_n, s_wel_first;
static uint32_t s_wel_at;

// Anonymous counters since power-on, for the manager screen. RAM only.
#define TOP_N 5
#define VIEWS_MAX 64
#define MISS_MAX 5
typedef struct { int32_t id; int n; } view_count_t;
static view_count_t *s_views;   // VIEWS_MAX
static struct { char q[24]; int n; } s_miss[MISS_MAX];
static int s_visits, s_opened, s_searches;
static lv_obj_t *s_staff, *s_staff_l, *s_stat_l[4], *s_top_l[TOP_N], *s_top_bar[TOP_N], *s_top_n[TOP_N], *s_miss_l[MISS_MAX];

static lv_obj_t *s_portal, *s_portal_note;
static bool s_portal_shown, s_last_portal_state;

static void open_details(int32_t id);
static void close_details(void);
static void apply_filters(bool keep_page);
static void fill_page(void);

// ---- small helpers -----------------------------------------------------------
static void data_lock(void)
{
    if (g_data_mutex) {
        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    }
}

static void data_unlock(void)
{
    if (g_data_mutex) {
        xSemaphoreGive(g_data_mutex);
    }
}

// Copy one game out under the lock: the network task may sort or replace the
// catalog at any time. The cover pixels are carried over between catalogs.
static bool get_game(int32_t id, gd_game_t *out)
{
    bool found = false;
    data_lock();
    for (int i = 0; g_games && i < g_game_count; i++) {
        if (g_games[i].id == id) {
            *out = g_games[i];
            found = true;
            break;
        }
    }
    data_unlock();
    return found;
}

static bool on_sale(const gd_game_t *g)
{
    return g->price > 0 && g->old_price > g->price && gd_now_ms() - g->sale_seen_ms < SALE_FRESH_MS;
}

static lv_obj_t *mk_obj(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    return o;
}

static void fill(lv_obj_t *o, uint32_t color, int radius)
{
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
}

static void border(lv_obj_t *o, uint32_t color, int w)
{
    lv_obj_set_style_border_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_border_width(o, w, 0);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
}

static lv_obj_t *mk_label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text ? text : "");
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

// Right-aligned text box. Hebrew lines use rtl = true; game titles are Latin.
static lv_obj_t *mk_text(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                         const lv_font_t *font, uint32_t color, bool rtl)
{
    lv_obj_t *l = mk_label(parent, text, font, color);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_size(l, w, h);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_base_dir(l, rtl ? LV_BASE_DIR_RTL : LV_BASE_DIR_LTR, 0);
    return l;
}

static lv_obj_t *mk_btn(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, int radius,
                        const char *text, const lv_font_t *font, lv_event_cb_t cb, void *arg,
                        lv_obj_t **label_out)
{
    lv_obj_t *b = mk_obj(parent, x, y, w, h);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    fill(b, color, radius);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x004C91), LV_STATE_PRESSED);
    lv_obj_t *l = mk_label(b, text, font, C_TEXT);
    lv_obj_set_style_base_dir(l, LV_BASE_DIR_RTL, 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, arg);
    if (label_out) {
        *label_out = l;
    }
    return b;
}

static void show(lv_obj_t *o, bool on)
{
    if (o) {
        lv_obj_set_flag(o, LV_OBJ_FLAG_HIDDEN, !on);
    }
}

// Skip no-op updates: setting a label always invalidates it.
static void set_text(lv_obj_t *l, const char *t)
{
    if (l && strcmp(lv_label_get_text(l), t) != 0) {
        lv_label_set_text(l, t);
    }
}

static void fmt_price(int price, char *out, size_t n)
{
    if (price <= 0) {
        snprintf(out, n, "-");
    } else if (price >= 1000) {
        snprintf(out, n, SHEKEL "%d,%03d", price / 1000, price % 1000);
    } else {
        snprintf(out, n, SHEKEL "%d", price);
    }
}

// Break a Latin title at spaces only. LVGL's own wrapping also breaks after dots
// ("K.T. / J.L") and counts the space at the line end, which shifts right-aligned
// lines. A title that needs more lines than the box has still ends in dots.
static void set_title(lv_obj_t *l, const char *title, const lv_font_t *font, int width)
{
    char out[GD_TITLE_LEN + 1];
    snprintf(out, sizeof(out), "%s", title);
    char *line = out, *space = NULL;
    int lines = 1, max = lv_obj_get_style_height(l, 0) / lv_font_get_line_height(font);
    for (char *p = out; ; p++) {
        if (*p && *p != ' ') {
            continue;
        }
        char keep = *p;
        *p = 0;
        lv_point_t sz;
        lv_text_get_size(&sz, line, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        *p = keep;
        if (sz.x > width && space && lines < max) {
            *space = '\n';
            line = space + 1;
            lines++;
        }
        if (!keep) {
            break;
        }
        space = p;
    }
    lv_label_set_text(l, out);
}

// ---- cover baking ------------------------------------------------------------
static inline int r5(uint16_t c) { return c >> 11; }
static inline int g6(uint16_t c) { return (c >> 5) & 0x3F; }
static inline int b5(uint16_t c) { return c & 0x1F; }

typedef struct {
    int r, g, b;
} rgb_t;

static inline rgb_t rgb_of(uint32_t c)
{
    return (rgb_t){(c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF};
}

static inline rgb_t rgb_of565(uint16_t c)
{
    return (rgb_t){r5(c) * 255 / 31, g6(c) * 255 / 63, b5(c) * 255 / 31};
}

// a = 0..256: weight of fg
static inline rgb_t mix(rgb_t fg, rgb_t bg, int a)
{
    return (rgb_t){(fg.r * a + bg.r * (256 - a)) >> 8, (fg.g * a + bg.g * (256 - a)) >> 8,
                   (fg.b * a + bg.b * (256 - a)) >> 8};
}

// Ordered dithering hides the RGB565 steps that dark gradients show otherwise.
static inline uint16_t dither565(rgb_t c, int x, int y)
{
    static const uint8_t bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
    int d = bayer[(y & 3) * 4 + (x & 3)];
    int r = LV_MIN(255, c.r + d / 2) >> 3, g = LV_MIN(255, c.g + d / 4) >> 2, b = LV_MIN(255, c.b + d / 2) >> 3;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

// Dark ambient colour of a cover: average weighted by saturation.
static uint32_t cover_tint(const gd_game_t *g)
{
    uint32_t c = gd_console_color(g->console);
    int r = (c >> 16) & 0xFF, gr = (c >> 8) & 0xFF, b = c & 0xFF;
    if (g->cover_loaded && g->cover_data) {
        const uint16_t *px = (const uint16_t *)g->cover_data;
        int64_t sr = 0, sg = 0, sb = 0, sw = 0;
        for (int i = 0; i < GD_COVER_SIZE * GD_COVER_SIZE; i += 5) {
            int pr = r5(px[i]) * 8, pg = g6(px[i]) * 4, pb = b5(px[i]) * 8;
            int hi = LV_MAX3(pr, pg, pb), lo = LV_MIN3(pr, pg, pb);
            int w = (hi - lo) * (hi - lo) / 64 + 1;
            sr += pr * w;
            sg += pg * w;
            sb += pb * w;
            sw += w;
        }
        r = (int)(sr / sw);
        gr = (int)(sg / sw);
        b = (int)(sb / sw);
    }
    int hi = LV_MAX3(r, gr, b);
    if (hi < 1) {
        hi = 1;
    }
    r = r * 92 / hi;
    gr = gr * 92 / hi;
    b = b * 92 / hi;
    return ((uint32_t)r << 16) | ((uint32_t)gr << 8) | (uint32_t)b;
}

static int corner_cover(int dx, int dy, int rad)
{
    // dx,dy: distance in px from the arc centre towards the corner; 0..256
    int d2 = dx * dx + dy * dy;
    if (d2 <= (rad - 1) * (rad - 1)) {
        return 256;
    }
    if (d2 >= rad * rad) {
        return 0;
    }
    return (rad * rad - d2) * 256 / (2 * rad - 1);
}

typedef struct {
    int w, h;                   // whole picture; the cover sits in its top-right corner
    int size;                   // cover edge
    int fade_l, fade_b;         // px over which the cover melts into the tint
    int rad;                    // corner radius of the picture
    uint32_t left;              // background at the left edge
    uint32_t tint;              // background beside and below the cover
    uint32_t corner;            // colour behind the rounded corners
    int light;                  // 256 = as is, lower = dimmed towards corner
    const uint16_t *back;       // optional tiled backdrop (GD_W x 4) seen through the corners
    int back_x, back_y;         // position of the picture on it
} bake_opt_t;

static void set_dsc(lv_image_dsc_t *d, const void *px, lv_color_format_t cf, int w, int h, int bpp)
{
    d->header.magic = LV_IMAGE_HEADER_MAGIC;
    d->header.cf = cf;
    d->header.w = w;
    d->header.h = h;
    d->header.stride = w * bpp;
    d->data_size = (uint32_t)(w * h * bpp);
    d->data = (const uint8_t *)px;
}

// Four dithered rows of a left -> tint gradient that is flat from x = flat on.
static void bake_gradient(uint16_t *px, int w, int flat, uint32_t left, uint32_t tint)
{
    rgb_t l = rgb_of(left), t = rgb_of(tint);
    for (int x = 0; x < w; x++) {
        rgb_t c = x < flat ? mix(t, l, x * 256 / flat) : t;
        for (int y = 0; y < 4; y++) {
            px[y * w + x] = dither565(c, x, y);
        }
    }
}

static void bake(bake_t *b, uint16_t *px, const gd_game_t *g, const bake_opt_t *o)
{
    const int n = o->size, w = o->w, h = o->h, x0 = w - n;
    const uint16_t *src = (g->cover_loaded && g->cover_data) ? (const uint16_t *)g->cover_data : NULL;
    const rgb_t tint = rgb_of(o->tint), corner = rgb_of(o->corner);
    const int step = ((GD_COVER_SIZE - 1) << 8) / (n - 1);

    bake_gradient(px, w, LV_MAX(x0, 1), o->left, o->tint);
    for (int y = 4; y < h; y++) {
        memcpy(&px[y * w], &px[(y & 3) * w], (size_t)w * 2);
    }
    for (int y = 0; src && y < n; y++) {
        int sy = y * step, fy = sy & 0xFF;
        const uint16_t *r0 = src + (sy >> 8) * GD_COVER_SIZE;
        const uint16_t *r1 = (sy >> 8) + 1 < GD_COVER_SIZE ? r0 + GD_COVER_SIZE : r0;
        uint16_t *out = &px[y * w + x0];
        int ab = n - 1 - y < o->fade_b ? (n - 1 - y) * 256 / o->fade_b : 256;
        for (int x = 0; x < n; x++) {
            int sx = x * step, i = sx >> 8, fx = sx & 0xFF;
            int j = i + 1 < GD_COVER_SIZE ? i + 1 : i;
            rgb_t c = mix(mix(rgb_of565(r1[j]), rgb_of565(r1[i]), fx),
                          mix(rgb_of565(r0[j]), rgb_of565(r0[i]), fx), fy);
            int a = x < o->fade_l ? ab * x / o->fade_l : ab;
            if (a < 256) {
                c = mix(c, tint, a);
            }
            if (o->light < 256) {
                c = mix(c, corner, o->light);
            }
            out[x] = dither565(c, x0 + x, y);
        }
    }
    for (int y = 0; y < o->rad; y++) {
        for (int x = 0; x < o->rad; x++) {
            int a = corner_cover(o->rad - x, o->rad - y, o->rad);
            if (a == 256) {
                continue;
            }
            for (int k = 0; k < 4; k++) {
                int cx = k & 1 ? w - 1 - x : x, cy = k & 2 ? h - 1 - y : y;
                uint16_t *p = &px[cy * w + cx];
                if (o->back) {
                    uint16_t bc = o->back[((cy + o->back_y) & 3) * GD_W + cx + o->back_x];
                    *p = a ? dither565(mix(rgb_of565(*p), rgb_of565(bc), a), cx, cy) : bc;
                } else {
                    *p = dither565(mix(rgb_of565(*p), corner, a), cx, cy);
                }
            }
        }
    }
    set_dsc(&b->dsc, px, LV_COLOR_FORMAT_RGB565, w, h, 2);
    if (b->img) {
        lv_image_set_src(b->img, &b->dsc);
        lv_obj_invalidate(b->img);
    }
}

// Struck-through regular price, chip and "-40%" badge
static void set_sale(lv_obj_t *old, lv_obj_t *off, lv_obj_t *off_l, const gd_game_t *g)
{
    bool sale = on_sale(g);
    show(old, sale);
    show(off, sale);
    if (sale) {
        char t[24];
        fmt_price(g->old_price, t, sizeof(t));
        lv_label_set_text(old, t);
        lv_label_set_text_fmt(off_l, "-%d%%", (g->old_price - g->price) * 100 / g->old_price);
    }
}

static lv_obj_t *mk_chip(lv_obj_t *parent, int x, int y, int h, const lv_font_t *font, lv_obj_t **l)
{
    lv_obj_t *c = mk_obj(parent, x, y, LV_SIZE_CONTENT, h);
    fill(c, C_CTRL, h / 2);
    lv_obj_set_style_pad_hor(c, h / 2, 0);
    *l = mk_label(c, "", font, 0xFFFFFF);
    lv_obj_align(*l, LV_ALIGN_LEFT_MID, 0, 0);
    return c;
}

static void set_chip(lv_obj_t *chip, lv_obj_t *l, gd_console_t c)
{
    lv_label_set_text(l, gd_console_name(c));
    lv_obj_set_style_bg_color(chip, lv_color_hex(gd_console_color(c)), 0);
    // Dark text on the light console colours keeps the chip readable.
    bool dark = (c == GD_CONSOLE_SWITCH2 || c == GD_CONSOLE_XBOX);
    lv_obj_set_style_text_color(l, lv_color_hex(dark ? C_INK : 0xFFFFFF), 0);
}

// ---- cards -------------------------------------------------------------------
static void swipe(lv_event_t *e);

static void card_click(lv_event_t *e)
{
    slot_t *s = (slot_t *)lv_event_get_user_data(e);
    if (s->id) {
        open_details(s->id);
    }
}

static void build_slots(void)
{
    const layout_t *L = &LAYOUTS[s_view];
    lv_obj_clean(s_grid);
    memset(s_slot, 0, MAX_SLOTS * sizeof(slot_t));
    for (int i = 0; i < L->cols * L->rows; i++) {
        slot_t *s = &s_slot[i];
        // RTL: the first card is the top-right one
        int col = L->cols - 1 - i % L->cols;
        s->card = mk_obj(s_grid, col * (L->w + GRID_GAP), (i / L->cols) * (L->h + GRID_GAP), L->w, L->h);
        lv_obj_add_flag(s->card, LV_OBJ_FLAG_CLICKABLE);
        show(s->card, false);
        lv_obj_set_style_radius(s->card, 16, 0);
        border(s->card, 0xFFFFFF, 0);
        lv_obj_set_style_border_post(s->card, true, 0);
        lv_obj_set_style_border_width(s->card, 3, LV_STATE_PRESSED);
        lv_obj_add_event_cb(s->card, card_click, LV_EVENT_CLICKED, s);

        int cx = L->w - L->cover;
        s->art.img = lv_image_create(s->card);
        s->ph = mk_label(s->card, "", &gd_font_32, C_TEXT);
        lv_obj_set_size(s->ph, L->cover, 40);
        lv_obj_set_pos(s->ph, cx, L->cover / 2 - 20);
        lv_obj_set_style_text_align(s->ph, LV_TEXT_ALIGN_CENTER, 0);

        const lv_font_t *tf = &gd_font_16, *pf = &gd_font_32, *of = &gd_font_16, *cf = &gd_font_14;
        int tx = 12, tw = cx - 14;
        int chip_h = 22, title_y = 38, title_h = 62, price_y = 104, price_h = 40;
        int title_x = tx, title_w = tw;
        if (s_view == VIEW_2X3) {
            tf = &gd_font_20; of = &gd_font_20; cf = &gd_font_16;
            chip_h = 26; title_y = 160; title_h = 56; price_y = 100;
            title_w = L->w - 28; title_x = 14;
        } else if (s_view == VIEW_2X2) {
            tf = &gd_font_24; pf = &gd_font_48; of = &gd_font_24; cf = &gd_font_20;
            chip_h = 32; title_y = 54; title_h = 96; price_y = 160; price_h = 58;
            tx = 16; tw = cx - 20; title_x = tx; title_w = tw;
        }
        s->chip = mk_chip(s->card, 0, 10, chip_h, cf, &s->chip_l);
        lv_obj_align(s->chip, LV_ALIGN_TOP_RIGHT, -(L->cover + 4), 10);
        s->title = mk_text(s->card, title_x, title_y, title_w, title_h, "", tf, C_TEXT, false);
        s->price = mk_text(s->card, tx, price_y, tw, price_h, "", pf, C_TEXT, false);
        s->old = mk_text(s->card, tx, 0, tw, lv_font_get_line_height(of), "", of, C_MUTED, false);
        lv_obj_set_style_text_align(s->old, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_style_text_decor(s->old, LV_TEXT_DECOR_STRIKETHROUGH, 0);
        // Regular view: beside the price. Larger views: above / beside with room.
        lv_obj_set_y(s->old, s_view == VIEW_2X3 ? price_y - 26 : price_y + price_h - lv_font_get_line_height(of) - 6);
        if (s_view == VIEW_2X3) {
            lv_obj_set_style_text_align(s->old, LV_TEXT_ALIGN_RIGHT, 0);
        }

        s->off = mk_chip(s->card, 0, 0, chip_h + 6, s_view == VIEW_2X2 ? &gd_font_24 : &gd_font_20, &s->off_l);
        lv_obj_set_style_bg_color(s->off, lv_color_hex(C_AMBER), 0);
        lv_obj_set_style_pad_hor(s->off, 8, 0);
        lv_obj_set_style_radius(s->off, 8, 0);
        lv_obj_set_style_text_color(s->off_l, lv_color_hex(C_INK), 0);
        lv_obj_align(s->off, LV_ALIGN_TOP_RIGHT, -8, 8);
    }
}

static void fill_slot(int i, int32_t id)
{
    const layout_t *L = &LAYOUTS[s_view];
    slot_t *s = &s_slot[i];
    static gd_game_t g;     // LVGL task only; too large for comfort on the stack
    if (!id || !get_game(id, &g)) {
        s->id = 0;
        show(s->card, false);
        return;
    }
    s->id = id;
    s->has_cover = g.cover_loaded;
    uint32_t tint = cover_tint(&g);
    if (s_card_px) {
        bake_opt_t o = {
            .w = L->w, .h = L->h, .size = L->cover, .fade_l = L->cover / 3,
            .fade_b = L->h > L->cover ? 36 : 0, .rad = 16,
            .left = C_CARD, .tint = tint, .corner = C_BG, .light = 256,
        };
        bake(&s->art, s_card_px + i * L->w * L->h, &g, &o);
    }
    show(s->ph, !g.cover_loaded);
    lv_label_set_text(s->ph, gd_console_name(g.console));
    set_chip(s->chip, s->chip_l, g.console);
    show(s->chip, g.cover_loaded);      // without a cover the console name is already the picture
    set_title(s->title, g.title, lv_obj_get_style_text_font(s->title, 0), lv_obj_get_style_width(s->title, 0));
    char p[24];
    fmt_price(g.price, p, sizeof(p));
    lv_label_set_text(s->price, p);
    lv_obj_set_style_text_color(s->price, lv_color_hex(on_sale(&g) ? C_AMBER : C_TEXT), 0);
    set_sale(s->old, s->off, s->off_l, &g);
    show(s->card, true);
}

static int per_page(void)
{
    return s_kb_open ? LAYOUTS[s_view].cols : LAYOUTS[s_view].cols * LAYOUTS[s_view].rows;
}

static int page_count(void)
{
    int n = (s_list_n + per_page() - 1) / per_page();
    return n < 1 ? 1 : n;
}

static lv_timer_t *s_fill_timer;
static int s_fill_next;
static uint32_t s_fill_t0;

static void fill_step(lv_timer_t *t)
{
    int k = s_page * per_page() + s_fill_next;
    if (s_fill_next < per_page() && k < s_list_n) {
        fill_slot(s_fill_next++, s_list[k]);
        return;
    }
    lv_timer_pause(t);
    ESP_LOGI(TAG, "page %d ready in %u ms", s_page + 1, (unsigned)(gd_now_ms() - s_fill_t0));
}

static void fill_page(void)
{
    int pages = page_count(), pp = per_page();
    s_page = LV_CLAMP(0, s_page, pages - 1);
    int total = LAYOUTS[s_view].cols * LAYOUTS[s_view].rows;
    for (int i = 0; i < total; i++) {
        s_slot[i].id = 0;       // a card that is about to change must not open the old game
        if (i >= pp || s_page * pp + i >= s_list_n) {
            show(s_slot[i].card, false);
        }
    }
    s_fill_next = 0;
    s_fill_t0 = gd_now_ms();
    lv_timer_resume(s_fill_timer);
    show(s_empty, s_list_n == 0);
    if (s_list_n == 0) {
        show(s_empty_btn, g_in_stock_count > 0);
        set_text(s_empty_l, g_in_stock_count > 0 ? "לא נמצאו משחקים שמתאימים לבחירה"
                          : (g_game_count > 0 ? "בודקים מה נמצא במלאי בסניף..." : "הקטלוג נטען..."));
    }

    bool nav = !s_kb_open;
    show(s_up, nav);
    show(s_down, nav);
    show(s_page_l, nav);
    show(s_pages_l, nav);
    show(s_track, nav);
    lv_obj_set_style_bg_color(s_up, lv_color_hex(s_page > 0 ? C_BLUE : C_CTRL), 0);
    lv_obj_set_style_bg_color(s_down, lv_color_hex(s_page < pages - 1 ? C_BLUE : C_CTRL), 0);
    lv_label_set_text_fmt(s_page_l, "%d", s_page + 1);
    lv_label_set_text_fmt(s_pages_l, "מתוך %d", pages);
    int th = LV_MAX(100 / pages, 10);
    lv_obj_set_height(s_thumb, th);
    lv_obj_set_y(s_thumb, pages > 1 ? s_page * (100 - th) / (pages - 1) : 0);
}

static void go_page(int delta)
{
    int p = LV_CLAMP(0, s_page + delta, page_count() - 1);
    if (p != s_page) {
        s_page = p;
        fill_page();
    }
}

static void page_click(lv_event_t *e)
{
    go_page((int)(intptr_t)lv_event_get_user_data(e));
}

static void swipe(lv_event_t *e)
{
    (void)e;
    lv_indev_t *in = lv_indev_active();
    if (!in) {
        return;
    }
    lv_dir_t d = lv_indev_get_gesture_dir(in);
    // Swiping up or towards the right brings the next page (RTL).
    if (d == LV_DIR_TOP || d == LV_DIR_RIGHT) {
        go_page(1);
    } else if (d == LV_DIR_BOTTOM || d == LV_DIR_LEFT) {
        go_page(-1);
    } else {
        return;
    }
    lv_indev_wait_release(in);
}

// ---- filters -----------------------------------------------------------------
static bool contains_ci(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        if (strncasecmp(hay, needle, n) == 0) {
            return true;
        }
    }
    return n == 0;
}

static int cmp_idx(const void *a, const void *b)
{
    const gd_game_t *x = &g_games[*(const int32_t *)a], *y = &g_games[*(const int32_t *)b];
    if (s_sort != SORT_NAME && x->price != y->price) {
        int px = x->price > 0 ? x->price : 1000000, py = y->price > 0 ? y->price : 1000000;
        if (x->price <= 0 || y->price <= 0) {
            return px - py;     // unknown prices last in both directions
        }
        return s_sort == SORT_CHEAP ? px - py : py - px;
    }
    int t = strcasecmp(x->title, y->title);
    return t ? t : (x->id > y->id) - (x->id < y->id);
}

static void update_tabs(int sale_n)
{
    for (int i = 0; i < TAB_COUNT; i++) {
        int tab = i == 0 ? TAB_ALL : (i == 1 ? TAB_SALE : i - 2);
        int n = tab == TAB_ALL ? g_in_stock_count : (tab == TAB_SALE ? sale_n : g_console_counts[tab]);
        const char *name = tab == TAB_ALL ? "הכול" : (tab == TAB_SALE ? "מבצעים" : gd_console_name((gd_console_t)tab));
        uint32_t col = tab == TAB_ALL ? C_RED : (tab == TAB_SALE ? C_AMBER : gd_console_color((gd_console_t)tab));
        bool on = s_tab == tab;
        bool dark = tab == TAB_SALE || tab == GD_CONSOLE_SWITCH2 || tab == GD_CONSOLE_XBOX;
        char t[48];
        snprintf(t, sizeof(t), "%s  %d", name, n);
        set_text(s_tab_l[i], t);
        lv_obj_set_style_bg_color(s_tab_btn[i], lv_color_hex(on ? col : C_CTRL), 0);
        lv_obj_set_style_border_color(s_tab_btn[i], lv_color_hex(col), 0);
        lv_obj_set_style_text_color(s_tab_l[i], lv_color_hex(on && dark ? C_INK : C_TEXT), 0);
        show(s_tab_btn[i], tab != TAB_SALE || sale_n > 0);
    }
}

static void apply_filters(bool keep_page)
{
    int sale_n = 0;
    data_lock();
    s_list_n = 0;
    for (int i = 0; g_games && i < g_game_count; i++) {
        if (g_games[i].in_stock && on_sale(&g_games[i])) {
            sale_n++;
        }
    }
    if (s_tab == TAB_SALE && sale_n == 0) {
        s_tab = TAB_ALL;        // the last sale ended while it was open
    }
    for (int i = 0; g_games && i < g_game_count; i++) {
        const gd_game_t *g = &g_games[i];
        if (!g->in_stock) {
            continue;
        }
        if (s_search_open) {
            if (!contains_ci(g->title, s_query)) {
                continue;       // search looks through all consoles
            }
        } else if (s_tab == TAB_SALE ? !on_sale(g) : (s_tab >= 0 && (int)g->console != s_tab)) {
            continue;
        }
        if (s_budget && (g->price < BUDGET_MIN[s_budget] || g->price > BUDGET_MAX[s_budget])) {
            continue;
        }
        s_list[s_list_n++] = i;
    }
    qsort(s_list, (size_t)s_list_n, sizeof(s_list[0]), cmp_idx);
    for (int i = 0; i < s_list_n; i++) {
        s_list[i] = g_games[s_list[i]].id;
    }
    data_unlock();

    if (!keep_page) {
        s_page = 0;
    }
    update_tabs(sale_n);
    char t[64];
    snprintf(t, sizeof(t), I_TAG "  %s", s_budget ? BUDGET_NAMES[s_budget] : "תקציב");
    set_text(s_budget_l, t);
    lv_obj_set_style_bg_color(s_budget_btn, lv_color_hex(s_budget ? C_BLUE : C_CTRL), 0);
    snprintf(t, sizeof(t), I_SORT "  %s", SORT_NAMES[s_sort]);
    set_text(s_sort_l, t);
    if (s_list_n == 1) {
        snprintf(t, sizeof(t), "נמצא משחק אחד");
    } else {
        snprintf(t, sizeof(t), "נמצאו %d משחקים", s_list_n);
    }
    set_text(s_result_l, t);
    fill_page();
}

static void tab_click(lv_event_t *e)
{
    s_tab = (int)(intptr_t)lv_event_get_user_data(e);
    apply_filters(false);
}

static void set_view(view_mode_t v)
{
    static const char *next[VIEW_MODE_COUNT] = {I_ZOOM "  הגדלה", I_ZOOM "  עוד הגדלה", I_ZOOM "  רגיל"};
    if (v < VIEW_3X3 || v >= VIEW_MODE_COUNT) {
        v = VIEW_3X3;
    }
    int first = s_page * per_page();
    s_view = v;
    s_page = first / per_page();        // stay near the same games
    set_text(s_zoom_l, next[v]);
    build_slots();
    fill_page();
    ESP_LOGI(TAG, "view mode %d", (int)v);
}

static void note_search(void)
{
    if (!s_search_open || strlen(s_query) < 3) {
        return;
    }
    s_searches++;
    if (s_list_n > 0 || s_budget) {
        return;
    }
    int k = 0;
    while (k < MISS_MAX - 1 && s_miss[k].n && strcmp(s_miss[k].q, s_query) != 0) {
        k++;
    }
    int n = strcmp(s_miss[k].q, s_query) == 0 ? s_miss[k].n + 1 : 1;
    memmove(&s_miss[1], &s_miss[0], (size_t)k * sizeof(s_miss[0]));     // latest first
    snprintf(s_miss[0].q, sizeof(s_miss[0].q), "%s", s_query);
    s_miss[0].n = n;
}

static void set_search(bool open, bool kb)
{
    if (!open) {
        note_search();
    }
    if (kb && s_view != VIEW_3X3) {
        set_view(VIEW_3X3);     // one full row of results fits above the keyboard
    }
    if (open != s_search_open) {
        s_query[0] = 0;
    }
    s_search_open = open;
    s_kb_open = open && kb;
    show(s_searchbar, open);
    show(s_tabs, !open);
    show(s_kb, s_kb_open);
    lv_obj_set_style_bg_color(s_search_btn, lv_color_hex(open ? C_BLUE : C_CTRL), 0);
    lv_label_set_text_fmt(s_query_l, "%s%s", s_query, s_kb_open ? "_" : "");
    apply_filters(false);
}

static void zoom_click(lv_event_t *e)
{
    (void)e;
    if (s_kb_open) {
        set_search(true, false);
    }
    set_view((view_mode_t)((s_view + 1) % VIEW_MODE_COUNT));
}

static void reset_filters(lv_event_t *e)
{
    (void)e;
    s_tab = TAB_ALL;
    s_sort = SORT_CHEAP;
    s_budget = 0;
    set_search(false, false);
}

// ---- search ------------------------------------------------------------------
// Titles are stored in Latin letters only (see clean_title), so is the keyboard.
static const char *KB_MAP[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    "A", "S", "D", "F", "G", "H", "J", "K", "L", I_BKSP, "\n",
    "Z", "X", "C", "V", "B", "N", "M", "רווח", "הצגה", ""};

static void kb_click(lv_event_t *e)
{
    lv_obj_t *kb = lv_event_get_target_obj(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(kb);
    const char *k = id == LV_BUTTONMATRIX_BUTTON_NONE ? NULL : lv_buttonmatrix_get_button_text(kb, id);
    if (!k) {
        return;
    }
    size_t n = strlen(s_query);
    if (strcmp(k, "הצגה") == 0) {
        s_kb_open = false;
        show(s_kb, false);
    } else if (strcmp(k, I_BKSP) == 0) {
        if (n) {
            s_query[n - 1] = 0;
        }
    } else if (n + 1 < sizeof(s_query)) {
        bool space = strcmp(k, "רווח") == 0;
        if (space && n == 0) {
            return;
        }
        s_query[n] = space ? ' ' : (char)tolower((unsigned char)k[0]);
        s_query[n + 1] = 0;
    }
    lv_label_set_text_fmt(s_query_l, "%s%s", s_query, s_kb_open ? "_" : "");
    apply_filters(false);
}

static void search_click(lv_event_t *e)
{
    (void)e;
    set_search(!s_search_open, true);
}

static void query_click(lv_event_t *e)
{
    (void)e;
    if (!s_kb_open) {
        set_search(true, true);
    }
}

static void search_close(lv_event_t *e)
{
    (void)e;
    set_search(false, false);
}

// ---- option popup (budget / sort) ---------------------------------------------
static bool s_popup_sort;

static void popup_close(lv_event_t *e)
{
    (void)e;
    if (s_popup) {
        lv_obj_delete_async(s_popup);
        s_popup = NULL;
    }
}

static void popup_pick(lv_event_t *e)
{
    int v = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_popup_sort) {
        s_sort = (sort_t)v;
    } else {
        s_budget = v;
    }
    popup_close(NULL);
    apply_filters(false);
}

static lv_obj_t *mk_overlay(lv_event_cb_t close_cb)
{
    lv_obj_t *o = mk_obj(s_scr, 0, 0, GD_W, GD_H);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (close_cb) {
        lv_obj_add_event_cb(o, close_cb, LV_EVENT_CLICKED, NULL);
    }
    return o;
}

static void popup_open(lv_event_t *e)
{
    s_popup_sort = (bool)(intptr_t)lv_event_get_user_data(e);
    int n = s_popup_sort ? SORT_COUNT : BUDGET_COUNT;
    int cur = s_popup_sort ? (int)s_sort : s_budget;
    lv_obj_t *anchor = s_popup_sort ? s_sort_btn : s_budget_btn;
    popup_close(NULL);
    s_popup = mk_overlay(popup_close);
    // Opens under its button, like a menu; no dimming, so only this area redraws.
    lv_obj_t *p = mk_obj(s_popup, lv_obj_get_x(anchor), HEAD_H - 2, lv_obj_get_width(anchor) + 40, 16 + n * 62);
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);
    fill(p, 0x101823, 18);
    border(p, 0x4B6584, 2);
    for (int i = 0; i < n; i++) {
        mk_btn(p, 8, 8 + i * 62, lv_obj_get_width(anchor) + 20, 54, i == cur ? C_BLUE : C_CTRL, 12,
               s_popup_sort ? SORT_NAMES[i] : BUDGET_NAMES[i], &gd_font_20, popup_pick,
               (void *)(intptr_t)i, NULL);
    }
}

// ---- game details ------------------------------------------------------------
// The bundled descriptions are 440x72 bitmaps (light text on a dark box). Turn
// one into an alpha mask at display size, so the text sits on any background,
// and push every line to the right edge, where Hebrew lines start.
static void bake_desc(void)
{
    if (!g_desc_buf || !s_desc_a8) {
        return;
    }
    const uint16_t *src = (const uint16_t *)g_desc_buf;
    uint8_t *a = s_desc_a8 + DESC_W * DESC_H;       // scratch, kept out of internal RAM
    static int8_t ink[GD_DESC_H];
    int bg = g6(src[0]), fg = bg + 8;
    for (int i = 0; i < GD_DESC_W * GD_DESC_H; i++) {
        fg = LV_MAX(fg, g6(src[i]));
    }
    memset(a, 0, GD_DESC_W * GD_DESC_H);
    for (int y = 0; y < GD_DESC_H; y++) {
        ink[y] = 0;
        for (int x = 0; x < GD_DESC_W; x++) {
            if (g6(src[y * GD_DESC_W + x]) > bg + 6) {
                ink[y] = 1;
                break;
            }
        }
    }
    for (int y = 0; y < GD_DESC_H;) {
        if (!ink[y]) {
            y++;
            continue;
        }
        int end = y, right = 0;
        while (end < GD_DESC_H && ink[end]) {
            for (int x = GD_DESC_W - 1; x > right; x--) {
                if (g6(src[end * GD_DESC_W + x]) > bg + 6) {
                    right = x;
                }
            }
            end++;
        }
        int shift = LV_MAX(GD_DESC_W - 3 - right, 0);   // keep the soft edge of the last letter
        for (int yy = y; yy < end; yy++) {
            for (int x = 0; x <= right + 2 && x + shift < GD_DESC_W; x++) {
                int v = (g6(src[yy * GD_DESC_W + x]) - bg) * 255 / (fg - bg);
                a[yy * GD_DESC_W + x + shift] = (uint8_t)LV_CLAMP(0, v, 255);
            }
        }
        y = end;
    }
    for (int y = 0; y < DESC_H; y++) {
        int sy = y * ((GD_DESC_H - 1) * 256 / (DESC_H - 1)), y0 = sy >> 8, fy = sy & 255;
        int y1 = LV_MIN(y0 + 1, GD_DESC_H - 1);
        for (int x = 0; x < DESC_W; x++) {
            int sx = x * ((GD_DESC_W - 1) * 256 / (DESC_W - 1)), x0 = sx >> 8, fx = sx & 255;
            int x1 = LV_MIN(x0 + 1, GD_DESC_W - 1);
            int t = a[y0 * GD_DESC_W + x0] * (256 - fx) + a[y0 * GD_DESC_W + x1] * fx;
            int u = a[y1 * GD_DESC_W + x0] * (256 - fx) + a[y1 * GD_DESC_W + x1] * fx;
            s_desc_a8[y * DESC_W + x] = (uint8_t)((t * (256 - fy) + u * fy) >> 16);
        }
    }
    set_dsc(&s_desc_dsc, s_desc_a8, LV_COLOR_FORMAT_A8, DESC_W, DESC_H, 1);
}

static void close_details(void)
{
    if (s_detail) {
        lv_obj_delete_async(s_detail);
        s_detail = NULL;
    }
    s_detail_id = 0;
    s_detail_stock = NULL;
    s_desc_img = NULL;
    s_desc_msg = NULL;
    s_desc_requested = false;
    s_desc_shown = false;
    s_hero.img = NULL;
    memset(s_sim, 0, sizeof(s_sim));
}

static void detail_close(lv_event_t *e)
{
    (void)e;
    close_details();
}

static void sim_click(lv_event_t *e)
{
    open_details((int32_t)(intptr_t)lv_event_get_user_data(e));
}

// Same console, closest price
static int find_similar(const gd_game_t *g, int32_t *out)
{
    int best[SIMILAR], n = 0;
    data_lock();
    for (int i = 0; g_games && i < g_game_count; i++) {
        const gd_game_t *o = &g_games[i];
        if (!o->in_stock || o->id == g->id || o->console != g->console || o->price <= 0) {
            continue;
        }
        int d = abs(o->price - g->price), k = n;
        while (k > 0 && best[k - 1] > d) {
            k--;
        }
        if (k >= SIMILAR) {
            continue;
        }
        if (n < SIMILAR) {
            n++;
        }
        for (int m = n - 1; m > k; m--) {
            best[m] = best[m - 1];
            out[m] = out[m - 1];
        }
        best[k] = d;
        out[k] = o->id;
    }
    data_unlock();
    return n;
}

static void note_view(int32_t id)
{
    int low = 0;
    s_opened++;
    for (int i = 0; i < VIEWS_MAX; i++) {
        if (s_views[i].id == id) {
            s_views[i].n++;
            return;
        }
        if (s_views[i].n < s_views[low].n) {
            low = i;
        }
    }
    s_views[low].id = id;       // a full table drops its least viewed game
    s_views[low].n = 1;
}

// Opening a game moves its branch check to the front of the queue, so the answer
// can change while the page is open. Say so instead of keeping the old claim.
static void update_detail_stock(void)
{
    static gd_game_t g;
    char t[96];
    if (!s_detail_stock || !get_game(s_detail_id, &g)) {
        return;
    }
    unsigned ago = g.stock_checked_ms ? (unsigned)((gd_now_ms() - g.stock_checked_ms) / 60000) : 0;
    bool sure = !g_unverified || gd_stock_visible(&g.stock);
    if (g.in_stock && !sure) {
        snprintf(t, sizeof(t), "המלאי והמחיר לא אומתו, שאלו עובד");
    } else if (!g.in_stock) {
        snprintf(t, sizeof(t), "אזל כרגע מהמלאי בסניף חולון");
    } else if (g.stock_checked_ms && ago < 2) {
        snprintf(t, sizeof(t), "במלאי בסניף חולון, נבדק עכשיו");
    } else if (ago >= 2 && ago < 120) {
        snprintf(t, sizeof(t), "במלאי בסניף חולון, נבדק לפני %u דקות", ago);
    } else {
        snprintf(t, sizeof(t), "במלאי בסניף חולון");
    }
    if (strcmp(lv_label_get_text(s_detail_stock), t) != 0) {
        lv_label_set_text(s_detail_stock, t);
        lv_obj_set_style_text_color(s_detail_stock, lv_color_hex(g.in_stock && sure ? C_GREEN : C_AMBER), 0);
    }
}

static void open_details(int32_t id)
{
    static gd_game_t g, o;
    if (!get_game(id, &g)) {
        return;
    }
    close_details();
    s_detail_id = id;
    note_view(id);
    s_hero_cover = g.cover_loaded;
    uint32_t tint = cover_tint(&g);

    s_detail = mk_overlay(NULL);
    fill(s_detail, C_BG, 0);
    const int hx = GD_W - MAX_COVER - 36;
    if (s_back_px) {
        bake_gradient(s_back_px, GD_W, hx - 24, C_BG, tint);
        set_dsc(&s_back_dsc, s_back_px, LV_COLOR_FORMAT_RGB565, GD_W, 4, 2);
        lv_obj_t *back = lv_image_create(s_detail);
        lv_obj_set_size(back, GD_W, GD_H);
        lv_image_set_inner_align(back, LV_IMAGE_ALIGN_TILE);
        lv_image_set_src(back, &s_back_dsc);
    }

    s_hero.img = lv_image_create(s_detail);
    lv_obj_set_pos(s_hero.img, hx, 32);
    bake_opt_t bo = {.w = MAX_COVER, .h = MAX_COVER, .size = MAX_COVER, .rad = 22, .left = tint, .tint = tint,
                     .corner = tint, .light = 256};
    if (s_over_px) {
        bake(&s_hero, s_over_px, &g, &bo);
    }
    if (!g.cover_loaded) {
        lv_obj_t *ph = mk_label(s_detail, gd_console_name(g.console), &gd_font_32, C_TEXT);
        lv_obj_align_to(ph, s_hero.img, LV_ALIGN_CENTER, 0, 0);
    }

    mk_btn(s_detail, 28, 28, 132, 56, C_CTRL, 16, I_CLOSE "  חזרה", &gd_font_20, detail_close, NULL, NULL);

    const int tx = 28, tw = hx - 28 - 30;
    lv_obj_t *cl, *chip = mk_chip(s_detail, 0, 0, 32, &gd_font_20, &cl);
    set_chip(chip, cl, g.console);
    lv_obj_align(chip, LV_ALIGN_TOP_RIGHT, -(GD_W - hx + 30), 34);
    s_detail_stock = mk_text(s_detail, 170, 36, hx - 30 - 170 - 104, 28, "", &gd_font_20, C_GREEN, true);
    update_detail_stock();
    set_title(mk_text(s_detail, tx, 80, tw, 80, "", &gd_font_32, C_TEXT, false), g.title, &gd_font_32, tw);

    char p[24];
    fmt_price(g.price, p, sizeof(p));
    lv_obj_t *price = mk_label(s_detail, p, &gd_font_48, on_sale(&g) ? C_AMBER : C_TEXT);
    lv_obj_align(price, LV_ALIGN_TOP_RIGHT, -(GD_W - hx + 30), 164);
    if (on_sale(&g)) {
        lv_obj_t *old = mk_label(s_detail, "", &gd_font_24, C_MUTED), *ol;
        lv_obj_set_style_text_decor(old, LV_TEXT_DECOR_STRIKETHROUGH, 0);
        lv_obj_t *off = mk_chip(s_detail, 0, 0, 36, &gd_font_24, &ol);
        lv_obj_set_style_bg_color(off, lv_color_hex(C_AMBER), 0);
        lv_obj_set_style_radius(off, 10, 0);
        lv_obj_set_style_text_color(ol, lv_color_hex(C_INK), 0);
        set_sale(old, off, ol, &g);
        lv_obj_align_to(old, price, LV_ALIGN_OUT_LEFT_MID, -18, 0);
        lv_obj_align_to(off, old, LV_ALIGN_OUT_LEFT_MID, -18, 0);
    }

    s_desc_img = lv_image_create(s_detail);
    lv_obj_set_pos(s_desc_img, hx - 30 - DESC_W, 236);
    lv_obj_set_style_image_recolor(s_desc_img, lv_color_hex(0xDCE5F0), 0);
    lv_obj_set_style_image_recolor_opa(s_desc_img, LV_OPA_COVER, 0);
    show(s_desc_img, false);
    s_desc_msg = mk_text(s_detail, tx, 244, tw, 28, "טוען תיאור...", &gd_font_20, C_MUTED, true);

    int32_t sim[SIMILAR];
    int n = find_similar(&g, sim);
    if (n) {
        mk_text(s_detail, GD_W - 36 - 500, 340, 500, 28, "עוד משחקים במחיר דומה", &gd_font_20, C_TEXT, true);
    }
    uint16_t *px = s_over_px ? s_over_px + MAX_COVER * MAX_COVER : NULL;
    const int cw = 180, gap = 14;
    for (int i = 0; i < n; i++) {
        if (!get_game(sim[i], &o)) {
            continue;
        }
        lv_obj_t *c = mk_obj(s_detail, GD_W - 36 - cw - i * (cw + gap), 376, cw, 200);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        fill(c, C_CARD, 16);
        border(c, 0xFFFFFF, 0);
        lv_obj_set_style_border_width(c, 3, LV_STATE_PRESSED);
        lv_obj_add_event_cb(c, sim_click, LV_EVENT_CLICKED, (void *)(intptr_t)o.id);
        s_sim[i].img = lv_image_create(c);
        lv_obj_set_pos(s_sim[i].img, (cw - 96) / 2, 12);
        uint32_t st = cover_tint(&o);
        bake_opt_t so = {.w = 96, .h = 96, .size = 96, .rad = 12, .left = st, .tint = st,
                         .corner = C_CARD, .light = 256};
        if (px) {
            bake(&s_sim[i], px + i * 96 * 96, &o, &so);
        }
        lv_obj_t *t = mk_text(c, 8, 116, cw - 16, 22, o.title, &gd_font_16, C_TEXT, false);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        fmt_price(o.price, p, sizeof(p));
        lv_obj_t *pl = mk_text(c, 8, 146, cw - 16, 40, p, &gd_font_32, on_sale(&o) ? C_AMBER : C_TEXT, false);
        lv_obj_set_style_text_align(pl, LV_TEXT_ALIGN_CENTER, 0);
    }
}

static void update_detail(void)
{
    if (!s_detail) {
        return;
    }
    update_detail_stock();
    if (!s_desc_requested) {
        s_desc_requested = true;
        gd_net_request_desc(s_detail_id);
    }
    if (s_desc_shown) {
        return;
    }
    if (g_desc_ready_id == s_detail_id && s_desc_a8) {
        bake_desc();
        lv_image_set_src(s_desc_img, &s_desc_dsc);
        show(s_desc_img, true);
        show(s_desc_msg, false);
        s_desc_shown = true;
    } else if (g_desc_failed_id == s_detail_id) {
        set_text(s_desc_msg, "אין כרגע תיאור למשחק הזה");
    }
}

// ---- welcome screen ----------------------------------------------------------
// Games for the spotlight: the biggest discounts, then whatever has a cover.
static void welcome_pick(void)
{
    int off[WELCOME_POOL];
    s_wel_n = 0;
    data_lock();
    for (int i = 0; g_games && i < g_game_count; i++) {
        const gd_game_t *g = &g_games[i];
        if (!g->in_stock || !g->cover_loaded) {
            continue;
        }
        int d = on_sale(g) ? (g->old_price - g->price) * 100 / g->old_price : 0, k = s_wel_n;
        while (k > 0 && off[k - 1] < d) {
            k--;
        }
        if (k >= WELCOME_POOL) {
            continue;
        }
        if (s_wel_n < WELCOME_POOL) {
            s_wel_n++;
        }
        for (int m = s_wel_n - 1; m > k; m--) {
            off[m] = off[m - 1];
            s_wel_pool[m] = s_wel_pool[m - 1];
        }
        off[k] = d;
        s_wel_pool[k] = g->id;
    }
    data_unlock();
}

static void welcome_fill(void)
{
    static gd_game_t g;
    uint16_t *px = s_over_px;
    uint32_t tint = C_HEAD;
    int32_t mid = s_wel_n ? s_wel_pool[(s_wel_first + WELCOME_N / 2) % s_wel_n] : 0;
    bool have = mid && get_game(mid, &g);
    if (have) {
        tint = cover_tint(&g);
        set_text(s_wel_title, g.title);
        char p[24];
        fmt_price(g.price, p, sizeof(p));
        lv_label_set_text(s_wel_price, p);
        lv_obj_set_style_text_color(s_wel_price, lv_color_hex(on_sale(&g) ? C_AMBER : C_TEXT), 0);
        set_sale(s_wel_old, s_wel_off, s_wel_off_l, &g);
        lv_obj_align(s_wel_price, LV_ALIGN_TOP_MID, 0, 416);
        lv_obj_align_to(s_wel_old, s_wel_price, LV_ALIGN_OUT_LEFT_MID, -20, 0);
        lv_obj_align_to(s_wel_off, s_wel_price, LV_ALIGN_OUT_RIGHT_MID, 20, 0);
    }
    show(s_wel_title, have);
    show(s_wel_price, have);
    if (!have) {
        show(s_wel_old, false);
        show(s_wel_off, false);
    }
    if (s_back_px) {            // a soft spotlight in the colour of the middle cover
        rgb_t t = rgb_of(tint), b = rgb_of(C_BG);
        for (int x = 0; x < GD_W; x++) {
            int a = 256 - abs(x - GD_W / 2) * 256 / (GD_W / 2);
            rgb_t c = mix(t, b, a * a / 256);
            for (int y = 0; y < 4; y++) {
                s_back_px[y * GD_W + x] = dither565(c, x, y);
            }
        }
        set_dsc(&s_back_dsc, s_back_px, LV_COLOR_FORMAT_RGB565, GD_W, 4, 2);
        lv_image_set_src(s_wel_back, &s_back_dsc);
        lv_obj_invalidate(s_wel_back);
    }
    for (int i = 0; i < WELCOME_N; i++) {
        int32_t id = i < s_wel_n ? s_wel_pool[(s_wel_first + i) % s_wel_n] : 0;
        if (s_wel_n && s_wel_n < WELCOME_N) {
            id = i == WELCOME_N / 2 ? mid : 0;
        }
        s_wel_id[i] = id;
        show(s_wel[i].img, id != 0);
        if (px && id && get_game(id, &g)) {
            int cx = lv_obj_get_style_x(s_wel[i].img, 0) + WEL_SIZE[i] / 2;
            int a = 256 - abs(cx - GD_W / 2) * 256 / (GD_W / 2);
            rgb_t c = mix(rgb_of(tint), rgb_of(C_BG), a * a / 256);
            uint32_t back = ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | (uint32_t)c.b;
            bake_opt_t o = {.w = WEL_SIZE[i], .h = WEL_SIZE[i], .size = WEL_SIZE[i], .rad = 18, .left = back,
                            .tint = back, .corner = back, .light = WEL_LIGHT[i],
                            .back = s_back_px, .back_x = cx - WEL_SIZE[i] / 2,
                            .back_y = lv_obj_get_style_y(s_wel[i].img, 0)};
            bake(&s_wel[i], px, &g, &o);
        }
        px = px ? px + WEL_SIZE[i] * WEL_SIZE[i] : NULL;
    }
    if (g_unverified) {
        lv_label_set_text(s_wel_count, "המלאי והמחירים לא אומתו");
    } else {
        lv_label_set_text_fmt(s_wel_count, "%d משחקים במלאי בסניף", g_in_stock_count);
    }
    lv_obj_set_style_text_color(s_wel_count, lv_color_hex(g_unverified ? C_AMBER : C_MUTED), 0);
    s_wel_at = lv_tick_get();
}

static void welcome_close(lv_event_t *e)
{
    (void)e;
    s_visits++;
    show(s_welcome, false);
}

static void welcome_game(lv_event_t *e)
{
    int32_t id = s_wel_id[(int)(intptr_t)lv_event_get_user_data(e)];
    welcome_close(NULL);
    if (id) {
        open_details(id);
    }
}

static void build_welcome(void)
{
    static const int cx[WELCOME_N] = {112, 288, 512, 736, 912};
    s_welcome = mk_overlay(welcome_close);
    fill(s_welcome, C_BG, 0);
    s_wel_back = lv_image_create(s_welcome);
    lv_obj_set_size(s_wel_back, GD_W, GD_H);
    lv_image_set_inner_align(s_wel_back, LV_IMAGE_ALIGN_TILE);
    lv_obj_t *logo = mk_obj(s_welcome, 912, 24, 88, 56);
    fill(logo, C_RED, 16);
    lv_obj_center(mk_label(logo, "BUG", &gd_font_32, 0xFFFFFF));
    s_wel_count = mk_text(s_welcome, 24, 40, 300, 28, "", &gd_font_20, C_MUTED, true);
    lv_obj_set_style_text_align(s_wel_count, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_t *t = mk_label(s_welcome, "מה משחקים היום?", &gd_font_48, C_TEXT);
    lv_obj_set_style_base_dir(t, LV_BASE_DIR_RTL, 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 28);
    for (int i = 0; i < WELCOME_N; i++) {
        s_wel[i].img = lv_image_create(s_welcome);
        lv_obj_set_pos(s_wel[i].img, cx[i] - WEL_SIZE[i] / 2, 232 - WEL_SIZE[i] / 2);
        lv_obj_add_flag(s_wel[i].img, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_wel[i].img, welcome_game, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    s_wel_title = mk_text(s_welcome, 162, 372, 700, 40, "", &gd_font_32, C_TEXT, false);
    lv_obj_set_style_text_align(s_wel_title, LV_TEXT_ALIGN_CENTER, 0);
    s_wel_price = mk_label(s_welcome, "", &gd_font_48, C_TEXT);
    s_wel_old = mk_label(s_welcome, "", &gd_font_24, C_MUTED);
    lv_obj_set_style_text_decor(s_wel_old, LV_TEXT_DECOR_STRIKETHROUGH, 0);
    s_wel_off = mk_chip(s_welcome, 0, 0, 40, &gd_font_24, &s_wel_off_l);
    lv_obj_set_style_bg_color(s_wel_off, lv_color_hex(C_AMBER), 0);
    lv_obj_set_style_radius(s_wel_off, 10, 0);
    lv_obj_set_style_text_color(s_wel_off_l, lv_color_hex(C_INK), 0);
    lv_obj_t *b = mk_obj(s_welcome, 352, 502, 320, 70);
    fill(b, C_RED, 35);
    lv_obj_t *bl = mk_label(b, "געו כדי להתחיל", &gd_font_32, 0xFFFFFF);
    lv_obj_set_style_base_dir(bl, LV_BASE_DIR_RTL, 0);
    lv_obj_center(bl);
    show(s_welcome, false);
}

static bool welcome_visible(void)
{
    return s_welcome && !lv_obj_has_flag(s_welcome, LV_OBJ_FLAG_HIDDEN);
}

static void welcome_open(void)
{
    popup_close(NULL);
    close_details();
    show(s_staff, false);
    reset_filters(NULL);
    if (s_view != VIEW_3X3) {
        set_view(VIEW_3X3);
    }
    s_wel_first = 0;
    welcome_pick();
    if (s_wel_n >= WELCOME_N) {
        s_wel_first = s_wel_n - WELCOME_N / 2;  // start with the best deal in the middle
    }
    welcome_fill();
    lv_obj_move_foreground(s_welcome);
    show(s_welcome, true);
}

// ---- manager screen (hold the BUG logo for two seconds) ---------------------------
static void staff_update(void)
{
    if (!s_staff || lv_obj_has_flag(s_staff, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    static gd_game_t g;
    char t[256];
    int sales = 0;
    data_lock();
    for (int i = 0; g_games && i < g_game_count; i++) {
        sales += g_games[i].in_stock && on_sale(&g_games[i]);
    }
    data_unlock();
    const int stat[4] = {s_visits, s_opened, s_searches, sales};
    for (int i = 0; i < 4; i++) {
        snprintf(t, sizeof(t), "%d", stat[i]);
        set_text(s_stat_l[i], t);
    }

    bool used[VIEWS_MAX] = {false};
    int most = 0;
    for (int r = 0; r < TOP_N; r++) {
        int b = -1;
        for (int i = 0; i < VIEWS_MAX; i++) {
            if (!used[i] && s_views[i].n > 0 && (b < 0 || s_views[i].n > s_views[b].n)) {
                b = i;
            }
        }
        bool on = b >= 0 && get_game(s_views[b].id, &g);
        if (b >= 0) {
            used[b] = true;
        }
        show(s_top_l[r], on || r == 0);
        show(s_top_n[r], on);
        show(s_top_bar[r], on);
        if (on) {
            most = most ? most : s_views[b].n;
            set_text(s_top_l[r], g.title);
            snprintf(t, sizeof(t), "%d", s_views[b].n);
            set_text(s_top_n[r], t);
            int w = LV_MAX(400 * s_views[b].n / most, 8);
            lv_obj_set_width(s_top_bar[r], w);
            lv_obj_set_x(s_top_bar[r], 996 - w);
        } else if (r == 0) {
            set_text(s_top_l[0], "עוד לא נפתחו משחקים");
        }
    }
    for (int i = 0; i < MISS_MAX; i++) {
        t[0] = 0;
        if (s_miss[i].n) {
            snprintf(t, sizeof(t), s_miss[i].n > 1 ? "%s  (x%d)" : "%s", s_miss[i].q, s_miss[i].n);
        } else if (i == 0) {
            snprintf(t, sizeof(t), "אין כרגע");
        }
        set_text(s_miss_l[i], t);
    }

    unsigned up = (unsigned)(gd_now_ms() / 60000);
    snprintf(t, sizeof(t), "נספר מאז ההפעלה, לפני %u שעות ו-%u דקות\nרשת: %s, כתובת: %s, %s", up / 60, up % 60,
             g_status.wifi_connected ? (g_status.ssid[0] ? g_status.ssid : "Wi-Fi") : "לא מחובר לרשת",
             g_status.wifi_connected ? g_status.ip : "-",
             g_status.syncing ? "מסנכרן מול האתר" : (g_status.server_online ? "מעודכן מהאתר" : "מוצג מהזיכרון"));
    set_text(s_staff_l, t);
}

static void staff_close(lv_event_t *e)
{
    (void)e;
    show(s_staff, false);
}

static void sync_click(lv_event_t *e)
{
    (void)e;
    gd_net_request_sync();
    snprintf(g_status.note, sizeof(g_status.note), "Sync requested");
}

static void logo_press(lv_event_t *e)
{
    static uint32_t t0;
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        t0 = lv_tick_get();
    } else if (t0 && lv_tick_elaps(t0) >= 2000) {
        t0 = 0;
        lv_obj_move_foreground(s_staff);
        show(s_staff, true);
        staff_update();
        lv_indev_wait_release(lv_indev_active());
    }
}

static void build_staff(void)
{
    static const char *stat[4] = {"ביקורים", "משחקים שנפתחו", "חיפושים", "במבצע עכשיו"};
    static const uint32_t color[4] = {0x60A5FA, C_GREEN, 0xC084FC, C_AMBER};
    s_staff = mk_overlay(NULL);
    fill(s_staff, C_BG, 0);
    mk_text(s_staff, 500, 24, 496, 42, "מסך מנהל", &gd_font_32, C_TEXT, true);
    mk_btn(s_staff, 28, 16, 132, 56, C_CTRL, 16, I_CLOSE "  סגירה", &gd_font_20, staff_close, NULL, NULL);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *c = mk_obj(s_staff, 28 + (3 - i) * 245, 88, 233, 108);
        fill(c, C_CARD, 16);
        s_stat_l[i] = mk_text(c, 16, 6, 201, 58, "0", &gd_font_48, color[i], false);
        mk_text(c, 16, 70, 201, 28, stat[i], &gd_font_20, C_MUTED, true);
    }
    mk_text(s_staff, 496, 214, 500, 32, "המשחקים הנצפים ביותר", &gd_font_24, C_TEXT, true);
    for (int i = 0; i < TOP_N; i++) {
        int y = 256 + i * 48;
        s_top_l[i] = mk_text(s_staff, 496, y, 500, 24, "", &gd_font_20, C_TEXT, false);
        s_top_bar[i] = mk_obj(s_staff, 988, y + 28, 8, 10);
        fill(s_top_bar[i], C_BLUE, 5);
        s_top_n[i] = mk_text(s_staff, 496, y + 18, 90, 26, "", &gd_font_20, C_MUTED, false);
        lv_obj_set_style_text_align(s_top_n[i], LV_TEXT_ALIGN_LEFT, 0);
    }
    mk_text(s_staff, 28, 214, 420, 32, "חיפשו ולא מצאו", &gd_font_24, C_TEXT, true);
    for (int i = 0; i < MISS_MAX; i++) {
        s_miss_l[i] = mk_text(s_staff, 28, 262 + i * 44, 420, 32, "", &gd_font_24, C_AMBER, false);
    }
    s_staff_l = mk_text(s_staff, 280, 522, 716, 60, "", &gd_font_20, C_MUTED, true);
    mk_btn(s_staff, 28, 520, 222, 60, C_RED, 14, I_SYNC "  סנכרון עכשיו", &gd_font_20, sync_click, NULL, NULL);
    show(s_staff, false);
}

// ---- Wi-Fi setup ---------------------------------------------------------------
static void portal_cancel_click(lv_event_t *e)
{
    (void)e;
    gd_net_portal_stop();
}

static void build_portal(void)
{
    s_portal = mk_obj(lv_layer_top(), 0, 0, GD_W, GD_H);
    lv_obj_add_flag(s_portal, LV_OBJ_FLAG_CLICKABLE);
    fill(s_portal, C_BG, 0);
    lv_obj_t *p = mk_obj(s_portal, 192, 80, 640, 440);
    fill(p, 0x101823, 20);
    border(p, 0x4B6584, 2);
    mk_text(p, 36, 28, 568, 42, "חיבור לרשת Wi-Fi", &gd_font_32, C_TEXT, true);
    mk_text(p, 36, 92, 568, 28, "1. התחברו מהטלפון לרשת הזו:", &gd_font_20, C_MUTED, true);
    mk_text(p, 36, 124, 568, 34, GD_AP_SSID, &gd_font_24, C_TEXT, false);
    mk_text(p, 36, 164, 568, 28, "סיסמה: " GD_AP_PASS, &gd_font_20, C_GREEN, true);
    mk_text(p, 36, 218, 568, 28, "2. דף ההגדרה ייפתח מעצמו. אם לא, גלשו לכתובת:", &gd_font_20, C_MUTED, true);
    mk_text(p, 36, 250, 568, 34, "http://192.168.4.1", &gd_font_24, 0x60A5FA, false);
    s_portal_note = mk_text(p, 220, 368, 384, 28, "", &gd_font_16, C_MUTED, false);
    mk_btn(p, 36, 350, 160, 60, C_CTRL, 14, "ביטול", &gd_font_20, portal_cancel_click, NULL, NULL);
    show(s_portal, false);
}

static void update_portal(void)
{
    bool active = g_status.portal_active;
    if (active != s_last_portal_state) {
        s_last_portal_state = active;
        if (active && !s_portal) {
            build_portal();
        }
        if (active) {
            close_details();
        }
        show(s_portal, active);
        s_portal_shown = active;
    }
    if (active && s_portal_note) {
        set_text(s_portal_note, g_status.note[0] ? g_status.note : "Waiting for setup...");
    }
}

// ---- status --------------------------------------------------------------------
static void update_status(void)
{
    char t[96];
    uint32_t col = C_MUTED;
    if (g_status.syncing) {
        snprintf(t, sizeof(t), "מעדכן מחירים...");
        col = C_AMBER;
    } else if (g_status.last_sync_ms) {
        unsigned min = (unsigned)((gd_now_ms() - g_status.last_sync_ms) / 60000);
        if (min < 1) {
            snprintf(t, sizeof(t), "המחירים עודכנו עכשיו");
        } else if (min == 1) {
            snprintf(t, sizeof(t), "המחירים עודכנו לפני דקה");
        } else if (min < 120) {
            snprintf(t, sizeof(t), "המחירים עודכנו לפני %u דקות", min);
        } else {
            snprintf(t, sizeof(t), "המחירים עודכנו לפני %u שעות", min / 60);
        }
        col = min < 120 ? C_GREEN : C_AMBER;
    } else {
        snprintf(t, sizeof(t), "ממתין לעדכון מחירים");
    }
    static uint32_t last = 1;
    if (col != last) {
        last = col;
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(col), 0);
    }
    set_text(s_fresh_l, t);
    show(s_warn, g_unverified);
    staff_update();
}

static void refresh_covers(void)
{
    static gd_game_t g;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (s_slot[i].card && s_slot[i].id && !s_slot[i].has_cover &&
            get_game(s_slot[i].id, &g) && g.cover_loaded) {
            fill_slot(i, s_slot[i].id);
        }
    }
    if (s_detail && !s_hero_cover && get_game(s_detail_id, &g) && g.cover_loaded) {
        s_opened--;             // a redraw, not a new view
        for (int i = 0; i < VIEWS_MAX; i++) {
            s_views[i].n -= s_views[i].id == s_detail_id;
        }
        open_details(s_detail_id);
    }
}

static void ui_tick(lv_timer_t *t)
{
    (void)t;
    static uint32_t filtered_at;
    if (g_ui_catalog_dirty || lv_tick_elaps(filtered_at) >= 600000u) {     // also expires old discounts
        g_ui_catalog_dirty = false;
        filtered_at = lv_tick_get();
        apply_filters(true);    // a background sync must not throw a shopper to page 1
    }
    if (g_ui_covers_dirty) {
        g_ui_covers_dirty = false;
        refresh_covers();
    }
    update_status();
    update_detail();
    update_portal();
    if (s_portal_shown) {
        return;
    }
    if (welcome_visible()) {
        if (lv_tick_elaps(s_wel_at) >= WELCOME_STEP_MS) {
            welcome_pick();     // prices and stock may have changed meanwhile
            s_wel_first = s_wel_n ? (s_wel_first + 1) % s_wel_n : 0;
            welcome_fill();
        }
    } else if (g_in_stock_count > 0 && lv_display_get_inactive_time(NULL) >= IDLE_RESET_MS) {
        ESP_LOGI(TAG, "idle: reset filters and show the welcome screen");
        welcome_open();
    }
}

// ---- construction ---------------------------------------------------------------
static void build_header(void)
{
    lv_obj_t *h = mk_obj(s_scr, 0, 0, GD_W, HEAD_H);
    fill(h, C_HEAD, 0);

    lv_obj_t *logo = mk_obj(h, 936, 8, 72, 48);
    fill(logo, C_RED, 14);
    lv_obj_add_flag(logo, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(logo, logo_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(logo, logo_press, LV_EVENT_PRESSING, NULL);
    lv_obj_center(mk_label(logo, "BUG", &gd_font_24, 0xFFFFFF));

    mk_text(h, 700, 6, 224, 30, "קניון חולון", &gd_font_24, C_TEXT, true);
    s_dot = mk_obj(h, 914, 44, 9, 9);
    fill(s_dot, C_MUTED, 5);
    s_fresh_l = mk_text(h, 684, 38, 222, 20, "", &gd_font_14, C_MUTED, true);

    s_warn = mk_obj(h, 684, 6, 244, 52);
    fill(s_warn, C_AMBER, 12);
    mk_text(s_warn, 8, 3, 228, 26, "מלאי ומחיר לא אומתו", &gd_font_20, C_INK, true);
    mk_text(s_warn, 8, 29, 228, 20, "בדקו עם עובד הסניף", &gd_font_16, C_INK, true);
    show(s_warn, false);

    s_search_btn = mk_btn(h, 540, 8, 136, 48, C_CTRL, 14, I_SEARCH "  חיפוש", &gd_font_20, search_click, NULL, NULL);
    s_budget_btn = mk_btn(h, 352, 8, 180, 48, C_CTRL, 14, "", &gd_font_20, popup_open, (void *)0, &s_budget_l);
    s_sort_btn = mk_btn(h, 178, 8, 166, 48, C_CTRL, 14, "", &gd_font_20, popup_open, (void *)1, &s_sort_l);
    mk_btn(h, 8, 8, 162, 48, C_CTRL, 14, I_ZOOM "  הגדלה", &gd_font_20, zoom_click, NULL, &s_zoom_l);
}

static void build_bar(void)
{
    static const int w[TAB_COUNT] = {120, 140, 112, 104, 126, 136, 112};
    s_tabs = mk_obj(s_scr, 0, BAR_Y, GD_W, BAR_H);
    lv_obj_set_style_pad_hor(s_tabs, 16, 0);
    lv_obj_set_style_pad_column(s_tabs, 8, 0);
    lv_obj_set_style_base_dir(s_tabs, LV_BASE_DIR_RTL, 0);
    lv_obj_set_flex_flow(s_tabs, LV_FLEX_FLOW_ROW);
    for (int i = 0; i < TAB_COUNT; i++) {
        int tab = i == 0 ? TAB_ALL : (i == 1 ? TAB_SALE : i - 2);
        s_tab_btn[i] = mk_btn(s_tabs, 0, 0, w[i], BAR_H, C_CTRL, BAR_H / 2, "", &gd_font_20,
                              tab_click, (void *)(intptr_t)tab, &s_tab_l[i]);
        border(s_tab_btn[i], C_LINE, 2);
        lv_obj_set_style_base_dir(s_tab_btn[i], LV_BASE_DIR_LTR, 0);
        lv_obj_set_style_base_dir(s_tab_l[i], tab < 0 ? LV_BASE_DIR_RTL : LV_BASE_DIR_LTR, 0);
    }

    s_searchbar = mk_obj(s_scr, 0, BAR_Y, GD_W, BAR_H);
    lv_obj_t *box = mk_obj(s_searchbar, 340, 0, 668, BAR_H);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box, query_click, LV_EVENT_CLICKED, NULL);
    fill(box, C_CTRL, 14);
    border(box, C_BLUE, 2);
    lv_obj_align(mk_label(box, I_SEARCH, &gd_font_20, C_MUTED), LV_ALIGN_LEFT_MID, 16, 0);
    s_query_l = mk_label(box, "", &gd_font_24, C_TEXT);
    lv_obj_align(s_query_l, LV_ALIGN_LEFT_MID, 52, 0);
    s_result_l = mk_label(box, "", &gd_font_16, C_MUTED);
    lv_obj_set_style_base_dir(s_result_l, LV_BASE_DIR_RTL, 0);
    lv_obj_align(s_result_l, LV_ALIGN_RIGHT_MID, -16, 0);
    mk_btn(s_searchbar, 78, 0, 250, BAR_H, C_RED, 14, I_CLOSE "  סגירת החיפוש", &gd_font_20, search_close, NULL, NULL);
    show(s_searchbar, false);
}

static void build_nav(void)
{
    s_up = mk_btn(s_scr, 8, GRID_Y, 62, 130, C_BLUE, 18, I_UP, &gd_font_24, page_click, (void *)-1, NULL);
    s_down = mk_btn(s_scr, 8, GRID_Y + GRID_H - 130, 62, 130, C_BLUE, 18, I_DOWN, &gd_font_24, page_click, (void *)1, NULL);
    s_page_l = mk_label(s_scr, "1", &gd_font_32, C_TEXT);
    lv_obj_set_size(s_page_l, 70, 40);
    lv_obj_set_pos(s_page_l, 4, 268);
    lv_obj_set_style_text_align(s_page_l, LV_TEXT_ALIGN_CENTER, 0);
    s_pages_l = mk_label(s_scr, "", &gd_font_16, C_MUTED);
    lv_obj_set_size(s_pages_l, 74, 22);
    lv_obj_set_pos(s_pages_l, 2, 308);
    lv_obj_set_style_text_align(s_pages_l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_base_dir(s_pages_l, LV_BASE_DIR_RTL, 0);
    s_track = mk_obj(s_scr, 36, 342, 6, 100);
    fill(s_track, C_CTRL, 3);
    s_thumb = mk_obj(s_track, 0, 0, 6, 20);
    fill(s_thumb, C_BLUE, 3);
}

static void build_keyboard(void)
{
    s_kb = lv_buttonmatrix_create(s_scr);
    lv_obj_remove_style_all(s_kb);
    lv_buttonmatrix_set_map(s_kb, KB_MAP);
    lv_obj_set_pos(s_kb, 0, KB_Y);
    lv_obj_set_size(s_kb, GD_W, GD_H - KB_Y);
    fill(s_kb, C_HEAD, 0);
    lv_obj_set_style_pad_all(s_kb, 12, 0);
    lv_obj_set_style_pad_gap(s_kb, 8, 0);
    lv_obj_set_style_text_font(s_kb, &gd_font_24, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_kb, lv_color_hex(C_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x223044), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_radius(s_kb, 12, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(C_BLUE), LV_PART_ITEMS | LV_STATE_PRESSED);
    // "show results" stands out
    lv_buttonmatrix_set_button_ctrl(s_kb, 38, LV_BUTTONMATRIX_CTRL_CHECKED);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(C_RED), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_buttonmatrix_set_button_width(s_kb, 37, 2);
    lv_buttonmatrix_set_button_width(s_kb, 38, 2);
    lv_obj_add_event_cb(s_kb, kb_click, LV_EVENT_VALUE_CHANGED, NULL);
    show(s_kb, false);
}

void gd_ui_init(void)
{
    ESP_LOGI(TAG, "ui: start");
    s_list = (int32_t *)heap_caps_calloc(GD_MAX_GAMES, sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_slot = (slot_t *)heap_caps_calloc(MAX_SLOTS, sizeof(slot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_views = (view_count_t *)heap_caps_calloc(VIEWS_MAX, sizeof(view_count_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_list || !s_slot || !s_views) {
        ESP_LOGE(TAG, "no PSRAM for the UI tables");
        return;
    }
    s_card_px = (uint16_t *)heap_caps_malloc(CARD_POOL_PX * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_over_px = (uint16_t *)heap_caps_malloc(OVER_POOL_PX * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_desc_a8 = (uint8_t *)heap_caps_malloc(DESC_W * DESC_H + GD_DESC_W * GD_DESC_H,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_back_px = (uint16_t *)heap_caps_malloc(GD_W * 4 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_card_px || !s_over_px || !s_back_px || !s_desc_a8) {
        ESP_LOGE(TAG, "no PSRAM for cover buffers");
    }

    s_scr = lv_screen_active();
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    fill(s_scr, C_BG, 0);
    lv_obj_add_event_cb(s_scr, swipe, LV_EVENT_GESTURE, NULL);

    build_header();
    build_bar();
    s_grid = mk_obj(s_scr, GRID_X, GRID_Y, GRID_W, GRID_H);
    build_nav();
    s_empty = mk_obj(s_scr, GRID_X, GRID_Y, GRID_W, 150);
    s_empty_l = mk_label(s_empty, "", &gd_font_24, C_MUTED);
    lv_obj_set_style_base_dir(s_empty_l, LV_BASE_DIR_RTL, 0);
    lv_obj_align(s_empty_l, LV_ALIGN_TOP_MID, 0, 24);
    s_empty_btn = mk_btn(s_empty, (GRID_W - 240) / 2, 78, 240, 56, C_BLUE, 14, "הצגת כל המשחקים", &gd_font_20,
           reset_filters, NULL, NULL);
    build_keyboard();
    build_staff();
    build_welcome();

    s_fill_timer = lv_timer_create(fill_step, 16, NULL);
    build_slots();
    apply_filters(false);
    lv_timer_create(ui_tick, 250, NULL);
    ESP_LOGI(TAG, "UI ready");
}

void gd_ui_notify_catalog(void)
{
    g_ui_catalog_dirty = true;
}

void gd_ui_notify_covers(void)
{
    g_ui_covers_dirty = true;
}

void gd_ui_notify_status(void)
{
    g_ui_status_dirty = true;
}

void gd_ui_set_view_mode(int mode)
{
    if (!bsp_display_lock(1000)) {
        return;
    }
    lv_display_trigger_activity(NULL);
    set_view((view_mode_t)mode);
    bsp_display_unlock();
}
