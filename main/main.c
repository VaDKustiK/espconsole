#include "esp_err.h"
#include "nvs_flash.h"
#include "wifi.h"
#include "nes.h"

esp_err_t usb_setup_start(void);
esp_err_t server_start(void);

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(wifi_manager_init());
    ESP_ERROR_CHECK(usb_setup_start());
    ESP_ERROR_CHECK(nes_init());
    ESP_ERROR_CHECK(server_start());
}
