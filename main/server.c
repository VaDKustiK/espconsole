#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nes.h"
#include "nes_core.h"
#include "wifi.h"

static bool header(httpd_req_t *req, const char *name, char *value, size_t capacity)
{
    size_t len = httpd_req_get_hdr_value_len(req, name);
    return len > 0 && len < capacity && httpd_req_get_hdr_value_str(req, name, value, capacity) == ESP_OK;
}

static bool authenticated(httpd_req_t *req, bool websocket, unsigned origin_port)
{
    char origin[96], host[64], expected[96], supplied[96];
    if (!header(req, "Host", host, sizeof(host))) return false;
    bool has_origin = header(req, "Origin", origin, sizeof(origin));
    // Browsers omit Origin on same-origin GET fetches. Token remains mandatory.
    if (!has_origin && (websocket || req->method != HTTP_GET)) return false;
    if (origin_port) {
        // IPv4/mDNS hostname or bracketed IPv6, preserving brackets.
        char *colon = strrchr(host, ':');
        char *bracket = strrchr(host, ']');
        if (colon && (!bracket || colon > bracket)) *colon = 0;
        snprintf(expected, sizeof(expected), "http://%s:%u", host, origin_port);
    } else snprintf(expected, sizeof(expected), "http://%s", host);
    if (has_origin && strcmp(origin, expected)) return false;
    const char *wanted = wifi_manager_admin_token();
    if (websocket) {
        if (!header(req, "Sec-WebSocket-Protocol", supplied, sizeof(supplied))) return false;
        char *save = NULL;
        for (char *part = strtok_r(supplied, ", ", &save); part; part = strtok_r(NULL, ", ", &save)) {
            if (strlen(part) == 32 && !memcmp(part, wanted, 32)) return true;
        }
        return false;
    }
    return header(req, "X-Console-Token", supplied, sizeof(supplied)) && strlen(supplied) == 32 && !memcmp(supplied, wanted, 32);
}

static esp_err_t json_reply(httpd_req_t *req, cJSON *object)
{
    if (!object) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    char *text = cJSON_PrintUnformatted(object);
    cJSON_Delete(object);
    if (!text) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    esp_err_t err = httpd_resp_sendstr(req, text);
    free(text);
    return err;
}

static esp_err_t profiles(httpd_req_t *req)
{
    if (!authenticated(req, false, 0)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Same-origin setup token required");
    console_wifi_profile_t list[CONSOLE_MAX_PROFILES];
    wifi_manager_profiles(list);
    cJSON *obj = cJSON_CreateObject(), *array = cJSON_CreateArray();
    if (!obj || !array) { cJSON_Delete(obj); cJSON_Delete(array); return json_reply(req, NULL); }
    cJSON_AddItemToObject(obj, "profiles", array);
    for (unsigned i = 0; i < CONSOLE_MAX_PROFILES; ++i) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "slot", i);
        cJSON_AddStringToObject(p, "ssid", list[i].ssid);
        cJSON_AddBoolToObject(p, "protected", list[i].password[0] != 0);
        cJSON_AddItemToArray(array, p);
    }
    memset(list, 0, sizeof(list));
    return json_reply(req, obj);
}

static esp_err_t change_profile(httpd_req_t *req)
{
    if (!authenticated(req, false, 0)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Same-origin setup token required");
    if (req->content_len <= 0 || req->content_len > 384) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
    char content[385] = {0}; size_t used = 0;
    while (used < req->content_len) {
        int n = httpd_req_recv(req, content + used, req->content_len - used);
        if (n <= 0) { memset(content, 0, sizeof(content)); return ESP_FAIL; }
        used += n;
    }
    const char *end = NULL;
    cJSON *obj = cJSON_ParseWithOpts(content, &end, true);
    cJSON *slot = cJSON_GetObjectItemCaseSensitive(obj, "slot");
    esp_err_t result = ESP_ERR_INVALID_ARG;
    if (cJSON_IsNumber(slot) && slot->valuedouble >= 0 && slot->valuedouble < CONSOLE_MAX_PROFILES && slot->valuedouble == slot->valueint) {
        if (req->method == HTTP_DELETE) result = wifi_manager_remove(slot->valueint);
        else {
            cJSON *ssid = cJSON_GetObjectItemCaseSensitive(obj, "ssid");
            cJSON *password = cJSON_GetObjectItemCaseSensitive(obj, "password");
            if (cJSON_IsString(ssid) && cJSON_IsString(password) && strlen(ssid->valuestring) <= 32 && strlen(password->valuestring) <= 63) {
                console_wifi_profile_t p = {0};
                strcpy(p.ssid, ssid->valuestring); strcpy(p.password, password->valuestring);
                result = wifi_manager_save(slot->valueint, &p);
                memset(&p, 0, sizeof(p));
            }
            if (cJSON_IsString(password)) memset(password->valuestring, 0, strlen(password->valuestring));
        }
    }
    cJSON_Delete(obj);
    memset(content, 0, sizeof(content));
    if (result == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid profile; SSID 1-32 bytes, password empty or 8-63 bytes");
    if (result != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Profile persistence failed");
    return httpd_resp_sendstr(req, "{\"saved\":true}");
}

static esp_err_t library(httpd_req_t *req)
{
    cJSON *games = cJSON_CreateArray();
    if (!games) return json_reply(req, NULL);
    for (size_t i = 0; i < nes_count(); i++) {
        if (!cJSON_AddItemToArray(games, cJSON_CreateString(nes_title(i)))) {
            cJSON_Delete(games);
            return json_reply(req, NULL);
        }
    }
    return json_reply(req, games);
}

static esp_err_t status(httpd_req_t *req)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return json_reply(req, NULL);
    wifi_manager_status_t wifi = wifi_manager_status();
    cJSON_AddStringToObject(obj, "ip", wifi.connected ? wifi.ip : "192.168.4.1");
    cJSON_AddNumberToObject(obj, "game", nes_active());
    cJSON_AddNumberToObject(obj, "frames", nes_frame_count());
    cJSON_AddNumberToObject(obj, "uptime_ms", esp_timer_get_time() / 1000);
    cJSON_AddNumberToObject(obj, "internal_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    return json_reply(req, obj);
}

extern const char index_start[] asm("_binary_index_html_start");
extern const char index_end[] asm("_binary_index_html_end");
extern const char css_start[] asm("_binary_style_css_start");
extern const char css_end[] asm("_binary_style_css_end");
extern const char js_start[] asm("_binary_app_js_start");
extern const char js_end[] asm("_binary_app_js_end");

typedef struct {
    const char *start, *end, *type;
} asset_t;

static esp_err_t asset(httpd_req_t *req)
{
    const asset_t *file = req->user_ctx;
    httpd_resp_set_type(req, file->type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "Content-Security-Policy",
        "default-src 'self'; connect-src 'self' ws:; object-src 'none'; base-uri 'none'; frame-ancestors 'none'");
    return httpd_resp_send(req, file->start, file->end - file->start);
}

static esp_err_t palette(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/octet-stream");
    return httpd_resp_send(req, (const char *)nes_palette, sizeof(nes_palette));
}

static httpd_handle_t video;
static uint8_t *packet;
static atomic_int viewer = -1;
static atomic_bool queued;
static uint32_t sequence;
static int64_t sent_at;
static int controller = -1; // Owned by the control server.
static bool playing;
static uint32_t last_input;
static httpd_handle_t http;
static atomic_bool control_work;

static esp_err_t upgrade(httpd_req_t *req, bool is_video)
{
    if (!authenticated(req, true, is_video ? 8080 : 0)) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Console token required");
        return ESP_FAIL;
    }
    if ((is_video ? atomic_load(&viewer) : controller) >= 0) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "Console already in use");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t allow_control(httpd_req_t *req) { return upgrade(req, false); }
static esp_err_t allow_video(httpd_req_t *req) { return upgrade(req, true); }

static void no_delay(int fd)
{
    int enabled = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
}

static size_t receive(httpd_req_t *req, uint8_t *data, size_t capacity)
{
    httpd_ws_frame_t frame = {0};
    if (httpd_ws_recv_frame(req, &frame, 0) != ESP_OK ||
        !frame.final || frame.type != HTTPD_WS_TYPE_BINARY || !frame.len || frame.len > capacity) return 0;
    frame.payload = data;
    return httpd_ws_recv_frame(req, &frame, frame.len) == ESP_OK ? frame.len : 0;
}

static void close_controller(void *unused)
{
    (void)unused;
    controller = -1;
    playing = false;
    nes_select(-1);
}

static esp_err_t control(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        controller = httpd_req_to_sockfd(req);
        no_delay(controller);
        req->sess_ctx = &controller;
        req->free_ctx = close_controller;
        return ESP_OK;
    }
    uint8_t message[5];
    size_t size = receive(req, message, sizeof(message));
    if (size == 2 && message[0] == 1 && message[1] < nes_count()) {
        playing = true;
        nes_select(message[1]);
    } else if (playing && size == 2 && message[0] == 0) {
        nes_set_input(message[1]);
    } else if (playing && size == 5 && message[0] == 2 &&
               (message[2] & NES_ZAPPER_ENABLED) && message[2] <= 7 && message[4] < NES_HEIGHT) {
        nes_set_input(message[1] | (uint32_t)message[2] << 8 |
            (uint32_t)message[3] << 16 | (uint32_t)message[4] << 24);
    } else {
        return ESP_FAIL;
    }
    last_input = xTaskGetTickCount();
    return ESP_OK;
}

static esp_err_t video_socket(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        int fd = httpd_req_to_sockfd(req);
        no_delay(fd);
        sent_at = 0;
        atomic_store(&viewer, fd);
        return ESP_OK;
    }
    uint8_t ack;
    if (receive(req, &ack, 1) != 1 || ack != 1) return ESP_FAIL;
    sent_at = 0;
    return ESP_OK;
}

static void close_video(httpd_handle_t server, int fd)
{
    (void)server;
    if (atomic_load(&viewer) == fd) atomic_store(&viewer, -1);
    close(fd);
}

static void send_frame(void *unused)
{
    (void)unused;
    int fd = atomic_load(&viewer);
    if (fd >= 0) {
        if (sent_at && esp_timer_get_time() - sent_at > 2000000) {
            httpd_sess_trigger_close(video, fd);
        } else if (!sent_at) {
            size_t size = nes_copy_frame(packet, NES_PIXELS + 1, &sequence);
            if (size) {
                httpd_ws_frame_t frame = {.type = HTTPD_WS_TYPE_BINARY, .payload = packet, .len = size};
                if (httpd_ws_send_frame_async(video, fd, &frame) == ESP_OK) sent_at = esp_timer_get_time();
                else httpd_sess_trigger_close(video, fd);
            }
        }
    }
    atomic_store(&queued, false);
}

static void expire_input(void *unused)
{
    (void)unused;
    if (playing) {
        uint32_t silence = xTaskGetTickCount() - last_input;
        if (silence > pdMS_TO_TICKS(2000)) httpd_sess_trigger_close(http, controller);
        else if (silence > pdMS_TO_TICKS(350)) nes_set_input(0);
    }
    atomic_store(&control_work, false);
}

static void pump(void *unused)
{
    (void)unused;
    unsigned ticks = 0;
    for (;;) {
        if (atomic_load(&viewer) >= 0 && !atomic_exchange(&queued, true)) {
            if (httpd_queue_work(video, send_frame, NULL) != ESP_OK) atomic_store(&queued, false);
        }
        if (++ticks % 20 == 0 && !atomic_exchange(&control_work, true)) {
            if (httpd_queue_work(http, expire_input, NULL) != ESP_OK) atomic_store(&control_work, false);
        }
        vTaskDelay(pdMS_TO_TICKS(4));
    }
}

esp_err_t server_start(void)
{
    static const asset_t index = {index_start, index_end, "text/html; charset=utf-8"};
    static const asset_t css = {css_start, css_end, "text/css; charset=utf-8"};
    static const asset_t js = {js_start, js_end, "text/javascript; charset=utf-8"};
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = asset, .user_ctx = (void *)&index},
        {.uri = "/style.css", .method = HTTP_GET, .handler = asset, .user_ctx = (void *)&css},
        {.uri = "/app.js", .method = HTTP_GET, .handler = asset, .user_ctx = (void *)&js},
        {.uri = "/palette", .method = HTTP_GET, .handler = palette},
        {.uri = "/api/games", .method = HTTP_GET, .handler = library},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status},
        {.uri = "/api/wifi", .method = HTTP_GET, .handler = profiles},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = change_profile},
        {.uri = "/api/wifi", .method = HTTP_DELETE, .handler = change_profile},
        {.uri = "/input", .method = HTTP_GET, .handler = control, .is_websocket = true,
         .supported_subprotocol = "espconsole", .ws_pre_handshake_cb = allow_control},
    };
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8080;
    config.max_uri_handlers = sizeof(routes) / sizeof(routes[0]);
    config.max_open_sockets = 6;
    config.stack_size = 8192;
    config.recv_wait_timeout = 2;
    config.send_wait_timeout = 1;
    config.lru_purge_enable = true;
    ESP_ERROR_CHECK(httpd_start(&http, &config));
    for (size_t i = 0; i < config.max_uri_handlers; i++) ESP_ERROR_CHECK(httpd_register_uri_handler(http, &routes[i]));

    config.server_port = 8081;
    config.ctrl_port++;
    config.max_uri_handlers = 1;
    config.max_open_sockets = 2;
    config.stack_size = 4096;
    config.lru_purge_enable = false;
    config.close_fn = close_video;
    ESP_ERROR_CHECK(httpd_start(&video, &config));
    const httpd_uri_t stream = {
        .uri = "/video", .method = HTTP_GET, .handler = video_socket, .is_websocket = true,
        .supported_subprotocol = "espconsole", .ws_pre_handshake_cb = allow_video,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(video, &stream));
    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set("espconsole"));
    ESP_ERROR_CHECK(mdns_service_add(NULL, "_http", "_tcp", 8080, NULL, 0));
    packet = heap_caps_malloc(NES_PIXELS + 1, MALLOC_CAP_SPIRAM);
    if (!packet) return ESP_ERR_NO_MEM;
    return xTaskCreate(pump, "stream", 3072, NULL, 2, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
