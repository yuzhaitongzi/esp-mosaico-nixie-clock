// SPDX-License-Identifier: Apache-2.0

#include "app_imu_shake.h"

#ifdef ESP_PLATFORM
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>

#include "bsp/imu.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "nixie_imu";

#define IMU_STARTUP_DELAY_MS 800U
#define IMU_POLL_MS          40U
#define IMU_TASK_STACK       6144U
#define IMU_SHAKE_DELTA_G    1.35f
#define IMU_SHAKE_PEAK_G     2.35f
#define IMU_COOLDOWN_US      1800000LL

static struct {
    bool running;
    bool hw_ready;
    TaskHandle_t task;
    atomic_bool shake_pending;
} s_imu;

static void imu_shake_task(void *arg)
{
    (void)arg;
    /* Defer BMI270 firmware upload until TinyUSB/Iris and GSP display are up. */
    vTaskDelay(pdMS_TO_TICKS(IMU_STARTUP_DELAY_MS));
    if (!s_imu.running) {
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = bsp_imu_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BMI270 init unavailable (%s)", esp_err_to_name(err));
        s_imu.running = false;
        vTaskDelete(NULL);
        return;
    }
    const bsp_imu_config_t cfg = BSP_IMU_CONFIG_DEFAULT();
    err = bsp_imu_start(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BMI270 start failed (%s)", esp_err_to_name(err));
        (void)bsp_imu_deinit();
        s_imu.running = false;
        vTaskDelete(NULL);
        return;
    }
    s_imu.hw_ready = true;
    ESP_LOGI(TAG, "BMI270 shake detector active");

    float prev_mag = 1.0f;
    bool seeded = false;
    int64_t last_trigger_us = 0;

    while (s_imu.running) {
        float ax = 0.0f, ay = 0.0f, az = 1.0f;
        if (bsp_imu_get_accel(&ax, &ay, &az) == ESP_OK) {
            const float mag = sqrtf(ax * ax + ay * ay + az * az);
            if (!seeded) {
                prev_mag = mag;
                seeded = true;
            } else {
                const float delta = fabsf(mag - prev_mag);
                prev_mag = mag;
                const int64_t now_us = esp_timer_get_time();
                if ((delta >= IMU_SHAKE_DELTA_G || mag >= IMU_SHAKE_PEAK_G) &&
                    (now_us - last_trigger_us) >= IMU_COOLDOWN_US) {
                    last_trigger_us = now_us;
                    atomic_store(&s_imu.shake_pending, true);
                    ESP_LOGI(TAG, "Shake detected (%d mg, delta %d mg)",
                             (int)(mag * 1000.0f), (int)(delta * 1000.0f));
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(IMU_POLL_MS));
    }

    if (s_imu.hw_ready) {
        (void)bsp_imu_stop();
        (void)bsp_imu_deinit();
        s_imu.hw_ready = false;
    }
    vTaskDelete(NULL);
}

void app_imu_shake_init(void)
{
    if (s_imu.running) return;
    atomic_init(&s_imu.shake_pending, false);
    s_imu.hw_ready = false;
    s_imu.running = true;
    if (xTaskCreate(imu_shake_task, "nixie_imu", IMU_TASK_STACK, NULL, 2, &s_imu.task) != pdPASS) {
        s_imu.running = false;
        ESP_LOGW(TAG, "failed to create IMU shake task");
    }
}

bool app_imu_shake_consume(void)
{
    return atomic_exchange(&s_imu.shake_pending, false);
}

void app_imu_shake_deinit(void)
{
    if (!s_imu.running) return;
    s_imu.running = false;
    vTaskDelay(pdMS_TO_TICKS(IMU_POLL_MS + 25U));
    s_imu.task = NULL;
}
#else
void app_imu_shake_init(void) {}
bool app_imu_shake_consume(void) { return false; }
void app_imu_shake_deinit(void) {}
#endif
