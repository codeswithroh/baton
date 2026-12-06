/*
 * libbaton: live upgrade for QNX resource-manager drivers.
 *
 * A driver written against this header is a normal QNX resource manager, but
 * libbaton can hand it, while it is running, to a newer build of itself:
 *
 *   shadow   the new build replays the live build's traffic (including every
 *            register access) and any divergence vetoes the upgrade
 *   handoff  driver state and every open connection move across inside one
 *            message-handler invocation; the new build registers the same
 *            pathname, and the newest plain registration wins every open()
 *   relay    clients that opened the old build keep their fd; the old build
 *            forwards their messages, so no client code changes
 *   watch    the new build's handler times are checked against a budget and
 *            the old build stays ready to take everything back
 *
 * Driver ops must be deterministic functions of (state, per-open state, input,
 * register reads). Touch hardware only through baton_rd32/baton_wr32/
 * baton_delay_us so the shadow replayer can see it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BATON_BATON_H
#define BATON_BATON_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- device */

typedef struct baton_dev baton_dev_t;

uint32_t baton_rd32(baton_dev_t *dev, uint32_t off);
void     baton_wr32(baton_dev_t *dev, uint32_t off, uint32_t val);
/* Busy-wait in live mode; a no-op when the shadow replayer runs the op. */
void     baton_delay_us(baton_dev_t *dev, uint32_t us);

/* ------------------------------------------------------- state encoding */

/* Tag-length-value records, so a newer build can read an older build's
 * state (unknown tags are skipped, missing tags keep their defaults). */
typedef struct baton_tlv_w {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    int      overflow;
} baton_tlv_w;

typedef struct baton_tlv_r {
    const uint8_t *buf;
    size_t         len;
    size_t         pos;
} baton_tlv_r;

void baton_tlv_put(baton_tlv_w *w, uint16_t tag, const void *val, uint16_t len);
void baton_tlv_put_u32(baton_tlv_w *w, uint16_t tag, uint32_t v);
void baton_tlv_put_i32(baton_tlv_w *w, uint16_t tag, int32_t v);
void baton_tlv_put_u64(baton_tlv_w *w, uint16_t tag, uint64_t v);
/* Returns 1 and fills tag/val/len for the next record, 0 at the end,
 * -1 on a malformed buffer. */
int  baton_tlv_next(baton_tlv_r *r, uint16_t *tag, const void **val, uint16_t *len);
int  baton_tlv_u32(const void *val, uint16_t len, uint32_t *out);
int  baton_tlv_i32(const void *val, uint16_t len, int32_t *out);
int  baton_tlv_u64(const void *val, uint16_t len, uint64_t *out);

/* -------------------------------------------------------- descriptions */

/* Optional tables a driver can publish so Baton can report shadow coverage
 * and explain a divergence in engineering units ("FORCE: live wrote 3.500 N,
 * new wrote 2.000 N") instead of raw register values. */
typedef struct baton_reg_desc {
    uint32_t    off;
    const char *name;       /* "FORCE"; NULL ends the table */
    const char *unit;       /* "N", or "" for a raw value */
    uint32_t    scale;      /* register counts per unit (1000 for milli-units); 0 or 1 = as is */
    int         is_signed;  /* the register holds an int32 */
} baton_reg_desc_t;

typedef struct baton_cmd_desc {
    unsigned    dcmd;
    const char *name;       /* "SET_LIMIT"; NULL ends the table */
} baton_cmd_desc_t;

/* ------------------------------------------------------------- driver */

typedef struct baton_driver {
    const char *name;          /* "motor" */
    const char *version;       /* "1.0.0", shown by `baton ls` */
    uint32_t    abi;           /* bump when the exported state layout changes */
    size_t      state_size;    /* driver-wide state, zeroed before init/import */
    size_t      ocb_size;      /* per-open state, zeroed before open */

    /* Fresh start only; not called when the driver takes over from a peer. */
    int     (*init)(void *state, baton_dev_t *dev);

    /* Return 0 or -errno. */
    int     (*open)(void *state, void *ocb, baton_dev_t *dev);
    void    (*close)(void *state, void *ocb, baton_dev_t *dev);
    /* Return bytes transferred or -errno. */
    ssize_t (*read)(void *state, void *ocb, baton_dev_t *dev, void *buf, size_t n);
    ssize_t (*write)(void *state, void *ocb, baton_dev_t *dev, const void *buf, size_t n);
    /* in: input bytes (in_len); out: up to *out_len bytes, set *out_len to
     * bytes produced. Return the devctl return value (>= 0) or -errno. */
    int     (*devctl)(void *state, void *ocb, baton_dev_t *dev, unsigned dcmd,
                      const void *in, size_t in_len, void *out, size_t *out_len);

    /* Serialize / restore driver-wide state. from_abi is the exporter's abi. */
    int     (*export_state)(const void *state, baton_tlv_w *w);
    int     (*import_state)(void *state, baton_tlv_r *r, uint32_t from_abi);
    /* Optional: convert one per-open record from an older abi. If NULL the
     * bytes are copied (truncated or zero-extended). */
    int     (*import_ocb)(void *ocb, const void *data, size_t len, uint32_t from_abi);

    /* Optional descriptions (see above). write_as names a register in regs
     * whose units also describe a 4-byte write() payload (the motor's force
     * command is in FORCE's units), or NULL. */
    const baton_reg_desc_t *regs;
    const baton_cmd_desc_t *cmds;
    const char             *write_as;
} baton_driver_t;

/* Parse the standard command line (see baton_usage), attach the device and
 * the pathname (or take over from a running peer), and serve forever.
 * Returns only on a startup error. */
int  baton_main(const baton_driver_t *drv, int argc, char **argv);
void baton_usage(const char *prog);

/* ---------------------------------------------------- shared constants */

#define BATON_MAX_PATH      128
#define BATON_MAX_NAME      48
#define BATON_REC_IO_MAX    128   /* bytes of input/output captured per op */
#define BATON_REC_MMIO_MAX  24    /* register accesses captured per op */
#define BATON_STATE_MAX     (16 * 1024)

#ifdef __cplusplus
}
#endif

#endif /* BATON_BATON_H */
