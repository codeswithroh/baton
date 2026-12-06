/*
 * IMU driver logic: reads a consistent sample with a sequence-lock protocol.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <string.h>
#include "baton/baton.h"
#include "imu.h"

typedef struct imu_state {
    uint32_t samples;
    uint32_t retries;
    uint32_t not_ready;
} imu_state_t;

typedef struct imu_ocb {
    uint32_t reads;
} imu_ocb_t;

enum { T_SAMPLES = 1, T_RETRIES, T_NOT_READY };

static int imu_open(void *vs, void *vo, baton_dev_t *dev)
{
    (void)vs; (void)dev;
    memset(vo, 0, sizeof(imu_ocb_t));
    return 0;
}

static ssize_t imu_read(void *vs, void *vo, baton_dev_t *dev, void *buf, size_t n)
{
    imu_state_t *s = vs;
    imu_ocb_t *o = vo;
    imu_sample_t smp;

    if (n < sizeof smp)
        return -EINVAL;
    if (!(baton_rd32(dev, IMU_REG_STATUS) & 1u)) {
        s->not_ready++;
        return -EAGAIN;
    }
    /* Take the slot the device presents. Its sequence lock only fails if
     * the device lapped us (published two samples while we read one); then
     * the next CUR names a complete slot. */
    for (int attempt = 0; attempt < 16; attempt++) {
        if (attempt > 1)
            baton_delay_us(dev, 5);
        uint32_t base = IMU_SLOT(baton_rd32(dev, IMU_REG_CUR));
        uint32_t s1 = baton_rd32(dev, base + IMU_S_SEQ);
        if (s1 & 1u) {
            s->retries++;
            continue;
        }
        smp.angle_urad    = (int32_t)baton_rd32(dev, base + IMU_S_ANGLE);
        smp.angvel_urad_s = (int32_t)baton_rd32(dev, base + IMU_S_ANGVEL);
        smp.pos_um        = (int32_t)baton_rd32(dev, base + IMU_S_POS);
        smp.vel_um_s      = (int32_t)baton_rd32(dev, base + IMU_S_VEL);
        uint32_t s2 = baton_rd32(dev, base + IMU_S_SEQ);
        if (s1 != s2) {
            s->retries++;
            continue;
        }
        smp.seq = s1 / 2;
        s->samples++;
        o->reads++;
        memcpy(buf, &smp, sizeof smp);
        return (ssize_t)sizeof smp;
    }
    return -EAGAIN;
}

static int imu_devctl(void *vs, void *vo, baton_dev_t *dev, unsigned dcmd,
                      const void *in, size_t in_len, void *out, size_t *out_len)
{
    imu_state_t *s = vs;
    (void)vo; (void)dev; (void)in; (void)in_len;
    size_t cap = *out_len;
    *out_len = 0;
    if (dcmd != DCMD_IMU_GET_INFO)
        return -ENOTTY;
    imu_info_t info = { s->samples, s->retries, s->not_ready };
    if (cap < sizeof info)
        return -EINVAL;
    memcpy(out, &info, sizeof info);
    *out_len = sizeof info;
    return 0;
}

static int imu_export(const void *vs, baton_tlv_w *w)
{
    const imu_state_t *s = vs;
    baton_tlv_put_u32(w, T_SAMPLES, s->samples);
    baton_tlv_put_u32(w, T_RETRIES, s->retries);
    baton_tlv_put_u32(w, T_NOT_READY, s->not_ready);
    return 0;
}

static int imu_import(void *vs, baton_tlv_r *r, uint32_t from_abi)
{
    imu_state_t *s = vs;
    uint16_t tag, len;
    const void *v;
    int rc;
    (void)from_abi;
    while ((rc = baton_tlv_next(r, &tag, &v, &len)) == 1) {
        if (tag == T_SAMPLES)   baton_tlv_u32(v, len, &s->samples);
        if (tag == T_RETRIES)   baton_tlv_u32(v, len, &s->retries);
        if (tag == T_NOT_READY) baton_tlv_u32(v, len, &s->not_ready);
    }
    return rc < 0 ? -EINVAL : 0;
}

/* for coverage and incident reports, in SI units */
#define IMU_SLOT_REGS(n, a, w, p, v) \
    { IMU_SLOT(n) + IMU_S_ANGLE,  a, "rad",   1000000, 1 }, \
    { IMU_SLOT(n) + IMU_S_ANGVEL, w, "rad/s", 1000000, 1 }, \
    { IMU_SLOT(n) + IMU_S_POS,    p, "m",     1000000, 1 }, \
    { IMU_SLOT(n) + IMU_S_VEL,    v, "m/s",   1000000, 1 }
static const baton_reg_desc_t imu_regs[] = {
    { IMU_REG_STATUS, "STATUS", "", 0, 0 },
    { IMU_REG_CUR,    "CUR",    "", 0, 0 },
    IMU_SLOT_REGS(0, "ANGLE0", "ANGVEL0", "POS0", "VEL0"),
    IMU_SLOT_REGS(1, "ANGLE1", "ANGVEL1", "POS1", "VEL1"),
    { 0, NULL, NULL, 0, 0 },
};

static const baton_cmd_desc_t imu_cmds[] = {
    { DCMD_IMU_GET_INFO, "GET_INFO" },
    { 0, NULL },
};

const baton_driver_t imu_driver = {
    .name = "imu",
    .version = "1.1.0",
    .abi = 1,
    .state_size = sizeof(imu_state_t),
    .ocb_size = sizeof(imu_ocb_t),
    .open = imu_open,
    .read = imu_read,
    .devctl = imu_devctl,
    .export_state = imu_export,
    .import_state = imu_import,
    .regs = imu_regs,
    .cmds = imu_cmds,
};
