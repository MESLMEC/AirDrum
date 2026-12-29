#include <stdbool.h>
#include <stdint.h>

#include <driver/i2s_std.h>
#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <nvs_flash.h>
#include <string.h>
#include <sys/_types.h>

#include "crash.h"
#include "hat.h"
#include "kick.h"
#include "snare.h"

#define ESPNOW_CHANNEL 1

#define I2S_BCK_GPIO 26
#define I2S_WS_GPIO 25
#define I2S_DOUT_GPIO 22

#define AUDIO_FRAMES 64
#define MIX_GAIN 230

static const char *TAG = "drm";

static QueueHandle_t hit_queue;
static i2s_chan_handle_t tx;

static void espnow_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data,
                           int len) {
  uint8_t id;
  int rssi = (info && info->rx_ctrl) ? info->rx_ctrl->rssi : 0;

  if (!data || len < 1)
    return;
  id = data[0];
  if (id > 3)
    return;
  ESP_LOGI(TAG, "recv id=%u rssi=%d", id, rssi);
  if (xQueueSend(hit_queue, &id, 0) != pdTRUE) {
    ESP_LOGW(TAG, "queue full, dropped id=%u", id);
  }
}

static void wifi_espnow_init() {
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_start());
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
  ESP_ERROR_CHECK(esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE));

  ESP_ERROR_CHECK(esp_now_init());
  hit_queue = xQueueCreate(8, sizeof(uint8_t));
  ESP_ERROR_CHECK(esp_now_register_recv_cb(espnow_recv_cb));
}

static void i2s_dac_init(void) {
  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 4;
  chan_cfg.dma_frame_num = AUDIO_FRAMES;
  ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx, NULL));

  i2s_std_config_t std_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = I2S_GPIO_UNUSED,
              .bclk = I2S_BCK_GPIO,
              .ws = I2S_WS_GPIO,
              .dout = I2S_DOUT_GPIO,
              .din = I2S_GPIO_UNUSED,
          },
  };
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &std_cfg));
  ESP_ERROR_CHECK(i2s_channel_enable(tx));
  ESP_LOGI(TAG, "I2S on: BCK=%d RCK=%d DIN=%d, 44100 Hz s16 stereo",
           I2S_BCK_GPIO, I2S_WS_GPIO, I2S_DOUT_GPIO);
}

typedef struct {
  const unsigned char *ptr;
  unsigned int len;
  bool active;
  unsigned int pos;
  uint32_t seq;
} sound_t;

static sound_t sounds[4] = {
    [0] = {hat, hat_len, false, 0, 0},
    [1] = {snare, snare_len, false, 0, 0},
    [2] = {kick, kick_len, false, 0, 0},
    [3] = {crash, crash_len, false, 0, 0},
};
static portMUX_TYPE sounds_mux = portMUX_INITIALIZER_UNLOCKED;

static void hit_task(void *arg) {
  (void)arg;

  while (1) {
    uint8_t id;
    if (xQueueReceive(hit_queue, &id, portMAX_DELAY) == pdTRUE) {
      portENTER_CRITICAL(&sounds_mux);
      sounds[id].pos = 0;
      sounds[id].active = true;
      sounds[id].seq++;
      portEXIT_CRITICAL(&sounds_mux);
    }
  }
}

void speaker_task(void *args) {
  while (1) {
    int16_t buf[AUDIO_FRAMES * 2];
    sound_t voices[4];
    portENTER_CRITICAL(&sounds_mux);
    memcpy(voices, sounds, sizeof(voices));
    portEXIT_CRITICAL(&sounds_mux);
    for (int f = 0; f < AUDIO_FRAMES; f++) {
      int32_t acc = 0;
      for (int i = 0; i < 4; i++) {
        if (!voices[i].active) {
          continue;
        }
        if (voices[i].pos + 1 >= voices[i].len) {
          voices[i].active = false;
          voices[i].pos = 0;
          continue;
        }

        unsigned int p = voices[i].pos;
        int16_t sample = (int16_t)(((uint16_t)voices[i].ptr[p + 1] << 8) |
                                   (uint16_t)voices[i].ptr[p]);
        acc += (sample * MIX_GAIN) / 256;
        voices[i].pos += 2;
      }
      if (acc > INT16_MAX)
        acc = INT16_MAX;
      if (acc < INT16_MIN)
        acc = INT16_MIN;

      buf[f * 2] = (int16_t)acc;
      buf[f * 2 + 1] = (int16_t)acc;
    }

    portENTER_CRITICAL(&sounds_mux);
    for (int i = 0; i < 4; i++) {
      if (sounds[i].seq == voices[i].seq) {
        sounds[i].pos = voices[i].pos;
        sounds[i].active = voices[i].active;
      }
    }
    portEXIT_CRITICAL(&sounds_mux);
    size_t written = 0;
    esp_err_t err =
        i2s_channel_write(tx, buf, sizeof(buf), &written, portMAX_DELAY);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "i2s write: %s", esp_err_to_name(err));
    }
  }
}

void app_main(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
      err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ESP_ERROR_CHECK(nvs_flash_init());
  }

  wifi_espnow_init();
  i2s_dac_init();
  if (xTaskCreatePinnedToCore(hit_task, "play", 4096, NULL, 10, NULL, 1) !=
      pdPASS)
    ESP_LOGE(TAG, "play task creation failed");
  if (xTaskCreatePinnedToCore(speaker_task, "speaker", 4096, NULL, 10, NULL,
                              1) != pdPASS)
    ESP_LOGE(TAG, "speaker task creation failed");
}
