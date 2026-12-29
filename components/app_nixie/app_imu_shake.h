// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize BMI270 IMU and start low-priority shake monitoring task.
 * Safe no-op on host simulator or if IMU hardware is absent. */
void app_imu_shake_init(void);

/** Consume and clear a pending shake gesture (thread-safe, non-blocking). */
bool app_imu_shake_consume(void);

/** Stop shake task and deinitialize IMU cleanly. */
void app_imu_shake_deinit(void);

#ifdef __cplusplus
}
#endif
