#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "lvgl.h"
#include "stock.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define GD_W 1024
#define GD_H 600

#define GD_MAX_GAMES 512
#define GD_TITLE_LEN 140
#define GD_SKU_LEN 48

#define GD_COVER_SIZE 96
#define GD_COVER_BYTES (GD_COVER_SIZE * GD_COVER_SIZE * 2)

#define GD_DESC_W 440
#define GD_DESC_H 72
#define GD_DESC_BYTES (GD_DESC_W * GD_DESC_H * 2)

#define GD_UDP_PORT 4210
#define GD_HTTP_PORT 8000

#define GD_AP_SSID "GameDeck-WiFi-Setup"
#define GD_AP_PASS "gamedeck123"
#define GD_FW_VERSION "1.0.0"

typedef enum {
    GD_CONSOLE_PS5 = 0,
    GD_CONSOLE_PS4,
    GD_CONSOLE_SWITCH,
    GD_CONSOLE_SWITCH2,
    GD_CONSOLE_XBOX,
    GD_CONSOLE_COUNT
} gd_console_t;

typedef struct {
    int32_t id;
    char title[GD_TITLE_LEN];
    char sku[GD_SKU_LEN];
    gd_console_t console;
    int price;
    int old_price;               // regular price while on sale, 0 otherwise
    uint32_t sale_seen_ms;       // when the site last confirmed the sale
    bool in_stock;               // shown on screen: gd_game_shown()
    gd_stock_t stock;
    bool found;                  // added from the site, not from the bundled catalog
    bool on_site;                // listed in the latest price sync
    uint32_t stock_checked_ms;   // last branch check since boot, 0 = none
    uint8_t *cover_data;
    lv_image_dsc_t cover;
    bool cover_loaded;
    uint32_t cover_retry_ms;
    uint8_t *desc_data;          // cached 440x72 RGB565 Hebrew description
    bool desc_loaded;
} gd_game_t;

typedef struct {
    bool wifi_connected;
    bool portal_active;
    bool server_online;
    bool syncing;
    uint32_t last_sync_ms;
    char ip[32];
    char ssid[33];
    int covers_loaded;
    int covers_total;
    char note[96];
} gd_status_t;

extern gd_game_t *g_games;
extern int g_game_count;
extern int g_console_counts[GD_CONSOLE_COUNT];
extern int g_in_stock_count;
extern uint32_t g_catalog_version;
extern char g_catalog_etag[96];
extern gd_status_t g_status;
extern SemaphoreHandle_t g_data_mutex;

// The site refuses the kiosk, so nothing can be confirmed. Games that were never
// checked are then listed too, and the UI says stock and prices are unverified.
extern volatile bool g_unverified;

extern volatile bool g_ui_catalog_dirty;
extern volatile bool g_ui_covers_dirty;
extern volatile bool g_ui_status_dirty;
extern volatile bool g_ap_started;
extern volatile int32_t g_desc_ready_id;
extern volatile int32_t g_desc_failed_id;
extern uint8_t *g_desc_buf;

const char *gd_console_name(gd_console_t c);
uint32_t gd_console_color(gd_console_t c);
uint32_t gd_now_ms(void);

// storage
esp_err_t gd_store_init(void);
esp_err_t gd_store_read_catalog(char **out, size_t *out_len);
esp_err_t gd_store_write_catalog(const char *data, size_t len);
esp_err_t gd_store_load_etag(void);
esp_err_t gd_store_save_etag(const char *etag);
esp_err_t gd_store_save_stock(const gd_game_t *games, int n);
void gd_store_load_stock(gd_game_t *games, int n);
esp_err_t gd_store_save_found(const gd_game_t *games, int n);
int gd_store_load_found(gd_game_t *games, int n, int max);
bool gd_store_load_cover(int32_t id, uint8_t *buf, size_t bytes);
bool gd_store_save_cover(int32_t id, const uint8_t *buf, size_t bytes);

// catalog
bool gd_game_shown(const gd_game_t *g);
esp_err_t gd_catalog_load_cache(void);
bool gd_catalog_install(const char *json, size_t len);
void gd_catalog_free(void);
// Adds a game found on the site. The caller holds g_data_mutex. Returns NULL when full.
gd_game_t *gd_catalog_add_found(int32_t id, const char *title, gd_console_t con, int price);

// network
void gd_net_start(void);
void gd_net_request_sync(void);
void gd_net_request_desc(int32_t id);
void gd_net_portal_start(void);
void gd_net_portal_stop(void);
void gd_net_store_creds(const char *ssid, const char *pass);

// captive portal
esp_err_t gd_portal_start(void);
void gd_portal_stop(void);
bool gd_portal_is_active(void);
bool gd_portal_take_saved(char *ssid, size_t ssid_len, char *pass, size_t pass_len);

// UI
void gd_ui_init(void);
void gd_ui_notify_catalog(void);
void gd_ui_notify_covers(void);
void gd_ui_set_view_mode(int mode);
void gd_ui_notify_status(void);
void gd_debug_start(void);
