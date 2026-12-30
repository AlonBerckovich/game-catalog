// Runs the real firmware/main/ui.c on a PC and saves screenshots (binary PPM).
// Usage: ui-sim <folder with 0.rgb565..N.rgb565 covers> <output folder>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "lvgl.h"
#include "../../main/app.h"

gd_game_t *g_games;
volatile bool g_unverified;
int g_game_count, g_console_counts[GD_CONSOLE_COUNT], g_in_stock_count;
gd_status_t g_status;
static int s_mutex;
SemaphoreHandle_t g_data_mutex = &s_mutex;
volatile int32_t g_desc_ready_id = -1, g_desc_failed_id = -1;
uint8_t *g_desc_buf;
static uint32_t s_ms = 1000;
static uint16_t s_fb[GD_W * GD_H];
static int s_tx, s_ty, s_flushed;
static bool s_down;
static const char *s_out;

uint32_t gd_now_ms(void) { return s_ms; }
void gd_net_request_sync(void) { g_status.syncing = true; }
void gd_net_portal_stop(void) { g_status.portal_active = false; }

const char *gd_console_name(gd_console_t c)
{
    static const char *n[] = {"PS5", "PS4", "Switch", "Switch 2", "Xbox"};
    return n[c];
}

uint32_t gd_console_color(gd_console_t c)
{
    static const uint32_t n[] = {0x3B82F6, 0x6366F1, 0xEF4444, 0xF97316, 0x22C55E};
    return n[c];
}

// Same format as the bundled descriptions: light text on a dark 440x72 box
void gd_net_request_desc(int32_t id)
{
    uint16_t *p = (uint16_t *)g_desc_buf;
    lv_obj_t *cv = lv_canvas_create(lv_layer_top());
    lv_obj_t *l = lv_label_create(cv);
    LV_FONT_DECLARE(gd_font_16);
    lv_canvas_set_buffer(cv, p, GD_DESC_W, GD_DESC_H, LV_COLOR_FORMAT_RGB565);
    lv_canvas_fill_bg(cv, lv_color_hex(0x121A28), LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(cv, &layer);
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = &gd_font_16;
    d.color = lv_color_hex(0xD6DFEE);
    d.bidi_dir = LV_BASE_DIR_RTL;
    d.align = LV_TEXT_ALIGN_LEFT;
    d.text = "כאן מופיע תיאור המשחק בעברית, כפי שהוא שמור במכשיר.\nשורה שנייה של התיאור, קצרה יותר.";
    lv_area_t a = {5, 5, GD_DESC_W - 5, GD_DESC_H - 1};
    lv_draw_label(&layer, &d, &a);
    lv_canvas_finish_layer(cv, &layer);
    (void)l;
    lv_obj_delete(cv);
    g_desc_ready_id = id;
}

static uint32_t tick(void) { return s_ms; }

static void flush(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    int w = lv_area_get_width(a);
    for (int y = a->y1; y <= a->y2; y++, px += w * 2) {
        memcpy(&s_fb[y * GD_W + a->x1], px, w * 2);
    }
    s_flushed += lv_area_get_size(a);
    lv_display_flush_ready(d);
}

static void touch(lv_indev_t *i, lv_indev_data_t *d)
{
    (void)i;
    d->point.x = s_tx;
    d->point.y = s_ty;
    d->state = s_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void run(int ms)
{
    for (int t = 0; t < ms; t += 5) {
        s_ms += 5;
        lv_timer_handler();
    }
}

static void hold(int x, int y, int ms)
{
    s_tx = x; s_ty = y; s_down = true;
    run(ms);
    s_down = false;
    run(400);
}

static void tap(int x, int y) { hold(x, y, 60); }

static void swipe(int x0, int y0, int x1, int y1)
{
    s_down = true;
    for (int i = 0; i <= 10; i++) {
        s_tx = x0 + (x1 - x0) * i / 10;
        s_ty = y0 + (y1 - y0) * i / 10;
        run(20);
    }
    s_down = false;
    run(400);
}

static void shot(const char *name)
{
    char p[300];
    snprintf(p, sizeof(p), "%s/%s.ppm", s_out, name);
    FILE *f = fopen(p, "wb");
    fprintf(f, "P6 %d %d 255\n", GD_W, GD_H);
    for (int i = 0; i < GD_W * GD_H; i++) {
        uint16_t c = s_fb[i];
        fputc((c >> 11) * 255 / 31, f);
        fputc(((c >> 5) & 63) * 255 / 63, f);
        fputc((c & 31) * 255 / 31, f);
    }
    fclose(f);
}

static const struct { const char *t; gd_console_t c; int p, old; } DEMO[] = {
    {"Suicide Squad: K.T.J.L - S.E", GD_CONSOLE_PS5, 39, 79},
    {"WWE 2K24", GD_CONSOLE_XBOX, 41, 0},
    {"Gotham Knights Standard Edition", GD_CONSOLE_PS5, 48, 99},
    {"Football Manager 2024", GD_CONSOLE_PS5, 49, 0},
    {"RoboCop: Rogue City", GD_CONSOLE_PS5, 49, 0},
    {"Power Rangers Ritas Rewind S.E", GD_CONSOLE_SWITCH, 59, 99},
    {"Assassins Creed Valhalla", GD_CONSOLE_PS5, 63, 0},
    {"GTA V: Premium Edition", GD_CONSOLE_PS4, 64, 0},
    {"Overpass 2", GD_CONSOLE_PS5, 70, 0},
};

int main(int argc, char **argv)
{
    if (argc < 3) {
        return 1;
    }
    s_out = argv[2];
    g_games = calloc(GD_MAX_GAMES, sizeof(gd_game_t));
    g_desc_buf = malloc(GD_DESC_BYTES);
    // 206 demo games: the 9 above, then generated ones without a cover
    for (int i = 0; i < 206; i++) {
        gd_game_t *g = &g_games[i];
        g->id = 1000 + i;
        g->in_stock = true;
        if (i < 9) {
            snprintf(g->title, sizeof(g->title), "%s", DEMO[i].t);
            g->console = DEMO[i].c;
            g->price = DEMO[i].p;
            g->old_price = DEMO[i].old;
            g->sale_seen_ms = s_ms;
            g->stock_checked_ms = 1;
            char p[300];
            snprintf(p, sizeof(p), "%s/%d.rgb565", argv[1], i);
            FILE *f = fopen(p, "rb");
            if (f) {
                g->cover_data = malloc(GD_COVER_BYTES);
                g->cover_loaded = fread(g->cover_data, 1, GD_COVER_BYTES, f) == GD_COVER_BYTES;
                fclose(f);
            }
        } else {
            snprintf(g->title, sizeof(g->title), "Demo game with a rather long title %d", i);
            g->console = (gd_console_t)(i % GD_CONSOLE_COUNT);
            g->price = i == 205 ? 1299 : 72 + i * 2;
        }
        g_console_counts[g->console]++;
    }
    g_game_count = g_in_stock_count = 206;
    g_status.wifi_connected = g_status.server_online = true;
    g_status.covers_loaded = 9;
    g_status.last_sync_ms = 1;
    snprintf(g_status.ip, sizeof(g_status.ip), "192.0.2.10");

    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *d = lv_display_create(GD_W, GD_H);
    static uint8_t buf[GD_W * 50 * 2];
    lv_display_set_buffers(d, buf, NULL, sizeof(buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(d, flush);
    lv_indev_t *in = lv_indev_create();
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, touch);

    gd_ui_init();
    run(20);                          shot("00-cascade");
    run(500);                         shot("01-home");
    s_flushed = 0; run(5000);         printf("idle redraw in 5 s: %d px\n", s_flushed);
    tap(38, 520);                     shot("02-page2");
    swipe(500, 200, 500, 450);        shot("03-swiped-back");
    tap(800, 95);                     shot("04-sales");
    tap(940, 95);
    tap(440, 32);                     shot("05-budget-menu");
    tap(440, 160);                    shot("06-budget-50");
    tap(440, 32); tap(440, 100);
    tap(260, 32);                     shot("07-sort-menu");
    tap(260, 160);                    shot("08-expensive-first");
    tap(260, 32); tap(260, 100);
    tap(610, 32);                     shot("09-search");
    tap(460, 460); tap(860, 390);     shot("10-search-go");
    tap(920, 565);                    shot("11-search-results");
    tap(200, 95);
    tap(80, 32);                      shot("12-zoom-2x3");
    tap(80, 32);                      shot("13-zoom-2x2");
    tap(80, 32);
    tap(900, 200); run(600);          shot("14-details");
    tap(500, 480); run(600);          shot("15-details-similar");
    for (int i = 0; i < 9; i++) { g_games[i].in_stock = false; }
    run(600);                         shot("15b-sold-out-while-open");
    for (int i = 0; i < 9; i++) { g_games[i].in_stock = true; }
    tap(90, 56);
    g_games[4].price = 45; g_ui_catalog_dirty = true; run(600);
    for (int i = 0; i < 6; i++) {           // some use, for the manager screen
        static const int x[] = {900, 600, 900, 280, 900, 600}, y[] = {200, 200, 200, 340, 200, 500};
        tap(x[i], y[i]); tap(90, 56);
    }
    tap(610, 32); tap(460, 460); tap(870, 385); tap(150, 385); tap(920, 565); tap(200, 95);
    for (int i = 0; i < 7; i++) { run(121000); tap(500, 535); }
    hold(970, 32, 2300);              shot("16-manager");
    tap(139, 550); tap(90, 44);
    run(121000);                      shot("17-welcome");
    run(4200);                        shot("18-welcome-next");
    tap(500, 230); run(600);          shot("18b-welcome-game");
    tap(90, 56);                      shot("19-after-welcome");
    g_status.portal_active = true; run(600); shot("20-wifi-setup");
    g_status.portal_active = false; run(600);
    g_game_count = g_in_stock_count = 0; memset(g_console_counts, 0, sizeof(g_console_counts));
    g_ui_catalog_dirty = true; run(600); shot("21-empty");
    g_game_count = 206;
    for (int i = 0; i < 206; i++) { g_games[i].in_stock = false; }
    g_ui_catalog_dirty = true; run(600); shot("22-checking-stock");
    for (int i = 0; i < 206; i++) { g_games[i].in_stock = true; g_console_counts[g_games[i].console]++; }
    g_in_stock_count = 206; g_unverified = true; g_status.last_sync_ms = 0;
    g_ui_catalog_dirty = true; run(600);    shot("23-unverified");
    tap(900, 200); run(600);                shot("24-unverified-details");
    tap(90, 56); run(121000);               shot("25-unverified-welcome");
    tap(90, 56); g_unverified = false;
    for (int i = 0; i < 3000; i++) {        // random taps must never crash or hang
        if (i == 50) { for (int k = 0; k < 206; k++) { g_games[k].in_stock = true; } g_game_count = g_in_stock_count = 206; g_ui_catalog_dirty = true; }
        s_tx = rand() % GD_W; s_ty = rand() % GD_H; s_down = true; run(40); s_down = false; run(300);
    }
    puts("random taps: ok");
    return 0;
}
