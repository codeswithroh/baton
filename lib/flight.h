/*
 * Flight recorder. While a new build shadows the live one, it keeps what it
 * replayed: the snapshot it started from and every record since. When the
 * push is refused or rolled back, that recording goes to batond, which saves
 * it as an incident (/var/baton/incidents/<id>/recording.bin). `baton
 * replay` runs any build of the driver against it, on the target or on a
 * development host, and reproduces the divergence exactly.
 *
 * Memory is bounded: after `cap` records the recorder folds what it has
 * into a checkpoint (the shadow's own state, exported) and starts again, so
 * a recording always replays from its snapshot to the end.
 *
 * Portable C, no QNX; tested on the host.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BATON_FLIGHT_H
#define BATON_FLIGHT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "core.h"

typedef struct baton_flight {
    uint8_t     *snap;
    size_t       snap_len, snap_cap;
    int          checkpoint;    /* snap is a checkpoint, not the live build's snapshot */
    baton_rec_t *rec;
    size_t       n, cap;
    uint64_t     folded;        /* records folded into checkpoints */
} baton_flight_t;

int  baton_flight_init(baton_flight_t *f, size_t cap);
void baton_flight_free(baton_flight_t *f);
/* Start over from a snapshot (shadow start, or a resynchronisation). */
int  baton_flight_start(baton_flight_t *f, const uint8_t *snap, size_t len);
/* Keep one record. Call it before the shadow steps the record: when the
 * recorder is full it exports sh (which has then replayed everything kept
 * so far) as the new starting point. */
int  baton_flight_add(baton_flight_t *f, const baton_shadow_t *sh, const baton_rec_t *rec);

/* ---------------------------------------------------- the file format */

typedef struct baton_flight_meta {
    char     driver[32];
    char     live_version[32];  /* the build that served the traffic */
    char     new_version[32];   /* the build that was shadowing it */
    uint32_t relax;             /* BRELAX_* the push used */
    uint32_t push_id;
} baton_flight_meta_t;

#define BATON_FLIGHT_MAGIC   0x464e5442u   /* "BTNF" */
#define BATON_FLIGHT_VERSION 1

/* Upper bound of the encoded size. */
size_t baton_flight_encoded_max(const baton_flight_t *f);
/* Little-endian, field by field: the same bytes on every host. Returns the
 * length, or 0 if cap is too small. */
size_t baton_flight_encode(const baton_flight_t *f, const baton_flight_meta_t *m,
                           uint8_t *buf, size_t cap);
/* Allocates f (free with baton_flight_free). 0 or -EINVAL on any damage. */
int    baton_flight_decode(const uint8_t *buf, size_t len, baton_flight_t *f,
                           baton_flight_meta_t *m);

/* ------------------------------------------------------ explanations */

/* The first divergence of a shadow, in the driver's own words. */
typedef struct baton_explain {
    int      have;              /* there was a divergence */
    char     op[12];            /* "write" */
    uint64_t seq;               /* the op's number in the live traffic */
    uint64_t t_us;              /* when the live build ran it (live clock) */
    char     reg[12];           /* register involved, or "" */
    char     unit[8];
    int      has_values;        /* live and nev below mean something */
    double   live, nev;         /* in unit */
    int      has_input;
    double   input;             /* a 4-byte write's payload, in write_as units */
    char     text[200];         /* "force command 3.5 N; FORCE: live wrote 3.5 N, new wrote 2 N" */
} baton_explain_t;

void baton_explain(const baton_shadow_t *sh, const char *new_version, baton_explain_t *x);

/* ------------------------------------------------------------ replay */

typedef struct baton_replay_result {
    uint64_t        replayed;
    uint64_t        records;
    uint64_t        skipped;
    int             diverged;
    size_t          div_index;  /* record index of the first divergence */
    char            first_div[160];
    baton_explain_t why;
    uint32_t        wait_new_max, wait_live_max, wait_new_op;
} baton_replay_result_t;

/* Run drv from the recording's snapshot through its records; stop at the
 * first divergence. 0, or -errno if the snapshot does not load. */
int baton_replay(const baton_driver_t *drv, const baton_flight_t *f, unsigned relax,
                 const char *version, baton_replay_result_t *r);

/* Print a replay report (what `baton replay` shows). */
void baton_replay_print(FILE *out, const baton_flight_meta_t *m, const char *version,
                        const baton_flight_t *f, const baton_replay_result_t *r);

/* Read DIR/recording.bin, or a recording file. 0 or -errno; prints why. */
int baton_flight_load(const char *path, baton_flight_t *f, baton_flight_meta_t *m);

/* Load a recording and replay it with drv: the body of `BINARY --replay DIR`
 * and of the host's `baton replay`. Exit status: 0 clean, 2 diverged,
 * 4 error (including a recording of a different driver). */
int baton_replay_main(const baton_driver_t *drv, const char *path);

#endif /* BATON_FLIGHT_H */
