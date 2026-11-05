#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/i2c.h> // TODO: change to driver/i2c_master.h [priority = 0]
#include <esp_log.h>
#include <esp_timer.h>
#include <math.h>


#define I2C_MASTER_NUM I2C_NUM_0
#define I2C_SDA_GPIO 8
#define I2C_SCL_GPIO 9
#define I2C_FREQ_HZ 400000

#define MPU6050_ADDR 0x68
#define MPU6050_PWR_CFG_REG 0x6b
#define MPU6050_GYRO_CFG_REG 0x1b
// #define MPU6050_AXEL_CFG_REG 0x1c
#define MPU_DATA_START_ADDR 0x3b


// Prepare ESP32-C3 to act as I2C master
void esp_i2c_master_init(void)
{
  i2c_config_t config = {
    .mode = I2C_MODE_MASTER,
    .sda_io_num = I2C_SDA_GPIO,
    .scl_io_num = I2C_SCL_GPIO,
    .sda_pullup_en = GPIO_PULLUP_ENABLE,
    .scl_pullup_en = GPIO_PULLUP_ENABLE,
    .master.clk_speed = I2C_FREQ_HZ
  };

  i2c_param_config(I2C_MASTER_NUM, &config);
  i2c_driver_install(I2C_MASTER_NUM, config.mode, 0, 0, 0);
}


// Configure the MPU6050 to act as needed
void mpu6050_init(void)
{
  uint8_t pwr_data[2] = { MPU6050_PWR_CFG_REG, 0b00000000 };
  uint8_t gyro_cfg[2] = { MPU6050_GYRO_CFG_REG, 0b00011000 }; // Bits[4:3]
  // uint8_t axel_cfg[2] = { MPU6050_AXEL_CFG_REG, 0b00000000 }; // Bits[4:3]
  i2c_master_write_to_device(I2C_MASTER_NUM, MPU6050_ADDR, pwr_data, 2, pdMS_TO_TICKS(100));
  i2c_master_write_to_device(I2C_MASTER_NUM, MPU6050_ADDR, gyro_cfg, 2, pdMS_TO_TICKS(100));
  // i2c_master_write_to_device(I2C_MASTER_NUM, MPU6050_ADDR, axel_cfg, 2, pdMS_TO_TICKS(100));
}


esp_err_t mpu6050_read_raw(
  int16_t *ax, int16_t *ay, int16_t *az,
  int16_t *gx, int16_t *gy, int16_t *gz)
{
  uint8_t start_addr = MPU_DATA_START_ADDR;
  uint8_t buffer[14];

  esp_err_t err = i2c_master_write_read_device(
    I2C_MASTER_NUM, MPU6050_ADDR,
    &start_addr, 1, buffer, 14,
    pdMS_TO_TICKS(100)
  );

  if (err != ESP_OK) return err;

  *ax = (int16_t) ((buffer[0] << 8) | buffer[1]);
  *ay = (int16_t) ((buffer[2] << 8) | buffer[3]);
  *az = (int16_t) ((buffer[4] << 8) | buffer[5]);

  *gx = (int16_t) ((buffer[8] << 8) | buffer[9]);
  *gy = (int16_t) ((buffer[10] << 8) | buffer[11]);
  *gz = (int16_t) ((buffer[12] << 8) | buffer[13]);

  return ESP_OK;
}

typedef enum {
  ROTATION_IDLE = 0,
  ROTATING,
} ROTATION_STATUS;

typedef enum {
  HIT_IDLE = 0,
  DOWN_SWING
} HIT_STATUS;

typedef enum {
  LEFT_DRUM = 0,
  RIGHT_DRUM
} SELECTED_DRUM;


void app_main() {
  esp_i2c_master_init();
  mpu6050_init();

  HIT_STATUS hit_status = HIT_IDLE;
  ROTATION_STATUS rotation_status = ROTATION_IDLE;
  SELECTED_DRUM selected_dum = LEFT_DRUM;
  int64_t last_time = esp_timer_get_time();

  int16_t ax, ay, az, gx, gy, gz;
  float rotation_offset = 0.0f;

  char *drum_names[] = {
    "kick", "snare"
  };


  // LOGIC:
  // the z angle offset value resets on each hit. so even if the drift will 
  // result in rotation angle = 43, when it is actually 40,
  // it would be reset as soon as a hit is detected.
  // so, all you have to do to reposition, is, "Hit".

  // and also, we don't calculate the drum selection whenever 
  // z angle changes sufficient amount. we calculate it on hit detection event.
  
  while (1) {
    int64_t now = esp_timer_get_time();
    float dt = (float) (now - last_time) / 1000000.0f;
    last_time = now;

    if (mpu6050_read_raw(&ax, &ay, &az, &gx, &gy, &gz) == ESP_OK) {

      switch (rotation_status) {
        case ROTATION_IDLE:
          if (abs(gz) > 700) {
            rotation_status = ROTATING;
          }
        break;

        case ROTATING:
          if (abs(gz) > 20) {
            rotation_offset += ((float) gz / 16.4f * dt);
          }
        break;
      }

      switch (hit_status) {
        case HIT_IDLE:
          if (gx > 3600) {
            hit_status = DOWN_SWING;
          }
        break;

        case DOWN_SWING:
          if (gx < 200) {
            if (fabsf(rotation_offset) > 20.0f) {
              // change in drum selection.
              if (rotation_offset < 0) { selected_dum = LEFT_DRUM; }
              else { selected_dum = RIGHT_DRUM; }
            }
            rotation_status = ROTATION_IDLE;
            rotation_offset = 0.0f;

            ESP_LOGI("EVENT", "Hit on Drum: %s", drum_names[selected_dum]);
            hit_status = HIT_IDLE;
          }
        break;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
