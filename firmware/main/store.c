#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_heap_caps.h"

#include "app.h"

static const char *TAG = "gd-store";
static bool s_mounted;

#define CATALOG_PATH "/spiffs/catalog.json"
#define CATALOG_TMP  "/spiffs/catalog.tmp"
#define ETAG_PATH    "/spiffs/catalog.etag"
#define STOCK_PATH   "/spiffs/stock.bin"
#define STOCK_TMP    "/spiffs/stock.tmp"
#define FOUND_PATH   "/spiffs/found.bin"
#define FOUND_TMP    "/spiffs/found.tmp"
#define FOUND_MAGIC  0x31464447u   // "GDF1"
#define STOCK_MAGIC  0x31534447u   // "GDS1"

typedef struct {
    int32_t id;
    uint8_t state;
    uint8_t misses;
    uint8_t presale;
    uint8_t unlisted;
    int32_t price;      // last price read from the site
} stock_rec_t;

typedef struct {
    int32_t id;
    int32_t price;
    int32_t console;
    char title[GD_TITLE_LEN];
} found_rec_t;

esp_err_t gd_store_init(void)
{
    if (s_mounted) {
        return ESP_OK;
    }
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = "storage",
        .max_files = 64,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS mount failed: %s", esp_err_to_name(err));
        return err;
    }
    size_t total = 0, used = 0;
    esp_spiffs_info("storage", &total, &used);
    ESP_LOGI(TAG, "SPIFFS mounted: %u KB total, %u KB used",
             (unsigned)(total / 1024), (unsigned)(used / 1024));
    s_mounted = true;
    return ESP_OK;
}

esp_err_t gd_store_read_catalog(char **out, size_t *out_len)
{
    if (!out || !out_len) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    *out_len = 0;
    FILE *f = fopen(CATALOG_PATH, "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 2 * 1024 * 1024) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    char *buf = (char *)heap_caps_malloc((size_t)sz + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return ESP_FAIL;
    }
    buf[got] = 0;
    *out = buf;
    *out_len = got;
    return ESP_OK;
}

esp_err_t gd_store_write_catalog(const char *data, size_t len)
{
    if (!data || len < 32) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(CATALOG_TMP, "wb");
    if (!f) {
        ESP_LOGE(TAG, "cannot open catalog tmp");
        return ESP_FAIL;
    }
    size_t wr = fwrite(data, 1, len, f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (wr != len) {
        remove(CATALOG_TMP);
        return ESP_FAIL;
    }
    remove(CATALOG_PATH);
    if (rename(CATALOG_TMP, CATALOG_PATH) != 0) {
        ESP_LOGE(TAG, "catalog rename failed");
        remove(CATALOG_TMP);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "catalog saved (%u bytes)", (unsigned)len);
    return ESP_OK;
}

esp_err_t gd_store_load_etag(void)
{
    FILE *f = fopen(ETAG_PATH, "rb");
    if (!f) {
        g_catalog_etag[0] = 0;
        return ESP_ERR_NOT_FOUND;
    }
    size_t n = fread(g_catalog_etag, 1, sizeof(g_catalog_etag) - 1, f);
    fclose(f);
    g_catalog_etag[n] = 0;
    // strip whitespace / CRLF
    while (n > 0 && (g_catalog_etag[n - 1] == '\n' || g_catalog_etag[n - 1] == '\r' ||
                     g_catalog_etag[n - 1] == ' ')) {
        g_catalog_etag[--n] = 0;
    }
    return n ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t gd_store_save_etag(const char *etag)
{
    if (!etag) {
        etag = "";
    }
    FILE *f = fopen(ETAG_PATH, "wb");
    if (!f) {
        return ESP_FAIL;
    }
    fwrite(etag, 1, strlen(etag), f);
    fclose(f);
    return ESP_OK;
}

// The last confirmed branch stock and site price survive a reboot, so the kiosk neither shows
// unchecked games nor starts empty while the first sweep runs.
esp_err_t gd_store_save_stock(const gd_game_t *games, int n)
{
    if (!games || n <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(STOCK_TMP, "wb");
    if (!f) {
        return ESP_FAIL;
    }
    uint32_t hdr[2] = {STOCK_MAGIC, (uint32_t)n};
    bool ok = fwrite(hdr, sizeof(hdr), 1, f) == 1;
    for (int i = 0; ok && i < n; i++) {
        stock_rec_t r = {
            .id = games[i].id,
            .state = games[i].stock.state,
            .misses = games[i].stock.misses,
            .presale = games[i].stock.presale ? 1 : 0,
            .unlisted = games[i].stock.unlisted,
            .price = games[i].price,
        };
        ok = fwrite(&r, sizeof(r), 1, f) == 1;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    if (!ok) {
        remove(STOCK_TMP);
        return ESP_FAIL;
    }
    remove(STOCK_PATH);
    if (rename(STOCK_TMP, STOCK_PATH) != 0) {
        remove(STOCK_TMP);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void gd_store_load_stock(gd_game_t *games, int n)
{
    FILE *f = fopen(STOCK_PATH, "rb");
    if (!f) {
        return;
    }
    uint32_t hdr[2] = {0};
    if (fread(hdr, sizeof(hdr), 1, f) == 1 && hdr[0] == STOCK_MAGIC && hdr[1] <= GD_MAX_GAMES) {
        stock_rec_t r;
        for (uint32_t k = 0; k < hdr[1] && fread(&r, sizeof(r), 1, f) == 1; k++) {
            if (r.state > GD_STOCK_OUT) {
                continue;
            }
            for (int i = 0; i < n; i++) {
                if (games[i].id == r.id) {
                    games[i].stock.state = r.state;
                    games[i].stock.misses = r.misses;
                    games[i].stock.presale = r.presale != 0;
                    games[i].stock.unlisted = r.unlisted;
                    if (r.price > 0) {
                        games[i].price = r.price;   // newer than the bundled one
                    }
                    break;
                }
            }
        }
    }
    fclose(f);
}

// Games found on the site since the catalog was bundled. One that left the site
// and is not in stock is dropped here, so the list cannot grow forever.
esp_err_t gd_store_save_found(const gd_game_t *games, int n)
{
    FILE *f = fopen(FOUND_TMP, "wb");
    if (!f) {
        return ESP_FAIL;
    }
    uint32_t magic = FOUND_MAGIC;
    bool ok = fwrite(&magic, sizeof(magic), 1, f) == 1;
    for (int i = 0; ok && i < n; i++) {
        const gd_game_t *g = &games[i];
        if (!g->found || (!g->on_site && !g->in_stock)) {
            continue;
        }
        found_rec_t r = {.id = g->id, .price = g->price, .console = g->console};
        memcpy(r.title, g->title, sizeof(r.title));
        ok = fwrite(&r, sizeof(r), 1, f) == 1;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    if (!ok) {
        remove(FOUND_TMP);
        return ESP_FAIL;
    }
    remove(FOUND_PATH);
    if (rename(FOUND_TMP, FOUND_PATH) != 0) {
        remove(FOUND_TMP);
        return ESP_FAIL;
    }
    return ESP_OK;
}

// Appends the saved games to games[0..n) and returns the new count.
int gd_store_load_found(gd_game_t *games, int n, int max)
{
    FILE *f = fopen(FOUND_PATH, "rb");
    if (!f) {
        return n;
    }
    uint32_t magic = 0;
    if (fread(&magic, sizeof(magic), 1, f) == 1 && magic == FOUND_MAGIC) {
        found_rec_t r;
        while (n < max && fread(&r, sizeof(r), 1, f) == 1) {
            bool known = r.id <= 0 || r.console < 0 || r.console >= GD_CONSOLE_COUNT;
            for (int i = 0; !known && i < n; i++) {
                known = games[i].id == r.id;
            }
            if (known) {
                continue;
            }
            gd_game_t *g = &games[n++];
            memset(g, 0, sizeof(*g));
            g->id = r.id;
            g->price = r.price;
            g->console = (gd_console_t)r.console;
            memcpy(g->title, r.title, sizeof(g->title));
            g->title[sizeof(g->title) - 1] = 0;
            g->found = true;
        }
    }
    fclose(f);
    return n;
}

static void cover_path(int32_t id, char *out, size_t n)
{
    snprintf(out, n, "/spiffs/t_%ld.bin", (long)id);
}

bool gd_store_load_cover(int32_t id, uint8_t *buf, size_t bytes)
{
    if (!buf || bytes != GD_COVER_BYTES) {
        return false;
    }
    char path[40];
    cover_path(id, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz != (long)bytes) {
        fclose(f);
        return false;
    }
    size_t got = fread(buf, 1, bytes, f);
    fclose(f);
    return got == bytes;
}

bool gd_store_save_cover(int32_t id, const uint8_t *buf, size_t bytes)
{
    if (!buf || bytes != GD_COVER_BYTES) {
        return false;
    }
    char path[40];
    cover_path(id, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }
    size_t wr = fwrite(buf, 1, bytes, f);
    fclose(f);
    if (wr != bytes) {
        remove(path);
        return false;
    }
    return true;
}
