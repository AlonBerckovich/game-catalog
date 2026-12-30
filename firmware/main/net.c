#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <strings.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_partition.h"

#include "lwip/sockets.h"
#include "lwip/inet.h"

#include "cJSON.h"
#include "app.h"
#include "site.h"

static const char *TAG = "gd-net";

#define NVS_GD    "gd"
#define NVS_WIFI  "gdwifi"

typedef struct {
    const char *ssid;
    const char *pass;
} wifi_cred_t;

// Wi-Fi credentials are kept out of version control.
// Copy wifi_secrets.h.example -> wifi_secrets.h and fill in your 2.4 GHz AP(s).
#if __has_include("wifi_secrets.h")
#include "wifi_secrets.h"
#else
static const wifi_cred_t KNOWN_WIFI[] = {
    {"YOUR_STORE_24GHZ_SSID", "YOUR_WIFI_PASSWORD"},
};
#endif
#define KNOWN_WIFI_COUNT (int)(sizeof(KNOWN_WIFI) / sizeof(KNOWN_WIFI[0]))

static esp_netif_t *s_sta_netif;
static volatile bool s_sta_started;
static volatile bool s_sta_associated;
static volatile bool s_wifi_connected;
static volatile int s_disconnects;
static int s_preferred_candidate = -1;
volatile bool g_ap_started;
static volatile bool s_portal_active;
static volatile bool s_portal_want;
static volatile bool s_portal_cancel;
static bool s_auto_portal_done;

static char s_active_ssid[33];
static char s_active_pass[65];
static bool s_have_saved;
static int s_candidate = -1;

static int s_udp = -1;
static bool s_have_server;
static char s_server_ip[32];
static int s_server_port = GD_HTTP_PORT;
static uint32_t s_last_discovery;
static uint32_t s_last_connect_try;
static uint32_t s_last_ping;
static uint32_t s_last_sync;
static uint32_t s_last_sync_try;
static uint32_t s_sync_retry_at;
static uint32_t s_last_cover;
static int s_cover_cursor;

static gd_game_t *find_game(int32_t id);
static int s_ping_fail;
static volatile bool s_sync_requested;
static volatile int32_t s_desc_req = -1;
static volatile bool s_desc_busy;
static int s_prefetch_cursor;
static uint32_t s_last_prefetch;
volatile int32_t g_desc_ready_id = -1;
volatile int32_t g_desc_failed_id = -1;

// Bundled Hebrew-description blob in the unused tail of the factory partition.
// Header: magic, version, count, header_size; records: id, offset, length.
#define GD_DESC_BLOB_OFFSET 0x200000u
#define GD_HTML_BUF_SIZE (1536 * 1024)
#define GD_INV_BUF_SIZE  (32 * 1024)
static char *s_inv_buf;
#define GD_DESC_BLOB_MAGIC  0x47445343u
static int s_blob_present = -1;
static uint8_t *s_desc_tmp;

typedef struct {
    int32_t id;
    uint32_t off;
    uint32_t len;
} desc_rec_t;

static const esp_partition_t *desc_partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                    ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
}

static bool desc_blob_check(void)
{
    if (s_blob_present >= 0) {
        return s_blob_present == 1;
    }
    const esp_partition_t *part = desc_partition();
    uint32_t hdr[4] = {0};
    if (part && esp_partition_read(part, GD_DESC_BLOB_OFFSET, hdr, sizeof(hdr)) == ESP_OK &&
        hdr[0] == GD_DESC_BLOB_MAGIC && hdr[1] == 1 && hdr[2] > 0 && hdr[2] <= 512 &&
        hdr[3] == 16 + hdr[2] * 12) {
        s_blob_present = 1;
        ESP_LOGI(TAG, "bundled descriptions: %u records", (unsigned)hdr[2]);
        return true;
    }
    s_blob_present = 0;
    return false;
}

static int32_t *s_blob_ids;     // 512 ids in PSRAM; internal RAM is scarce at boot
static uint32_t s_blob_id_count;
static bool s_blob_ids_loaded;

static bool desc_blob_has(int32_t id)
{
    if (!desc_blob_check()) {
        return false;
    }
    if (!s_blob_ids) {
        s_blob_ids = (int32_t *)heap_caps_calloc(512, sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_blob_ids) {
            return false;
        }
    }
    if (!s_blob_ids_loaded) {
        const esp_partition_t *part = desc_partition();
        uint32_t hdr[4] = {0};
        if (!part || esp_partition_read(part, GD_DESC_BLOB_OFFSET, hdr, sizeof(hdr)) != ESP_OK) {
            return false;
        }
        uint32_t n = hdr[2] > 512 ? 512 : hdr[2];
        for (uint32_t i = 0; i < n; i++) {
            desc_rec_t rec;
            if (esp_partition_read(part, GD_DESC_BLOB_OFFSET + 16 + i * sizeof(rec),
                                   &rec, sizeof(rec)) != ESP_OK) {
                n = i;
                break;
            }
            s_blob_ids[i] = rec.id;
        }
        s_blob_id_count = n;
        s_blob_ids_loaded = true;
    }
    for (uint32_t i = 0; i < s_blob_id_count; i++) {
        if (s_blob_ids[i] == id) {
            return true;
        }
    }
    return false;
}

static bool desc_blob_load(int32_t id)
{
    if (!s_desc_tmp || !desc_blob_check()) {
        return false;
    }
    const esp_partition_t *part = desc_partition();
    uint32_t hdr[4] = {0};
    if (!part || esp_partition_read(part, GD_DESC_BLOB_OFFSET, hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    uint32_t count = hdr[2];
    for (uint32_t i = 0; i < count; i++) {
        desc_rec_t rec;
        if (esp_partition_read(part, GD_DESC_BLOB_OFFSET + 16 + i * sizeof(rec),
                               &rec, sizeof(rec)) != ESP_OK) {
            return false;
        }
        if (rec.id != id) {
            continue;
        }
        if (rec.len == 0 || rec.len > GD_DESC_BYTES) {
            return false;
        }
        if (esp_partition_read(part, GD_DESC_BLOB_OFFSET + rec.off,
                               s_desc_tmp, rec.len) != ESP_OK) {
            return false;
        }
        uint32_t pix = 0, pos = 0, total = GD_DESC_W * GD_DESC_H;
        while (pix < total && pos + 4 <= rec.len) {
            uint16_t run = 0, val = 0;
            memcpy(&run, s_desc_tmp + pos, 2);
            memcpy(&val, s_desc_tmp + pos + 2, 2);
            pos += 4;
            if (run == 0) {
                break;
            }
            for (uint32_t k = 0; k < run && pix < total; k++, pix++) {
                g_desc_buf[2 * pix] = (uint8_t)(val & 0xFF);
                g_desc_buf[2 * pix + 1] = (uint8_t)(val >> 8);
            }
        }
        return pix == total;
    }
    return false;
}

static char s_device_id[24];
static char *s_catalog_buf;

static bool nvs_get_str_key(const char *ns, const char *key, char *out, size_t n)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = n;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return err == ESP_OK && len > 1;
}

static void nvs_set_str_key(const char *ns, const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, key, val ? val : "");
    nvs_commit(h);
    ESP_LOGI(TAG, "NVS %s/%s saved", ns, key);
    nvs_close(h);
}

static void nvs_set_u16_key(const char *ns, const char *key, uint16_t val)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u16(h, key, val);
    nvs_commit(h);
    nvs_close(h);
}

static bool nvs_get_u16_key(const char *ns, const char *key, uint16_t *val)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_get_u16(h, key, val);
    nvs_close(h);
    return err == ESP_OK;
}

static void save_wifi_creds(const char *ssid, const char *pass)
{
    nvs_set_str_key(NVS_WIFI, "ssid", ssid);
    nvs_set_str_key(NVS_WIFI, "pass", pass ? pass : "");
}

static void save_server(void)
{
    if (!s_have_server) {
        return;
    }
    nvs_set_str_key(NVS_GD, "srv_ip", s_server_ip);
    nvs_set_u16_key(NVS_GD, "srv_port", (uint16_t)s_server_port);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            s_sta_started = true;
            ESP_LOGI(TAG, "STA started");
            if (s_active_ssid[0]) {
                esp_wifi_connect();
            }
        } else if (id == WIFI_EVENT_AP_START) {
            g_ap_started = true;
            ESP_LOGI(TAG, "softAP started");
        } else if (id == WIFI_EVENT_AP_STOP) {
            g_ap_started = false;
            ESP_LOGI(TAG, "softAP stopped");
        } else if (id == WIFI_EVENT_STA_CONNECTED) {
            wifi_event_sta_connected_t *c = (wifi_event_sta_connected_t *)data;
            s_sta_associated = true;
            if (c) {
                ESP_LOGI(TAG, "STA connected to '%.*s' ch=%u auth=%d bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                         c->ssid_len, (char *)c->ssid, (unsigned)c->channel, (int)c->authmode,
                         c->bssid[0], c->bssid[1], c->bssid[2],
                         c->bssid[3], c->bssid[4], c->bssid[5]);
            } else {
                ESP_LOGI(TAG, "STA connected");
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
            if (d) {
                ESP_LOGW(TAG, "Wi-Fi disconnected (reason %d, rssi %d, bssid %02x:%02x:%02x:%02x:%02x:%02x)",
                         d->reason, d->rssi,
                         d->bssid[0], d->bssid[1], d->bssid[2],
                         d->bssid[3], d->bssid[4], d->bssid[5]);
            } else {
                ESP_LOGW(TAG, "Wi-Fi disconnected (reason -1)");
            }
            if (s_wifi_connected) {
                ESP_LOGW(TAG, "Wi-Fi lost");
            }
            s_sta_associated = false;
            s_wifi_connected = false;
            s_disconnects++;
            g_status.wifi_connected = false;
            g_status.server_online = false;
            g_ui_status_dirty = true;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        snprintf(g_status.ip, sizeof(g_status.ip), IPSTR, IP2STR(&e->ip_info.ip));
        g_status.wifi_connected = true;
        g_status.server_online = false;  // corrected by discovery/ping
        snprintf(g_status.ssid, sizeof(g_status.ssid), "%s", s_active_ssid);
        s_wifi_connected = true;
        s_disconnects = 0;
        s_last_ping = 0;
        s_last_discovery = 0;
        s_sync_requested = true;
        g_ui_status_dirty = true;
        ESP_LOGI(TAG, "GOT IP %s on %s", g_status.ip, s_active_ssid);
        if (!s_have_saved && s_active_ssid[0]) {
            save_wifi_creds(s_active_ssid, s_active_pass);
            s_have_saved = true;
        }
    }
}

static void wifi_scan_diag(void)
{
    wifi_scan_config_t sc = {0};
    sc.show_hidden = true;
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    ESP_LOGI(TAG, "C6 scan_start -> %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        return;
    }
    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    ESP_LOGI(TAG, "C6 scan found %u APs", (unsigned)ap_num);
    if (ap_num == 0) {
        return;
    }
    uint16_t max_ap = ap_num > 24 ? 24 : ap_num;
    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(max_ap, sizeof(wifi_ap_record_t));
    if (!recs) {
        return;
    }
    int best_idx = -1;
    int8_t best_rssi = -127;
    if (esp_wifi_scan_get_ap_records(&max_ap, recs) == ESP_OK) {
        for (uint16_t i = 0; i < max_ap; i++) {
            ESP_LOGI(TAG, "  AP[%u] ssid='%s' ch=%u rssi=%d auth=%d bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                     (unsigned)i, (char *)recs[i].ssid, (unsigned)recs[i].primary,
                     (int)recs[i].rssi, (int)recs[i].authmode,
                     recs[i].bssid[0], recs[i].bssid[1], recs[i].bssid[2],
                     recs[i].bssid[3], recs[i].bssid[4], recs[i].bssid[5]);
            for (int k = 0; k < KNOWN_WIFI_COUNT; k++) {
                if (strcmp((char *)recs[i].ssid, KNOWN_WIFI[k].ssid) == 0 && recs[i].rssi > best_rssi) {
                    best_rssi = recs[i].rssi;
                    best_idx = k;
                }
            }
        }
    }
    if (best_idx >= 0) {
        s_preferred_candidate = best_idx;
        ESP_LOGI(TAG, "Matched known AP '%s' (rssi %d)", KNOWN_WIFI[best_idx].ssid, (int)best_rssi);
    }
    free(recs);
}

static void wifi_connect(const char *ssid, const char *pass)
{
    wifi_config_t wc = {0};
    strncpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, pass ? pass : "", sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", ssid);
    snprintf(s_active_pass, sizeof(s_active_pass), "%s", pass ? pass : "");
    s_last_connect_try = gd_now_ms();
    if (s_sta_associated || s_wifi_connected) {
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    esp_err_t e_cfg = esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_err_t err = esp_wifi_connect();
    ESP_LOGI(TAG, "connecting to '%s' (cfg=%s connect=%s)",
             ssid, esp_err_to_name(e_cfg), esp_err_to_name(err));
}

static void wifi_start_candidate(void)
{
    // Locked to the store AP. Saved credentials and the setup portal are
    // intentionally ignored so the kiosk cannot be moved to another network.
    s_have_saved = false;
    s_candidate = (s_preferred_candidate >= 0) ? s_preferred_candidate : 0;
    wifi_connect(KNOWN_WIFI[s_candidate].ssid, KNOWN_WIFI[s_candidate].pass);
}

static void udp_open(void)
{
    if (s_udp >= 0) {
        return;
    }
    s_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_udp < 0) {
        ESP_LOGE(TAG, "UDP socket failed");
        return;
    }
    int yes = 1;
    setsockopt(s_udp, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(GD_UDP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_udp, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "UDP bind %d failed", GD_UDP_PORT);
        close(s_udp);
        s_udp = -1;
    } else {
        ESP_LOGI(TAG, "UDP discovery on %d", GD_UDP_PORT);
    }
}

static void send_discovery(void)
{
    if (s_udp < 0 || !s_wifi_connected) {
        return;
    }
    const char *msg = "DISCOVER_GAMEDECK";
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(GD_UDP_PORT);

    to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(s_udp, msg, strlen(msg), 0, (struct sockaddr *)&to, sizeof(to));

    esp_netif_ip_info_t ip = {0};
    if (s_sta_netif && esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK && ip.netmask.addr) {
        to.sin_addr.s_addr = (ip.ip.addr & ip.netmask.addr) | ~ip.netmask.addr;
        sendto(s_udp, msg, strlen(msg), 0, (struct sockaddr *)&to, sizeof(to));
    }
}

static void handle_beacon(const char *msg, struct sockaddr_in *from)
{
    if (from) {
        uint32_t host_ip = ntohl(from->sin_addr.s_addr);
        // Ignore our own setup AP subnet (the PC server also beacons there).
        if ((host_ip & 0xFFFFFF00u) == 0xC0A80400u) {
            return;
        }
    }
    const char *prefix = "GAMEDECK_SERVER:";
    if (strncmp(msg, prefix, strlen(prefix)) != 0) {
        return;
    }
    const char *p = msg + strlen(prefix);
    const char *colon = strrchr(p, ':');
    int port = colon ? atoi(colon + 1) : GD_HTTP_PORT;
    if (port <= 0 || port > 65535) {
        port = GD_HTTP_PORT;
    }
    char ip[32];
    if (from && from->sin_addr.s_addr) {
        snprintf(ip, sizeof(ip), "%s", inet_ntoa(from->sin_addr));
    } else {
        size_t n = colon ? (size_t)(colon - p) : strlen(p);
        if (n >= sizeof(ip)) {
            return;
        }
        memcpy(ip, p, n);
        ip[n] = 0;
    }
    bool changed = !s_have_server || strcmp(ip, s_server_ip) != 0 || port != s_server_port;
    bool was_online = g_status.server_online;
    snprintf(s_server_ip, sizeof(s_server_ip), "%s", ip);
    s_server_port = port;
    s_have_server = true;
    g_status.server_online = true;
    s_ping_fail = 0;
    if (changed || !was_online) {
        s_last_ping = 0;
    }
    if (changed) {
        ESP_LOGI(TAG, "server found at %s:%d", s_server_ip, s_server_port);
        save_server();
        if (g_game_count == 0) {
            s_sync_requested = true;
        }
        g_ui_status_dirty = true;
    }
}

static void poll_udp(void)
{
    if (s_udp < 0) {
        return;
    }
    char buf[192];
    for (int i = 0; i < 8; i++) {
        struct sockaddr_in from = {0};
        socklen_t fl = sizeof(from);
        int n = recvfrom(s_udp, buf, sizeof(buf) - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
        if (n <= 0) {
            break;
        }
        buf[n] = 0;
        handle_beacon(buf, &from);
    }
}

static esp_http_client_handle_t http_open(const char *path, int timeout_ms)
{
    char url[192];
    snprintf(url, sizeof(url), "http://%s:%d%s", s_server_ip, s_server_port, path);
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .disable_auto_redirect = true,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h) {
        esp_http_client_set_header(h, "X-GameDeck-Id", s_device_id);
    }
    return h;
}

static int http_status(esp_http_client_handle_t h)
{
    if (!h) {
        return -1;
    }
    if (esp_http_client_open(h, 0) != ESP_OK) {
        return -1;
    }
    esp_http_client_fetch_headers(h);
    return esp_http_client_get_status_code(h);
}

static int http_read_exact(esp_http_client_handle_t h, uint8_t *buf, int need, int timeout_ms)
{
    int got = 0;
    uint32_t start = gd_now_ms();
    while (got < need) {
        int r = esp_http_client_read(h, (char *)buf + got, need - got);
        if (r < 0) {
            break;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(h)) {
                break;
            }
            if (gd_now_ms() - start > (uint32_t)timeout_ms) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        got += r;
        start = gd_now_ms();
    }
    return got;
}

static void do_ping(void)
{
    if (!s_have_server || !s_wifi_connected) {
        return;
    }
    esp_http_client_handle_t h = http_open("/ping", 2500);
    int status = http_status(h);
    bool ok = false;
    if (status == 200) {
        char body[512] = {0};
        int n = http_read_exact(h, (uint8_t *)body, sizeof(body) - 1, 2000);
        if (n > 0) {
            body[n] = 0;
            const char *v = strstr(body, "\"v\":");
            if (v) {
                int ver = atoi(v + 4);
                ESP_LOGI(TAG, "ping v=%d local=%u", ver, (unsigned)g_catalog_version);
                if (ver > 0 && (uint32_t)ver != g_catalog_version) {
                    s_sync_requested = true;
                    ESP_LOGI(TAG, "catalog v%d available", ver);
                }
            } else {
                ESP_LOGW(TAG, "ping body without v: %.80s", body);
            }
        }
        ok = true;
    } else {
        ESP_LOGW(TAG, "ping HTTP %d", status);
    }
    esp_http_client_cleanup(h);

    if (ok) {
        if (!g_status.server_online) {
            g_ui_status_dirty = true;
        }
        g_status.server_online = true;
        s_ping_fail = 0;
    } else {
        s_ping_fail++;
        if (s_ping_fail >= 2 && g_status.server_online) {
            g_status.server_online = false;
            g_ui_status_dirty = true;
            ESP_LOGW(TAG, "server ping failed");
        }
    }
}

static void do_sync(void)
{
    if (!s_have_server || !s_wifi_connected || !s_catalog_buf) {
        return;
    }
    g_status.syncing = true;
    g_ui_status_dirty = true;

    esp_http_client_handle_t h = http_open("/catalog.json", 15000);
    if (!h) {
        g_status.syncing = false;
        s_sync_retry_at = gd_now_ms() + 30000;
        return;
    }
    char vbuf[16];
    snprintf(vbuf, sizeof(vbuf), "%u", (unsigned)g_catalog_version);
    esp_http_client_set_header(h, "X-GameDeck-Known-Version", vbuf);
    if (g_catalog_etag[0]) {
        esp_http_client_set_header(h, "If-None-Match", g_catalog_etag);
    }

    int status = http_status(h);
    if (status == 304) {
        esp_http_client_cleanup(h);
        g_status.syncing = false;
        g_status.server_online = true;
        g_status.last_sync_ms = gd_now_ms();
        s_sync_retry_at = 0;
        g_ui_status_dirty = true;
        ESP_LOGI(TAG, "catalog unchanged (304)");
        return;
    }
    if (status != 200) {
        esp_http_client_cleanup(h);
        g_status.syncing = false;
        g_status.server_online = false;
        s_sync_retry_at = gd_now_ms() + 30000;
        g_ui_status_dirty = true;
        ESP_LOGW(TAG, "catalog HTTP %d", status);
        return;
    }

    int len = http_read_exact(h, (uint8_t *)s_catalog_buf, 1024 * 1024 - 1, 12000);
    char new_etag[96] = {0};
    char *etag_hdr = NULL;
    if (esp_http_client_get_header(h, "ETag", &etag_hdr) == ESP_OK && etag_hdr) {
        snprintf(new_etag, sizeof(new_etag), "%s", etag_hdr);
    }
    esp_http_client_cleanup(h);

    if (len < 32) {
        g_status.syncing = false;
        s_sync_retry_at = gd_now_ms() + 30000;
        g_ui_status_dirty = true;
        ESP_LOGW(TAG, "catalog too short (%d)", len);
        return;
    }
    s_catalog_buf[len] = 0;

    if (!gd_catalog_install(s_catalog_buf, (size_t)len)) {
        g_status.syncing = false;
        s_sync_retry_at = gd_now_ms() + 30000;
        g_ui_status_dirty = true;
        ESP_LOGE(TAG, "catalog rejected");
        return;
    }
    gd_store_write_catalog(s_catalog_buf, (size_t)len);
    if (new_etag[0]) {
        snprintf(g_catalog_etag, sizeof(g_catalog_etag), "%s", new_etag);
        gd_store_save_etag(new_etag);
    }
    g_status.syncing = false;
    g_status.server_online = true;
    g_status.last_sync_ms = gd_now_ms();
    s_sync_retry_at = 0;
    s_last_cover = 0;
    s_ping_fail = 0;
    g_ui_status_dirty = true;
    ESP_LOGI(TAG, "synced catalog v%u (%d bytes)", (unsigned)g_catalog_version, len);
}

static void set_cover(gd_game_t *g, uint8_t *buf)
{
    g->cover_data = buf;
    g->cover.header.magic = LV_IMAGE_HEADER_MAGIC;
    g->cover.header.cf = LV_COLOR_FORMAT_RGB565;
    g->cover.header.w = GD_COVER_SIZE;
    g->cover.header.h = GD_COVER_SIZE;
    g->cover.header.stride = GD_COVER_SIZE * 2;
    g->cover.data_size = GD_COVER_BYTES;
    g->cover.data = buf;
    g->cover_loaded = true;
}

static int count_loaded_covers(void)
{
    int c = 0;
    if (g_data_mutex) {
        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    }
    for (int i = 0; i < g_game_count; i++) {
        if (g_games[i].cover_loaded) {
            c++;
        }
    }
    if (g_data_mutex) {
        xSemaphoreGive(g_data_mutex);
    }
    return c;
}

static void cover_cache_task(void *arg)
{
    for (int pass = 0; pass < 2; pass++) {
        int loaded_this_pass = 0;
        for (int i = 0; i < g_game_count; i++) {
            int32_t id = 0;
            bool have = false;
            if (g_data_mutex) {
                xSemaphoreTake(g_data_mutex, portMAX_DELAY);
            }
            if (i < g_game_count) {
                id = g_games[i].id;
                have = g_games[i].cover_loaded;
            }
            if (g_data_mutex) {
                xSemaphoreGive(g_data_mutex);
            }
            if (have) {
                continue;
            }
            uint8_t *buf = (uint8_t *)heap_caps_malloc(GD_COVER_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (buf) {
                if (gd_store_load_cover(id, buf, GD_COVER_BYTES)) {
                    if (g_data_mutex) {
                        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
                    }
                    gd_game_t *g = find_game(id);
                    if (g && !g->cover_loaded) {
                        set_cover(g, buf);
                        loaded_this_pass++;
                        buf = NULL;
                    }
                    if (g_data_mutex) {
                        xSemaphoreGive(g_data_mutex);
                    }
                }
                if (buf) {
                    heap_caps_free(buf);
                }
            }
            if ((i & 3) == 0) {
                g_status.covers_loaded = count_loaded_covers();
                g_status.covers_total = g_game_count;
                g_ui_covers_dirty = true;
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
        int total_loaded = count_loaded_covers();
        g_status.covers_loaded = total_loaded;
        g_status.covers_total = g_game_count;
        g_ui_covers_dirty = true;
        g_ui_status_dirty = true;
        if (total_loaded >= g_game_count || loaded_this_pass == 0) {
            break;
        }
    }
    ESP_LOGI(TAG, "cached covers: %d/%d", g_status.covers_loaded, g_game_count);
    vTaskDelete(NULL);
}
static bool all_zero(const uint8_t *buf, int n)
{
    for (int i = 0; i < n; i++) {
        if (buf[i]) {
            return false;
        }
    }
    return true;
}

static int missing_covers(int32_t *ids, int maxn)
{
    int n = 0;
    if (g_game_count <= 0) {
        return 0;
    }
    uint32_t now = gd_now_ms();
    for (int k = 0; k < g_game_count && n < maxn; k++) {
        int i = (s_cover_cursor + k) % g_game_count;
        if (!g_games[i].cover_loaded && now >= g_games[i].cover_retry_ms) {
            ids[n++] = g_games[i].id;
        }
    }
    return n;
}

static gd_game_t *find_game(int32_t id)
{
    for (int k = 0; k < g_game_count; k++) {
        if (g_games[k].id == id) {
            return &g_games[k];
        }
    }
    return NULL;
}

static void cover_retry_later(int32_t id, uint32_t delay_ms)
{
    gd_game_t *g = find_game(id);
    if (g) {
        g->cover_retry_ms = gd_now_ms() + delay_ms;
    }
}

static void upscale_44_to_96(const uint8_t *src, uint8_t *dst)
{
    const uint16_t *s = (const uint16_t *)src;
    uint16_t *d = (uint16_t *)dst;
    for (int y = 0; y < GD_COVER_SIZE; y++) {
        int sy = y * 44 / GD_COVER_SIZE;
        for (int x = 0; x < GD_COVER_SIZE; x++) {
            int sx = x * 44 / GD_COVER_SIZE;
            d[y * GD_COVER_SIZE + x] = s[sy * 44 + sx];
        }
    }
}

// Some products only have the 44x44 cache. Scale it up so the card still shows art.
static bool fetch_cover_44(int32_t id)
{
    const int small_bytes = 44 * 44 * 2;
    uint8_t *small = (uint8_t *)heap_caps_malloc(small_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!small) {
        return false;
    }
    char path[48];
    snprintf(path, sizeof(path), "/thumbs/%ld.bin", (long)id);
    esp_http_client_handle_t h = http_open(path, 5000);
    int status = http_status(h);
    int got = 0;
    if (status == 200) {
        got = http_read_exact(h, small, small_bytes, 4000);
    }
    esp_http_client_cleanup(h);
    if (got != small_bytes || all_zero(small, small_bytes)) {
        heap_caps_free(small);
        return false;
    }
    uint8_t *big = (uint8_t *)heap_caps_malloc(GD_COVER_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!big) {
        heap_caps_free(small);
        return false;
    }
    upscale_44_to_96(small, big);
    heap_caps_free(small);
    gd_game_t *g = find_game(id);
    if (!g) {
        heap_caps_free(big);
        return false;
    }
    gd_store_save_cover(id, big, GD_COVER_BYTES);
    set_cover(g, big);
    g_status.covers_loaded++;
    return true;
}

static void fetch_cover_batch(void)
{
    int32_t ids[6];
    int n = missing_covers(ids, 6);
    if (n == 0 || !s_have_server || !s_wifi_connected) {
        return;
    }
    char path[160];
    int off = snprintf(path, sizeof(path), "/thumbs/batch?size=96&ids=");
    for (int i = 0; i < n && off < (int)sizeof(path) - 12; i++) {
        off += snprintf(path + off, sizeof(path) - off, "%s%ld", i ? "," : "", (long)ids[i]);
    }

    esp_http_client_handle_t h = http_open(path, 9000);
    int status = http_status(h);
    int stored = 0;
    int32_t zero_ids[6];
    int zero_count = 0;
    if (status == 200) {
        for (int i = 0; i < n; i++) {
            uint8_t *buf = (uint8_t *)heap_caps_malloc(GD_COVER_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!buf) {
                break;
            }
            int got = http_read_exact(h, buf, GD_COVER_BYTES, 7000);
            if (got != GD_COVER_BYTES) {
                heap_caps_free(buf);
                break;
            }
            if (all_zero(buf, GD_COVER_BYTES)) {
                heap_caps_free(buf);
                zero_ids[zero_count++] = ids[i];
                continue;   // keep streaming: later ids in this batch are still valid
            }
            gd_game_t *g = find_game(ids[i]);
            if (!g) {
                heap_caps_free(buf);
                continue;
            }
            gd_store_save_cover(g->id, buf, GD_COVER_BYTES);
            set_cover(g, buf);
            g_status.covers_loaded++;
            stored++;
        }
    }
    esp_http_client_cleanup(h);

    // The 96 px cache may lag behind the 44 px one. Fall back per product.
    for (int i = 0; i < zero_count; i++) {
        if (fetch_cover_44(zero_ids[i])) {
            stored++;
        } else {
            cover_retry_later(zero_ids[i], 5 * 60 * 1000);
        }
    }

    s_cover_cursor = (s_cover_cursor + n) % (g_game_count ? g_game_count : 1);
    if (stored > 0) {
        g_ui_covers_dirty = true;
        g_ui_status_dirty = true;
        ESP_LOGI(TAG, "covers %d/%d", g_status.covers_loaded, g_game_count);
    }
}

static bool serve_cached_desc(int32_t id)
{
    gd_game_t *g = find_game(id);
    if (g && g->desc_loaded && g->desc_data) {
        memcpy(g_desc_buf, g->desc_data, GD_DESC_BYTES);
        g_desc_failed_id = -1;
        g_desc_ready_id = id;
        return true;
    }
    return false;
}

static void handle_desc_request(void)
{
    int32_t id = s_desc_req;
    if (id < 0 || s_desc_busy) {
        return;
    }
    s_desc_req = -1;
    s_desc_busy = true;
    if (desc_blob_load(id)) {
        g_desc_failed_id = -1;
        g_desc_ready_id = id;
        s_desc_busy = false;
        return;
    }
    if (serve_cached_desc(id)) {
        s_desc_busy = false;
        return;
    }
    if (!s_have_server || !s_wifi_connected || !g_status.server_online || !s_desc_tmp) {
        g_desc_failed_id = id;
        s_desc_busy = false;
        return;
    }
    char path[64];
    snprintf(path, sizeof(path), "/desc/%ld.bin", (long)id);
    esp_http_client_handle_t h = http_open(path, 8000);
    int status = http_status(h);
    int got = 0;
    if (status == 200) {
        got = http_read_exact(h, s_desc_tmp, GD_DESC_BYTES, 7000);
    }
    esp_http_client_cleanup(h);
    if (got == GD_DESC_BYTES) {
        gd_game_t *g = find_game(id);
        if (g && !g->desc_loaded) {
            if (!g->desc_data) {
                g->desc_data = (uint8_t *)heap_caps_malloc(
                    GD_DESC_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            }
            if (g->desc_data) {
                memcpy(g->desc_data, s_desc_tmp, GD_DESC_BYTES);
                g->desc_loaded = true;
            }
        }
        memcpy(g_desc_buf, s_desc_tmp, GD_DESC_BYTES);
        g_desc_failed_id = -1;
        g_desc_ready_id = id;
        ESP_LOGI(TAG, "description %ld ready", (long)id);
    } else {
        g_desc_ready_id = -1;
        g_desc_failed_id = id;
        ESP_LOGW(TAG, "description %ld failed", (long)id);
    }
    s_desc_busy = false;
}

static void prefetch_desc(void)
{
    // All 206 descriptions are bundled in flash at 0x210000. Keep PC prefetch
    // only as an optional fallback if a local server happens to be online.
    if (!s_have_server || !s_wifi_connected || !g_status.server_online || s_desc_busy || s_desc_req >= 0) {
        return;
    }
    if (g_game_count <= 0) {
        return;
    }
    uint32_t now = gd_now_ms();
    if (now - s_last_prefetch < 120) {
        return;
    }
    for (int k = 0; k < g_game_count; k++) {
        int i = (s_prefetch_cursor + k) % g_game_count;
        if (!g_games[i].desc_loaded && g_games[i].id != g_desc_failed_id &&
            !desc_blob_has(g_games[i].id)) {
            s_prefetch_cursor = (i + 1) % g_game_count;
            s_last_prefetch = now;
            s_desc_req = g_games[i].id;
            return;
        }
    }
}

// -----------------------------------------------------------------------------
// Direct standalone BUG.co.il HTTPS sync (ZERO PC required)
//   - Live regular + sale prices from the 4 console categories every 60 minutes
//   - A game is shown only after Branch 40 confirmed it (openBranchModal(40));
//     one check every 4.5s
//     (~13 req/min, safely below BUG's 20/min check-inventory rate limit)
// -----------------------------------------------------------------------------

static bool s_stock_dirty;
static bool s_found_dirty;
static volatile int32_t s_stock_first;   // game a customer just opened

static int direct_price_cmp(const void *a, const void *b)
{
    const gd_game_t *ga = (const gd_game_t *)a;
    const gd_game_t *gb = (const gd_game_t *)b;
    int pa = ga->price > 0 ? ga->price : 1000000;
    int pb = gb->price > 0 ? gb->price : 1000000;
    if (pa != pb) {
        return pa - pb;
    }
    return strcasecmp(ga->title, gb->title);
}

static void recompute_counts_and_sort(bool do_sort)
{
    if (!g_games || g_game_count <= 0) {
        return;
    }
    if (g_data_mutex) {
        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    }
    if (do_sort) {
        qsort(g_games, (size_t)g_game_count, sizeof(gd_game_t), direct_price_cmp);
    }
    int counts[GD_CONSOLE_COUNT] = {0};
    int in_stock = 0;
    for (int i = 0; i < g_game_count; i++) {
        if (g_games[i].in_stock) {
            in_stock++;
            if (g_games[i].console < GD_CONSOLE_COUNT) {
                counts[g_games[i].console]++;
            }
        }
    }
    memcpy(g_console_counts, counts, sizeof(counts));
    g_in_stock_count = in_stock;
    if (g_data_mutex) {
        xSemaphoreGive(g_data_mutex);
    }
}

static int s_bug_status;    // HTTP status of the last request to the site

static int bug_https_get(const char *url, char *buf, int buf_max, int timeout_ms)
{
    if (!url || !buf || buf_max < 64) {
        return -1;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = timeout_ms,
        .buffer_size = 8192,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "GameDeck-IoT/" GD_FW_VERSION,    // say who we are, so the site can allow us
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        return -1;
    }
    esp_http_client_set_header(h, "Accept-Encoding", "identity");
    esp_http_client_set_header(h, "Accept", "text/html,*/*");
    int status = http_status(h);
    s_bug_status = status;
    int len = -1;
    if (status == 200) {
        int got = 0;
        int need = buf_max - 1;
        uint32_t last_rx = gd_now_ms();
        while (got < need) {
            int r = esp_http_client_read(h, buf + got, need - got);
            if (r < 0) {
                break;
            }
            if (r == 0) {
                if (esp_http_client_is_complete_data_received(h)) {
                    break;
                }
                if (got > 0 && (gd_now_ms() - last_rx) > 1200) {
                    break;
                }
                if ((gd_now_ms() - last_rx) > (uint32_t)timeout_ms) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            got += r;
            last_rx = gd_now_ms();
        }
        buf[got] = 0;
        len = got;
    } else {
        ESP_LOGW(TAG, "BUG HTTPS %d for %s", status, url);
    }
    esp_http_client_cleanup(h);
    return len;
}

static int parse_int_price(const char *s, const char *end)
{
    int val = 0;
    bool started = false;
    for (const char *p = s; p < end && *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isdigit(c)) {
            val = val * 10 + (c - '0');
            started = true;
            if (val > 50000) {
                break;
            }
        } else if (c == ',' && started) {
            continue;
        } else if (c == '.' && started) {
            // Round half-up on decimal prices like 178.93
            if (p + 1 < end && isdigit((unsigned char)p[1]) && p[1] >= '5') {
                val++;
            }
            break;
        } else if (started) {
            break;
        }
    }
    return val;
}

static int parse_bug_max_page(const char *html)
{
    int max_p = 1;
    const char *p = html;
    while ((p = strstr(p, "page=")) != NULL) {
        if (p > html && (p[-1] == '?' || p[-1] == '&')) {
            int v = atoi(p + 5);
            if (v > max_p && v <= 12) {
                max_p = v;
            }
        }
        p += 5;
    }
    return max_p;
}

// A game that is on the site but not in the catalog joins it hidden, and is
// shown once the regular Branch 40 check confirms it. Caller holds the mutex.
static void add_site_game(int32_t pid, const char *start, const char *end, int price, bool presale)
{
    static const gd_console_t MAP[] = {
        [GD_SITE_PS5] = GD_CONSOLE_PS5,
        [GD_SITE_PS4] = GD_CONSOLE_PS4,
        [GD_SITE_SWITCH] = GD_CONSOLE_SWITCH,
        [GD_SITE_SWITCH2] = GD_CONSOLE_SWITCH2,
        [GD_SITE_XBOX] = GD_CONSOLE_XBOX,
    };
    static char title[GD_TITLE_LEN];
    gd_site_console_t con = gd_site_parse_game(start, end, title, sizeof(title));
    if (con == GD_SITE_NONE) {
        return;
    }
    gd_game_t *g = gd_catalog_add_found(pid, title, MAP[con], price);
    if (!g) {
        ESP_LOGW(TAG, "catalog full (%d), skipping '%s'", g_game_count, title);
        return;
    }
    g->stock.presale = presale;
    s_found_dirty = true;
    ESP_LOGI(TAG, "new on site: %ld '%s' (%s)", (long)pid, g->title, gd_console_name(g->console));
}

static void parse_bug_category_prices(const char *html, int len, int *matched_out, int *changed_out)
{
    const char *end = html + len;
    const char *p = html;
    while (p < end) {
        const char *m = strstr(p, "data-prodID=\"");
        if (!m) {
            break;
        }
        m += 13;
        int32_t pid = (int32_t)atoi(m);
        const char *next_m = strstr(m, "data-prodID=\"");
        const char *block_end = next_m ? next_m : end;
        if (block_end - m > 6000) {
            block_end = m + 6000;
        }
        if (pid > 0) {
            // BUG reports pre-orders as available at the branch, so the badge
            // has to override the stock check.
            bool presale = gd_stock_has_presale_badge(m, block_end);
            if (g_data_mutex) {
                xSemaphoreTake(g_data_mutex, portMAX_DELAY);
            }
            gd_game_t *pg = find_game(pid);
            if (pg) {
                pg->on_site = true;
            }
            if (pg && pg->stock.presale != presale) {
                pg->stock.presale = presale;
                pg->in_stock = gd_game_shown(pg);
                s_stock_dirty = true;
            }
            if (g_data_mutex) {
                xSemaphoreGive(g_data_mutex);
            }

            // Find <div class="price"> inside this product cube
            const char *pr = strstr(m, "class=\"price\"");
            if (!pr || pr >= block_end) {
                pr = strstr(m, "class='price'");
            }
            if (pr && pr < block_end) {
                const char *pr_end = strstr(pr, "</div>");
                if (!pr_end || pr_end > block_end) {
                    pr_end = block_end;
                }
                // Current/sale price is in <ins> or <span> (not <del>)
                const char *cur = strstr(pr, "<ins");
                if (!cur || cur >= pr_end) {
                    cur = strstr(pr, "<span");
                }
                if (cur && cur < pr_end) {
                    const char *gt = strchr(cur, '>');
                    if (gt && gt < pr_end) {
                        int price = parse_int_price(gt + 1, pr_end);
                        if (price > 0 && price < 50000) {
                            // Sale cards are <del>regular</del><span>sale</span>
                            int regular = 0;
                            const char *del = strstr(pr, "<del");
                            if (del && del < pr_end) {
                                const char *dgt = strchr(del, '>');
                                const char *dend = strstr(del, "</del>");
                                if (dgt && dend && dgt < dend && dend < pr_end) {
                                    regular = parse_int_price(dgt + 1, dend);
                                }
                            }
                            if (g_data_mutex) {
                                xSemaphoreTake(g_data_mutex, portMAX_DELAY);
                            }
                            gd_game_t *g = find_game(pid);
                            if (g) {
                                (*matched_out)++;
                                g->old_price = regular > price ? regular : 0;
                                g->sale_seen_ms = gd_now_ms();
                                if (g->price != price) {
                                    ESP_LOGI(TAG, "live price %ld '%s': %d -> %d ILS",
                                             (long)pid, g->title, g->price, price);
                                    g->price = price;
                                    s_found_dirty |= g->found;
                                    s_stock_dirty = true;
                                    (*changed_out)++;
                                }
                            } else if (price <= GD_SITE_MAX_PRICE) {
                                add_site_game(pid, m, block_end, price, presale);
                            }
                            if (g_data_mutex) {
                                xSemaphoreGive(g_data_mutex);
                            }
                        }
                    }
                }
            }
        }
        p = next_m ? next_m : end;
    }
}

static uint32_t s_stock_saved_ms;

#define GD_STOCK_SAVE_MS     (5u * 60u * 1000u)     // limits flash writes
static void save_stock_if_due(uint32_t now, bool force)
{
    if (!s_stock_dirty || (!force && now - s_stock_saved_ms < GD_STOCK_SAVE_MS)) {
        return;
    }
    // Only net_task modifies g_games after boot, so reading it here is safe.
    if (gd_store_save_stock(g_games, g_game_count) == ESP_OK) {
        s_stock_dirty = false;
    }
    s_stock_saved_ms = now;
}

// bug_https_get returns what it has when the connection stalls, so a page only
// counts as read when its end arrived.
static bool page_complete(const char *html, int len)
{
    return strstr(html + (len > 256 ? len - 256 : 0), "</html>") != NULL;
}

// Counts how often each game was missing from the site, after a complete sync.
static void update_listing(void)
{
    if (g_data_mutex) {
        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    }
    for (int i = 0; i < g_game_count; i++) {
        gd_game_t *g = &g_games[i];
        uint8_t unlisted = 0;
        if (!g->on_site) {
            unlisted = g->stock.unlisted < GD_STOCK_MAX_UNLISTED ? g->stock.unlisted + 1
                                                                 : GD_STOCK_MAX_UNLISTED;
        }
        if (unlisted != g->stock.unlisted) {
            g->stock.unlisted = unlisted;
            g->in_stock = gd_game_shown(g);
            s_stock_dirty = true;
        }
    }
    if (g_data_mutex) {
        xSemaphoreGive(g_data_mutex);
    }
}

#define GD_BLOCKED_RETRY_MS  (15u * 60u * 1000u)    // the site said no: do not hammer it
#define GD_CONFIRMED_ENOUGH  20

// Turns the "unverified" list on when the site refuses us and the last good
// sync is old, and off once the branch confirmed enough games to fill a page.
static void set_unverified(bool on)
{
    if (g_unverified == on) {
        return;
    }
    if (g_data_mutex) {
        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    }
    g_unverified = on;
    for (int i = 0; i < g_game_count; i++) {
        g_games[i].in_stock = gd_game_shown(&g_games[i]);
    }
    if (g_data_mutex) {
        xSemaphoreGive(g_data_mutex);
    }
    recompute_counts_and_sort(false);
    g_ui_catalog_dirty = true;
    g_ui_status_dirty = true;
    ESP_LOGW(TAG, "stock and prices are %s", on ? "UNVERIFIED: the site refuses the kiosk" : "verified again");
}

static int confirmed_count(void)
{
    int n = 0;
    for (int i = 0; i < g_game_count; i++) {
        n += gd_stock_visible(&g_games[i].stock);
    }
    return n;
}

static void do_direct_bug_sync(void)
{
    if (!s_wifi_connected || !s_catalog_buf || g_game_count <= 0) {
        return;
    }
    static const char *CATS[] = {
        "https://www.bug.co.il/playstation5",
        "https://www.bug.co.il/playstation/",
        "https://www.bug.co.il/nintendo-switch/",
        "https://www.bug.co.il/xboxseriesx",
    };
    g_status.syncing = true;
    g_ui_status_dirty = true;
    ESP_LOGI(TAG, "direct BUG.co.il live price sync starting...");
    for (int i = 0; i < g_game_count; i++) {
        g_games[i].on_site = false;
    }

    int pages_ok = 0;
    int pages_failed = 0;
    int matched = 0;
    int changed = 0;

    for (size_t c = 0; c < sizeof(CATS) / sizeof(CATS[0]); c++) {
        int n = bug_https_get(CATS[c], s_catalog_buf, GD_HTML_BUF_SIZE, 20000);
        if (n <= 0) {
            pages_failed++;
            continue;
        }
        pages_ok++;
        pages_failed += page_complete(s_catalog_buf, n) ? 0 : 1;
        int last_page = parse_bug_max_page(s_catalog_buf);
        if (last_page > 10) {
            last_page = 10;
        }
        parse_bug_category_prices(s_catalog_buf, n, &matched, &changed);
        ESP_LOGI(TAG, "  %s p1/%d (%d B, matched=%d)", CATS[c], last_page, n, matched);

        for (int pg = 2; pg <= last_page; pg++) {
            vTaskDelay(pdMS_TO_TICKS(150));
            char url[160];
            snprintf(url, sizeof(url), "%s%cpage=%d", CATS[c],
                     strchr(CATS[c], '?') ? '&' : '?', pg);
            int pn = bug_https_get(url, s_catalog_buf, GD_HTML_BUF_SIZE, 20000);
            if (pn > 0) {
                pages_ok++;
                pages_failed += page_complete(s_catalog_buf, pn) ? 0 : 1;
                parse_bug_category_prices(s_catalog_buf, pn, &matched, &changed);
            } else {
                pages_failed++;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    g_status.syncing = false;
    if (pages_ok > 0 && matched >= 20) {
        if (pages_failed == 0) {
            update_listing();
        }
        recompute_counts_and_sort(true);
        // After a partial sync, "not on the site" only means "not read", so
        // saving then would drop games by mistake.
        if (s_found_dirty && pages_failed == 0 &&
            gd_store_save_found(g_games, g_game_count) == ESP_OK) {
            s_found_dirty = false;
        }
        save_stock_if_due(gd_now_ms(), true);
        g_status.server_online = true;
        g_status.last_sync_ms = gd_now_ms();
        s_sync_retry_at = 0;
        g_ui_catalog_dirty = true;
        g_ui_status_dirty = true;
        ESP_LOGI(TAG, "direct BUG sync LIVE: pages=%d matched=%d price_changes=%d in_stock=%d",
                 pages_ok, matched, changed, g_in_stock_count);
    } else {
        bool blocked = pages_ok == 0 && s_bug_status == 403;
        if (blocked && (!g_status.last_sync_ms || gd_now_ms() - g_status.last_sync_ms > 3u * 60u * 60u * 1000u)) {
            set_unverified(true);
        }
        uint32_t wait = blocked ? GD_BLOCKED_RETRY_MS : 60000u;
        s_sync_retry_at = gd_now_ms() + wait;
        g_ui_status_dirty = true;
        ESP_LOGW(TAG, "direct BUG sync incomplete (pages=%d matched=%d, HTTP %d); retry in %us",
                 pages_ok, matched, s_bug_status, (unsigned)(wait / 1000));
    }
}

static uint32_t s_next_stock_ms;
static int s_stock_checked;
static int s_stock_in;
static int s_stock_out;
static bool s_stock_ui_pending;
static int32_t s_stock_retry_pid;
static int s_stock_retries;
static uint32_t s_stock_ui_ms;

#define GD_STOCK_GAP_MS      4500u                  // ~13 req/min, under BUG's 20/min
#define GD_STOCK_RECHECK_MS  (45u * 60u * 1000u)
#define GD_STOCK_RECHECK_OUT_MS (90u * 60u * 1000u) // sold out changes rarely
#define GD_STOCK_FIRST_MS    (60u * 1000u)
#define GD_STOCK_UI_MS       (60u * 1000u)

// Rebuilding the grid is the heaviest thing the UI does and it scrolls back to
// the top, so stock changes are shown in batches rather than one by one.
static void show_stock_if_due(uint32_t now, bool force)
{
    if (!s_stock_ui_pending ||
        (!force && g_in_stock_count > 0 && now - s_stock_ui_ms < GD_STOCK_UI_MS)) {
        return;
    }
    s_stock_ui_pending = false;
    s_stock_ui_ms = now;
    recompute_counts_and_sort(false);
    g_ui_catalog_dirty = true;
    g_ui_status_dirty = true;
}

static void poll_direct_holon_stock(uint32_t now)
{
    if (!s_wifi_connected || g_status.syncing || !s_inv_buf || g_game_count <= 0) {
        return;
    }
    if (now < s_next_stock_ms) {
        return;
    }

    // Pick the game that waited longest. An index cursor is not enough: the
    // price sync re-sorts the list and would make the sweep skip games.
    int32_t pid = 0;
    char title[64] = {0};
    uint32_t oldest = 0;
    if (g_data_mutex) {
        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    }
    int32_t first = s_stock_first;
    s_stock_first = 0;
    for (int i = 0; i < g_game_count; i++) {
        const gd_game_t *g = &g_games[i];
        if (g->id <= 0) {
            continue;   // not on the site, so its stock can never be confirmed
        }
        uint32_t age = g->stock_checked_ms ? now - g->stock_checked_ms : UINT32_MAX;
        // A customer is looking at this game right now: check it next.
        bool now_open = g->id == first && age >= GD_STOCK_FIRST_MS;
        uint32_t due = g->stock.state == GD_STOCK_OUT ? GD_STOCK_RECHECK_OUT_MS : GD_STOCK_RECHECK_MS;
        if (now_open || (age >= due && age > oldest)) {
            oldest = age;
            pid = g->id;
            snprintf(title, sizeof(title), "%.60s", g->title);
            if (now_open || (age == UINT32_MAX && first <= 0)) {
                break;
            }
        }
    }
    if (g_data_mutex) {
        xSemaphoreGive(g_data_mutex);
    }

    if (pid == 0) {
        if (s_stock_checked > 0) {
            ESP_LOGI(TAG, "Holon #40 live stock sweep done: checked=%d in=%d out=%d unknown=%d",
                     s_stock_checked, s_stock_in, s_stock_out,
                     s_stock_checked - s_stock_in - s_stock_out);
            s_stock_checked = 0;
            s_stock_in = 0;
            s_stock_out = 0;
            show_stock_if_due(now, true);
            save_stock_if_due(now, true);
        }
        s_next_stock_ms = now + GD_STOCK_GAP_MS;
        return;
    }

    char url[128];
    snprintf(url, sizeof(url), "https://www.bug.co.il/product/check-inventory?productId=%ld", (long)pid);
    int n = bug_https_get(url, s_inv_buf, GD_INV_BUF_SIZE, 12000);
    if (s_bug_status == 403) {
        // Refused, not throttled. It says nothing about this game, so its
        // stock state must not change.
        ESP_LOGW(TAG, "Holon #40 check-inventory refused (HTTP 403); next try in 15 min");
        s_next_stock_ms = gd_now_ms() + GD_BLOCKED_RETRY_MS;
        return;
    }
    gd_inv_result_t r = gd_stock_parse_branch40(s_inv_buf, n);
    if (r == GD_INV_RATE_LIMITED && pid == s_stock_retry_pid && ++s_stock_retries >= 3) {
        r = GD_INV_UNKNOWN;     // one broken product must not block the rest
    }
    if (r == GD_INV_RATE_LIMITED) {
        if (pid != s_stock_retry_pid) {
            s_stock_retry_pid = pid;
            s_stock_retries = 0;
        }
        ESP_LOGW(TAG, "Holon #40 check-inventory rate limit on %ld; backing off 65s", (long)pid);
        s_next_stock_ms = gd_now_ms() + 65000;
        return;
    }
    s_next_stock_ms = gd_now_ms() + GD_STOCK_GAP_MS;
    s_stock_retry_pid = 0;

    s_stock_checked++;
    if (r == GD_INV_IN) {
        s_stock_in++;
    } else if (r == GD_INV_OUT) {
        s_stock_out++;
    } else {
        ESP_LOGW(TAG, "Holon #40 no usable stock answer for '%s' (%ld), %d B", title, (long)pid, n);
    }
    if (r != GD_INV_UNKNOWN && !g_status.server_online) {
        g_status.server_online = true;
        g_ui_status_dirty = true;
    }

    bool changed = false;
    bool visible = false;
    if (g_data_mutex) {
        xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    }
    gd_game_t *g = find_game(pid);
    if (g) {
        gd_stock_t before = g->stock;
        changed = gd_stock_apply(&g->stock, r);
        visible = gd_game_shown(g);
        g->in_stock = visible;
        g->stock_checked_ms = gd_now_ms() | 1u;   // never 0, which means "not checked"
        if (before.state != g->stock.state || before.misses != g->stock.misses) {
            s_stock_dirty = true;
        }
    }
    if (g_data_mutex) {
        xSemaphoreGive(g_data_mutex);
    }
    if (g_unverified && g_status.last_sync_ms && confirmed_count() >= GD_CONFIRMED_ENOUGH) {
        set_unverified(false);
    }
    if (changed) {
        s_stock_ui_pending = true;
        ESP_LOGI(TAG, "Holon #40 stock change: '%s' (%ld) -> %s",
                 title, (long)pid, visible ? "SHOWN" : "HIDDEN");
    } else if ((s_stock_checked % 15) == 0) {
        ESP_LOGI(TAG, "Holon #40 live stock progress: checked=%d in=%d out=%d",
                 s_stock_checked, s_stock_in, s_stock_out);
    }
    show_stock_if_due(gd_now_ms(), false);
    save_stock_if_due(gd_now_ms(), false);
}

static void net_task(void *arg)
{
    // identity
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BASE);
    snprintf(s_device_id, sizeof(s_device_id), "P4-%02X%02X%02X", mac[3], mac[4], mac[5]);

    s_catalog_buf = (char *)heap_caps_malloc(GD_HTML_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_inv_buf = (char *)heap_caps_malloc(GD_INV_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_desc_tmp = (uint8_t *)heap_caps_malloc(GD_DESC_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_catalog_buf || !s_inv_buf || !s_desc_tmp || !g_desc_buf) {
        ESP_LOGE(TAG, "PSRAM allocation failed (catalog/inv/desc)");
    }

    // saved server
    char ip[32] = {0};
    uint16_t port = 0;
    if (nvs_get_str_key(NVS_GD, "srv_ip", ip, sizeof(ip)) && strncmp(ip, "192.168.4.", 10) != 0) {
        if (nvs_get_u16_key(NVS_GD, "srv_port", &port) && port) {
            snprintf(s_server_ip, sizeof(s_server_ip), "%s", ip);
            s_server_port = port;
            s_have_server = true;
            ESP_LOGI(TAG, "remembered server %s:%d", s_server_ip, s_server_port);
        }
    }

    esp_err_t net_err = esp_netif_init();
    if (net_err != ESP_OK && net_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(net_err));
    }
    net_err = esp_event_loop_create_default();
    if (net_err != ESP_OK && net_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(net_err));
    }
    s_sta_netif = esp_netif_create_default_wifi_sta();
    vTaskDelay(pdMS_TO_TICKS(300));
    gd_debug_start();
    xTaskCreatePinnedToCore(cover_cache_task, "gd_covers", 6144, NULL, 2, NULL, 1);

    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&ic);
    ESP_LOGI(TAG, "esp_wifi_init -> %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi init failed; UI stays in cache mode");
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    esp_wifi_set_mode(WIFI_MODE_STA);
    err = esp_wifi_start();
    ESP_LOGI(TAG, "esp_wifi_start -> %s", esp_err_to_name(err));
    if (err == ESP_OK) {
        esp_wifi_set_ps(WIFI_PS_NONE);
        vTaskDelay(pdMS_TO_TICKS(500));
        wifi_scan_diag();
    }
    wifi_start_candidate();
    udp_open();

    for (;;) {
        uint32_t now = gd_now_ms();

        if (s_portal_active) {
            char ssid[33] = {0}, pass[65] = {0};
            if (gd_portal_take_saved(ssid, sizeof(ssid), pass, sizeof(pass))) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                gd_portal_stop();
                s_portal_active = false;
                g_status.portal_active = false;
                save_wifi_creds(ssid, pass);
                s_have_saved = true;
                s_disconnects = 0;
                s_auto_portal_done = false;
                snprintf(g_status.note, sizeof(g_status.note), "Connecting to %s...", ssid);
                g_ui_status_dirty = true;
                wifi_connect(ssid, pass);
            } else if (s_portal_cancel) {
                s_portal_cancel = false;
                gd_portal_stop();
                s_portal_active = false;
                g_status.portal_active = false;
                s_disconnects = 0;
                snprintf(g_status.note, sizeof(g_status.note), "Wi-Fi setup closed");
                g_ui_status_dirty = true;
                wifi_start_candidate();
            }
            vTaskDelay(pdMS_TO_TICKS(150));
            continue;
        }

        if (s_portal_want) {
            s_portal_want = false;
            if (gd_portal_start() == ESP_OK) {
                s_portal_active = true;
                g_status.portal_active = true;
                g_status.wifi_connected = false;
                snprintf(g_status.note, sizeof(g_status.note), "Connect your phone to the setup network");
                g_ui_status_dirty = true;
                ESP_LOGI(TAG, "captive portal started");
            }
            continue;
        }

        // Reconnect logic: stay on the store AP, retry forever. Keep the
        // interval gentle so failed attempts do not starve the LVGL task.
        if (!s_wifi_connected && s_sta_started) {
            uint32_t wait_ms = s_sta_associated ? 30000 : 15000;
            if (now - s_last_connect_try > wait_ms) {
                if (s_sta_associated) {
                    ESP_LOGW(TAG, "Associated to '%s' but no IP after 30s; retrying", s_active_ssid);
                    s_sta_associated = false;
                }
                if (s_preferred_candidate >= 0 && (s_disconnects % 3) != 2) {
                    s_candidate = s_preferred_candidate;
                } else if (KNOWN_WIFI_COUNT > 1) {
                    s_candidate = (s_candidate + 1) % KNOWN_WIFI_COUNT;
                }
                wifi_connect(KNOWN_WIFI[s_candidate].ssid, KNOWN_WIFI[s_candidate].pass);
            }
        }

        poll_udp();

        // Descriptions can be served from the bundled flash blob or the
        // PSRAM cache without any network, so handle them before the
        // Wi-Fi/online gate.
        if (s_desc_req >= 0) {
            handle_desc_request();
        }
        prefetch_desc();

        if (s_wifi_connected) {
            // Standalone direct-to-BUG.co.il mode (ZERO PC server required):
            // 1. Live prices & sales refresh immediately on connect, every 60 min,
            //    and whenever the user taps "Sync Now".
            if (!s_sync_requested && s_sync_retry_at && now >= s_sync_retry_at) {
                s_sync_requested = true;
                s_sync_retry_at = 0;
            }
            if (!s_sync_requested &&
                (s_last_sync_try == 0 || now - s_last_sync_try >= 60u * 60u * 1000u)) {
                s_sync_requested = true;
            }
            if (s_sync_requested) {
                s_sync_requested = false;
                s_last_sync_try = now;
                do_direct_bug_sync();
                s_last_sync = now;
            }
            // 2. Polite live Holon Mall Branch 40 stock check (1 game / 4.5s).
            poll_direct_holon_stock(gd_now_ms());
        }
        vTaskDelay(pdMS_TO_TICKS(120));
    }
}

void gd_net_start(void)
{
    if (xTaskCreatePinnedToCore(net_task, "gd_net", 20480, NULL, 4, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "no internal RAM for the network task");
    }
}

void gd_net_request_sync(void)
{
    s_sync_requested = true;
}

void gd_net_request_desc(int32_t id)
{
    s_stock_first = id;
    g_desc_ready_id = -1;
    g_desc_failed_id = -1;
    s_desc_req = id;
}

void gd_net_store_creds(const char *ssid, const char *pass)
{
    if (ssid && ssid[0]) {
        save_wifi_creds(ssid, pass ? pass : "");
    }
}

void gd_net_portal_start(void)
{
    s_portal_want = true;
}

void gd_net_portal_stop(void)
{
    s_portal_cancel = true;
}
