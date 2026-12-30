// GameDeck IoT - BUG Holon Mall (Branch 40) - ESP32-P4 7" kiosk
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"

#include "app.h"

static const char *TAG = "gamedeck";

gd_game_t *g_games;
uint8_t *g_desc_buf;
SemaphoreHandle_t g_data_mutex;
gd_status_t g_status;
int g_game_count;
int g_console_counts[GD_CONSOLE_COUNT];
int g_in_stock_count;
uint32_t g_catalog_version;
char g_catalog_etag[96];

void app_main(void)
{
    ESP_LOGI(TAG, "=== GameDeck IoT P4 kiosk v%s ===", GD_FW_VERSION);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    g_data_mutex = xSemaphoreCreateMutex();
    g_games = (gd_game_t *)heap_caps_calloc(GD_MAX_GAMES, sizeof(gd_game_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_desc_buf = (uint8_t *)heap_caps_malloc(GD_DESC_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!g_games || !g_desc_buf) {
        ESP_LOGE(TAG, "PSRAM alloc failed: games=%p desc=%p", g_games, g_desc_buf);
    }

    gd_store_init();
    gd_catalog_load_cache();

    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BSP_LCD_DRAW_BUFF_SIZE,
        .double_buffer = BSP_LCD_DRAW_BUFF_DOUBLE,
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
            .sw_rotate = false,
        }
    };
    cfg.lvgl_port_cfg.task_stack = 12288;
    lv_display_t *disp = bsp_display_start_with_config(&cfg);
    ESP_LOGI(TAG, "display=%p psram free=%u", disp,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (!disp) {
        ESP_LOGE(TAG, "display init failed");
        return;
    }
    bsp_display_backlight_on();

    ESP_LOGI(TAG, "locking LVGL");
    bsp_display_lock(0);
    ESP_LOGI(TAG, "LVGL locked");
    gd_ui_init();
    ESP_LOGI(TAG, "UI init done");
    bsp_display_unlock();

    gd_net_start();

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        ESP_LOGI(TAG, "alive heap=%u internal=%u (min %u) psram=%u games=%d",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 g_game_count);
    }
}
