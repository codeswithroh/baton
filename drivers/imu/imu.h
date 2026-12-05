/* /dev/imu0: pendulum angle and cart position sensor. Shared by the driver
 * and its clients. SPDX-License-Identifier: Apache-2.0 */
#ifndef IMU_H
#define IMU_H

#include <stdint.h>
#include "baton/dcmd.h"

/* Register block (offsets from the IMU base). The device double-buffers its
 * samples, like the latched output registers of a real IMU: it writes each
 * new sample into the slot it is not presenting, then points CUR at it. A
 * reader takes the slot CUR names, so a writer stalled in the middle of an
 * update never blocks it. Each slot has its own sequence lock (odd while
 * that slot is written) to catch the rare case of a writer lapping a slow
 * reader. */
#define IMU_REG_STATUS  0x00   /* bit0: ready */
#define IMU_REG_CUR     0x04   /* samples published; newest is in slot CUR & 1 */
#define IMU_SLOT0       0x08
#define IMU_SLOT_SIZE   0x14
#define IMU_SLOT(n)     (IMU_SLOT0 + ((n) & 1u) * IMU_SLOT_SIZE)
/* within a slot */
#define IMU_S_SEQ       0x00   /* odd while written; 2 * sample number when done */
#define IMU_S_ANGLE     0x04   /* int32, micro-radians, 0 = upright */
#define IMU_S_ANGVEL    0x08   /* int32, micro-radians / s */
#define IMU_S_POS       0x0C   /* int32, micrometres */
#define IMU_S_VEL       0x10   /* int32, micrometres / s */
#define IMU_REG_SPAN    0x30

/* How a device publishes sample number n (n >= 1) into a register block. */
static inline void imu_publish(volatile uint32_t *r, uint32_t n, int32_t angle,
                               int32_t angvel, int32_t pos, int32_t vel)
{
    volatile uint32_t *s = r + IMU_SLOT(n) / 4;
    s[IMU_S_SEQ / 4] = 2 * n - 1;
    s[IMU_S_ANGLE / 4] = (uint32_t)angle;
    s[IMU_S_ANGVEL / 4] = (uint32_t)angvel;
    s[IMU_S_POS / 4] = (uint32_t)pos;
    s[IMU_S_VEL / 4] = (uint32_t)vel;
    s[IMU_S_SEQ / 4] = 2 * n;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r[IMU_REG_CUR / 4] = n;
    r[IMU_REG_STATUS / 4] = 1;
}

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
