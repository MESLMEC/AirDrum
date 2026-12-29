#include <driver/i2c_master.h>
#include <esp_log.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include <sdkconfig.h>

#if (CONFIG_I2C_SDA_GPIO < 0) || (CONFIG_I2C_SCL_GPIO < 0)
#error                                                                         \
    "Configuration error: the I2C pin assignment (CONFIG_I2C_SDA_GPIO and CONFIG_I2C_SCL_GPIO) has not been defined for the selected target. Please specify these values in sdkconfig.defaults.<target> to make the assignment permanent, or in menuconfig for a temporary configuration."
#endif

#ifdef CONFIG_IS_RIGHT_STICK
#define STICK_BASE 2
#else
#define STICK_BASE 0
#endif

#define I2C_FREQ_HZ 400'000

#define MPU6050_PWR_CFG_REG 0x6b
#define MPU6050_GYRO_CFG_REG 0x1b
// #define MPU6050_AXEL_CFG_REG 0x1c
#define MPU_DATA_START_ADDR 0x3b

#define ESPNOW_CHANNEL 1 // make kconfig accessible later

static uint8_t base_mac[ESP_NOW_ETH_ALEN] = {0x78, 0x1c, 0x3c,
                                             0xa4, 0xa3, 0xdc};

static void espnow_send_cb(const esp_now_send_info_t *info,
                           esp_now_send_status_t status);

static void send_beat(uint8_t hit_idx);

static uint8_t hit_idx = 0;

static void protocol_init(void) {
  ESP_ERROR_CHECK(esp_now_init());

  // register send cb
  ESP_ERROR_CHECK(esp_now_register_send_cb(espnow_send_cb));

  // peer info
  esp_now_peer_info_t peer = {0};
  peer.channel = ESPNOW_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;
  memcpy(peer.peer_addr, base_mac, 6);

  ESP_ERROR_CHECK(esp_now_add_peer(&peer));

  // set peer config rate , add peer
  esp_now_rate_config_t proto_rate;
  proto_rate.phymode = WIFI_PHY_MODE_11G;
  proto_rate.ersu = false;
  proto_rate.dcm = false;
  proto_rate.rate = WIFI_PHY_RATE_2M_L;

  ESP_ERROR_CHECK(esp_now_set_peer_rate_config(peer.peer_addr, &proto_rate));
}

/* initialize wifi, this comes before init esp_now*/
static void wifi_espnow_init(void) {
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_start());
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); /* must not doze */
  ESP_ERROR_CHECK(esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE));

  protocol_init();
}

static void send_beat(uint8_t hit_idx) {
  esp_err_t err = esp_now_send(base_mac, &hit_idx, sizeof(hit_idx));
  if (err != ESP_OK) {
    ESP_LOGW("P", "Failed to queue data transmission: %s",
             esp_err_to_name(err));
  }
}

static uint8_t s_send_retry = 0;
static void espnow_send_cb(const esp_now_send_info_t *info,
                           esp_now_send_status_t status) {
  if (status == ESP_NOW_SEND_SUCCESS) {
    s_send_retry = 0;
  } else if (s_send_retry == 0) {
    s_send_retry = 1;
    ESP_LOGW("Error", "delivery failed, retrying");
    send_beat(hit_idx);
  } else {
    s_send_retry = 0;
    ESP_LOGW("Error", "delivery failed x2 -> dropped");
  }
}

// Prepare ESP32-C3 to act as I2C master
i2c_master_dev_handle_t dev_handle;
void esp_i2c_master_init(void) {
  i2c_master_bus_config_t bus_config = {
      .i2c_port = I2C_NUM_0,
      .sda_io_num = CONFIG_I2C_SDA_GPIO,
      .scl_io_num = CONFIG_I2C_SCL_GPIO,
      .clk_source = I2C_CLK_SRC_DEFAULT,
      .glitch_ignore_cnt = 7,
      .flags.enable_internal_pullup = true,
  };
  i2c_master_bus_handle_t bus_handle;
  ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &bus_handle));

  i2c_device_config_t dev_cfg = {
      .dev_addr_length = I2C_ADDR_BIT_LEN_7,
      .device_address = CONFIG_MPU6050_ADDR,
      .scl_speed_hz = I2C_FREQ_HZ,
  };
  ESP_ERROR_CHECK(i2c_master_bus_add_device(bus_handle, &dev_cfg, &dev_handle));
}

// Configure the MPU6050 to act as needed
void mpu6050_init(void) {
  uint8_t pwr_data[2] = {MPU6050_PWR_CFG_REG, 0b00000000};
  uint8_t gyro_cfg[2] = {MPU6050_GYRO_CFG_REG, 0b00011000}; // Bits[4:3]
  // uint8_t axel_cfg[2] = { MPU6050_AXEL_CFG_REG, 0b00000000 }; // Bits[4:3]
  ESP_ERROR_CHECK(i2c_master_transmit(dev_handle, pwr_data, 2, -1));

  // i2c_master_write_to_device(I2C_MASTER_NUM, MPU6050_ADDR, gyro_cfg, 2,
  // pdMS_TO_TICKS(100));
  ESP_ERROR_CHECK(i2c_master_transmit(dev_handle, gyro_cfg, 2, -1));
  // i2c_master_write_to_device(I2C_MASTER_NUM, MPU6050_ADDR, axel_cfg, 2,
  // pdMS_TO_TICKS(100));
}

esp_err_t mpu6050_read_raw(int16_t *ax, int16_t *ay, int16_t *az, int16_t *gx,
                           int16_t *gy, int16_t *gz) {
  uint8_t start_addr = MPU_DATA_START_ADDR;
  uint8_t buffer[14];

  ESP_ERROR_CHECK(
      i2c_master_transmit_receive(dev_handle, &start_addr, 1, buffer, 14, -1));

  *ax = (int16_t)((buffer[0] << 8) | buffer[1]);
  *ay = (int16_t)((buffer[2] << 8) | buffer[3]);
  *az = (int16_t)((buffer[4] << 8) | buffer[5]);

  *gx = (int16_t)((buffer[8] << 8) | buffer[9]);
  *gy = (int16_t)((buffer[10] << 8) | buffer[11]);
  *gz = (int16_t)((buffer[12] << 8) | buffer[13]);

  return ESP_OK;
}

typedef enum {
  ROTATION_IDLE = 0,
  ROTATING,
} ROTATION_STATUS;

typedef enum { HIT_IDLE = 0, DOWN_SWING } HIT_STATUS;

void app_main() {
  // NVS init
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
      ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ESP_ERROR_CHECK(nvs_flash_init());
  }

  wifi_espnow_init();

  esp_i2c_master_init();
  mpu6050_init();

  HIT_STATUS hit_status = HIT_IDLE;
  ROTATION_STATUS rotation_status = ROTATION_IDLE;
  int64_t last_time = esp_timer_get_time();

  int16_t ax, ay, az, gx, gy, gz;
  float rotation_offset = 0.0f;
  int side = 0;

  // LOGIC:
  // the z angle offset value resets on each hit. so even if the drift will
  // result in rotation angle = 43, when it is actually 40,
  // it would be reset as soon as a hit is detected.
  // so, all you have to do to reposition, is, "Hit".

  // and also, we don't calculate the drum selection whenever
  // z angle changes sufficient amount. we calculate it on hit detection event.

  while (1) {
    int64_t now = esp_timer_get_time();
    float dt = (float)(now - last_time) / 1000000.0f;
    last_time = now;

    if (mpu6050_read_raw(&ax, &ay, &az, &gx, &gy, &gz) == ESP_OK) {

      switch (rotation_status) {
      case ROTATION_IDLE:
        if (abs(gz) > CONFIG_ROTATION_TRIGGER_GZ) {
          rotation_status = ROTATING;
        }
        break;

      case ROTATING:
        if (abs(gz) > CONFIG_GYRO_DEADBAND_GZ) {
          rotation_offset += ((float)gz / 16.4f * dt);
        }
        break;
      }

      switch (hit_status) {
      case HIT_IDLE:
        if (gx > CONFIG_HIT_START_GX) {
          hit_status = DOWN_SWING;
        }
        break;

      case DOWN_SWING:
        if (gx < CONFIG_HIT_END_GX) {
          if (rotation_offset > (float)CONFIG_SIDE_THRESHOLD_DEG)
            side = 1; // swung right
          else if (rotation_offset < -(float)CONFIG_SIDE_THRESHOLD_DEG)
            side = 0; // swung left
          hit_idx = STICK_BASE + side;
          ESP_LOGI("E", "%d", hit_idx);
          send_beat(hit_idx);
          rotation_status = ROTATION_IDLE;
          rotation_offset = 0.0f;
          hit_status = HIT_IDLE;
        }
        break;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(CONFIG_LOOP_PERIOD_MS));
  }
}
