/*
 * Motor driver logic. One source, six builds (MOTOR_VARIANT):
 *
 *   1  1.0.0        the build running in the field (state abi 1)
 *   2  2.0.0        good upgrade: adds a slew limiter (DCMD_MOTOR_SET_SLEW)
 *                   and a new state field (abi 2, reads abi-1 state)
 *   3  2.0.1-bad    regression: clamps with the limit in centinewtons instead
 *                   of millinewtons, so any command over 2 N is cut to 2 N.
 *                   Deployed, it drops the pendulum. Shadow mode refuses it.
 *   4  2.0.2-slow   regression: waits 2 ms for a "settle" bit after every
 *                   command. Behaviour is identical, so shadow passes; the
 *                   watch window sees the budget miss and rolls back.
 *   5  2.0.3-crash  regression: dereferences a stale pointer after 1500
 *                   commands. Push it with --no-shadow to see the crash
 *                   rollback.
 *   6  2.1.0        regression in a state migration: 2.1.0 keeps the force
 *                   limit under a new tag (T_LIMIT_V2) and its import forgot
 *                   the old one, so a device whose limit was changed from
 *                   the default comes back at 20 N after the handoff. On a
 *                   motor at the default limit it is identical to 2.0.0, so
 *                   a canary on such a motor passes; on /dev/motor1 (12 N)
 *                   shadow refuses it. The staged-rollout demo.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "baton/baton.h"
#include "motor.h"

#ifndef MOTOR_VARIANT
#define MOTOR_VARIANT 1
#endif

#if MOTOR_VARIANT == 1
#define MOTOR_VERSION "1.0.0"
#define MOTOR_ABI 1
#elif MOTOR_VARIANT == 2
#define MOTOR_VERSION "2.0.0"
#define MOTOR_ABI 2
#elif MOTOR_VARIANT == 3
#define MOTOR_VERSION "2.0.1-bad"
#define MOTOR_ABI 2
#elif MOTOR_VARIANT == 4
#define MOTOR_VERSION "2.0.2-slow"
#define MOTOR_ABI 2
#elif MOTOR_VARIANT == 5
#define MOTOR_VERSION "2.0.3-crash"
#define MOTOR_ABI 2
#elif MOTOR_VARIANT == 6
#define MOTOR_VERSION "2.1.0"
#define MOTOR_ABI 3
#else
#error "unknown MOTOR_VARIANT"
#endif

typedef struct motor_state {
    uint32_t enabled;
    int32_t  limit_mN;
    uint32_t writes;
    uint32_t clamps;
    int32_t  last_mN;
#if MOTOR_ABI >= 2
    int32_t  slew_mN;          /* 0 = off */
#endif
} motor_state_t;

typedef struct motor_ocb {
    uint32_t writes;
} motor_ocb_t;

enum { T_ENABLED = 1, T_LIMIT, T_WRITES, T_CLAMPS, T_LAST, T_SLEW, T_LIMIT_V2 };

static int motor_init(void *vs, baton_dev_t *dev)
{
    motor_state_t *s = vs;
    s->limit_mN = MOTOR_LIMIT_DEFAULT_MN;
    baton_wr32(dev, MOTOR_REG_FORCE, 0);
    baton_wr32(dev, MOTOR_REG_CTRL, 0);
    return 0;
}

static int motor_open(void *vs, void *vo, baton_dev_t *dev)
{
    (void)vs; (void)dev;
    memset(vo, 0, sizeof(motor_ocb_t));
    return 0;
}

static void motor_close(void *vs, void *vo, baton_dev_t *dev)
{
    (void)vs; (void)vo; (void)dev;
}

static int32_t clamp(motor_state_t *s, int32_t cmd)
{
#if MOTOR_VARIANT == 3
    int32_t lim = s->limit_mN / 10;     /* BUG: centinewtons */
#else
    int32_t lim = s->limit_mN;
#endif
    if (cmd > lim) {
        s->clamps++;
        return lim;
    }
    if (cmd < -lim) {
        s->clamps++;
        return -lim;
    }
    return cmd;
}

static ssize_t motor_write(void *vs, void *vo, baton_dev_t *dev, const void *buf, size_t n)
{
    motor_state_t *s = vs;
    motor_ocb_t *o = vo;
    int32_t cmd;

    if (n != sizeof cmd)
        return -EINVAL;
    if (!s->enabled)
        return -EIO;
    memcpy(&cmd, buf, sizeof cmd);

    cmd = clamp(s, cmd);
#if MOTOR_ABI >= 2
    if (s->slew_mN > 0) {
        int32_t d = cmd - s->last_mN;
        if (d > s->slew_mN)
            cmd = s->last_mN + s->slew_mN;
        else if (d < -s->slew_mN)
            cmd = s->last_mN - s->slew_mN;
    }
#endif
    baton_wr32(dev, MOTOR_REG_FORCE, (uint32_t)cmd);
#if MOTOR_VARIANT == 4
    baton_delay_us(dev, 2000);          /* BUG: settle time from the wrong table */
#endif
#if MOTOR_VARIANT == 5
    {
        static uint32_t live_writes;
        static motor_ocb_t *stale;
        if (++live_writes == 1500)
            stale = NULL;               /* BUG: freed by a refactor */
        else if (live_writes == 1)
            stale = o;
        if (live_writes >= 1500)
            stale->writes++;            /* crashes */
    }
#endif
    s->last_mN = cmd;
    s->writes++;
    o->writes++;
    return (ssize_t)sizeof cmd;
}

static ssize_t motor_read(void *vs, void *vo, baton_dev_t *dev, void *buf, size_t n)
{
    motor_state_t *s = vs;
    (void)vo;
    motor_status_t st;
    if (n < sizeof st)
        return -EINVAL;
    st.enabled = s->enabled;
    st.limit_mN = s->limit_mN;
    st.last_mN = s->last_mN;
    st.hw_status = baton_rd32(dev, MOTOR_REG_STATUS);
    memcpy(buf, &st, sizeof st);
    return (ssize_t)sizeof st;
}

static int in_i32(const void *in, size_t in_len, int32_t *v)
{
    if (in_len < sizeof *v)
        return -EINVAL;
    memcpy(v, in, sizeof *v);
    return 0;
}

static int motor_devctl(void *vs, void *vo, baton_dev_t *dev, unsigned dcmd,
                        const void *in, size_t in_len, void *out, size_t *out_len)
{
    motor_state_t *s = vs;
    motor_ocb_t *o = vo;
    int32_t v;
    size_t cap = *out_len;
    *out_len = 0;

    switch (dcmd) {
    case DCMD_MOTOR_ENABLE:
        if (in_i32(in, in_len, &v))
            return -EINVAL;
        s->enabled = v ? 1u : 0u;
        if (!s->enabled) {
            baton_wr32(dev, MOTOR_REG_FORCE, 0);
            s->last_mN = 0;
        }
        baton_wr32(dev, MOTOR_REG_CTRL, s->enabled);
        return 0;
    case DCMD_MOTOR_SET_LIMIT:
        if (in_i32(in, in_len, &v) || v < 0 || v > MOTOR_LIMIT_MAX_MN)
            return -EINVAL;
        s->limit_mN = v;
        return 0;
    case DCMD_MOTOR_GET_STATS: {
        motor_stats_t st = {
            .writes = s->writes, .clamps = s->clamps, .last_mN = s->last_mN,
            .limit_mN = s->limit_mN, .enabled = s->enabled, .ocb_writes = o->writes,
        };
        if (cap < sizeof st)
            return -EINVAL;
        memcpy(out, &st, sizeof st);
        *out_len = sizeof st;
        return 0;
    }
#if MOTOR_ABI >= 2
    case DCMD_MOTOR_SET_SLEW:
        if (in_i32(in, in_len, &v) || v < 0)
            return -EINVAL;
        s->slew_mN = v;
        return 0;
#endif
    default:
        return -ENOTTY;
    }
}

static int motor_export(const void *vs, baton_tlv_w *w)
{
    const motor_state_t *s = vs;
    baton_tlv_put_u32(w, T_ENABLED, s->enabled);
    baton_tlv_put_i32(w, T_LIMIT, s->limit_mN);
    baton_tlv_put_u32(w, T_WRITES, s->writes);
    baton_tlv_put_u32(w, T_CLAMPS, s->clamps);
    baton_tlv_put_i32(w, T_LAST, s->last_mN);
#if MOTOR_ABI >= 2
    baton_tlv_put_i32(w, T_SLEW, s->slew_mN);
#endif
#if MOTOR_ABI >= 3
    baton_tlv_put_i32(w, T_LIMIT_V2, s->limit_mN);
#endif
    return 0;
}

static int motor_import(void *vs, baton_tlv_r *r, uint32_t from_abi)
{
    motor_state_t *s = vs;
    uint16_t tag, len;
    const void *v;
    int rc;

    (void)from_abi;     /* abi-1 state simply has no T_SLEW: slew stays 0 */
    s->limit_mN = MOTOR_LIMIT_DEFAULT_MN;
    while ((rc = baton_tlv_next(r, &tag, &v, &len)) == 1) {
        switch (tag) {
        case T_ENABLED: baton_tlv_u32(v, len, &s->enabled); break;
#if MOTOR_ABI >= 3
        case T_LIMIT_V2: baton_tlv_i32(v, len, &s->limit_mN); break;
        case T_LIMIT:   break;          /* BUG: older state's limit is dropped */
#else
        case T_LIMIT:   baton_tlv_i32(v, len, &s->limit_mN); break;
#endif
        case T_WRITES:  baton_tlv_u32(v, len, &s->writes); break;
        case T_CLAMPS:  baton_tlv_u32(v, len, &s->clamps); break;
        case T_LAST:    baton_tlv_i32(v, len, &s->last_mN); break;
#if MOTOR_ABI >= 2
        case T_SLEW:    baton_tlv_i32(v, len, &s->slew_mN); break;
#endif
        default: break;                 /* written by a newer build */
        }
    }
    return rc < 0 ? -EINVAL : 0;
}

/* for coverage and incident reports: FORCE in newtons, not raw mN */
static const baton_reg_desc_t motor_regs[] = {
    { MOTOR_REG_CTRL,   "CTRL",   "",  0,    0 },
    { MOTOR_REG_FORCE,  "FORCE",  "N", 1000, 1 },
    { MOTOR_REG_STATUS, "STATUS", "",  0,    0 },
    { MOTOR_REG_TEMP,   "TEMP",   "C", 100,  1 },
    { 0, NULL, NULL, 0, 0 },
};

static const baton_cmd_desc_t motor_cmds[] = {
    { DCMD_MOTOR_ENABLE,    "ENABLE" },
    { DCMD_MOTOR_SET_LIMIT, "SET_LIMIT" },
    { DCMD_MOTOR_GET_STATS, "GET_STATS" },
#if MOTOR_ABI >= 2
    { DCMD_MOTOR_SET_SLEW,  "SET_SLEW" },
#endif
    { 0, NULL },
};

const baton_driver_t motor_driver = {
    .name = "motor",
    .version = MOTOR_VERSION,
    .abi = MOTOR_ABI,
    .state_size = sizeof(motor_state_t),
    .ocb_size = sizeof(motor_ocb_t),
    .init = motor_init,
    .open = motor_open,
    .close = motor_close,
    .read = motor_read,
    .write = motor_write,
    .devctl = motor_devctl,
    .export_state = motor_export,
    .import_state = motor_import,
    .regs = motor_regs,
    .cmds = motor_cmds,
    .write_as = "FORCE",        /* write() carries a force command in mN */
};
