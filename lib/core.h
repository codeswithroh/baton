/*
 * Portable core of libbaton: device access modes, op records, the shadow
 * ring and the replay comparator. Nothing in here depends on QNX, so it is
 * unit-tested on the host (see test/).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BATON_CORE_H
#define BATON_CORE_H

#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include "baton/baton.h"

/* ------------------------------------------------------------ records */

enum baton_op {
    BOP_OPEN = 1,
    BOP_CLOSE,
    BOP_READ,
    BOP_WRITE,
    BOP_DEVCTL,
};

enum { BMMIO_READ = 1, BMMIO_WRITE = 2 };

typedef struct baton_mmio_ev {
    uint32_t off;
    uint32_t val;
    uint8_t  kind;
    uint8_t  used;      /* replay bookkeeping */
    uint8_t  pad[2];
} baton_mmio_ev_t;

enum {
    BREC_TRUNC_IO   = 1u << 0,  /* input/output longer than BATON_REC_IO_MAX */
    BREC_TRUNC_MMIO = 1u << 1,  /* more than BATON_REC_MMIO_MAX accesses */
};

typedef struct baton_rec {
    uint64_t seq;
    uint64_t ocb_id;
    uint32_t op;
    uint32_t arg;       /* READ: bytes requested; DEVCTL: dcmd */
    uint32_t cap;       /* DEVCTL: output capacity offered to the driver */
    int32_t  status;    /* >= 0 result, < 0 -errno */
    uint32_t wait_us;   /* time the op asked to busy-wait (baton_delay_us) */
    uint64_t t_us;      /* CLOCK_MONOTONIC when the live build finished it */
    uint16_t in_len;
    uint16_t out_len;
    uint16_t nmmio;
    uint16_t flags;
    uint8_t  in[BATON_REC_IO_MAX];
    uint8_t  out[BATON_REC_IO_MAX];
    baton_mmio_ev_t mmio[BATON_REC_MMIO_MAX];
} baton_rec_t;

/* ------------------------------------------------------------- device */

enum baton_dev_mode {
    BDEV_LIVE = 0,      /* real (or simulated) registers */
    BDEV_REPLAY,        /* serve reads from a record, compare writes */
    BDEV_DETACHED,      /* hardware handed to a peer: any access is a bug */
};

enum baton_div {
    BDIV_NONE = 0,
    BDIV_STATUS,        /* different return value */
    BDIV_OUTPUT,        /* different reply bytes */
    BDIV_WRITE,         /* register write differs (offset, value or order) */
    BDIV_EXTRA_WRITE,   /* wrote a register the live build did not */
    BDIV_MISSING_WRITE, /* skipped a write the live build made */
    BDIV_UNSEEN_READ,   /* read a register the live build never read */
    BDIV_UNSHADOWABLE,  /* record was truncated; cannot be compared */
};

struct baton_dev {
    enum baton_dev_mode mode;
    volatile uint32_t  *regs;
    size_t              size;

    /* LIVE: when non-NULL, every access is appended here */
    baton_rec_t        *trace;

    /* REPLAY state */
    baton_rec_t        *replay;
    uint16_t            replay_wpos;     /* next expected write index */
    enum baton_div      div;
    uint32_t            div_off;        /* register the new build touched */
    uint32_t            div_live_off;   /* register the live build touched there */
    uint32_t            div_want, div_got;
    uint32_t            wait_us;        /* waits the op asked for (REPLAY) */

    /* LIVE: delay implementation; NULL means busy-wait on a monotonic clock */
    void              (*delay)(uint32_t us);
};

void        baton_dev_init_live(baton_dev_t *dev, volatile uint32_t *regs, size_t size);
const char *baton_div_name(enum baton_div d);
const char *baton_op_name(uint32_t op);

/* ------------------------------------------------------------- ring */

/* Single producer (the live build, under its state lock), single consumer
 * (the shadow thread of the incoming build). Lives in shared memory. */
typedef struct baton_ring {
    uint32_t          magic;
    uint32_t          cap;        /* entries, power of two */
    _Atomic uint64_t  head;       /* next slot to write */
    _Atomic uint64_t  tail;       /* next slot to read */
    _Atomic uint32_t  overflow;   /* producer dropped a record */
    _Atomic uint32_t  closed;
    baton_rec_t       slot[];
} baton_ring_t;

#define BATON_RING_MAGIC 0x42544e52u /* "BTNR" */

size_t baton_ring_bytes(uint32_t cap);
void   baton_ring_init(baton_ring_t *r, uint32_t cap);
/* Producer: returns 0, or -1 if full (overflow is then set). */
int    baton_ring_push(baton_ring_t *r, const baton_rec_t *rec);
/* Consumer: returns 1 with *out filled, 0 if empty. */
int    baton_ring_pop(baton_ring_t *r, baton_rec_t *out);

/* ------------------------------------------------------------ replay */

/* One shadow instance of a driver: its own state and its own per-open table,
 * driven only by records. */
typedef struct baton_shadow_ocb {
    uint64_t id;
    void    *priv;
} baton_shadow_ocb_t;

typedef struct baton_shadow {
    const baton_driver_t *drv;
    void                 *state;
    baton_shadow_ocb_t   *ocbs;
    size_t                nocbs, cap;
    baton_dev_t           dev;

    uint64_t replayed;
    uint64_t diverged;
    uint64_t skipped;
    uint64_t expected_seq;
    uint64_t gaps;
    char     first_div[160];
    unsigned relax;       /* BRELAX_* */

    /* the first divergence in full, for incident reports */
    int            have_div;
    baton_rec_t    div_rec;       /* the live build's record of that op */
    enum baton_div div_kind;
    uint32_t       div_off, div_live_off, div_want, div_got;
    int32_t        div_status;    /* what the new build returned */

    /* busy-waits: the longest one op asked for, new build and live build */
    uint32_t wait_new_max, wait_live_max;
    uint32_t wait_new_op;         /* BOP_* of the op with wait_new_max */
} baton_shadow_t;

enum {
    BRELAX_OUTPUT = 1u << 0,   /* ignore reply bytes, keep status/writes */
};

int  baton_shadow_init(baton_shadow_t *sh, const baton_driver_t *drv);
void baton_shadow_free(baton_shadow_t *sh);
/* Seed the shadow from a snapshot made by baton_snapshot_export(). */
int  baton_shadow_load(baton_shadow_t *sh, const uint8_t *snap, size_t len);
/* Replay one record. Returns BDIV_NONE or the first divergence found. */
enum baton_div baton_shadow_step(baton_shadow_t *sh, const baton_rec_t *rec);
/* Snapshot of the shadow's own state and connections, for promotion. */
int  baton_shadow_export(const baton_shadow_t *sh, uint8_t *buf, size_t cap, size_t *len);

/* ---------------------------------------------------- fault injection */

/* "in.<phase>:<action>" or "out.<phase>:<action>", action kill | exit |
 * stall=MS. Used only by the chaos tests (batond -F). */
enum { BFAULT_NONE = 0, BFAULT_KILL, BFAULT_EXIT, BFAULT_STALL };
typedef struct baton_fault {
    char     phase[24];
    int      action;
    uint32_t ms;
} baton_fault_t;
/* 0 (an empty spec disarms) or -EINVAL. */
int baton_fault_parse(const char *spec, baton_fault_t *f);

/* --------------------------------------------------------- snapshots */

/* A snapshot is the driver-wide state plus every open connection, framed as
 * TLV so builds with different abi values can exchange it. */
enum {
    BSNAP_MAGIC = 1,     /* u32 */
    BSNAP_ABI,           /* u32 */
    BSNAP_STATE,         /* nested TLV from export_state */
    BSNAP_OCB,           /* u64 id + u32 origin pid + raw ocb bytes */
    BSNAP_DRIVER,        /* driver name, must match */
};
#define BATON_SNAP_MAGIC 0x4254534eu /* "BTSN" */

typedef struct baton_snap_ocb {
    uint64_t       id;
    uint32_t       origin;    /* pid that opened it from the client side */
    const uint8_t *data;
    size_t         len;
} baton_snap_ocb_t;

/* Write header + state. Then call baton_snapshot_add_ocb per connection. */
int baton_snapshot_begin(baton_tlv_w *w, const baton_driver_t *drv, const void *state);
void baton_snapshot_add_ocb(baton_tlv_w *w, uint64_t id, uint32_t origin,
                            const void *ocb, size_t len);

/* Parse: imports driver state into `state` (zeroed by caller) and calls
 * on_ocb for each connection. Returns 0 or -errno. */
int baton_snapshot_import(const uint8_t *buf, size_t len, const baton_driver_t *drv,
                          void *state, uint32_t *from_abi,
                          int (*on_ocb)(void *ctx, const baton_snap_ocb_t *o),
                          void *ctx);

/* Copy an exported per-open record into a fresh ocb of this build. */
int baton_ocb_import(const baton_driver_t *drv, void *ocb,
                     const void *data, size_t len, uint32_t from_abi);

/* ------------------------------------------------------- op execution */

/* Run one driver op against dev in LIVE mode, optionally recording into rec
 * (rec may be NULL). Used by the resource manager and by the host tests. */
int32_t baton_run_open(const baton_driver_t *drv, void *state, void *ocb,
                       baton_dev_t *dev, uint64_t ocb_id, baton_rec_t *rec);
void    baton_run_close(const baton_driver_t *drv, void *state, void *ocb,
                        baton_dev_t *dev, uint64_t ocb_id, baton_rec_t *rec);
ssize_t baton_run_read(const baton_driver_t *drv, void *state, void *ocb,
                       baton_dev_t *dev, uint64_t ocb_id, void *buf, size_t n,
                       baton_rec_t *rec);
ssize_t baton_run_write(const baton_driver_t *drv, void *state, void *ocb,
                        baton_dev_t *dev, uint64_t ocb_id, const void *buf,
                        size_t n, baton_rec_t *rec);
int     baton_run_devctl(const baton_driver_t *drv, void *state, void *ocb,
                         baton_dev_t *dev, uint64_t ocb_id, unsigned dcmd,
                         const void *in, size_t in_len, void *out,
                         size_t *out_len, baton_rec_t *rec);

#endif /* BATON_CORE_H */
