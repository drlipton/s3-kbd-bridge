#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"

#include "bridge.h"
#include "keymap.h"

static const char *TAG = "web";

extern const char page_html_start[] asm("_binary_page_html_start");
extern const char page_html_end[] asm("_binary_page_html_end");

static char *s_page;
static size_t s_page_len;
static char s_pass[33] = BRIDGE_PASS;

static bool pass_ok(const char *pass)
{
    size_t n = pass ? strlen(pass) : 0;
    if (n < 8 || n > 32) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = pass[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

static void load_pass(void)
{
    nvs_handle_t h;
    if (nvs_open("bridge", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t n = sizeof(s_pass);
    if (nvs_get_str(h, "wifi", s_pass, &n) != ESP_OK || !pass_ok(s_pass)) {
        snprintf(s_pass, sizeof(s_pass), "%s", BRIDGE_PASS);
    }
    nvs_close(h);
}

static void fill_ap(wifi_config_t *wifi_config)
{
    memset(wifi_config, 0, sizeof(*wifi_config));
    strncpy((char *)wifi_config->ap.ssid, BRIDGE_SSID, sizeof(wifi_config->ap.ssid));
    wifi_config->ap.ssid_len = strlen(BRIDGE_SSID);
    strncpy((char *)wifi_config->ap.password, s_pass, sizeof(wifi_config->ap.password) - 1);
    wifi_config->ap.channel = 1;
    wifi_config->ap.max_connection = 4;
    wifi_config->ap.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config->ap.pmf_cfg.capable = true;
    wifi_config->ap.pmf_cfg.required = false;
}

void portal_copy_pass(char *dst, size_t n)
{
    if (!dst || n == 0) {
        return;
    }
    snprintf(dst, n, "%s", s_pass);
}

bool portal_set_pass(const char *pass)
{
    if (!pass_ok(pass)) {
        return false;
    }
    snprintf(s_pass, sizeof(s_pass), "%s", pass);
    nvs_handle_t h;
    if (nvs_open("bridge", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "wifi", s_pass);
        nvs_commit(h);
        nvs_close(h);
    }
    wifi_config_t wifi_config;
    fill_ap(&wifi_config);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &wifi_config);
    if (err == ESP_OK) {
        esp_wifi_deauth_sta(0);
    }
    ESP_LOGI(TAG, "Wi-Fi password updated (%s)", esp_err_to_name(err));
    return err == ESP_OK;
}

static int jnum(const char *body, const char *key, int *out)
{
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(body, pat);
    if (!p) {
        return 0;
    }
    p += strlen(pat);
    while (*p == ' ') {
        p++;
    }
    *out = (int)strtol(p, NULL, 10);
    return 1;
}

static esp_err_t read_body(httpd_req_t *req, char *buf, size_t len)
{
    if (req->content_len <= 0 || (size_t)req->content_len >= len) {
        return ESP_FAIL;
    }
    int remain = req->content_len;
    int total = 0;
    while (remain > 0) {
        int n = httpd_req_recv(req, buf + total, remain);
        if (n <= 0) {
            return ESP_FAIL;
        }
        total += n;
        remain -= n;
    }
    buf[total] = 0;
    return ESP_OK;
}

static esp_err_t send_page(httpd_req_t *req)
{
    const char *body = s_page ? s_page : page_html_start;
    size_t len = s_page ? s_page_len : (size_t)(page_html_end - page_html_start);
    ESP_LOGI(TAG, "page %s (%u bytes)", req->uri, (unsigned)len);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, body, len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "page send failed: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t h_status(httpd_req_t *req)
{
    char buf[384];
    bridge_status_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t h_map(httpd_req_t *req)
{
    char *hex = malloc(KEYMAP_LAYERS * 256 * 6 + 8);
    char *json = malloc(KEYMAP_LAYERS * 256 * 6 + 800);
    char *mac = malloc(KEYMAP_MACROS * (1 + KEYMAP_MACRO_STEPS * 2) * 2 + 8);
    if (!hex || !json || !mac) {
        free(hex);
        free(json);
        free(mac);
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "oom");
    }
    keymap_write_hex(hex, KEYMAP_LAYERS * 256 * 6 + 8);
    keymap_write_macros(mac, KEYMAP_MACROS * (1 + KEYMAP_MACRO_STEPS * 2) * 2 + 8);
    snprintf(json, KEYMAP_LAYERS * 256 * 6 + 800, "{\"tap\":%u,\"host\":%u,\"map\":\"%s\",\"mac\":\"%s\"}",
             keymap_taphold(), keymap_host(), hex, mac);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, json);
    free(hex);
    free(json);
    free(mac);
    return err;
}

static esp_err_t h_devices(httpd_req_t *req)
{
    char *buf = malloc(2048);
    if (!buf) {
        return ESP_FAIL;
    }
    bridge_devices_json(buf, 2048);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, buf);
    free(buf);
    return err;
}

static esp_err_t h_key(httpd_req_t *req)
{
    char body[320];
    int layer = 0, code = 0, type = 0, arg = 0, arg2 = 0;
    if (read_body(req, body, sizeof(body)) != ESP_OK ||
        !jnum(body, "layer", &layer) || !jnum(body, "code", &code) || !jnum(body, "t", &type)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    jnum(body, "a", &arg);
    jnum(body, "b", &arg2);
    if (type == ACT_MACRO) {
        uint8_t mods[KEYMAP_MACRO_STEPS];
        uint8_t keys[KEYMAP_MACRO_STEPS];
        int n = 0;
        const char *p = strstr(body, "\"steps\":");
        if (!p || !(p = strchr(p, '['))) {
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "bad");
        }
        p++;
        while (n < KEYMAP_MACRO_STEPS && (p = strchr(p, '[')) != NULL) {
            int m = 0, k = 0;
            if (sscanf(p, "[%d,%d]", &m, &k) != 2 || m < 0 || m > 255 || k <= 0 || k > 255) {
                break;
            }
            mods[n] = (uint8_t)m;
            keys[n] = (uint8_t)k;
            n++;
            p++;
        }
        if (n < 1) {
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "bad");
        }
        if (!keymap_set_macro(layer, code, mods, keys, n)) {
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "store");
        }
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    if (!keymap_set(layer, code, (uint8_t)type, (uint8_t)arg, (uint8_t)arg2)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "store");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_reset(httpd_req_t *req)
{
    char body[64];
    int layer = -1;
    if (read_body(req, body, sizeof(body)) == ESP_OK) {
        jnum(body, "layer", &layer);
    }
    keymap_reset(layer);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_settings(httpd_req_t *req)
{
    char body[80];
    int tap = 0;
    int host = -1;
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    bool any = false;
    if (jnum(body, "tap", &tap)) {
        keymap_set_taphold((uint16_t)tap);
        any = true;
    }
    if (jnum(body, "host", &host) && host >= 0 && host <= 3) {
        keymap_set_host((uint8_t)host);
        any = true;
    }
    if (!any) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static bool parse_mac(const char *str, uint8_t bda[6])
{
    unsigned v[6];
    if (sscanf(str, "%02x:%02x:%02x:%02x:%02x:%02x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        bda[i] = (uint8_t)v[i];
    }
    return true;
}

static esp_err_t h_connect(httpd_req_t *req)
{
    char body[96];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    const char *p = strstr(body, "\"addr\":\"");
    int type = 0;
    uint8_t bda[6];
    if (!p) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    p += 8;
    char mac[24];
    int i = 0;
    while (*p && *p != '"' && i < 23) {
        mac[i++] = *p++;
    }
    mac[i] = 0;
    jnum(body, "type", &type);
    if (!parse_mac(mac, bda)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    bridge_connect_request(bda, (uint8_t)type);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_forget(httpd_req_t *req)
{
    char body[64];
    if (req->content_len > 0) {
        read_body(req, body, sizeof(body));
    }
    bridge_forget();
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_map_post(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 24000) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    char *body = malloc((size_t)req->content_len + 1);
    if (!body || read_body(req, body, (size_t)req->content_len + 1) != ESP_OK) {
        free(body);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    const char *map = strstr(body, "\"map\":\"");
    int tap = -1;
    int host = -1;
    jnum(body, "tap", &tap);
    jnum(body, "host", &host);
    bool ok = false;
    if (map) {
        map += 7;
        char *end = strchr(map, '"');
        if (end) {
            *end = 0;
            ok = keymap_load_hex(map, tap);
        }
    }
    if (ok && host >= 0 && host <= 3) {
        keymap_set_host((uint8_t)host);
    }
    const char *mac = strstr(body, "\"mac\":\"");
    if (ok && mac) {
        mac += 7;
        char *mend = strchr(mac, '"');
        if (mend) {
            *mend = 0;
            keymap_load_macros(mac);
        }
    }
    free(body);
    if (!ok) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_output(httpd_req_t *req)
{
    char body[64];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    int mode = 0;
    if (strstr(body, "\"ble\"")) {
        mode = 2;
    } else if (strstr(body, "\"usb\"")) {
        mode = 1;
    }
    bridge_set_output(mode);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_wifi(httpd_req_t *req)
{
    char body[80];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    const char *p = strstr(body, "\"pass\":\"");
    if (!p) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    p += 8;
    char pass[33];
    int i = 0;
    while (*p && *p != '"' && i < 32) {
        pass[i++] = *p++;
    }
    pass[i] = 0;
    if (!portal_set_pass(pass)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "bad");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_scan(httpd_req_t *req)
{
    char body[64];
    if (req->content_len > 0) {
        read_body(req, body, sizeof(body));
    }
    bridge_request_scan();
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "captive DNS on port 53");
    uint8_t req[384];
    uint8_t resp[420];
    while (1) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int len = recvfrom(sock, req, sizeof(req), 0, (struct sockaddr *)&from, &flen);
        if (len < 12) {
            continue;
        }
        int i = 12;
        if (req[2] & 0x78) {
            continue;
        }
        while (i < len && req[i] != 0) {
            int lab = req[i];
            if ((lab & 0xc0) || lab > 63 || i + 1 + lab >= len) {
                i = -1;
                break;
            }
            i += lab + 1;
        }
        if (i < 0 || i + 5 > len) {
            continue;
        }
        unsigned qtype = ((unsigned)req[i + 1] << 8) | req[i + 2];
        i += 5;
        if (qtype != 1) {
            memcpy(resp, req, i);
            resp[2] = 0x81;
            resp[3] = 0x80;
            resp[6] = 0;
            resp[7] = 0;
            sendto(sock, resp, i, 0, (struct sockaddr *)&from, flen);
            continue;
        }
        if (i + 16 > (int)sizeof(resp)) {
            continue;
        }
        memcpy(resp, req, i);
        resp[2] = 0x81;
        resp[3] = 0x80;
        resp[6] = 0;
        resp[7] = 1;
        int o = i;
        resp[o++] = 0xC0;
        resp[o++] = 0x0C;
        resp[o++] = 0x00;
        resp[o++] = 0x01;
        resp[o++] = 0x00;
        resp[o++] = 0x01;
        resp[o++] = 0x00;
        resp[o++] = 0x00;
        resp[o++] = 0x00;
        resp[o++] = 30;
        resp[o++] = 0x00;
        resp[o++] = 0x04;
        resp[o++] = 192;
        resp[o++] = 168;
        resp[o++] = 4;
        resp[o++] = 1;
        sendto(sock, resp, o, 0, (struct sockaddr *)&from, flen);
    }
}

static void wifi_events(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = data;
        ESP_LOGI(TAG, "joined " MACSTR, MAC2STR(e->mac));
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = data;
        ESP_LOGI(TAG, "left " MACSTR " reason %d", MAC2STR(e->mac), e->reason);
    }
}

void portal_start(void)
{
    esp_netif_init();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_events, NULL, NULL));

    load_pass();
    wifi_config_t wifi_config;
    fill_ap(&wifi_config);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_LOGI(TAG, "network \"%s\"  password \"%s\"  http://192.168.4.1", BRIDGE_SSID, s_pass);

    xTaskCreate(dns_task, "dns", 4096, NULL, 3, NULL);

    s_page_len = (size_t)(page_html_end - page_html_start);
    s_page = malloc(s_page_len);
    if (s_page) {
        memcpy(s_page, page_html_start, s_page_len);
    } else {
        ESP_LOGW(TAG, "page stays in flash (%u bytes)", (unsigned)s_page_len);
    }

    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.max_uri_handlers = 20;
    http.stack_size = 12288;
    http.max_req_hdr_len = 4096;
    http.max_uri_len = 1024;
    http.lru_purge_enable = false;
    http.recv_wait_timeout = 10;
    http.send_wait_timeout = 10;
    http.core_id = 1;
    http.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &http));

    const httpd_uri_t routes[] = {
        {.uri = "/api/status", .method = HTTP_GET, .handler = h_status},
        {.uri = "/api/map", .method = HTTP_GET, .handler = h_map},
        {.uri = "/api/map", .method = HTTP_POST, .handler = h_map_post},
        {.uri = "/api/output", .method = HTTP_POST, .handler = h_output},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = h_wifi},
        {.uri = "/api/devices", .method = HTTP_GET, .handler = h_devices},
        {.uri = "/api/key", .method = HTTP_POST, .handler = h_key},
        {.uri = "/api/reset", .method = HTTP_POST, .handler = h_reset},
        {.uri = "/api/settings", .method = HTTP_POST, .handler = h_settings},
        {.uri = "/api/connect", .method = HTTP_POST, .handler = h_connect},
        {.uri = "/api/forget", .method = HTTP_POST, .handler = h_forget},
        {.uri = "/api/scan", .method = HTTP_POST, .handler = h_scan},
        {.uri = "/*", .method = HTTP_GET, .handler = send_page},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &routes[i]));
    }
}
