#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "cJSON.h"

#include "app.h"

static const char *TAG = "gd-catalog";

static int price_cmp(const void *a, const void *b)
{
    const gd_game_t *ga = (const gd_game_t *)a;
    const gd_game_t *gb = (const gd_game_t *)b;
    int pa = ga->price > 0 ? ga->price : 0x7FFFFFFF;
    int pb = gb->price > 0 ? gb->price : 0x7FFFFFFF;
    if (pa != pb) {
        return (pa > pb) - (pa < pb);
    }
    int t = strcasecmp(ga->title, gb->title);
    if (t != 0) {
        return t;
    }
    return (ga->id > gb->id) - (ga->id < gb->id);
}

volatile bool g_unverified;

bool gd_game_shown(const gd_game_t *g)
{
    return gd_stock_visible(&g->stock) ||
           (g_unverified && g->stock.state == GD_STOCK_UNKNOWN && !g->stock.presale);
}

static gd_game_t *alloc_games(void)
{
    return (gd_game_t *)heap_caps_calloc(GD_MAX_GAMES, sizeof(gd_game_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

const char *gd_console_name(gd_console_t c)
{
    switch (c) {
    case GD_CONSOLE_PS5:     return "PS5";
    case GD_CONSOLE_PS4:     return "PS4";
    case GD_CONSOLE_SWITCH:  return "Switch";
    case GD_CONSOLE_SWITCH2: return "Switch 2";
    case GD_CONSOLE_XBOX:    return "Xbox";
    default:                 return "Other";
    }
}

uint32_t gd_console_color(gd_console_t c)
{
    switch (c) {
    case GD_CONSOLE_PS5:     return 0x3B82F6;
    case GD_CONSOLE_PS4:     return 0x6366F1;
    case GD_CONSOLE_SWITCH:  return 0xEF4444;
    case GD_CONSOLE_SWITCH2: return 0xF97316;
    case GD_CONSOLE_XBOX:    return 0x22C55E;
    default:                 return 0x94A3B8;
    }
}

uint32_t gd_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) {
        return false;
    }
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, n) == 0) {
            return true;
        }
    }
    return false;
}

static bool ends_with_ci(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    if (b == 0 || b > a) {
        return false;
    }
    return strcasecmp(s + a - b, suffix) == 0;
}

static void clean_title(char *dst, const char *src, gd_console_t c)
{
    if (!src) {
        src = "";
    }
    snprintf(dst, GD_TITLE_LEN, "%s", src);

    const char *suffixes[4] = {0};
    int n = 0;
    switch (c) {
    case GD_CONSOLE_PS5:
        suffixes[n++] = " PlayStation 5";
        suffixes[n++] = " PS5";
        break;
    case GD_CONSOLE_PS4:
        suffixes[n++] = " PlayStation 4";
        suffixes[n++] = " PS4";
        break;
    case GD_CONSOLE_SWITCH2:
        suffixes[n++] = " Nintendo Switch 2";
        suffixes[n++] = " Switch 2";
        break;
    case GD_CONSOLE_SWITCH:
        suffixes[n++] = " Nintendo Switch";
        suffixes[n++] = " Switch";
        break;
    case GD_CONSOLE_XBOX:
        suffixes[n++] = " Xbox Series X";
        suffixes[n++] = " Xbox Series S";
        suffixes[n++] = " Xbox";
        break;
    default:
        break;
    }
    for (int i = 0; i < n; i++) {
        if (suffixes[i] && ends_with_ci(dst, suffixes[i])) {
            dst[strlen(dst) - strlen(suffixes[i])] = 0;
            break;
        }
    }
    // Titles come from an HTML shop; keep them to printable ASCII so the
    // Montserrat font never renders missing-glyph boxes.
    {
        char *w = dst;
        for (char *r = dst; *r; r++) {
            unsigned char ch = (unsigned char)*r;
            if (ch >= 0x20 && ch < 0x7F) {
                *w++ = (char)ch;
            } else if (ch == '\t') {
                *w++ = ' ';
            }
        }
        *w = 0;
        char *o = dst;
        bool space = false;
        for (char *r = dst; *r; r++) {
            if (*r == ' ') {
                if (!space) {
                    *o++ = ' ';
                }
                space = true;
            } else {
                *o++ = *r;
                space = false;
            }
        }
        *o = 0;
    }
    // trim trailing whitespace
    size_t len = strlen(dst);
    while (len > 0 && (dst[len - 1] == ' ' || dst[len - 1] == '\t')) {
        dst[--len] = 0;
    }
    if (len == 0) {
        snprintf(dst, GD_TITLE_LEN, "%s", src);
    }
}

static bool map_console(const char *name, gd_console_t *out)
{
    if (!name) {
        return false;
    }
    if (strcasecmp(name, "PlayStation 5") == 0 || contains_ci(name, "PS5")) {
        *out = GD_CONSOLE_PS5;
    } else if (strcasecmp(name, "PlayStation 4") == 0 || contains_ci(name, "PS4")) {
        *out = GD_CONSOLE_PS4;
    } else if (contains_ci(name, "Switch 2")) {
        *out = GD_CONSOLE_SWITCH2;
    } else if (contains_ci(name, "Switch")) {
        *out = GD_CONSOLE_SWITCH;
    } else if (contains_ci(name, "Xbox")) {
        *out = GD_CONSOLE_XBOX;
    } else {
        return false;
    }
    return true;
}

bool gd_catalog_install(const char *json, size_t len)
{
    if (!json || len < 32) {
        return false;
    }
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) {
        ESP_LOGE(TAG, "cJSON parse failed");
        return false;
    }
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "games");
    if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) < 1) {
        ESP_LOGE(TAG, "catalog has no games");
        cJSON_Delete(root);
        return false;
    }

    gd_game_t *games = alloc_games();
    if (!games) {
        ESP_LOGE(TAG, "no PSRAM for catalog");
        cJSON_Delete(root);
        return false;
    }

    int n = 0;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (n >= GD_MAX_GAMES) {
            break;
        }
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(it, "id");
        cJSON *jtitle = cJSON_GetObjectItemCaseSensitive(it, "title");
        cJSON *jconsole = cJSON_GetObjectItemCaseSensitive(it, "console");
        cJSON *jstock = cJSON_GetObjectItemCaseSensitive(it, "stock");
        if (!cJSON_IsNumber(jid) || !cJSON_IsString(jtitle) || !cJSON_IsString(jconsole)) {
            continue;
        }
        const char *stock = cJSON_GetStringValue(jstock);
        if (!stock || strcasecmp(stock, "in") != 0) {
            continue;
        }
        gd_console_t con;
        if (!map_console(cJSON_GetStringValue(jconsole), &con)) {
            continue;
        }
        gd_game_t *g = &games[n];
        g->id = (int32_t)cJSON_GetNumberValue(jid);
        clean_title(g->title, cJSON_GetStringValue(jtitle), con);
        g->console = con;
        // "stock":"in" here is only a snapshot from when the catalog was built.
        // The game stays hidden until Branch 40 confirms it.
        g->in_stock = false;

        cJSON *jsku = cJSON_GetObjectItemCaseSensitive(it, "sku");
        if (cJSON_IsString(jsku)) {
            snprintf(g->sku, sizeof(g->sku), "%s", cJSON_GetStringValue(jsku));
        }

        cJSON *jprice = cJSON_GetObjectItemCaseSensitive(it, "price");
        if (cJSON_IsNumber(jprice)) {
            g->price = (int)(cJSON_GetNumberValue(jprice) + 0.5);
        } else {
            cJSON *jpt = cJSON_GetObjectItemCaseSensitive(it, "price_text");
            if (cJSON_IsString(jpt)) {
                g->price = atoi(cJSON_GetStringValue(jpt));
            }
        }
        n++;
    }

    if (n == 0) {
        ESP_LOGE(TAG, "no in-stock games parsed");
        heap_caps_free(games);
        cJSON_Delete(root);
        return false;
    }

    // Never replace a healthy catalogue with a partial/off-hours stock pull.
    // SAP stock is static, so a >20% drop means a scrape/site failure.
    if (g_game_count >= 80 && n < (g_game_count * 8) / 10) {
        ESP_LOGW(TAG, "catalog looks partial (%d vs %d cached, below 80%%); keeping current cache",
                 n, g_game_count);
        heap_caps_free(games);
        cJSON_Delete(root);
        return false;
    }

    cJSON *jv = cJSON_GetObjectItemCaseSensitive(root, "v");
    uint32_t version = cJSON_IsNumber(jv) ? (uint32_t)cJSON_GetNumberValue(jv) : g_catalog_version;
    // Free the thousands of JSON nodes before reading files: each flash read
    // walks the whole heap, which made the first boot take over a minute.
    cJSON_Delete(root);

    n = gd_store_load_found(games, n, GD_MAX_GAMES);

    // Display order: cheapest first, then title.
    qsort(games, (size_t)n, sizeof(gd_game_t), price_cmp);

    gd_store_load_stock(games, n);

    // carry cached artwork and live stock over by product id
    gd_game_t *old = g_games;
    int oldn = g_game_count;
    int covers = 0;
    int descs = 0;
    if (old) {
        for (int i = 0; i < n; i++) {
            for (int j = 0; j < oldn; j++) {
                if (old[j].id != games[i].id) {
                    continue;
                }
                if (old[j].price == games[i].price) {
                    games[i].old_price = old[j].old_price;
                    games[i].sale_seen_ms = old[j].sale_seen_ms;
                }
                games[i].stock = old[j].stock;
                games[i].stock_checked_ms = old[j].stock_checked_ms;
                if (old[j].cover_loaded && old[j].cover_data) {
                    games[i].cover_data = old[j].cover_data;
                    games[i].cover = old[j].cover;
                    games[i].cover_loaded = true;
                    old[j].cover_data = NULL;
                    old[j].cover_loaded = false;
                }
                if (old[j].desc_loaded && old[j].desc_data) {
                    games[i].desc_data = old[j].desc_data;
                    games[i].desc_loaded = true;
                    old[j].desc_data = NULL;
                    old[j].desc_loaded = false;
                }
                break;
            }
            if (games[i].cover_loaded) {
                covers++;
            }
            if (games[i].desc_loaded) {
                descs++;
            }
        }
    }

    int counts[GD_CONSOLE_COUNT] = {0};
    int in_stock = 0;
    for (int i = 0; i < n; i++) {
        games[i].in_stock = gd_game_shown(&games[i]);
        if (games[i].in_stock) {
            counts[games[i].console]++;
            in_stock++;
        }
    }

    if (g_data_mutex) {
        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    }
    g_games = games;
    g_game_count = n;
    g_in_stock_count = in_stock;
    memcpy(g_console_counts, counts, sizeof(counts));
    g_catalog_version = version;
    g_status.covers_total = n;
    g_status.covers_loaded = covers;
    if (g_data_mutex) {
        xSemaphoreGive(g_data_mutex);
    }

    if (old) {
        // note: covers of removed products are intentionally left allocated;
        // the id set is stable and catalog churn is tiny.
        heap_caps_free(old);
    }

    g_ui_catalog_dirty = true;
    g_ui_covers_dirty = true;
    ESP_LOGI(TAG, "catalog v%u: %d games, %d confirmed in stock (PS5 %d, PS4 %d, NS %d, NS2 %d, Xbox %d), covers %d, descs %d",
             (unsigned)version, n, in_stock, counts[0], counts[1], counts[2], counts[3], counts[4], covers, descs);
    return true;
}

gd_game_t *gd_catalog_add_found(int32_t id, const char *title, gd_console_t con, int price)
{
    if (!g_games || g_game_count >= GD_MAX_GAMES) {
        return NULL;
    }
    gd_game_t *g = &g_games[g_game_count];
    memset(g, 0, sizeof(*g));
    g->id = id;
    clean_title(g->title, title, con);
    g->console = con;
    g->price = price;
    g->found = true;
    g->on_site = true;
    g_game_count++;
    g_status.covers_total = g_game_count;
    return g;
}

esp_err_t gd_catalog_load_cache(void)
{
    char *buf = NULL;
    size_t len = 0;
    esp_err_t err = gd_store_read_catalog(&buf, &len);
    if (err == ESP_OK) {
        if (gd_catalog_install(buf, len)) {
            ESP_LOGI(TAG, "cache loaded: %d games", g_game_count);
        } else {
            ESP_LOGW(TAG, "cached catalog is invalid");
            err = ESP_FAIL;
        }
        heap_caps_free(buf);
    } else {
        ESP_LOGW(TAG, "no cached catalog (%s)", esp_err_to_name(err));
    }
    gd_store_load_etag();
    // This is a cache load, not a server sync. Keep the header honest until
    // the first real /catalog.json exchange.
    g_status.last_sync_ms = 0;
    g_status.covers_total = g_game_count;
    return err;
}

void gd_catalog_free(void)
{
    if (g_games) {
        for (int i = 0; i < g_game_count; i++) {
            if (g_games[i].cover_data) {
                heap_caps_free(g_games[i].cover_data);
                g_games[i].cover_data = NULL;
            }
        }
        heap_caps_free(g_games);
        g_games = NULL;
    }
    g_game_count = 0;
}
