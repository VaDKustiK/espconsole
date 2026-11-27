#pragma once
#include <stdbool.h>
#include "esp_err.h"

#define CONSOLE_MAX_PROFILES 8

typedef struct {
    char ssid[33];
    char password[64];
} console_wifi_profile_t;

typedef struct {
    bool connected, provisioning;
    char ip[16], ssid[33], ap_ssid[33];
    int rssi;
} wifi_manager_status_t;

esp_err_t wifi_manager_init(void);
wifi_manager_status_t wifi_manager_status(void);
void wifi_manager_profiles(console_wifi_profile_t profiles[CONSOLE_MAX_PROFILES]);
esp_err_t wifi_manager_save(unsigned slot, const console_wifi_profile_t *profile);
esp_err_t wifi_manager_remove(unsigned slot);
const char *wifi_manager_admin_token(void);
const char *wifi_manager_ap_password(void); // Physical USB setup only, never HTTP.
