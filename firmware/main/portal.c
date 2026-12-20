#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_http_server.h"

#include "lwip/sockets.h"

#include "app.h"

static const char *TAG = "gd-portal";

static httpd_handle_t s_http;
static TaskHandle_t s_dns_task;
static volatile bool s_dns_run;
static volatile bool s_active;
static volatile bool s_saved;
static char s_saved_ssid[33];
static char s_saved_pass[65];
static esp_netif_t *s_ap_netif;

static const char *PAGE_HEAD =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>GameDeck Wi-Fi Setup</title><style>"
    "body{font-family:system-ui,Segoe UI,Arial;background:#0b0f14;color:#e2e8f0;margin:0;padding:24px}"
    ".card{max-width:470px;margin:0 auto;background:#121a24;border:1px solid #26364a;border-radius:18px;padding:24px}"
    ".logo{display:inline-block;background:#e60012;color:#fff;font-weight:800;letter-spacing:.5px;padding:7px 11px;border-radius:9px;margin-bottom:14px}"
    "h1{font-size:22px;margin:0 0 4px}.sub{color:#94a3b8;font-size:13px;margin:0 0 18px}"
    "label.net{display:flex;justify-content:space-between;align-items:center;gap:10px;padding:10px 12px;border:1px solid #26364a;border-radius:10px;margin:6px 0;background:#0f1720;font-size:14px}"
    "input[type=radio]{accent-color:#e60012;transform:scale(1.15)}"
    "input[type=text],input[type=password]{width:100%;box-sizing:border-box;background:#0b1118;border:1px solid #2b3b50;color:#e2e8f0;border-radius:10px;padding:12px;margin:8px 0 14px;font-size:15px}"
    "button{width:100%;background:#e60012;color:#fff;border:0;border-radius:12px;padding:14px;font-size:16px;font-weight:700}"
    ".note{color:#94a3b8;font-size:12px;margin-top:14px;line-height:1.55}"
    ".ok{color:#22c55e;font-weight:700}.err{color:#ef4444;font-weight:700}"
    "</style></head><body><div class='card'><div class='logo'>BUG</div>";

static const char *PAGE_TAIL =
    "<div class='note'>GameDeck IoT kiosk &middot; BUG Holon Mall, Branch 40</div>"
    "</div></body></html>";

static void html_escape(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 8 < n; p++) {
        switch (*p) {
        case '&': o += snprintf(out + o, n - o, "&amp;"); break;
        case '<': o += snprintf(out + o, n - o, "&lt;"); break;
        case '>': o += snprintf(out + o, n - o, "&gt;"); break;
        case '"': o += snprintf(out + o, n - o, "&quot;"); break;
        case '\'': o += snprintf(out + o, n - o, "&#39;"); break;
        default: out[o++] = *p; break;
        }
    }
    out[o] = 0;
}

static void url_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '+') {
            *o++ = ' ';
            s++;
        } else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(hex, NULL, 16);
            s += 3;
        } else {
            *o++ = *s++;
        }
    }
    *o = 0;
}

static bool form_value(const char *body, const char *key, char *out, size_t n)
{
    char pat[40];
    snprintf(pat, sizeof(pat), "%s=", key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, pat, strlen(pat)) == 0) {
            p += strlen(pat);
            const char *end = strchr(p, '&');
            size_t len = end ? (size_t)(end - p) : strlen(p);
            if (len >= n) {
                len = n - 1;
            }
            memcpy(out, p, len);
            out[len] = 0;
            url_decode(out);
            return out[0] != 0;
        }
        p = strchr(p, '&');
        if (p) {
            p++;
        }
    }
    out[0] = 0;
    return false;
}

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
    httpd_resp_sendstr_chunk(req,
        "<h1>Wi-Fi Setup</h1><p class='sub'>Choose the store network, enter its password, and press Connect.</p>"
        "<form method='POST' action='/save'>");

    httpd_resp_sendstr_chunk(req,
        "<p class='note' style='color:#cbd5e1'>Enter the exact Wi-Fi network name and password, then press Connect.</p>");

    httpd_resp_sendstr_chunk(req,
        "<div style='margin-top:16px;color:#94a3b8;font-size:12px'>Wi-Fi network name</div>"
        "<input type='text' name='ssid_manual' placeholder='e.g. Bug Holon' autocomplete='off' autocapitalize='off'>"
        "<div style='color:#94a3b8;font-size:12px'>Password</div>"
        "<input type='password' name='password' placeholder='Wi-Fi password'>"
        "<button type='submit'>Connect</button></form>"
        "<div class='note'>Store network: <b>Bug Holon</b> &middot; The kiosk stores the password securely in its own flash.</div>");
    httpd_resp_sendstr_chunk(req, PAGE_TAIL);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t save_post(httpd_req_t *req)
{
    char body[512] = {0};
    int ret = httpd_req_recv(req, body, sizeof(body) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty request");
        return ESP_FAIL;
    }
    body[ret] = 0;

    char ssid[33] = {0}, manual[33] = {0}, pass[65] = {0};
    form_value(body, "ssid", ssid, sizeof(ssid));
    form_value(body, "ssid_manual", manual, sizeof(manual));
    form_value(body, "password", pass, sizeof(pass));
    if (manual[0]) {
        snprintf(ssid, sizeof(ssid), "%s", manual);
    }
    if (!ssid[0]) {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_sendstr_chunk(req, PAGE_HEAD);
        httpd_resp_sendstr_chunk(req,
            "<h1>Missing network</h1><p class='sub'>Choose a network or type its name.</p>"
            "<a href='/' style='color:#60a5fa'>Try again</a>");
        httpd_resp_sendstr_chunk(req, PAGE_TAIL);
        httpd_resp_send_chunk(req, NULL, 0);
        return ESP_OK;
    }

    snprintf(s_saved_ssid, sizeof(s_saved_ssid), "%s", ssid);
    snprintf(s_saved_pass, sizeof(s_saved_pass), "%s", pass);
    s_saved = true;
    ESP_LOGI(TAG, "credentials received for '%s'", s_saved_ssid);

    char safe[160];
    html_escape(s_saved_ssid, safe, sizeof(safe));
    char msg[420];
    snprintf(msg, sizeof(msg),
             "<h1>Saved</h1><p class='sub'>Connecting to <b>%s</b>...</p>"
             "<p class='note'>The kiosk is switching to your network. You can close this page and "
             "disconnect your phone from the setup Wi-Fi.</p>"
             "<p class='note'>If it cannot connect, the setup network will appear again in about a minute.</p>",
             safe);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
    httpd_resp_sendstr_chunk(req, msg);
    httpd_resp_sendstr_chunk(req, PAGE_TAIL);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t redirect_get(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static void dns_task(void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) {
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(s);
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[512];
    while (s_dns_run) {
        struct sockaddr_in from = {0};
        socklen_t fl = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (n < 12) {
            continue;
        }
        int q = 12;
        while (q < n && buf[q]) {
            q += buf[q] + 1;
        }
        q += 5;  // zero label + qtype(2) + qclass(2)
        if (q + 16 > (int)sizeof(buf) || q > n) {
            continue;
        }
        uint8_t out[512];
        memcpy(out, buf, n);
        out[2] = 0x81;
        out[3] = 0x80;
        out[6] = 0x00;
        out[7] = 0x01;
        out[8] = out[9] = out[10] = out[11] = 0;
        int o = q;
        out[o++] = 0xC0;
        out[o++] = 0x0C;
        out[o++] = 0x00;
        out[o++] = 0x01;
        out[o++] = 0x00;
        out[o++] = 0x01;
        out[o++] = 0x00;
        out[o++] = 0x00;
        out[o++] = 0x00;
        out[o++] = 0x3C;
        out[o++] = 0x00;
        out[o++] = 0x04;
        out[o++] = 192;
        out[o++] = 168;
        out[o++] = 4;
        out[o++] = 1;
        sendto(s, out, o, 0, (struct sockaddr *)&from, fl);
    }
    close(s);
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t gd_portal_start(void)
{
    if (s_active) {
        return ESP_OK;
    }
    s_saved = false;
    if (!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
    }
    esp_wifi_disconnect();
    esp_wifi_set_mode(WIFI_MODE_APSTA);

    wifi_config_t ap = {0};
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "%s", GD_AP_SSID);
    snprintf((char *)ap.ap.password, sizeof(ap.ap.password), "%s", GD_AP_PASS);
    ap.ap.ssid_len = strlen(GD_AP_SSID);
    ap.ap.channel = 6;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.pmf_cfg.required = false;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP config failed: %s", esp_err_to_name(err));
        return err;
    }
    g_ap_started = false;
    esp_wifi_start();

    // The AP netif needs a moment before lwIP accepts listen sockets.
    int waited = 0;
    while (waited < 50) {
        bool up = g_ap_started && (!s_ap_netif || esp_netif_is_netif_up(s_ap_netif));
        if (up) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        waited++;
    }
    ESP_LOGI(TAG, "AP netif ready after %d ms", waited * 100);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 12;
    cfg.stack_size = 24576;
    cfg.lru_purge_enable = true;
    cfg.server_port = 80;
    err = httpd_start(&s_http, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd start failed: %s", esp_err_to_name(err));
        return err;
    }
    httpd_uri_t u_root = {.uri = "/", .method = HTTP_GET, .handler = root_get};
    httpd_uri_t u_save = {.uri = "/save", .method = HTTP_POST, .handler = save_post};
    httpd_uri_t u_204 = {.uri = "/generate_204", .method = HTTP_GET, .handler = redirect_get};
    httpd_uri_t u_apple = {.uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = redirect_get};
    httpd_uri_t u_ncsi = {.uri = "/ncsi.txt", .method = HTTP_GET, .handler = redirect_get};
    httpd_uri_t u_ms = {.uri = "/connecttest.txt", .method = HTTP_GET, .handler = redirect_get};
    httpd_uri_t u_canon = {.uri = "/canonical.html", .method = HTTP_GET, .handler = redirect_get};
    httpd_register_uri_handler(s_http, &u_root);
    httpd_register_uri_handler(s_http, &u_save);
    httpd_register_uri_handler(s_http, &u_204);
    httpd_register_uri_handler(s_http, &u_apple);
    httpd_register_uri_handler(s_http, &u_ncsi);
    httpd_register_uri_handler(s_http, &u_ms);
    httpd_register_uri_handler(s_http, &u_canon);

    s_dns_run = true;
    xTaskCreate(dns_task, "gd_dns", 4096, NULL, 3, &s_dns_task);
    s_active = true;
    ESP_LOGI(TAG, "AP '%s' up, portal at http://192.168.4.1", GD_AP_SSID);
    return ESP_OK;
}

void gd_portal_stop(void)
{
    if (!s_active) {
        return;
    }
    s_dns_run = false;
    for (int i = 0; i < 20 && s_dns_task; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_http) {
        httpd_stop(s_http);
        s_http = NULL;
    }
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_active = false;
    ESP_LOGI(TAG, "portal stopped");
}

bool gd_portal_is_active(void)
{
    return s_active;
}

bool gd_portal_take_saved(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    if (!s_saved) {
        return false;
    }
    snprintf(ssid, ssid_len, "%s", s_saved_ssid);
    snprintf(pass, pass_len, "%s", s_saved_pass);
    s_saved = false;
    return true;
}
