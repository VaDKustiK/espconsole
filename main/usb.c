#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void reply(const char *prefix, cJSON *obj)
{
    if (!obj) return;
    char *data = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!data) return;
    // Physical USB protocol only. Never echo received commands/passwords.
    printf("%s %s\n", prefix, data);
    memset(data, 0, strlen(data)); free(data);
}

static void local_info(void)
{
    cJSON *obj = cJSON_CreateObject();
    wifi_manager_status_t w = wifi_manager_status();
    cJSON_AddStringToObject(obj, "token", wifi_manager_admin_token());
    cJSON_AddStringToObject(obj, "ap_ssid", w.ap_ssid);
    cJSON_AddStringToObject(obj, "ap_password", wifi_manager_ap_password());
    cJSON_AddStringToObject(obj, "ip", w.connected ? w.ip : "192.168.4.1");
    cJSON_AddNumberToObject(obj, "max_profiles", CONSOLE_MAX_PROFILES);
    reply("ECINFO", obj);
}

static void local_set(char *json)
{
    cJSON *obj = cJSON_ParseWithOpts(json, NULL, true);
    cJSON *token = cJSON_GetObjectItemCaseSensitive(obj, "token"), *id = cJSON_GetObjectItemCaseSensitive(obj, "id");
    cJSON *slot = cJSON_GetObjectItemCaseSensitive(obj, "slot"), *ssid = cJSON_GetObjectItemCaseSensitive(obj, "ssid"), *password = cJSON_GetObjectItemCaseSensitive(obj, "password");
    esp_err_t result = ESP_ERR_INVALID_ARG;
    if (cJSON_IsString(token) && strlen(token->valuestring) == 32 && !memcmp(token->valuestring, wifi_manager_admin_token(), 32) &&
        cJSON_IsNumber(slot) && slot->valuedouble == slot->valueint && slot->valueint >= 0 && slot->valueint < CONSOLE_MAX_PROFILES &&
        cJSON_IsString(ssid) && strlen(ssid->valuestring) <= 32 && cJSON_IsString(password) && strlen(password->valuestring) <= 63) {
        console_wifi_profile_t profile = {0};
        strcpy(profile.ssid, ssid->valuestring); strcpy(profile.password, password->valuestring);
        result = wifi_manager_save(slot->valueint, &profile);
        memset(&profile, 0, sizeof(profile));
    }
    cJSON *response = cJSON_CreateObject();
    if (cJSON_IsString(id) && strlen(id->valuestring) <= 16) cJSON_AddStringToObject(response, "id", id->valuestring);
    cJSON_AddBoolToObject(response, "ok", result == ESP_OK);
    if (result != ESP_OK) cJSON_AddStringToObject(response, "error", "Invalid profile/token or NVS write failed");
    if (cJSON_IsString(password)) memset(password->valuestring, 0, strlen(password->valuestring));
    if (cJSON_IsString(token)) memset(token->valuestring, 0, strlen(token->valuestring));
    cJSON_Delete(obj);
    reply("ECRESULT", response);
}

static void provisioning_task(void *unused)
{
    (void)unused;
    char line[512] = {0}; size_t used = 0;
    setvbuf(stdin, NULL, _IONBF, 0);
    for (;;) {
        int c = fgetc(stdin);
        if (c == EOF) { clearerr(stdin); vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if (c == '\n' || c == '\r') {
            if (used < sizeof(line)) {
                line[used] = 0;
                if (!strcmp(line, "ECINFO")) local_info();
                else if (!strncmp(line, "ECSET ", 6)) local_set(line + 6);
            }
            memset(line, 0, sizeof(line)); used = 0;
        } else if (used < sizeof(line) - 1) line[used++] = (char)c;
        else used = sizeof(line); // Discard overlong input through the next newline.
    }
}

esp_err_t usb_setup_start(void)
{
    // Setup secrets are revealed only on explicit ECINFO, never in normal boot logs.
    return xTaskCreate(provisioning_task, "usb_setup", 4096, NULL, 1, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
