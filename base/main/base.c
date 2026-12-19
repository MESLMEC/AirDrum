#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <driver/i2s_std.h>
#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <nvs_flash.h>

#define ESPNOW_CHANNEL 1

static void espnow_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data,
                           int len);

static void wifidelity_init() {
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_start());
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
  ESP_ERROR_CHECK(esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE));

}

static void proto_init(){

  ESP_ERROR_CHECK(esp_now_init());

  ESP_ERROR_CHECK(esp_now_register_recv_cb(espnow_recv_cb));
}

static void espnow_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data,
                           int len) {
  uint8_t id;
  int rssi = (info && info->rx_ctrl) ? info->rx_ctrl->rssi : 0;

  if (!data || len < 1)
    return;
  id = data[0];
  if (id > 3)
    return;
  ESP_LOGI("base", "id=%u rssi=%d", id, rssi);

}

void app_main(void)
{

  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ESP_ERROR_CHECK(nvs_flash_init());
  }

  wifidelity_init();
  proto_init();
}
