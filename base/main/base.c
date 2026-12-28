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
} sound_t;

static const sound_t sounds[4] = {
    [0] = {hat, hat_len},
    [1] = {snare, snare_len},
    [2] = {kick, kick_len},
    [3] = {crash, crash_len},
};

static void play_task(void *arg) {
  (void)arg;

  for (;;) {
    uint8_t id;
    if (xQueueReceive(hit_queue, &id, portMAX_DELAY) != pdTRUE)
      continue;

    const sound_t *s = &sounds[id];
    int16_t buf[AUDIO_FRAMES * 2];

    unsigned int offset = 0;
    while ((offset + 1) < s->len) {
      unsigned int frames = (s->len - offset) / 2;
      if (frames > AUDIO_FRAMES)
        frames = AUDIO_FRAMES;
      for (unsigned int i = 0; i < frames; i++) {
        unsigned int pos = offset + (i * 2);
        int16_t sample = (int16_t)(((s->ptr[pos + 1]) << 8) | (s->ptr[pos]));
        buf[(i * 2)] = sample;
        buf[((i * 2) + 1)] = sample;
      }
      size_t written = 0;
      i2s_channel_write(tx, buf, (frames * 2 * sizeof(int16_t)), &written,
                        portMAX_DELAY);
      offset += (frames * 2);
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
  xTaskCreatePinnedToCore(play_task, "play", 4096, NULL, 10, NULL, 1);
}
