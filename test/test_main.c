/*
 * Host tests for the portable half of Baton: state encoding, the shadow ring,
 * record/replay divergence detection and the balance loop itself. Builds and
 * runs on Linux or macOS with no QNX SDP: `make test`.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../lib/core.h"
#include "../lib/cover.h"
#include "../lib/flight.h"
#include "../drivers/imu/imu.h"
#include "../drivers/motor/motor.h"
#include "../sim/model.h"

extern const baton_driver_t imu_driver;
extern const baton_driver_t motor_driver_v1, motor_driver_v2, motor_driver_v3,
                            motor_driver_v4, motor_driver_v6;

int test_failures, test_checks;
void test_trust(void);
void test_rollout(void);

#define CHECK(cond, ...) do {                                         \
    test_checks++;                                                         \
    if (!(cond)) {                                                    \
        test_failures++;                                                   \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                 \
        printf(__VA_ARGS__);                                          \
        printf("\n");                                                 \
    }                                                                 \
} while (0)

/* ------------------------------------------------------ simulated rig */

/* One register file holds both devices, like a board's MMIO window. */
#define IMU_BASE   0x00
#define MOTOR_BASE 0x40
static uint32_t regfile[0x80 / 4];

typedef struct rig {
    cartpole_t pole;
    baton_dev_t imu_dev, motor_dev;
    const baton_driver_t *motor;
    void *imu_state, *motor_state;
    void *imu_ocb, *motor_ocb;
    baton_ring_t *ring;          /* motor records, when shadowing */
    uint64_t seq;
    uint32_t imu_seq;
} rig_t;

static void plant_publish(rig_t *r)
{
    uint32_t *imu = &regfile[IMU_BASE / 4];
    imu_publish(imu, ++r->imu_seq, (int32_t)lrint(r->pole.th * 1e6),
                (int32_t)lrint(r->pole.thd * 1e6), (int32_t)lrint(r->pole.x * 1e6),
                (int32_t)lrint(r->pole.xd * 1e6));
}

static double plant_force(void)
{
    uint32_t *mot = &regfile[MOTOR_BASE / 4];
    if (!(mot[MOTOR_REG_CTRL / 4] & 1))
        return 0;
    return (int32_t)mot[MOTOR_REG_FORCE / 4] / 1000.0;
}

static void motor_record(rig_t *r, baton_rec_t *rec)
{
    rec->seq = r->seq++;
    if (r->ring)
        baton_ring_push(r->ring, rec);
}

static void rig_init(rig_t *r, const baton_driver_t *motor, double th0, baton_ring_t *ring)
{
    memset(r, 0, sizeof *r);
    memset(regfile, 0, sizeof regfile);
    r->pole.th = th0;
    r->motor = motor;
    r->ring = ring;
    baton_dev_init_live(&r->imu_dev, &regfile[IMU_BASE / 4], IMU_REG_SPAN);
    baton_dev_init_live(&r->motor_dev, &regfile[MOTOR_BASE / 4], MOTOR_REG_SPAN);
    r->imu_state = calloc(1, imu_driver.state_size);
    r->imu_ocb = calloc(1, imu_driver.ocb_size);
    r->motor_state = calloc(1, motor->state_size);
    r->motor_ocb = calloc(1, motor->ocb_size);
    motor->init(r->motor_state, &r->motor_dev);
    imu_driver.open(r->imu_state, r->imu_ocb, &r->imu_dev);
    plant_publish(r);

    baton_rec_t rec;
    baton_run_open(motor, r->motor_state, r->motor_ocb, &r->motor_dev, 7, &rec);
    motor_record(r, &rec);
    int32_t one = 1;
    size_t out = 0;
    baton_run_devctl(motor, r->motor_state, r->motor_ocb, &r->motor_dev, 7,
                     DCMD_MOTOR_ENABLE, &one, sizeof one, NULL, &out, &rec);
    motor_record(r, &rec);
}

static void rig_free(rig_t *r)
{
    free(r->imu_state); free(r->imu_ocb);
    free(r->motor_state); free(r->motor_ocb);
}

/* One 1 kHz control cycle: read the IMU, run the law, command the motor. */
static void rig_cycle(rig_t *r)
{
    imu_sample_t s;
    ssize_t n = baton_run_read(&imu_driver, r->imu_state, r->imu_ocb, &r->imu_dev,
                               1, &s, sizeof s, NULL);
    if (n == (ssize_t)sizeof s) {
        int32_t f = balance_law(s.pos_um, s.vel_um_s, s.angle_urad, s.angvel_urad_s);
        baton_rec_t rec;
        baton_run_write(r->motor, r->motor_state, r->motor_ocb, &r->motor_dev, 7,
                        &f, sizeof f, &rec);
        motor_record(r, &rec);
    }
    for (int i = 0; i < 4; i++)
        cartpole_step(&r->pole, plant_force(), 0.00025);
    plant_publish(r);
}

/* ---------------------------------------------------------------- tests */

static void test_tlv(void)
{
    printf("tlv round trip\n");
    uint8_t buf[64];
    baton_tlv_w w = { buf, sizeof buf, 0, 0 };
    baton_tlv_put_u32(&w, 1, 0xdeadbeef);
    baton_tlv_put_i32(&w, 2, -42);
    baton_tlv_put_u64(&w, 3, 0x0102030405060708ull);
    CHECK(!w.overflow, "unexpected overflow");

    baton_tlv_r r = { buf, w.len, 0 };
    uint16_t tag, len;
    const void *v;
    uint32_t u; int32_t i; uint64_t q;
    CHECK(baton_tlv_next(&r, &tag, &v, &len) == 1 && tag == 1 && !baton_tlv_u32(v, len, &u) && u == 0xdeadbeef, "u32");
    CHECK(baton_tlv_next(&r, &tag, &v, &len) == 1 && tag == 2 && !baton_tlv_i32(v, len, &i) && i == -42, "i32");
    CHECK(baton_tlv_next(&r, &tag, &v, &len) == 1 && tag == 3 && !baton_tlv_u64(v, len, &q) && q == 0x0102030405060708ull, "u64");
    CHECK(baton_tlv_next(&r, &tag, &v, &len) == 0, "end");

    baton_tlv_w small = { buf, 6, 0, 0 };
    baton_tlv_put_u32(&small, 1, 1);
    CHECK(small.overflow, "overflow not detected");

    baton_tlv_r bad = { (const uint8_t *)"\x01\x00\x09\x00\x00", 5, 0 };
    CHECK(baton_tlv_next(&bad, &tag, &v, &len) == -1, "truncated record accepted");
}

static void test_ring(void)
{
    printf("shadow ring\n");
    uint32_t cap = 4;
    baton_ring_t *r = malloc(baton_ring_bytes(cap));
    baton_ring_init(r, cap);
    baton_rec_t rec = { 0 }, out;
    for (uint64_t i = 0; i < 4; i++) {
        rec.seq = i;
        CHECK(baton_ring_push(r, &rec) == 0, "push %llu", (unsigned long long)i);
    }
    CHECK(baton_ring_push(r, &rec) == -1 && atomic_load(&r->overflow), "overflow");
    for (uint64_t i = 0; i < 4; i++)
        CHECK(baton_ring_pop(r, &out) == 1 && out.seq == i, "pop order %llu", (unsigned long long)i);
    CHECK(baton_ring_pop(r, &out) == 0, "empty");
    free(r);
}

static void test_balance(void)
{
    printf("closed loop balances (motor 1.0.0)\n");
    rig_t r;
    rig_init(&r, &motor_driver_v1, 0.10, NULL);
    double worst = 0;
    for (int t = 0; t < 10000; t++) {
        rig_cycle(&r);
        if (t > 3000)
            worst = fmax(worst, fabs(r.pole.th));
    }
    CHECK(!cartpole_fallen(&r.pole), "pole fell");
    CHECK(worst < 0.01, "not settled: |th| up to %.4f rad after 3 s", worst);
    CHECK(fabs(r.pole.x) < 0.05, "cart drifted to %.3f m", r.pole.x);
    rig_free(&r);
}

static void test_bad_build_drops_pendulum(void)
{
    printf("motor 2.0.1-bad, if deployed, drops the pendulum\n");
    rig_t r;
    rig_init(&r, &motor_driver_v3, 0.15, NULL);
    for (int t = 0; t < 5000; t++)
        rig_cycle(&r);
    CHECK(cartpole_fallen(&r.pole), "expected the pole to fall, th = %.3f", r.pole.th);
    rig_free(&r);
}

typedef struct shadow_result {
    uint64_t replayed, diverged, skipped, gaps;
    char first[160];
    int promote_ok;     /* the shadow's export equals the live state */
} shadow_result_t;

/* A limit set before the snapshot (0: leave the default and change it to
 * 18 N mid-shadow instead), for state-migration bugs that need a device
 * whose state is not the default. */
static int32_t shadow_pre_limit_mN;

/* Run the live build for `cycles` with the pendulum disturbed, snapshot it
 * after `snap_at` cycles, and replay everything after the snapshot through
 * `candidate`. */
static shadow_result_t run_shadow(const baton_driver_t *live, const baton_driver_t *candidate,
                                  int cycles, int snap_at, double th0)
{
    shadow_result_t res = { 0 };
    uint32_t cap = 8192;
    baton_ring_t *ring = malloc(baton_ring_bytes(cap));
    baton_ring_init(ring, cap);

    rig_t r;
    rig_init(&r, live, th0, NULL);
    uint8_t snap[BATON_STATE_MAX];
    size_t snap_len = 0;
    if (shadow_pre_limit_mN) {
        size_t out = 0;
        baton_rec_t rec;
        baton_run_devctl(live, r.motor_state, r.motor_ocb, &r.motor_dev, 7, DCMD_MOTOR_SET_LIMIT,
                         &shadow_pre_limit_mN, sizeof shadow_pre_limit_mN, NULL, &out, &rec);
    }

    for (int t = 0; t < cycles; t++) {
        if (t == snap_at) {
            baton_tlv_w w = { snap, sizeof snap, 0, 0 };
            baton_snapshot_begin(&w, live, r.motor_state);
            baton_snapshot_add_ocb(&w, 7, 1234, r.motor_ocb, live->ocb_size);
            snap_len = w.len;
            r.ring = ring;
            r.seq = 0;
        }
        rig_cycle(&r);
        if (t == snap_at + 300)
            r.pole.thd += 0.8;          /* someone taps the pendulum */
        if (t == snap_at + 100 && !shadow_pre_limit_mN) {
            /* a client changes the limit mid-shadow */
            int32_t lim = 18000;
            size_t out = 0;
            baton_rec_t rec;
            baton_run_devctl(live, r.motor_state, r.motor_ocb, &r.motor_dev, 7,
                             DCMD_MOTOR_SET_LIMIT, &lim, sizeof lim, NULL, &out, &rec);
            motor_record(&r, &rec);
            motor_stats_t st;
            out = sizeof st;
            baton_run_devctl(live, r.motor_state, r.motor_ocb, &r.motor_dev, 7,
                             DCMD_MOTOR_GET_STATS, NULL, 0, &st, &out, &rec);
            motor_record(&r, &rec);
        }
    }

    baton_shadow_t sh;
    baton_shadow_init(&sh, candidate);
    int rc = baton_shadow_load(&sh, snap, snap_len);
    CHECK(rc == 0, "shadow load failed: %d", rc);
    baton_rec_t rec;
    while (baton_ring_pop(ring, &rec))
        baton_shadow_step(&sh, &rec);
    /* hot-standby promotion: what the shadow rebuilt must be exactly what
     * the live build would have handed over at this moment */
    {
        static uint8_t a[BATON_STATE_MAX], b[BATON_STATE_MAX];
        size_t alen = 0, blen = 0;
        baton_tlv_w w = { a, sizeof a, 0, 0 };
        baton_snapshot_begin(&w, live, r.motor_state);
        baton_snapshot_add_ocb(&w, 7, 0, r.motor_ocb, live->ocb_size);
        alen = w.len;
        int erc = baton_shadow_export(&sh, b, sizeof b, &blen);
        void *sa = calloc(1, candidate->state_size), *sb = calloc(1, candidate->state_size);
        int ia = baton_snapshot_import(a, alen, candidate, sa, NULL, NULL, NULL);
        int ib = baton_snapshot_import(b, blen, candidate, sb, NULL, NULL, NULL);
        res.promote_ok = erc == 0 && ia == 0 && ib == 0 && sh.nocbs == 1 && sh.ocbs[0].id == 7 &&
                         memcmp(sa, sb, candidate->state_size) == 0;
        free(sa);
        free(sb);
    }
    res.replayed = sh.replayed;
    res.diverged = sh.diverged;
    res.skipped = sh.skipped;
    res.gaps = sh.gaps;
    memcpy(res.first, sh.first_div, sizeof res.first);
    baton_shadow_free(&sh);
    rig_free(&r);
    free(ring);
    return res;
}

static void test_shadow(void)
{
    printf("shadow 1.0.0 -> 1.0.0 (identity)\n");
    shadow_result_t s = run_shadow(&motor_driver_v1, &motor_driver_v1, 3000, 500, 0.12);
    CHECK(s.replayed > 2000 && s.diverged == 0 && s.gaps == 0 && s.skipped == 0,
          "replayed %llu diverged %llu gaps %llu skipped %llu: %s",
          (unsigned long long)s.replayed, (unsigned long long)s.diverged,
          (unsigned long long)s.gaps, (unsigned long long)s.skipped, s.first);

    printf("shadow 1.0.0 -> 2.0.0 (new feature, abi 1 -> 2): accept\n");
    s = run_shadow(&motor_driver_v1, &motor_driver_v2, 3000, 500, 0.12);
    CHECK(s.replayed > 2000 && s.diverged == 0, "diverged %llu: %s",
          (unsigned long long)s.diverged, s.first);
    CHECK(s.promote_ok, "shadow export differs from the live state (promotion would lose state)");

    printf("shadow 1.0.0 -> 2.0.1-bad (units bug): refuse\n");
    s = run_shadow(&motor_driver_v1, &motor_driver_v3, 3000, 500, 0.12);
    CHECK(s.diverged > 0, "bad build was not caught");
    CHECK(strstr(s.first, "register write differs") != NULL, "unexpected first divergence: %s", s.first);
    printf("    first divergence: %s\n", s.first);

    printf("shadow 1.0.0 -> 2.0.2-slow (timing bug): shadow cannot see it\n");
    s = run_shadow(&motor_driver_v1, &motor_driver_v4, 3000, 500, 0.12);
    CHECK(s.diverged == 0, "slow build diverged: %s", s.first);
}

/* 2.1.0's import drops the limit of older state: invisible on a motor at
 * the default limit (the canary), refused on one set to 12 N. */
static void test_migration_bug(void)
{
    printf("shadow 1.0.0 -> 2.1.0, motor at the default limit: accept (the canary passes)\n");
    shadow_result_t s = run_shadow(&motor_driver_v1, &motor_driver_v6, 3000, 500, 0.12);
    CHECK(s.replayed > 2000 && s.diverged == 0, "diverged %llu: %s",
          (unsigned long long)s.diverged, s.first);
    /* the limit changed to 18 N mid-shadow: 2.1.0 tracks it while replaying,
     * but importing the live state would drop it again */
    CHECK(!s.promote_ok, "promotion check missed the dropped limit");

    printf("shadow 1.0.0 -> 2.1.0, motor limited to 12 N: refuse\n");
    shadow_pre_limit_mN = 12000;
    s = run_shadow(&motor_driver_v1, &motor_driver_v6, 3000, 500, 0.12);
    CHECK(s.diverged > 0 && strstr(s.first, "register write differs"), "not caught: %s", s.first);
    printf("    first divergence: %s\n", s.first);

    printf("shadow 1.0.0 -> 2.0.0, motor limited to 12 N: accept (the limit migrates)\n");
    s = run_shadow(&motor_driver_v1, &motor_driver_v2, 3000, 500, 0.12);
    CHECK(s.diverged == 0 && s.promote_ok, "2.0.0 diverged: %s", s.first);

    printf("shadow 2.1.0 -> 1.0.0 (the rollout's revert), 12 N: accept\n");
    s = run_shadow(&motor_driver_v6, &motor_driver_v1, 3000, 500, 0.12);
    CHECK(s.diverged == 0 && s.promote_ok, "revert diverged: %s", s.first);
    shadow_pre_limit_mN = 0;
}

static void test_imu_shadow(void)
{
    printf("shadow imu 1.0.0 -> 1.0.0 with torn reads\n");
    uint32_t *imu = &regfile[IMU_BASE / 4];
    memset(regfile, 0, sizeof regfile);
    baton_dev_t dev;
    baton_dev_init_live(&dev, imu, IMU_REG_SPAN);
    void *st = calloc(1, imu_driver.state_size), *oc = calloc(1, imu_driver.ocb_size);
    imu_driver.open(st, oc, &dev);

    uint8_t snap[BATON_STATE_MAX];
    baton_tlv_w w = { snap, sizeof snap, 0, 0 };
    baton_snapshot_begin(&w, &imu_driver, st);
    baton_snapshot_add_ocb(&w, 3, 99, oc, imu_driver.ocb_size);

    baton_shadow_t sh;
    baton_shadow_init(&sh, &imu_driver);
    CHECK(baton_shadow_load(&sh, snap, w.len) == 0, "load");

    for (uint32_t i = 0; i < 200; i++) {
        imu_publish(imu, i + 1, (int32_t)(i * 10), 0, 0, 0);
        if (i % 7 == 3)     /* the device is in the middle of the next sample */
            imu[(IMU_SLOT(i + 2) + IMU_S_SEQ) / 4] = 2 * (i + 2) - 1;
        imu_sample_t smp;
        baton_rec_t rec;
        baton_run_read(&imu_driver, st, oc, &dev, 3, &smp, sizeof smp, &rec);
        rec.seq = i;
        baton_shadow_step(&sh, &rec);
    }
    CHECK(sh.replayed == 200 && sh.diverged == 0, "replayed %llu diverged %llu: %s",
          (unsigned long long)sh.replayed, (unsigned long long)sh.diverged, sh.first_div);
    baton_shadow_free(&sh);
    free(st); free(oc);
}

/* Day 2 regression: a device stalled in the middle of an update (on the
 * emulated VM the writer's vCPU can stop for milliseconds) must not make a
 * read fail; the reader takes the last complete sample. */
static void test_imu_stalled_writer(void)
{
    printf("imu read while the device is stalled mid-update\n");
    uint32_t *imu = &regfile[IMU_BASE / 4];
    memset(regfile, 0, sizeof regfile);
    baton_dev_t dev;
    baton_dev_init_live(&dev, imu, IMU_REG_SPAN);
    void *st = calloc(1, imu_driver.state_size), *oc = calloc(1, imu_driver.ocb_size);
    imu_driver.open(st, oc, &dev);

    imu_publish(imu, 41, 1234, 5, -6, 7);
    /* sample 42 half written into the other slot, then the writer stops */
    volatile uint32_t *next = imu + IMU_SLOT(42) / 4;
    next[IMU_S_SEQ / 4] = 2 * 42 - 1;
    next[IMU_S_ANGLE / 4] = 999999;
    imu_sample_t smp;
    memset(&smp, 0, sizeof smp);
    ssize_t n = imu_driver.read(st, oc, &dev, &smp, sizeof smp);
    CHECK(n == (ssize_t)sizeof smp, "read failed while the writer was stalled: %zd", n);
    CHECK(smp.seq == 41 && smp.angle_urad == 1234 && smp.vel_um_s == 7,
          "got sample %u angle %d", smp.seq, smp.angle_urad);
    CHECK(IMU_REG_SPAN <= 0x40, "imu registers overlap the motor block");

    /* the writer finishes: the next read sees the new sample */
    imu_publish(imu, 42, 4321, 0, 0, 0);
    n = imu_driver.read(st, oc, &dev, &smp, sizeof smp);
    CHECK(n == (ssize_t)sizeof smp && smp.seq == 42 && smp.angle_urad == 4321,
          "after the update: n %zd seq %u angle %d", n, smp.seq, smp.angle_urad);
    free(st); free(oc);
}

static void test_snapshot_abi(void)
{
    printf("snapshot: abi 1 state imports into abi 2, foreign driver refused\n");
    rig_t r;
    rig_init(&r, &motor_driver_v1, 0.0, NULL);
    int32_t lim = 12345;
    size_t out = 0;
    baton_run_devctl(&motor_driver_v1, r.motor_state, r.motor_ocb, &r.motor_dev, 7,
                     DCMD_MOTOR_SET_LIMIT, &lim, sizeof lim, NULL, &out, NULL);

    uint8_t snap[BATON_STATE_MAX];
    baton_tlv_w w = { snap, sizeof snap, 0, 0 };
    CHECK(baton_snapshot_begin(&w, &motor_driver_v1, r.motor_state) == 0, "export");

    void *s2 = calloc(1, motor_driver_v2.state_size);
    uint32_t abi = 0;
    CHECK(baton_snapshot_import(snap, w.len, &motor_driver_v2, s2, &abi, NULL, NULL) == 0, "import");
    CHECK(abi == 1, "abi %u", abi);

    /* the limit survived the move: read it back through the new build */
    void *o2 = calloc(1, motor_driver_v2.ocb_size);
    motor_stats_t st;
    out = sizeof st;
    motor_driver_v2.devctl(s2, o2, &r.motor_dev, DCMD_MOTOR_GET_STATS, NULL, 0, &st, &out);
    CHECK(st.limit_mN == 12345 && st.enabled == 1, "limit %d enabled %u", st.limit_mN, st.enabled);

    void *si = calloc(1, imu_driver.state_size);
    CHECK(baton_snapshot_import(snap, w.len, &imu_driver, si, NULL, NULL, NULL) != 0,
          "imu accepted a motor snapshot");
    free(s2); free(o2); free(si);
    rig_free(&r);
}

static void test_fault_spec(void)
{
    printf("fault specs\n");
    baton_fault_t f;
    CHECK(baton_fault_parse("in.shadow:kill", &f) == 0 && f.action == BFAULT_KILL &&
          !strcmp(f.phase, "in.shadow"), "in.shadow:kill");
    CHECK(baton_fault_parse("out.quiesce:stall=600", &f) == 0 && f.action == BFAULT_STALL &&
          f.ms == 600 && !strcmp(f.phase, "out.quiesce"), "out.quiesce:stall=600");
    CHECK(baton_fault_parse("", &f) == 0 && f.action == BFAULT_NONE, "empty disarms");
    CHECK(baton_fault_parse("shadow:kill", &f) == -EINVAL, "side is required");
    CHECK(baton_fault_parse("in.shadow:stall=", &f) == -EINVAL, "stall needs ms");
    CHECK(baton_fault_parse("in.shadow:explode", &f) == -EINVAL && f.action == BFAULT_NONE, "unknown action");
    CHECK(baton_fault_parse("in.a-very-long-phase-name-here:kill", &f) == -EINVAL, "long phase");
}


/* ------------------------------------------- flight recorder and replay */

/* Live traffic of `live` after a snapshot, as the ring would carry it. */
static baton_ring_t *record_traffic(const baton_driver_t *live, int cycles, double th0,
                                    uint8_t *snap, size_t *snap_len)
{
    uint32_t cap = 8192;
    baton_ring_t *ring = malloc(baton_ring_bytes(cap));
    baton_ring_init(ring, cap);
    rig_t r;
    rig_init(&r, live, th0, NULL);
    for (int t = 0; t < cycles; t++) {
        if (t == 200) {
            baton_tlv_w w = { snap, BATON_STATE_MAX, 0, 0 };
            baton_snapshot_begin(&w, live, r.motor_state);
            baton_snapshot_add_ocb(&w, 7, 1234, r.motor_ocb, live->ocb_size);
            *snap_len = w.len;
            r.ring = ring;
            r.seq = 0;
        }
        rig_cycle(&r);
        if (t == 700)
            r.pole.thd += 0.8;          /* a tap: forces well over 2 N */
        if (t == 300) {
            motor_stats_t st;
            size_t out = sizeof st;
            baton_rec_t rec;
            baton_run_devctl(live, r.motor_state, r.motor_ocb, &r.motor_dev, 7,
                             DCMD_MOTOR_GET_STATS, NULL, 0, &st, &out, &rec);
            motor_record(&r, &rec);
        }
    }
    rig_free(&r);
    return ring;
}

/* What the incoming build does: shadow the ring, recording as it goes. */
static void shadow_recorded(const baton_driver_t *cand, baton_ring_t *ring, const uint8_t *snap,
                            size_t snap_len, size_t flight_cap, baton_flight_t *f,
                            baton_shadow_t *sh, baton_cover_t *cov)
{
    baton_flight_init(f, flight_cap);
    baton_flight_start(f, snap, snap_len);
    baton_shadow_init(sh, cand);
    baton_shadow_load(sh, snap, snap_len);
    baton_cover_init(cov, cand);
    baton_rec_t rec;
    while (baton_ring_pop(ring, &rec)) {
        baton_flight_add(f, sh, &rec);
        baton_cover_add(cov, &rec);
        if (baton_shadow_step(sh, &rec) != BDIV_NONE)
            break;                      /* the incoming build stops at the first */
    }
}

static void test_flight(void)
{
    static uint8_t snap[BATON_STATE_MAX];
    size_t snap_len = 0;

    printf("flight recorder: 2.0.1-bad refused, recording replays to the same divergence\n");
    /* a small start: commands stay under 2 N until the tap at cycle 700 */
    baton_ring_t *ring = record_traffic(&motor_driver_v1, 3000, 0.02, snap, &snap_len);
    baton_flight_t f;
    baton_shadow_t sh;
    baton_cover_t cov;
    /* a small recorder, so the divergence lands after a few checkpoints */
    shadow_recorded(&motor_driver_v3, ring, snap, snap_len, 128, &f, &sh, &cov);
    CHECK(sh.diverged == 1 && sh.have_div, "bad build not caught (%llu)", (unsigned long long)sh.diverged);
    CHECK(f.checkpoint && f.folded > 0, "expected checkpoints (folded %llu)", (unsigned long long)f.folded);
    baton_explain_t x;
    baton_explain(&sh, "2.0.1-bad", &x);
    CHECK(x.have && !strcmp(x.op, "write") && !strcmp(x.reg, "FORCE") && !strcmp(x.unit, "N"),
          "explain: op %s reg %s unit %s", x.op, x.reg, x.unit);
    CHECK(x.has_values && fabs(x.live) > 2.0 && fabs(fabs(x.nev) - 2.0) < 1e-9 && x.has_input &&
          fabs(x.input) >= fabs(x.live) - 1e-9, "values live %.3f new %.3f input %.3f", x.live, x.nev, x.input);
    CHECK(strstr(x.text, "FORCE: live wrote ") && strstr(x.text, "2.0.1-bad wrote ") &&
          strstr(x.text, "2 N"), "text: %s", x.text);
    printf("    %s #%llu: %s\n", x.op, (unsigned long long)x.seq, x.text);

    baton_flight_meta_t m = { "motor", "1.0.0", "2.0.1-bad", 0, 7 };
    size_t cap = baton_flight_encoded_max(&f);
    uint8_t *buf = malloc(cap);
    size_t len = baton_flight_encode(&f, &m, buf, cap);
    CHECK(len > 0 && len <= cap, "encode %zu of %zu", len, cap);

    baton_flight_t g;
    baton_flight_meta_t gm;
    CHECK(baton_flight_decode(buf, len, &g, &gm) == 0, "decode");
    CHECK(g.n == f.n && g.snap_len == f.snap_len && g.checkpoint == f.checkpoint &&
          g.folded == f.folded && !strcmp(gm.new_version, "2.0.1-bad") && gm.push_id == 7,
          "decoded header differs");
    int same = 1;
    for (size_t i = 0; i < g.n && same; i++)
        same = g.rec[i].seq == f.rec[i].seq && g.rec[i].nmmio == f.rec[i].nmmio &&
               g.rec[i].in_len == f.rec[i].in_len &&
               !memcmp(g.rec[i].in, f.rec[i].in, f.rec[i].in_len) &&
               !memcmp(g.rec[i].mmio, f.rec[i].mmio, f.rec[i].nmmio * sizeof f.rec[i].mmio[0]);
    CHECK(same, "decoded records differ");

    baton_replay_result_t rr;
    CHECK(baton_replay(&motor_driver_v3, &g, 0, "2.0.1-bad", &rr) == 0, "replay");
    CHECK(rr.diverged && rr.div_index == g.n - 1 && rr.why.seq == x.seq &&
          !strcmp(rr.why.text, x.text) && !strcmp(rr.first_div, sh.first_div),
          "replay did not reproduce: %s / %s", rr.why.text, rr.first_div);
    CHECK(baton_replay(&motor_driver_v2, &g, 0, "2.0.0", &rr) == 0 && !rr.diverged &&
          rr.replayed == g.n, "2.0.0 against the same recording: %s", rr.first_div);
    CHECK(baton_replay(&motor_driver_v1, &g, 0, "1.0.0", &rr) == 0 && !rr.diverged,
          "1.0.0 against its own traffic: %s", rr.first_div);

    /* damage */
    buf[len / 2] ^= 0x01;
    baton_flight_t h;
    baton_flight_meta_t hm;
    CHECK(baton_flight_decode(buf, len, &h, &hm) == -EINVAL, "flipped bit accepted");
    buf[len / 2] ^= 0x01;
    CHECK(baton_flight_decode(buf, len - 9, &h, &hm) == -EINVAL, "cut-short file accepted");
    CHECK(baton_flight_decode(buf, 10, &h, &hm) == -EINVAL, "tiny file accepted");
    free(buf);
    baton_flight_free(&g);
    baton_flight_free(&f);
    baton_shadow_free(&sh);
    free(ring);

    printf("replay: 2.0.2-slow's 2 ms wait shows up although shadow passes\n");
    ring = record_traffic(&motor_driver_v1, 1500, 0.12, snap, &snap_len);
    shadow_recorded(&motor_driver_v4, ring, snap, snap_len, 4096, &f, &sh, &cov);
    CHECK(!sh.diverged && sh.wait_new_max == 2000 && sh.wait_live_max == 0 &&
          sh.wait_new_op == BOP_WRITE, "waits: new %u (op %u), live %u", sh.wait_new_max,
          sh.wait_new_op, sh.wait_live_max);

    printf("coverage of that traffic\n");
    unsigned seen, declared;
    baton_cover_count(&cov, &seen, &declared);
    /* 2.0.2-slow declares open, close, read, write + 4 devctls */
    CHECK(declared == 8 && seen == 2, "seen %u of %u", seen, declared);
    char so[200], mi[200];
    baton_cover_text(&cov, so, sizeof so, mi, sizeof mi);
    CHECK(strstr(so, "write ") && strstr(so, "devctl GET_STATS 1") && strstr(mi, "devctl SET_SLEW") &&
          strstr(mi, "open") && !strstr(mi, "write"), "seen '%s' missing '%s'", so, mi);
    const baton_cover_reg_t *fr = NULL;
    for (uint32_t i = 0; i < cov.nregs; i++)
        if (!strcmp(cov.reg[i].name, "FORCE"))
            fr = &cov.reg[i];
    CHECK(fr && fr->nw > 1000 && fr->wmin < 0 && fr->wmax > 2000, "FORCE range %lld..%lld (%u)",
          fr ? (long long)fr->wmin : 0, fr ? (long long)fr->wmax : 0, fr ? fr->nw : 0);
    /* the range is what reached the register (commands clamped at 20 N) */
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (size_t i = 0; i < f.n; i++)
        for (uint16_t k = 0; k < f.rec[i].nmmio; k++)
            if (f.rec[i].mmio[k].kind == BMMIO_WRITE && f.rec[i].mmio[k].off == MOTOR_REG_FORCE) {
                int32_t v = (int32_t)f.rec[i].mmio[k].val;
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
    CHECK(fr && fr->wmin == lo && fr->wmax == hi, "range %lld..%lld, register %lld..%lld",
          fr ? (long long)fr->wmin : 0, fr ? (long long)fr->wmax : 0, (long long)lo, (long long)hi);

    baton_cover_need_t need[2];
    char why[200];
    CHECK(baton_cover_need_parse("FORCE -0.5 0.5", &need[0]) == 0 && need[0].lo == -0.5 &&
          need[0].hi == 0.5 && !strcmp(need[0].reg, "FORCE"), "parse with spaces");
    CHECK(baton_cover_check(&cov, 0, need, 1, why, sizeof why) == 0, "FORCE +-0.5 N: %s", why);
    CHECK(baton_cover_need_parse("FORCE=-30..30", &need[1]) == 0 && need[1].lo == -30 &&
          need[1].hi == 30, "parse =lo..hi");
    CHECK(baton_cover_check(&cov, 0, need, 2, why, sizeof why) == -1 &&
          strstr(why, "shadow saw FORCE from ") && strstr(why, ", needs -30 to 30 N"),
          "why: %s", why);
    printf("    %s\n", why);
    baton_cover_need_t nope;
    CHECK(baton_cover_need_parse("SPEED 0 1", &nope) == 0 &&
          baton_cover_check(&cov, 0, &nope, 1, why, sizeof why) == -1 && strstr(why, "no register SPEED"),
          "unknown register: %s", why);
    CHECK(baton_cover_need_parse("TEMP 0 1", &nope) == 0 &&
          baton_cover_check(&cov, 0, &nope, 1, why, sizeof why) == -1 && strstr(why, "no TEMP accesses"),
          "unseen register: %s", why);
    CHECK(baton_cover_check(&cov, 25, NULL, 0, why, sizeof why) == 0, "25%% of 8 with 2 seen");
    CHECK(baton_cover_check(&cov, 50, NULL, 0, why, sizeof why) == -1 && strstr(why, "2 of 8"),
          "50%%: %s", why);
    CHECK(baton_cover_need_parse("FORCE 1", &nope) == -1 && baton_cover_need_parse("FORCE 2 1", &nope) == -1 &&
          baton_cover_need_parse("=1..2", &nope) == -1 && baton_cover_need_parse("FORCE 1..2x", &nope) == -1,
          "bad ranges accepted");
    baton_flight_free(&f);
    baton_shadow_free(&sh);
    free(ring);
}

/* The quiet-moment tracker the incoming build runs while it shadows. */
static baton_rec_t force_rec(uint32_t off, double newtons, uint32_t scale, uint64_t t_us)
{
    baton_rec_t r;
    memset(&r, 0, sizeof r);
    r.op = BOP_WRITE;
    r.t_us = t_us;
    r.nmmio = 1;
    r.mmio[0].off = off;
    r.mmio[0].val = (uint32_t)(int32_t)(newtons * (scale > 1 ? scale : 1));
    r.mmio[0].kind = BMMIO_WRITE;
    return r;
}

static void test_quiet(void)
{
    printf("quiet moment: hand over only after the commands calm down\n");
    baton_cover_t c;
    baton_cover_init(&c, &motor_driver_v1);
    const baton_cover_reg_t *fr = NULL;
    for (uint32_t i = 0; i < c.nregs; i++)
        if (!strcmp(c.reg[i].name, "FORCE"))
            fr = &c.reg[i];
    CHECK(fr != NULL, "motor describes FORCE");
    if (!fr)
        return;
    baton_quiet_t q;
    memset(&q, 0, sizeof q);
    CHECK(baton_quiet_ms(&q, 5000000) == 0, "not armed: 0 ms");
    CHECK(baton_quiet_arm(&q, &c, "SPEED", 1.0, 0) == -1 && q.armed == -1, "unknown register");
    CHECK(baton_quiet_arm(&q, &c, "FORCE", 1.0, 1000000) == 0 && q.armed == 1, "arm FORCE");
    CHECK(baton_quiet_ms(&q, 1250000) == 250, "quiet since armed: %u", baton_quiet_ms(&q, 1250000));

    baton_rec_t r = force_rec(fr->off, 0.8, fr->scale, 1100000);    /* small: still quiet */
    baton_quiet_add(&q, &c, &r);
    CHECK(q.nloud == 0 && baton_quiet_ms(&q, 1300000) == 300, "0.8 N is quiet");
    r = force_rec(fr->off, -3.0, fr->scale, 1400000);               /* a gust, negative */
    baton_quiet_add(&q, &c, &r);
    CHECK(q.nloud == 1 && fabs(q.last_loud + 3.0) < 1e-6 && baton_quiet_ms(&q, 1450000) == 50,
          "-3 N resets: last %.3f, %u ms", q.last_loud, baton_quiet_ms(&q, 1450000));
    r = force_rec(fr->off, 1.0, fr->scale, 1500000);                /* at the limit: quiet */
    baton_quiet_add(&q, &c, &r);
    CHECK(q.nloud == 1 && baton_quiet_ms(&q, 1700000) == 300, "1.0 N is within the limit");
    r = force_rec(fr->off, 5.0, fr->scale, 1600000);
    r.mmio[0].kind = BMMIO_READ;                                    /* reads are not commands */
    baton_quiet_add(&q, &c, &r);
    r = force_rec(fr->off + 4, 5.0, fr->scale, 1600000);            /* another register */
    baton_quiet_add(&q, &c, &r);
    CHECK(q.nloud == 1 && baton_quiet_ms(&q, 1700000) == 300, "reads and other registers ignored");
    r = force_rec(fr->off, 2.5, fr->scale, 1200000);                /* late, out of order */
    baton_quiet_add(&q, &c, &r);
    CHECK(q.nloud == 2 && baton_quiet_ms(&q, 1700000) == 300, "an older op never moves time back");
    CHECK(baton_quiet_ms(&q, 1000000) == 0, "clock before the last loud write: 0");

    baton_quiet_rule_t rule;
    char t[128];
    CHECK(baton_quiet_parse("FORCE 1.5 250", &rule) == 0 && rule.limit == 1.5 &&
          rule.window_ms == 250 && rule.max_wait_ms == BATON_QUIET_MAX_WAIT_MS, "parse");
    baton_quiet_text(&rule, &c, t, sizeof t);
    CHECK(!strcmp(t, "FORCE within +-1.5 N for 250 ms (wait at most 3000 ms)"), "text: %s", t);
    CHECK(baton_quiet_parse(" FORCE 1 300 1000 ", &rule) == 0 && rule.max_wait_ms == 1000,
          "spaces around");
    CHECK(baton_quiet_parse("ABCDEFGHIJKLM 1 300", &rule) == -1, "register name too long");
}

int main(void)
{
    test_tlv();
    test_ring();
    test_balance();
    test_bad_build_drops_pendulum();
    test_shadow();
    test_migration_bug();
    test_imu_shadow();
    test_imu_stalled_writer();
    test_snapshot_abi();
    test_fault_spec();
    test_flight();
    test_quiet();
    test_trust();
    test_rollout();
    printf("\n%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
