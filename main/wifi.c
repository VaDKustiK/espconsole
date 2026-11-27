#include "wifi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define CONNECTED BIT0
#define DISCONNECTED BIT1
#define CHANGED BIT2
#define SCAN_LIMIT 32

_Static_assert(CONSOLE_MAX_PROFILES <= 8, "Attempt mask must cover every profile");

static bool console_profile_valid(const console_wifi_profile_t *p)
{
    if (!p || !memchr(p->ssid, 0, sizeof(p->ssid)) || !memchr(p->password, 0, sizeof(p->password))) return false;
    size_t ssid = strlen(p->ssid), password = strlen(p->password);
    return ssid > 0 && ssid <= 32 && (password == 0 || (password >= 8 && password <= 63));
}

static int console_profile_choose(const console_wifi_profile_t profiles[CONSOLE_MAX_PROFILES],
                           const int rssi[CONSOLE_MAX_PROFILES], uint8_t attempted)
{
    int best = -1;
    for (int i = 0; i < CONSOLE_MAX_PROFILES; ++i) {
        if ((attempted & (1u << i)) || !console_profile_valid(&profiles[i]) || rssi[i] < -100) continue;
        if (best < 0 || rssi[i] > rssi[best]) best = i;
    }
    return best;
}

static const char *TAG = "wifi_manager";
static SemaphoreHandle_t s_lock;
static EventGroupHandle_t s_events;
static nvs_handle_t s_nvs;
static wifi_manager_status_t s_status;
static console_wifi_profile_t s_profiles[CONSOLE_MAX_PROFILES];
static char s_admin[33], s_ap_password[17];

const char *wifi_manager_admin_token(void) { return s_admin; }
const char *wifi_manager_ap_password(void) { return s_ap_password; }

wifi_manager_status_t wifi_manager_status(void)
{
    wifi_manager_status_t status;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    status = s_status;
    xSemaphoreGive(s_lock);
    wifi_ap_record_t ap;
    if (status.connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) status.rssi = ap.rssi;
    return status;
}

void wifi_manager_profiles(console_wifi_profile_t profiles[CONSOLE_MAX_PROFILES])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(profiles, s_profiles, sizeof(s_profiles));
    xSemaphoreGive(s_lock);
}

static esp_err_t write_profile(unsigned slot, const console_wifi_profile_t *p)
{
    char key[12];
    snprintf(key, sizeof(key), "profile%u", slot);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = nvs_set_blob(s_nvs, key, p, sizeof(*p));
    if (err == ESP_OK) err = nvs_commit(s_nvs);
    if (err == ESP_OK) s_profiles[slot] = *p;
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) xEventGroupSetBits(s_events, CHANGED);
    return err;
}

esp_err_t wifi_manager_save(unsigned slot, const console_wifi_profile_t *p)
{
    if (slot >= CONSOLE_MAX_PROFILES || !console_profile_valid(p)) return ESP_ERR_INVALID_ARG;
    return write_profile(slot, p);
}

esp_err_t wifi_manager_remove(unsigned slot)
{
    if (slot >= CONSOLE_MAX_PROFILES) return ESP_ERR_INVALID_ARG;
    console_wifi_profile_t empty = {0};
    return write_profile(slot, &empty);
}

static void event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *info = data;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.connected = true;
        snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&info->ip_info.ip));
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "Station ready at http://" IPSTR ":8080", IP2STR(&info->ip_info.ip));
        xEventGroupSetBits(s_events, CONNECTED);
    } else if ((base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) ||
               (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP)) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.connected = false;
        s_status.ip[0] = s_status.ssid[0] = 0;
        xSemaphoreGive(s_lock);
        xEventGroupClearBits(s_events, CONNECTED);
        xEventGroupSetBits(s_events, DISCONNECTED);
    }
}

static void fallback(bool enable)
{
    wifi_mode_t wanted = enable ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    esp_err_t err = esp_wifi_set_mode(wanted);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Mode change failed: %s", esp_err_to_name(err));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.provisioning = enable;
    xSemaphoreGive(s_lock);
    if (enable) ESP_LOGI(TAG, "Fallback hotspot active: open http://192.168.4.1:8080 (no captive portal required)");
}

static void connection_task(void *arg)
{
    (void)arg;
    wifi_ap_record_t *records = calloc(SCAN_LIMIT, sizeof(*records));
    if (!records) {
        fallback(true);
        ESP_LOGE(TAG, "Scan allocation failed; provisioning remains available");
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        if (wifi_manager_status().connected) {
            EventBits_t bits = xEventGroupWaitBits(s_events, CHANGED | DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(30000));
            if (!(bits & (CHANGED | DISCONNECTED))) continue;
        }
        esp_wifi_disconnect();
        // Drain events from the previous connection before starting another attempt.
        vTaskDelay(pdMS_TO_TICKS(100));
        xEventGroupClearBits(s_events, CONNECTED | DISCONNECTED | CHANGED);
        console_wifi_profile_t profiles[CONSOLE_MAX_PROFILES];
        wifi_manager_profiles(profiles);
        int rssi[CONSOLE_MAX_PROFILES];
        for (unsigned i = 0; i < CONSOLE_MAX_PROFILES; ++i) rssi[i] = -127;
        wifi_scan_config_t scan = {.show_hidden = false};
        esp_err_t err = esp_wifi_scan_start(&scan, true);
        uint16_t count = SCAN_LIMIT;
        if (err == ESP_OK) err = esp_wifi_scan_get_ap_records(&count, records);
        if (err != ESP_OK) {
            esp_wifi_clear_ap_list();
            count = 0;
            ESP_LOGW(TAG, "Scan failed: %s", esp_err_to_name(err));
        }
        for (unsigned i = 0; i < CONSOLE_MAX_PROFILES; ++i) {
            for (unsigned j = 0; j < count; ++j) {
                if (console_profile_valid(&profiles[i]) && !strcmp(profiles[i].ssid, (char *)records[j].ssid)) {
                    if (records[j].rssi > rssi[i]) rssi[i] = records[j].rssi;
                }
            }
        }
        uint8_t attempted = 0;
        int index;
        while ((index = console_profile_choose(profiles, rssi, attempted)) >= 0) {
            attempted |= 1u << index;
            wifi_config_t cfg = {0};
            memcpy(cfg.sta.ssid, profiles[index].ssid, strlen(profiles[index].ssid));
            memcpy(cfg.sta.password, profiles[index].password, strlen(profiles[index].password));
            cfg.sta.threshold.authmode = profiles[index].password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
            cfg.sta.pmf_cfg.capable = true;
            xEventGroupClearBits(s_events, CONNECTED | DISCONNECTED);
            err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
            if (err == ESP_OK) err = esp_wifi_connect();
            if (err != ESP_OK) continue;
            EventBits_t bits = xEventGroupWaitBits(s_events, CONNECTED | DISCONNECTED | CHANGED, pdTRUE, pdFALSE, pdMS_TO_TICKS(15000));
            if ((bits & CONNECTED) && !(bits & CHANGED) && wifi_manager_status().connected) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                strlcpy(s_status.ssid, profiles[index].ssid, sizeof(s_status.ssid));
                xSemaphoreGive(s_lock);
                fallback(false);
                break;
            }
            esp_wifi_disconnect();
            vTaskDelay(pdMS_TO_TICKS(100));
            if (bits & CHANGED) { xEventGroupSetBits(s_events, CHANGED); break; }
        }
        memset(profiles, 0, sizeof(profiles));
        if (!wifi_manager_status().connected) {
            fallback(true);
            xEventGroupWaitBits(s_events, CHANGED, pdTRUE, pdFALSE, pdMS_TO_TICKS(20000));
        }
    }
}

static esp_err_t secret(const char *key, char *dest, size_t chars)
{
    size_t len = chars + 1;
    esp_err_t err = nvs_get_str(s_nvs, key, dest, &len);
    if (err == ESP_OK && len == chars + 1 && strlen(dest) == chars) return ESP_OK;
    if (err != ESP_ERR_NVS_NOT_FOUND) return err == ESP_OK ? ESP_ERR_INVALID_STATE : err;
    uint8_t random[16];
    esp_fill_random(random, sizeof(random));
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < chars; ++i) dest[i] = hex[(i & 1) ? random[i / 2] & 15 : random[i / 2] >> 4];
    dest[chars] = 0;
    return nvs_set_str(s_nvs, key, dest);
}

esp_err_t wifi_manager_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_events = xEventGroupCreate();
    if (!s_lock || !s_events) return ESP_ERR_NO_MEM;
    ESP_ERROR_CHECK(nvs_open("console_v1", NVS_READWRITE, &s_nvs));
    ESP_ERROR_CHECK(secret("admin", s_admin, 32));
    ESP_ERROR_CHECK(secret("hotspot", s_ap_password, 16));
    ESP_ERROR_CHECK(nvs_commit(s_nvs));
    for (unsigned i = 0; i < CONSOLE_MAX_PROFILES; ++i) {
        char key[12]; size_t size = sizeof(s_profiles[i]);
        snprintf(key, sizeof(key), "profile%u", i);
        esp_err_t err = nvs_get_blob(s_nvs, key, &s_profiles[i], &size);
        if (err != ESP_OK || size != sizeof(s_profiles[i]) || !console_profile_valid(&s_profiles[i])) memset(&s_profiles[i], 0, sizeof(s_profiles[i]));
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    esp_netif_t *ap = esp_netif_create_default_wifi_ap();
    if (!sta || !ap) return ESP_ERR_NO_MEM;
    ESP_ERROR_CHECK(esp_netif_set_hostname(sta, "espconsole"));
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    snprintf(s_status.ap_ssid, sizeof(s_status.ap_ssid), "ESPConsole-%02X%02X%02X", mac[3], mac[4], mac[5]);
    wifi_config_t apcfg = {0};
    strlcpy((char *)apcfg.ap.ssid, s_status.ap_ssid, sizeof(apcfg.ap.ssid));
    strlcpy((char *)apcfg.ap.password, s_ap_password, sizeof(apcfg.ap.password));
    apcfg.ap.ssid_len = strlen(s_status.ap_ssid);
    apcfg.ap.channel = 1; apcfg.ap.max_connection = 2; apcfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &apcfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_LOGI(TAG, "Use the local USB setup helper to retrieve setup details or save Wi-Fi profiles");
    if (xTaskCreate(connection_task, "wifi_manager", 6144, NULL, 3, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}
