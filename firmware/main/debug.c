// GameDeck P4 diagnostics: LAN screenshot endpoint.
// GET http://<kiosk-ip>:8080/screen.bmp returns the live 1024x600 LVGL screen.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"

#include "app.h"

static const char *TAG = "gd-debug";
static httpd_handle_t s_srv;
static uint8_t *s_bmp;
static bool s_busy;

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static esp_err_t screen_get(httpd_req_t *req)
{
    if (s_busy) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "busy");
        return ESP_FAIL;
    }
    s_busy = true;
    const int w = GD_W, h = GD_H;
    const int row = w * 3;
    const int pad = (4 - (row & 3)) & 3;
    const int data = (row + pad) * h;
    const int total = 54 + data;
    if (!s_bmp) {
        s_bmp = (uint8_t *)heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_bmp) {
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        return ESP_FAIL;
    }
    if (!bsp_display_lock(2000)) {
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "lvgl busy");
        return ESP_FAIL;
    }
    lv_draw_buf_t *snap = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
    if (!snap) {
        bsp_display_unlock();
        s_busy = false;
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "snapshot failed");
        return ESP_FAIL;
    }
    const uint8_t *src = snap->data;
    uint32_t stride = snap->header.stride;

    memset(s_bmp, 0, 54);
    s_bmp[0] = 'B';
    s_bmp[1] = 'M';
    put32(s_bmp + 2, total);
    put32(s_bmp + 10, 54);
    put32(s_bmp + 14, 40);
    put32(s_bmp + 18, (uint32_t)w);
    put32(s_bmp + 22, (uint32_t)h);
    put16(s_bmp + 26, 1);
    put16(s_bmp + 28, 24);
    put32(s_bmp + 34, (uint32_t)data);

    for (int y = 0; y < h; y++) {
        const uint16_t *line = (const uint16_t *)(src + (size_t)(h - 1 - y) * stride);
        uint8_t *dst = s_bmp + 54 + (size_t)y * (row + pad);
        for (int x = 0; x < w; x++) {
            uint16_t p = line[x];
            uint8_t r = (p >> 11) & 0x1F;
            uint8_t g = (p >> 5) & 0x3F;
            uint8_t b = p & 0x1F;
            dst[x * 3 + 0] = (uint8_t)((b * 255 + 15) / 31);
            dst[x * 3 + 1] = (uint8_t)((g * 255 + 31) / 63);
            dst[x * 3 + 2] = (uint8_t)((r * 255 + 15) / 31);
        }
    }
    lv_draw_buf_destroy(snap);
    bsp_display_unlock();

    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, (const char *)s_bmp, total);
    s_busy = false;
    return err;
}

static esp_err_t view_get(httpd_req_t *req)
{
    char q[32] = {0};
    int mode = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char val[8] = {0};
        if (httpd_query_key_value(q, "m", val, sizeof(val)) == ESP_OK) {
            mode = atoi(val);
        }
    }
    gd_ui_set_view_mode(mode);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

void gd_debug_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 8080;
    cfg.ctrl_port = 32769;
    cfg.max_uri_handlers = 4;
    cfg.stack_size = 12288;
    cfg.lru_purge_enable = true;
    if (httpd_start(&s_srv, &cfg) != ESP_OK) {
        ESP_LOGW(TAG, "screenshot server failed to start");
        return;
    }
    httpd_uri_t uri = {.uri = "/screen.bmp", .method = HTTP_GET, .handler = screen_get};
    httpd_register_uri_handler(s_srv, &uri);
    httpd_uri_t vuri = {.uri = "/view", .method = HTTP_GET, .handler = view_get};
    httpd_register_uri_handler(s_srv, &vuri);
    ESP_LOGI(TAG, "screenshot: http://<kiosk-ip>:8080/screen.bmp");
}
