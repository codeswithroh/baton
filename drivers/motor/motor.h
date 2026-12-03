/* /dev/motor0: force actuator for the cart. Shared by the driver and its
 * clients. SPDX-License-Identifier: Apache-2.0 */
#ifndef MOTOR_H
#define MOTOR_H

#include <stdint.h>
#include "baton/dcmd.h"

/* Register block (offsets from the motor base). */
#define MOTOR_REG_CTRL    0x00   /* bit0: enable */
#define MOTOR_REG_FORCE   0x04   /* int32, milli-newtons */
#define MOTOR_REG_STATUS  0x08   /* bit0: ready, bit1: fault */
#define MOTOR_REG_TEMP    0x0C   /* only some boards: winding temp, centi-degC */
#define MOTOR_REG_SPAN    0x10

#define MOTOR_LIMIT_DEFAULT_MN  20000
#define MOTOR_LIMIT_MAX_MN      50000

typedef struct motor_stats {
    uint32_t writes;        /* force commands accepted (driver lifetime) */
    uint32_t clamps;        /* commands clipped to the limit */
    int32_t  last_mN;       /* last force written to the register */
    int32_t  limit_mN;
    uint32_t enabled;
    uint32_t ocb_writes;    /* commands on this connection */
} motor_stats_t;

typedef struct motor_status {
    uint32_t enabled;
    int32_t  limit_mN;
    int32_t  last_mN;
    uint32_t hw_status;
} motor_status_t;

/* write(fd, &int32_mN, 4) commands a force. read() returns motor_status_t. */
#define DCMD_MOTOR_ENABLE    __DIOT(_DCMD_MISC, 0x40, int32_t)
#define DCMD_MOTOR_SET_LIMIT __DIOT(_DCMD_MISC, 0x41, int32_t)
#define DCMD_MOTOR_GET_STATS __DIOF(_DCMD_MISC, 0x42, motor_stats_t)
/* since 2.0.0: max change in mN between consecutive commands (0 = off) */
#define DCMD_MOTOR_SET_SLEW  __DIOT(_DCMD_MISC, 0x43, int32_t)

#endif
