#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"

#include "app.h"

volatile bool g_ui_catalog_dirty;
volatile bool g_ui_covers_dirty;
volatile bool g_ui_status_dirty;

static const char *TAG = "gd-ui";

#define C_BG        0x0B0F14
#define C_PANEL     0x0E141B
#define C_CARD      0x151C25
#define C_CARD2     0x1B2530
#define C_LINE      0x243244
#define C_TEXT      0xF1F5F9
#define C_MUTED     0x94A3B8
#define C_RED       0xE60012
#define C_GREEN     0x22C55E
#define C_AMBER     0xF59E0B

#define HEADER_H 62
#define TABS_Y   62
#define TABS_H   54
#define GRID_Y   116
#define GRID_H   460
#define GRID_W   976
#define FOOTER_Y 576

static lv_obj_t *s_grid;
static lv_obj_t *s_tabs;
static lv_obj_t *s_tab_btn[6];
static lv_obj_t *s_tab_lbl[6];
static lv_obj_t *s_live_pill;
static lv_obj_t *s_live_dot;
static lv_obj_t *s_live_lbl;
static lv_obj_t *s_view_btn;
static lv_obj_t *s_view_lbl;
static lv_obj_t *s_ip_lbl;
static lv_obj_t *s_sync_lbl;
static lv_obj_t *s_foot_left;
static lv_obj_t *s_foot_right;
static lv_obj_t *s_empty;
static lv_obj_t *s_up_btn;
static lv_obj_t *s_down_btn;
static lv_obj_t *s_modal;
static lv_obj_t *s_modal_cover;
static lv_obj_t *s_modal_desc;
static lv_obj_t *s_modal_desc_msg;
static lv_obj_t *s_portal;
static lv_obj_t *s_portal_note;
static int s_filter = -1;
typedef enum {
    VIEW_3X3 = 0,
    VIEW_2X3 = 1,
    VIEW_2X2 = 2,
    VIEW_MODE_COUNT
} view_mode_t;
static view_mode_t s_view_mode = VIEW_3X3;
static const char *VIEW_LABELS[VIEW_MODE_COUNT] = {"3x3", "2x3", "2x2"};
#define VIEW_IDLE_RESET_MS 120000u
static int s_modal_game = -1;
static bool s_desc_requested;
static bool s_desc_shown;
static bool s_portal_shown;
static bool s_last_portal_state;

typedef struct {
    lv_obj_t *img;
    int game;
    bool shown;
} card_ref_t;

static card_ref_t s_cards[GD_MAX_GAMES];
static int s_card_count;
static lv_image_dsc_t s_ph;
static uint16_t *s_ph_data;
static lv_image_dsc_t s_desc_dsc;

static lv_obj_t *mk_obj(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    return o;
}

static lv_obj_t *mk_label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text ? text : "");
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

static lv_obj_t *mk_pill(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color,
                         const char *text, const lv_font_t *font)
{
    lv_obj_t *p = mk_obj(parent);
    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_bg_color(p, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(p, h / 2, 0);
    lv_obj_t *l = mk_label(p, text, font, C_TEXT);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
    return p;
}

static void fmt_price(int price, char *out, size_t n)
{
    if (price <= 0) {
        snprintf(out, n, "- ILS");
        return;
    }
    char raw[16];
    snprintf(raw, sizeof(raw), "%d", price);
    int len = (int)strlen(raw);
    char rev[24];
    int o = 0, digits = 0;
    for (int i = len - 1; i >= 0; i--) {
        rev[o++] = raw[i];
        if (++digits % 3 == 0 && i > 0) {
            rev[o++] = ',';
        }
    }
    int j = 0;
    for (int i = o - 1; i >= 0; i--) {
        out[j++] = rev[i];
    }
    out[j] = 0;
    snprintf(out + j, n - j, " ILS");
}

static uint32_t tab_color(int i)
{
    switch (i) {
        case 1:  return 0x0070D1;   // PS5 - blue
        case 2:  return 0x4FC3F7;   // PS4 - light blue
        case 3:  return 0xE60012;   // Switch - red
        case 4:  return 0xA31F34;   // Switch 2 - burgundy
        case 5:  return 0x16A34A;   // Xbox - green
        default: return C_RED;      // ALL - BUG red
    }
}

static void style_tab(int i, bool selected)
{
    if (!s_tab_btn[i]) {
        return;
    }
    uint32_t color = tab_color(i);
    if (selected) {
        lv_obj_set_style_bg_color(s_tab_btn[i], lv_color_hex(color), 0);
        lv_obj_set_style_border_color(s_tab_btn[i], lv_color_hex(color), 0);
        // PS4 light blue needs dark text; the rest use white.
        lv_obj_set_style_text_color(s_tab_lbl[i],
            lv_color_hex(i == 2 ? 0x0B1118 : 0xFFFFFF), 0);
    } else {
        lv_obj_set_style_bg_color(s_tab_btn[i], lv_color_hex(C_CARD), 0);
        lv_obj_set_style_border_color(s_tab_btn[i], lv_color_hex(color), 0);
        lv_obj_set_style_text_color(s_tab_lbl[i], lv_color_hex(color), 0);
    }
}

static void update_tabs(void)
{
    static const char *names[6] = {"ALL", "PS5", "PS4", "Switch", "Switch 2", "Xbox"};
    int counts[6] = {g_in_stock_count, g_console_counts[0], g_console_counts[1],
                     g_console_counts[2], g_console_counts[3], g_console_counts[4]};
    for (int i = 0; i < 6; i++) {
        lv_label_set_text_fmt(s_tab_lbl[i], "%s  %d", names[i], counts[i]);
        style_tab(i, (i == 0 && s_filter < 0) || (i > 0 && s_filter == i - 1));
    }
}

static void open_details(int idx);

static void card_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    open_details(idx);
}

static void make_card(int idx)
{
    gd_game_t *g = &g_games[idx];
    int cols = (s_view_mode == VIEW_2X2) ? 2 : 3;
    int card_w = (s_view_mode == VIEW_2X2) ? 472 : 312;
    int card_h = (s_view_mode == VIEW_3X3) ? 138 : 214;
    int step_x = (s_view_mode == VIEW_2X2) ? 484 : 322;
    int step_y = (s_view_mode == VIEW_3X3) ? 148 : 224;

    lv_obj_t *card = lv_obj_create(s_grid);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(card, card_w, card_h);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, (s_view_mode == VIEW_2X2) ? 14 : 12, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(C_LINE), 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD2), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, lv_color_hex(C_RED), LV_STATE_PRESSED);
    int slot = s_card_count;
    lv_obj_set_pos(card, (slot % cols) * step_x, (slot / cols) * step_y);
    lv_obj_add_event_cb(card, card_click, LV_EVENT_CLICKED, (void *)(intptr_t)idx);

    lv_obj_t *accent = mk_obj(card);
    lv_obj_set_pos(accent, 0, (s_view_mode == VIEW_3X3) ? 12 : 14);
    lv_obj_set_size(accent, (s_view_mode == VIEW_2X2) ? 6 : ((s_view_mode == VIEW_2X3) ? 5 : 4),
                    (s_view_mode == VIEW_3X3) ? 114 : 186);
    lv_obj_set_style_bg_color(accent, lv_color_hex(gd_console_color(g->console)), 0);
    lv_obj_set_style_bg_opa(accent, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(accent, 2, 0);

    int cov_sz = (s_view_mode == VIEW_2X2) ? 168 : ((s_view_mode == VIEW_2X3) ? 128 : GD_COVER_SIZE);
    uint32_t cov_scale = (s_view_mode == VIEW_2X2) ? 448 : ((s_view_mode == VIEW_2X3) ? 341 : 256);
    int cov_x = (s_view_mode == VIEW_2X2) ? 16 : 12;
    int cov_y = (s_view_mode == VIEW_2X2) ? 23 : ((s_view_mode == VIEW_2X3) ? 12 : 21);

    lv_obj_t *box = mk_obj(card);
    lv_obj_set_pos(box, cov_x, cov_y);
    lv_obj_set_size(box, cov_sz, cov_sz);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, (s_view_mode == VIEW_2X2) ? 14 : 12, 0);
    lv_obj_set_style_clip_corner(box, true, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *img = lv_image_create(box);
    lv_obj_set_size(img, cov_sz, cov_sz);
    lv_obj_center(img);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
    lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
    bool shown = false;
    if (g->cover_loaded) {
        lv_image_set_src(img, &g->cover);
        shown = true;
    } else {
        lv_image_set_src(img, &s_ph);
    }
    if (cov_scale != 256) {
        lv_image_set_scale(img, cov_scale);
        lv_image_set_antialias(img, true);
    }

    char price[32];
    fmt_price(g->price, price, sizeof(price));

    if (s_view_mode == VIEW_3X3) {
        lv_obj_t *title = mk_label(card, g->title, &lv_font_montserrat_16, C_TEXT);
        lv_obj_set_pos(title, 120, 8);
        lv_obj_set_size(title, 180, 40);
        lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_line_space(title, -1, 0);

        int chip_w = 56;
        if (g->console == GD_CONSOLE_SWITCH) chip_w = 74;
        else if (g->console == GD_CONSOLE_SWITCH2) chip_w = 88;
        else if (g->console == GD_CONSOLE_PS5 || g->console == GD_CONSOLE_PS4) chip_w = 54;
        else if (g->console == GD_CONSOLE_XBOX) chip_w = 60;
        lv_obj_t *chip = mk_obj(card);
        lv_obj_set_size(chip, chip_w, 20);
        lv_obj_set_pos(chip, 120, 52);
        lv_obj_set_style_pad_left(chip, 8, 0);
        lv_obj_set_style_pad_right(chip, 8, 0);
        lv_obj_set_style_radius(chip, 10, 0);
        lv_obj_set_style_bg_color(chip, lv_color_hex(gd_console_color(g->console)), 0);
        lv_obj_set_style_bg_opa(chip, LV_OPA_20, 0);
        lv_obj_set_style_border_width(chip, 1, 0);
        lv_obj_set_style_border_color(chip, lv_color_hex(gd_console_color(g->console)), 0);
        lv_obj_set_style_border_opa(chip, LV_OPA_60, 0);
        lv_obj_remove_flag(chip, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *cl = mk_label(chip, gd_console_name(g->console), &lv_font_montserrat_12, C_TEXT);
        lv_obj_align(cl, LV_ALIGN_CENTER, 0, 0);

        lv_obj_t *pl = mk_label(card, price, &lv_font_montserrat_22, C_TEXT);
        lv_obj_set_pos(pl, 120, 71);
        lv_obj_set_size(pl, 180, 30);

        lv_obj_t *stock = mk_obj(card);
        lv_obj_set_pos(stock, 120, 106);
        lv_obj_set_size(stock, 86, 22);
        lv_obj_set_style_radius(stock, 11, 0);
        lv_obj_set_style_bg_color(stock, lv_color_hex(C_GREEN), 0);
        lv_obj_set_style_bg_opa(stock, LV_OPA_20, 0);
        lv_obj_set_style_border_width(stock, 1, 0);
        lv_obj_set_style_border_color(stock, lv_color_hex(C_GREEN), 0);
        lv_obj_set_style_border_opa(stock, LV_OPA_60, 0);
        lv_obj_remove_flag(stock, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *sl = mk_label(stock, "IN STOCK", &lv_font_montserrat_12, C_GREEN);
        lv_obj_align(sl, LV_ALIGN_CENTER, 0, 0);
    } else if (s_view_mode == VIEW_2X3) {
        int chip_w = 64;
        if (g->console == GD_CONSOLE_SWITCH) chip_w = 84;
        else if (g->console == GD_CONSOLE_SWITCH2) chip_w = 102;
        else if (g->console == GD_CONSOLE_PS5 || g->console == GD_CONSOLE_PS4) chip_w = 62;
        else if (g->console == GD_CONSOLE_XBOX) chip_w = 70;
        lv_obj_t *chip = mk_obj(card);
        lv_obj_set_size(chip, chip_w, 24);
        lv_obj_set_pos(chip, 150, 14);
        lv_obj_set_style_pad_left(chip, 8, 0);
        lv_obj_set_style_pad_right(chip, 8, 0);
        lv_obj_set_style_radius(chip, 12, 0);
        lv_obj_set_style_bg_color(chip, lv_color_hex(gd_console_color(g->console)), 0);
        lv_obj_set_style_bg_opa(chip, LV_OPA_20, 0);
        lv_obj_set_style_border_width(chip, 1, 0);
        lv_obj_set_style_border_color(chip, lv_color_hex(gd_console_color(g->console)), 0);
        lv_obj_set_style_border_opa(chip, LV_OPA_60, 0);
        lv_obj_remove_flag(chip, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *cl = mk_label(chip, gd_console_name(g->console), &lv_font_montserrat_14, C_TEXT);
        lv_obj_align(cl, LV_ALIGN_CENTER, 0, 0);

        lv_obj_t *pl = mk_label(card, price, &lv_font_montserrat_28, C_TEXT);
        lv_obj_set_pos(pl, 150, 50);
        lv_obj_set_size(pl, 152, 36);

        lv_obj_t *stock = mk_obj(card);
        lv_obj_set_pos(stock, 150, 100);
        lv_obj_set_size(stock, 106, 28);
        lv_obj_set_style_radius(stock, 14, 0);
        lv_obj_set_style_bg_color(stock, lv_color_hex(C_GREEN), 0);
        lv_obj_set_style_bg_opa(stock, LV_OPA_20, 0);
        lv_obj_set_style_border_width(stock, 1, 0);
        lv_obj_set_style_border_color(stock, lv_color_hex(C_GREEN), 0);
        lv_obj_set_style_border_opa(stock, LV_OPA_60, 0);
        lv_obj_remove_flag(stock, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *sl = mk_label(stock, "IN STOCK", &lv_font_montserrat_14, C_GREEN);
        lv_obj_align(sl, LV_ALIGN_CENTER, 0, 0);

        lv_obj_t *title = mk_label(card, g->title, &lv_font_montserrat_20, C_TEXT);
        lv_obj_set_pos(title, 14, 148);
        lv_obj_set_size(title, 286, 56);
        lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_line_space(title, 1, 0);
    } else {
        // VIEW_2X2: maximum accessibility layout (2 rows x 2 cols, 472x214 cards)
        lv_obj_t *title = mk_label(card, g->title, &lv_font_montserrat_24, C_TEXT);
        lv_obj_set_pos(title, 200, 14);
        lv_obj_set_size(title, 258, 62);
        lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_line_space(title, 0, 0);

        int chip_w = 72;
        if (g->console == GD_CONSOLE_SWITCH) chip_w = 96;
        else if (g->console == GD_CONSOLE_SWITCH2) chip_w = 114;
        else if (g->console == GD_CONSOLE_PS5 || g->console == GD_CONSOLE_PS4) chip_w = 70;
        else if (g->console == GD_CONSOLE_XBOX) chip_w = 80;
        lv_obj_t *chip = mk_obj(card);
        lv_obj_set_size(chip, chip_w, 28);
        lv_obj_set_pos(chip, 200, 82);
        lv_obj_set_style_pad_left(chip, 10, 0);
        lv_obj_set_style_pad_right(chip, 10, 0);
        lv_obj_set_style_radius(chip, 14, 0);
        lv_obj_set_style_bg_color(chip, lv_color_hex(gd_console_color(g->console)), 0);
        lv_obj_set_style_bg_opa(chip, LV_OPA_20, 0);
        lv_obj_set_style_border_width(chip, 1, 0);
        lv_obj_set_style_border_color(chip, lv_color_hex(gd_console_color(g->console)), 0);
        lv_obj_set_style_border_opa(chip, LV_OPA_60, 0);
        lv_obj_remove_flag(chip, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *cl = mk_label(chip, gd_console_name(g->console), &lv_font_montserrat_16, C_TEXT);
        lv_obj_align(cl, LV_ALIGN_CENTER, 0, 0);

        lv_obj_t *pl = mk_label(card, price, &lv_font_montserrat_32, C_TEXT);
        lv_obj_set_pos(pl, 200, 116);
        lv_obj_set_size(pl, 258, 40);

        lv_obj_t *stock = mk_obj(card);
        lv_obj_set_pos(stock, 200, 166);
        lv_obj_set_size(stock, 122, 32);
        lv_obj_set_style_radius(stock, 16, 0);
        lv_obj_set_style_bg_color(stock, lv_color_hex(C_GREEN), 0);
        lv_obj_set_style_bg_opa(stock, LV_OPA_20, 0);
        lv_obj_set_style_border_width(stock, 1, 0);
        lv_obj_set_style_border_color(stock, lv_color_hex(C_GREEN), 0);
        lv_obj_set_style_border_opa(stock, LV_OPA_60, 0);
        lv_obj_remove_flag(stock, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *sl = mk_label(stock, "IN STOCK", &lv_font_montserrat_16, C_GREEN);
        lv_obj_align(sl, LV_ALIGN_CENTER, 0, 0);
    }

    if (s_card_count < GD_MAX_GAMES) {
        s_cards[s_card_count].img = img;
        s_cards[s_card_count].game = idx;
        s_cards[s_card_count].shown = shown;
        s_card_count++;
    }
}

static int s_build_game;
static int s_build_shown;
static bool s_building;

static void build_cards_chunk(int max_cards)
{
    if (!s_building || !g_games) {
        return;
    }
    int built = 0;
    while (s_build_game < g_game_count && built < max_cards) {
        int i = s_build_game++;
        if (!g_games[i].in_stock) {
            continue;
        }
        if (s_filter >= 0 && (int)g_games[i].console != s_filter) {
            continue;
        }
        make_card(i);
        s_build_shown++;
        built++;
    }
    if (s_build_game >= g_game_count) {
        s_building = false;
        if (s_build_shown == 0) {
            lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_empty, g_game_count ? "No games in this category" : "Waiting for the catalog...");
        } else {
            lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_update_layout(s_grid);
    }
}

static void rebuild_cards(void)
{
    if (!g_games) {
        return;
    }
    lv_obj_clean(s_grid);
    s_card_count = 0;
    s_build_game = 0;
    s_build_shown = 0;
    s_building = true;
    lv_obj_scroll_to_y(s_grid, 0, LV_ANIM_OFF);
    update_tabs();
    build_cards_chunk(10);
}
static void update_card_covers(void)
{
    for (int i = 0; i < s_card_count; i++) {
        if (!s_cards[i].shown) {
            int idx = s_cards[i].game;
            if (idx >= 0 && idx < g_game_count && g_games[idx].cover_loaded) {
                lv_image_set_src(s_cards[i].img, &g_games[idx].cover);
                s_cards[i].shown = true;
            }
        }
    }
}

static void tab_click(lv_event_t *e)
{
    int tab = (int)(intptr_t)lv_event_get_user_data(e);
    s_filter = tab - 1;
    rebuild_cards();
}

static void apply_view_mode(view_mode_t mode)
{
    if (mode < VIEW_3X3 || mode >= VIEW_MODE_COUNT) {
        mode = VIEW_3X3;
    }
    s_view_mode = mode;
    if (s_view_lbl) {
        lv_label_set_text(s_view_lbl, VIEW_LABELS[s_view_mode]);
    }
    lv_display_trigger_activity(NULL);
    ESP_LOGI(TAG, "view mode -> %s", VIEW_LABELS[s_view_mode]);
    rebuild_cards();
}

static void view_click(lv_event_t *e)
{
    apply_view_mode((view_mode_t)((s_view_mode + 1) % VIEW_MODE_COUNT));
}

static void scroll_up_cb(lv_event_t *e)
{
    int step = (s_view_mode == VIEW_3X3) ? (3 * 148) : (2 * 224);
    lv_obj_scroll_by_bounded(s_grid, 0, step, LV_ANIM_OFF);
}

static void scroll_down_cb(lv_event_t *e)
{
    int step = (s_view_mode == VIEW_3X3) ? (3 * 148) : (2 * 224);
    lv_obj_scroll_by_bounded(s_grid, 0, -step, LV_ANIM_OFF);
}

static void sync_click(lv_event_t *e)
{
    gd_net_request_sync();
    snprintf(g_status.note, sizeof(g_status.note), "Sync requested");
}

static void close_details(void)
{
    if (s_modal) {
        lv_obj_delete(s_modal);
        s_modal = NULL;
    }
    s_modal_game = -1;
    s_modal_desc = NULL;
    s_modal_desc_msg = NULL;
    s_modal_cover = NULL;
    s_desc_requested = false;
    s_desc_shown = false;
}

static void overlay_click(lv_event_t *e)
{
    (void)e;
    // The whole modal is a dismiss target: tapping the panel, cover, title
    // or description closes it, exactly like tapping the dark backdrop.
    close_details();
}

static void close_btn_click(lv_event_t *e)
{
    close_details();
}

static void open_details(int idx)
{
    if (idx < 0 || idx >= g_game_count) {
        return;
    }
    close_details();
    s_modal_game = idx;
    gd_game_t *g = &g_games[idx];

    s_modal = lv_obj_create(lv_layer_top());
    lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_modal, GD_W, GD_H);
    lv_obj_set_pos(s_modal, 0, 0);
    lv_obj_set_style_bg_color(s_modal, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_70, 0);
    lv_obj_set_style_border_width(s_modal, 0, 0);
    lv_obj_set_style_radius(s_modal, 0, 0);
    lv_obj_set_style_pad_all(s_modal, 0, 0);
    lv_obj_add_event_cb(s_modal, overlay_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *panel = lv_obj_create(s_modal);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(panel, 920, 500);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x111923), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x2A3A4D), 0);
    lv_obj_set_style_radius(panel, 18, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_set_style_clip_corner(panel, true, 0);
    lv_obj_add_event_cb(panel, overlay_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *stripe = mk_obj(panel);
    lv_obj_set_size(stripe, 920, 5);
    lv_obj_set_style_bg_color(stripe, lv_color_hex(C_RED), 0);
    lv_obj_set_style_bg_opa(stripe, LV_OPA_COVER, 0);

    lv_obj_t *close = lv_button_create(panel);
    lv_obj_set_size(close, 40, 40);
    lv_obj_set_pos(close, 864, 16);
    lv_obj_set_style_bg_color(close, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_radius(close, 12, 0);
    lv_obj_set_style_shadow_width(close, 0, 0);
    lv_obj_set_style_border_width(close, 0, 0);
    lv_obj_add_event_cb(close, close_btn_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *xl = mk_label(close, "X", &lv_font_montserrat_18, C_TEXT);
    lv_obj_center(xl);

    lv_obj_t *box = mk_obj(panel);
    lv_obj_set_pos(box, 28, 28);
    lv_obj_set_size(box, 200, 200);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 14, 0);
    lv_obj_set_style_clip_corner(box, true, 0);
    s_modal_cover = lv_image_create(box);
    lv_obj_set_size(s_modal_cover, 192, 192);
    lv_obj_center(s_modal_cover);
    lv_image_set_inner_align(s_modal_cover, LV_IMAGE_ALIGN_CENTER);
    if (g->cover_loaded) {
        lv_image_set_src(s_modal_cover, &g->cover);
        lv_image_set_scale(s_modal_cover, 512);
    } else {
        lv_image_set_src(s_modal_cover, &s_ph);
        lv_image_set_scale(s_modal_cover, 512);
    }

    lv_obj_t *chip = mk_obj(panel);
    lv_obj_set_size(chip, LV_SIZE_CONTENT, 24);
    lv_obj_set_pos(chip, 28, 244);
    lv_obj_set_style_pad_left(chip, 10, 0);
    lv_obj_set_style_pad_right(chip, 10, 0);
    lv_obj_set_style_radius(chip, 12, 0);
    lv_obj_set_style_bg_color(chip, lv_color_hex(gd_console_color(g->console)), 0);
    lv_obj_set_style_bg_opa(chip, LV_OPA_20, 0);
    lv_obj_set_style_border_width(chip, 1, 0);
    lv_obj_set_style_border_color(chip, lv_color_hex(gd_console_color(g->console)), 0);
    lv_obj_t *cl = mk_label(chip, gd_console_name(g->console), &lv_font_montserrat_12, C_TEXT);
    lv_obj_center(cl);

    lv_obj_t *stock = mk_obj(panel);
    lv_obj_set_pos(stock, 132, 244);
    lv_obj_set_size(stock, 96, 24);
    lv_obj_set_style_radius(stock, 12, 0);
    lv_obj_set_style_bg_color(stock, lv_color_hex(C_GREEN), 0);
    lv_obj_set_style_bg_opa(stock, LV_OPA_20, 0);
    lv_obj_set_style_border_width(stock, 1, 0);
    lv_obj_set_style_border_color(stock, lv_color_hex(C_GREEN), 0);
    lv_obj_t *sl = mk_label(stock, "IN STOCK", &lv_font_montserrat_12, C_GREEN);
    lv_obj_center(sl);

    char price[32];
    fmt_price(g->price, price, sizeof(price));
    lv_obj_t *pl = mk_label(panel, price, &lv_font_montserrat_32, C_TEXT);
    lv_obj_set_pos(pl, 28, 278);
    lv_obj_set_size(pl, 210, 40);

    lv_obj_t *avail = mk_label(panel, "Available at BUG Holon Mall", &lv_font_montserrat_12, C_MUTED);
    lv_obj_set_pos(avail, 28, 322);
    lv_obj_set_size(avail, 210, 36);
    lv_label_set_long_mode(avail, LV_LABEL_LONG_MODE_WRAP);

    lv_obj_t *title = mk_label(panel, g->title, &lv_font_montserrat_28, C_TEXT);
    lv_obj_set_pos(title, 260, 24);
    lv_obj_set_size(title, 632, 70);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);

    char meta[128];
    snprintf(meta, sizeof(meta), "%s   |   SKU %s", gd_console_name(g->console), g->sku[0] ? g->sku : "-");
    lv_obj_t *ml = mk_label(panel, meta, &lv_font_montserrat_14, C_MUTED);
    lv_obj_set_pos(ml, 260, 96);
    lv_obj_set_size(ml, 632, 22);

    lv_obj_t *div = mk_obj(panel);
    lv_obj_set_pos(div, 260, 126);
    lv_obj_set_size(div, 632, 1);
    lv_obj_set_style_bg_color(div, lv_color_hex(C_LINE), 0);
    lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);

    s_modal_desc = lv_image_create(panel);
    lv_obj_set_pos(s_modal_desc, 260, 144);
    lv_obj_set_size(s_modal_desc, 616, 101);
    lv_obj_add_flag(s_modal_desc, LV_OBJ_FLAG_HIDDEN);
    lv_image_set_scale(s_modal_desc, 358);
    lv_image_set_inner_align(s_modal_desc, LV_IMAGE_ALIGN_CENTER);

    s_modal_desc_msg = mk_label(panel, "Loading Hebrew description...", &lv_font_montserrat_14, C_MUTED);
    lv_obj_set_pos(s_modal_desc_msg, 260, 156);
    lv_obj_set_size(s_modal_desc_msg, 632, 40);
    lv_label_set_long_mode(s_modal_desc_msg, LV_LABEL_LONG_MODE_WRAP);

    lv_obj_t *dot = mk_obj(panel);
    lv_obj_set_pos(dot, 260, 438);
    lv_obj_set_size(dot, 8, 8);
    lv_obj_set_style_radius(dot, 4, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(C_GREEN), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_t *instock = mk_label(panel, "In stock at BUG Holon Mall  -  Branch 40", &lv_font_montserrat_14, C_GREEN);
    lv_obj_set_pos(instock, 276, 430);
    lv_obj_set_size(instock, 560, 24);

    lv_obj_t *hint = mk_label(panel, "Tap anywhere to close", &lv_font_montserrat_12, C_MUTED);
    lv_obj_set_pos(hint, 260, 462);
    lv_obj_set_size(hint, 400, 18);

    if (g_desc_ready_id == g->id && g_desc_buf) {
        if (s_modal_desc_msg) {
            lv_obj_add_flag(s_modal_desc_msg, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_remove_flag(s_modal_desc, LV_OBJ_FLAG_HIDDEN);
        lv_image_set_src(s_modal_desc, &s_desc_dsc);
        s_desc_shown = true;
    }

    // Transparent full-screen catcher: any tap closes the details,
    // including taps on the panel, image and X button.
    lv_obj_t *catcher = lv_obj_create(s_modal);
    lv_obj_remove_flag(catcher, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(catcher, GD_W, GD_H);
    lv_obj_set_pos(catcher, 0, 0);
    lv_obj_set_style_bg_opa(catcher, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(catcher, 0, 0);
    lv_obj_set_style_radius(catcher, 0, 0);
    lv_obj_set_style_pad_all(catcher, 0, 0);
    lv_obj_add_flag(catcher, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(catcher, close_btn_click, LV_EVENT_CLICKED, NULL);
}

static void update_modal(void)
{
    if (!s_modal || s_modal_game < 0 || s_modal_game >= g_game_count) {
        return;
    }
    gd_game_t *g = &g_games[s_modal_game];
    if (!s_desc_requested) {
        s_desc_requested = true;
        gd_net_request_desc(g->id);
    }
    if (s_desc_shown) {
        return;
    }
    if (g_desc_ready_id == g->id) {
        if (s_modal_desc_msg) {
            lv_obj_add_flag(s_modal_desc_msg, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_modal_desc) {
            lv_obj_remove_flag(s_modal_desc, LV_OBJ_FLAG_HIDDEN);
            lv_image_set_src(s_modal_desc, &s_desc_dsc);
        }
        s_desc_shown = true;
    } else if (g_desc_failed_id == g->id) {
        if (s_modal_desc_msg) {
            lv_label_set_text(s_modal_desc_msg, "Hebrew description is available when the kiosk is online.");
        }
    }
}

static void portal_cancel_click(lv_event_t *e)
{
    gd_net_portal_stop();
}

static void build_portal(void)
{
    s_portal = lv_obj_create(lv_layer_top());
    lv_obj_remove_flag(s_portal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_portal, GD_W, GD_H);
    lv_obj_set_pos(s_portal, 0, 0);
    lv_obj_set_style_bg_color(s_portal, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_portal, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_portal, 0, 0);
    lv_obj_set_style_radius(s_portal, 0, 0);
    lv_obj_set_style_pad_all(s_portal, 0, 0);

    lv_obj_t *panel = lv_obj_create(s_portal);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(panel, 640, 400);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x111923), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel, 1, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x2A3A4D), 0);
    lv_obj_set_style_radius(panel, 20, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_set_style_clip_corner(panel, true, 0);

    lv_obj_t *stripe = mk_obj(panel);
    lv_obj_set_size(stripe, 640, 6);
    lv_obj_set_style_bg_color(stripe, lv_color_hex(C_RED), 0);
    lv_obj_set_style_bg_opa(stripe, LV_OPA_COVER, 0);

    lv_obj_t *title = mk_label(panel, "Wi-Fi Setup", &lv_font_montserrat_28, C_TEXT);
    lv_obj_set_pos(title, 36, 28);
    lv_obj_set_size(title, 568, 40);

    lv_obj_t *s1 = mk_label(panel, "1. On your phone, connect to this Wi-Fi network:", &lv_font_montserrat_14, C_MUTED);
    lv_obj_set_pos(s1, 36, 82);
    lv_obj_set_size(s1, 568, 22);

    lv_obj_t *ssid = mk_label(panel, GD_AP_SSID, &lv_font_montserrat_24, C_TEXT);
    lv_obj_set_pos(ssid, 36, 108);
    lv_obj_set_size(ssid, 568, 30);

    lv_obj_t *pw = mk_label(panel, "Password:  " GD_AP_PASS, &lv_font_montserrat_18, C_GREEN);
    lv_obj_set_pos(pw, 36, 142);
    lv_obj_set_size(pw, 568, 26);

    lv_obj_t *s2 = mk_label(panel, "2. The setup page opens automatically.", &lv_font_montserrat_14, C_MUTED);
    lv_obj_set_pos(s2, 36, 188);
    lv_obj_set_size(s2, 568, 22);

    lv_obj_t *s3 = mk_label(panel, "If it does not, open  http://192.168.4.1", &lv_font_montserrat_14, 0x60A5FA);
    lv_obj_set_pos(s3, 36, 212);
    lv_obj_set_size(s3, 568, 22);

    s_portal_note = mk_label(panel, "Waiting for setup...", &lv_font_montserrat_12, C_MUTED);
    lv_obj_set_pos(s_portal_note, 36, 252);
    lv_obj_set_size(s_portal_note, 568, 40);
    lv_label_set_long_mode(s_portal_note, LV_LABEL_LONG_MODE_WRAP);

    lv_obj_t *spin = lv_spinner_create(panel);
    lv_obj_set_size(spin, 34, 34);
    lv_obj_set_pos(spin, 36, 318);
    lv_obj_set_style_arc_color(spin, lv_color_hex(C_RED), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(spin, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spin, lv_color_hex(0x263445), LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 4, LV_PART_MAIN);

    lv_obj_t *cancel = lv_button_create(panel);
    lv_obj_set_size(cancel, 160, 42);
    lv_obj_set_pos(cancel, 444, 314);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_radius(cancel, 12, 0);
    lv_obj_set_style_shadow_width(cancel, 0, 0);
    lv_obj_set_style_border_width(cancel, 1, 0);
    lv_obj_set_style_border_color(cancel, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(cancel, portal_cancel_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ctl = mk_label(cancel, "Cancel", &lv_font_montserrat_14, C_TEXT);
    lv_obj_center(ctl);

    lv_obj_add_flag(s_portal, LV_OBJ_FLAG_HIDDEN);
    s_portal_shown = false;
}

static void update_portal(void)
{
    bool active = g_status.portal_active;
    if (active != s_last_portal_state) {
        s_last_portal_state = active;
        if (active) {
            if (s_modal) {
                close_details();
            }
            if (!s_portal) {
                build_portal();
            }
            if (s_portal) {
                lv_obj_remove_flag(s_portal, LV_OBJ_FLAG_HIDDEN);
                lv_obj_move_foreground(s_portal);
                s_portal_shown = true;
            }
        } else if (s_portal) {
            lv_obj_add_flag(s_portal, LV_OBJ_FLAG_HIDDEN);
            s_portal_shown = false;
        }
    }
    if (active && s_portal_shown && s_portal_note) {
        lv_label_set_text(s_portal_note, g_status.note[0] ? g_status.note : "Waiting for setup...");
    }
}

static void update_status(void)
{
    const char *badge = "CACHE";
    uint32_t bcol = 0x334155;
    uint32_t txt = 0xE2E8F0;
    if (g_status.portal_active) {
        badge = "SETUP";
        bcol = C_AMBER;
        txt = 0x451A03;
    } else if (g_status.syncing) {
        badge = "SYNC";
        bcol = C_AMBER;
        txt = 0x451A03;
    } else if (g_status.server_online) {
        badge = "LIVE";
        bcol = C_GREEN;
        txt = 0x052E16;
    }
    if (s_live_pill) {
        lv_obj_set_style_bg_color(s_live_pill, lv_color_hex(bcol), 0);
        lv_obj_set_style_bg_opa(s_live_pill, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(s_live_pill, lv_color_hex(bcol), 0);
        lv_obj_set_style_bg_color(s_live_dot, lv_color_hex(txt), 0);
        lv_obj_set_style_bg_opa(s_live_dot, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(s_live_lbl, lv_color_hex(txt), 0);
        lv_label_set_text(s_live_lbl, badge);
    }

    if (s_ip_lbl) {
        if (g_status.portal_active) {
            lv_label_set_text(s_ip_lbl, "192.168.4.1 (setup)");
        } else if (g_status.wifi_connected) {
            lv_label_set_text(s_ip_lbl, g_status.ip);
        } else {
            lv_label_set_text(s_ip_lbl, "");
        }
    }

    if (s_sync_lbl) {
        char buf[160];
        if (g_status.portal_active) {
            snprintf(buf, sizeof(buf), "%s", g_status.note[0] ? g_status.note : "Open the setup page on your phone");
        } else if (g_status.syncing) {
            snprintf(buf, sizeof(buf), "Syncing live from BUG.co.il...");
        } else if (g_in_stock_count > 0 && g_status.last_sync_ms) {
            uint32_t age = (gd_now_ms() - g_status.last_sync_ms) / 1000;
            char when[32];
            if (age < 60) {
                snprintf(when, sizeof(when), "%us ago", (unsigned)age);
            } else if (age < 3600) {
                snprintf(when, sizeof(when), "%um ago", (unsigned)(age / 60));
            } else {
                snprintf(when, sizeof(when), "%uh ago", (unsigned)(age / 3600));
            }
            snprintf(buf, sizeof(buf), "Synced %s  |  %d games", when, g_in_stock_count);
        } else if (g_in_stock_count > 0) {
            snprintf(buf, sizeof(buf), "Cached catalog  |  %d games", g_in_stock_count);
        } else {
            snprintf(buf, sizeof(buf), "Connecting to BUG.co.il...");
        }
        lv_label_set_text(s_sync_lbl, buf);
    }

    if (s_foot_left) {
        char buf[96];
        if (g_status.covers_loaded > 0) {
            snprintf(buf, sizeof(buf), "In stock only  |  %d games  |  %d covers cached",
                     g_in_stock_count, g_status.covers_loaded);
        } else {
            snprintf(buf, sizeof(buf), "In stock only  |  %d games", g_in_stock_count);
        }
        lv_label_set_text(s_foot_left, buf);
    }
    if (s_foot_right) {
        char buf[96];
        if (g_status.wifi_connected) {
            snprintf(buf, sizeof(buf), "%s  |  %s", g_status.ssid[0] ? g_status.ssid : "Wi-Fi", g_status.ip);
        } else {
            snprintf(buf, sizeof(buf), "GameDeck IoT  |  offline");
        }
        lv_label_set_text(s_foot_right, buf);
    }
}

static void ui_tick(lv_timer_t *t)
{
    if (s_building) {
        build_cards_chunk(10);
    }
    if (g_ui_catalog_dirty) {
        g_ui_catalog_dirty = false;
        update_tabs();
        rebuild_cards();
    }
    if (g_ui_covers_dirty) {
        g_ui_covers_dirty = false;
        update_card_covers();
    }
    update_status();
    update_modal();
    update_portal();
    if (s_view_mode != VIEW_3X3 && !s_modal && !s_portal_shown &&
        lv_display_get_inactive_time(NULL) >= VIEW_IDLE_RESET_MS) {
        ESP_LOGI(TAG, "inactivity 2m -> resetting view mode to 3x3");
        apply_view_mode(VIEW_3X3);
    }
}

static void build_placeholder(void)
{
    s_ph_data = (uint16_t *)heap_caps_malloc(GD_COVER_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ph_data) {
        return;
    }
    for (int y = 0; y < GD_COVER_SIZE; y++) {
        for (int x = 0; x < GD_COVER_SIZE; x++) {
            uint16_t c = (((x / 12) + (y / 12)) & 1) ? 0x1E293B : 0x172029;
            s_ph_data[y * GD_COVER_SIZE + x] = c;
        }
    }
    s_ph.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_ph.header.cf = LV_COLOR_FORMAT_RGB565;
    s_ph.header.w = GD_COVER_SIZE;
    s_ph.header.h = GD_COVER_SIZE;
    s_ph.header.stride = GD_COVER_SIZE * 2;
    s_ph.data_size = GD_COVER_BYTES;
    s_ph.data = (const uint8_t *)s_ph_data;
}

static void build_header(lv_obj_t *scr)
{
    lv_obj_t *hdr = mk_obj(scr);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_size(hdr, GD_W, HEADER_H);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(hdr, 1, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(hdr, lv_color_hex(0x1E293B), 0);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *logo = mk_obj(hdr);
    lv_obj_set_pos(logo, 16, 11);
    lv_obj_set_size(logo, 40, 40);
    lv_obj_set_style_bg_color(logo, lv_color_hex(C_RED), 0);
    lv_obj_set_style_bg_opa(logo, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(logo, 11, 0);
    lv_obj_t *ll = mk_label(logo, "BUG", &lv_font_montserrat_14, 0xFFFFFF);
    lv_obj_center(ll);

    lv_obj_t *t1 = mk_label(hdr, "BUG - HOLON MALL", &lv_font_montserrat_20, C_TEXT);
    lv_obj_set_pos(t1, 66, 8);
    lv_obj_set_size(t1, 290, 24);
    lv_obj_t *t2 = mk_label(hdr, "Branch 40  |  GameDeck IoT", &lv_font_montserrat_12, C_MUTED);
    lv_obj_set_pos(t2, 66, 33);
    lv_obj_set_size(t2, 290, 18);

    s_view_btn = lv_button_create(hdr);
    lv_obj_set_size(s_view_btn, 108, 40);
    lv_obj_set_pos(s_view_btn, 392, 11);
    lv_obj_set_style_bg_color(s_view_btn, lv_color_hex(0x0070D1), 0);
    lv_obj_set_style_bg_color(s_view_btn, lv_color_hex(0x003B73), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_view_btn, 12, 0);
    lv_obj_set_style_border_width(s_view_btn, 2, 0);
    lv_obj_set_style_border_color(s_view_btn, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_shadow_width(s_view_btn, 0, 0);
    lv_obj_add_event_cb(s_view_btn, view_click, LV_EVENT_CLICKED, NULL);
    s_view_lbl = mk_label(s_view_btn, VIEW_LABELS[s_view_mode], &lv_font_montserrat_24, 0xFFFFFF);
    lv_obj_center(s_view_lbl);

    s_live_pill = mk_obj(hdr);
    lv_obj_set_pos(s_live_pill, 540, 13);
    lv_obj_set_size(s_live_pill, 74, 24);
    lv_obj_set_style_radius(s_live_pill, 12, 0);
    lv_obj_set_style_border_width(s_live_pill, 0, 0);
    s_live_dot = mk_obj(s_live_pill);
    lv_obj_set_pos(s_live_dot, 9, 8);
    lv_obj_set_size(s_live_dot, 8, 8);
    lv_obj_set_style_radius(s_live_dot, 4, 0);
    s_live_lbl = mk_label(s_live_pill, "CACHE", &lv_font_montserrat_12, C_MUTED);
    lv_obj_set_pos(s_live_lbl, 22, 4);
    lv_obj_set_size(s_live_lbl, 48, 16);

    s_ip_lbl = mk_label(hdr, "", &lv_font_montserrat_12, C_MUTED);
    lv_obj_set_pos(s_ip_lbl, 624, 16);
    lv_obj_set_size(s_ip_lbl, 116, 18);

    s_sync_lbl = mk_label(hdr, "Searching for GameDeck server...", &lv_font_montserrat_12, C_MUTED);
    lv_obj_set_pos(s_sync_lbl, 540, 38);
    lv_obj_set_size(s_sync_lbl, 200, 16);

    lv_obj_t *sync = lv_button_create(hdr);
    lv_obj_set_size(sync, 200, 36);
    lv_obj_set_pos(sync, 748, 13);
    lv_obj_set_style_bg_color(sync, lv_color_hex(C_RED), 0);
    lv_obj_set_style_radius(sync, 10, 0);
    lv_obj_set_style_shadow_width(sync, 0, 0);
    lv_obj_set_style_border_width(sync, 0, 0);
    lv_obj_add_event_cb(sync, sync_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = mk_label(sync, "Sync Now", &lv_font_montserrat_12, 0xFFFFFF);
    lv_obj_center(sl);
}

static void build_tabs(lv_obj_t *scr)
{
    s_tabs = mk_obj(scr);
    lv_obj_set_pos(s_tabs, 0, TABS_Y);
    lv_obj_set_size(s_tabs, GD_W, TABS_H);
    lv_obj_set_style_pad_left(s_tabs, 16, 0);
    lv_obj_set_style_pad_top(s_tabs, 9, 0);
    lv_obj_set_style_pad_column(s_tabs, 8, 0);
    lv_obj_set_flex_flow(s_tabs, LV_FLEX_FLOW_ROW);

    static const char *names[6] = {"ALL", "PS5", "PS4", "Switch", "Switch 2", "Xbox"};
    static const int widths[6] = {96, 104, 104, 132, 140, 112};
    for (int i = 0; i < 6; i++) {
        s_tab_btn[i] = lv_button_create(s_tabs);
        lv_obj_set_size(s_tab_btn[i], widths[i], 36);
        lv_obj_set_style_radius(s_tab_btn[i], 18, 0);
        lv_obj_set_style_shadow_width(s_tab_btn[i], 0, 0);
        lv_obj_set_style_border_width(s_tab_btn[i], 1, 0);
        lv_obj_set_style_bg_color(s_tab_btn[i], lv_color_hex(C_CARD), 0);
        lv_obj_set_style_border_color(s_tab_btn[i], lv_color_hex(C_LINE), 0);
        lv_obj_set_style_pad_all(s_tab_btn[i], 0, 0);
        s_tab_lbl[i] = mk_label(s_tab_btn[i], names[i], &lv_font_montserrat_12, C_MUTED);
        lv_obj_center(s_tab_lbl[i]);
        lv_obj_add_event_cb(s_tab_btn[i], tab_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    style_tab(0, true);

    lv_obj_t *in_stock = mk_obj(scr);
    lv_obj_set_pos(in_stock, 856, 75);
    lv_obj_set_size(in_stock, 152, 28);
    lv_obj_set_style_radius(in_stock, 14, 0);
    lv_obj_set_style_bg_color(in_stock, lv_color_hex(C_GREEN), 0);
    lv_obj_set_style_bg_opa(in_stock, LV_OPA_20, 0);
    lv_obj_set_style_border_width(in_stock, 1, 0);
    lv_obj_set_style_border_color(in_stock, lv_color_hex(C_GREEN), 0);
    lv_obj_set_style_border_opa(in_stock, LV_OPA_60, 0);
    lv_obj_t *isl = mk_label(in_stock, "IN STOCK ONLY", &lv_font_montserrat_12, C_GREEN);
    lv_obj_center(isl);
}

void gd_ui_init(void)
{
    ESP_LOGI(TAG, "ui: start");
    build_placeholder();
    ESP_LOGI(TAG, "ui: placeholder");
    s_desc_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_desc_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_desc_dsc.header.w = GD_DESC_W;
    s_desc_dsc.header.h = GD_DESC_H;
    s_desc_dsc.header.stride = GD_DESC_W * 2;
    s_desc_dsc.data_size = GD_DESC_BYTES;
    s_desc_dsc.data = g_desc_buf;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);

    build_header(scr);
    ESP_LOGI(TAG, "ui: header");
    build_tabs(scr);
    ESP_LOGI(TAG, "ui: tabs");

    s_grid = mk_obj(scr);
    lv_obj_add_flag(s_grid, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_grid, 0, GRID_Y);
    lv_obj_set_size(s_grid, GRID_W, GRID_H);
    lv_obj_set_style_pad_all(s_grid, 10, 0);
    lv_obj_set_scroll_dir(s_grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_grid, LV_SCROLLBAR_MODE_ON);
    lv_obj_set_style_width(s_grid, 6, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_grid, lv_color_hex(0x334155), LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_grid, 3, LV_PART_SCROLLBAR);

    s_up_btn = lv_button_create(scr);
    lv_obj_set_size(s_up_btn, 50, 86);
    lv_obj_set_pos(s_up_btn, 970, 132);
    lv_obj_set_style_bg_color(s_up_btn, lv_color_hex(0x0070D1), 0);
    lv_obj_set_style_bg_opa(s_up_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_up_btn, 18, 0);
    lv_obj_set_style_border_width(s_up_btn, 2, 0);
    lv_obj_set_style_border_color(s_up_btn, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_shadow_width(s_up_btn, 0, 0);
    lv_obj_set_style_bg_color(s_up_btn, lv_color_hex(0x003B73), LV_STATE_PRESSED);
    lv_obj_add_event_cb(s_up_btn, scroll_up_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ul = mk_label(s_up_btn, "^", &lv_font_montserrat_32, 0xFFFFFF);
    lv_obj_center(ul);

    s_down_btn = lv_button_create(scr);
    lv_obj_set_size(s_down_btn, 50, 86);
    lv_obj_set_pos(s_down_btn, 970, 444);
    lv_obj_set_style_bg_color(s_down_btn, lv_color_hex(0x0070D1), 0);
    lv_obj_set_style_bg_opa(s_down_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_down_btn, 18, 0);
    lv_obj_set_style_border_width(s_down_btn, 2, 0);
    lv_obj_set_style_border_color(s_down_btn, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_shadow_width(s_down_btn, 0, 0);
    lv_obj_set_style_bg_color(s_down_btn, lv_color_hex(0x003B73), LV_STATE_PRESSED);
    lv_obj_add_event_cb(s_down_btn, scroll_down_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *dl = mk_label(s_down_btn, "v", &lv_font_montserrat_32, 0xFFFFFF);
    lv_obj_center(dl);

    s_empty = mk_label(scr, "Waiting for the catalog...", &lv_font_montserrat_18, C_MUTED);
    lv_obj_set_pos(s_empty, 0, 330);
    lv_obj_set_size(s_empty, GD_W, 30);
    lv_obj_set_style_text_align(s_empty, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *ftr = mk_obj(scr);
    lv_obj_set_pos(ftr, 0, FOOTER_Y);
    lv_obj_set_size(ftr, GD_W, 24);
    lv_obj_set_style_bg_color(ftr, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_bg_opa(ftr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ftr, 1, 0);
    lv_obj_set_style_border_side(ftr, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(ftr, lv_color_hex(0x1E293B), 0);
    lv_obj_remove_flag(ftr, LV_OBJ_FLAG_CLICKABLE);

    s_foot_left = mk_label(ftr, "In stock only", &lv_font_montserrat_12, C_MUTED);
    lv_obj_set_pos(s_foot_left, 16, 4);
    lv_obj_set_size(s_foot_left, 560, 16);
    s_foot_right = mk_label(ftr, "GameDeck IoT", &lv_font_montserrat_12, C_MUTED);
    lv_obj_align(s_foot_right, LV_ALIGN_RIGHT_MID, -16, 0);

    update_tabs();
    ESP_LOGI(TAG, "ui: building cards");
    rebuild_cards();
    ESP_LOGI(TAG, "ui: cards done");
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
    apply_view_mode((view_mode_t)mode);
    bsp_display_unlock();
}
