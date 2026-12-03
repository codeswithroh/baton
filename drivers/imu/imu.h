/* /dev/imu0: pendulum angle and cart position sensor. Shared by the driver
 * and its clients. SPDX-License-Identifier: Apache-2.0 */
#ifndef IMU_H
#define IMU_H

#include <stdint.h>
#include "baton/dcmd.h"

/* Register block (offsets from the IMU base). The device bumps SEQ to an odd
 * value before it updates the sample and to the next even value after. */
#define IMU_REG_STATUS  0x00   /* bit0: ready */
#define IMU_REG_SEQ     0x04
#define IMU_REG_ANGLE   0x08   /* int32, micro-radians, 0 = upright */
#define IMU_REG_ANGVEL  0x0C   /* int32, micro-radians / s */
#define IMU_REG_POS     0x10   /* int32, micrometres */
#define IMU_REG_VEL     0x14   /* int32, micrometres / s */
#define IMU_REG_SPAN    0x18

typedef struct imu_sample {
    uint32_t seq;
    int32_t  angle_urad;
    int32_t  angvel_urad_s;
    int32_t  pos_um;
    int32_t  vel_um_s;
} imu_sample_t;

typedef struct imu_info {
    uint32_t samples;
    uint32_t retries;
    uint32_t not_ready;
} imu_info_t;

/* read(fd, &sample, sizeof sample) returns the latest consistent sample. */
#define DCMD_IMU_GET_INFO __DIOF(_DCMD_MISC, 0x50, imu_info_t)

#endif
