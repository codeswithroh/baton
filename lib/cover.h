/*
 * Shadow coverage: what the live traffic replayed in shadow actually
 * exercised. Which operations and devctls it saw, and the range of values
 * each described register was written with or read as. batond gates a push
 * on it (policy cover-range, min-coverage), so a build is not judged on
 * traffic that never reached the code it changes.
 *
 * Portable C, no QNX; tested on the host. The struct travels inside
 * BM_SHADOW_REPORT, so it has a fixed size.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BATON_COVER_H
#define BATON_COVER_H

#include <stddef.h>
#include <stdint.h>

struct baton_driver;
struct baton_rec;

#define BATON_COVER_CMDS 12
#define BATON_COVER_REGS 12

typedef struct baton_cover_reg {
    char     name[12];
    char     unit[8];
    uint32_t off;
    uint32_t scale;         /* counts per unit; 0 or 1 = as is */
    uint32_t is_signed;
    uint32_t nw, nr;        /* writes and reads seen */
    int64_t  wmin, wmax;    /* raw values written (as signed if is_signed) */
    int64_t  rmin, rmax;    /* raw values read */
} baton_cover_reg_t;

typedef struct baton_cover_cmd {
    uint32_t dcmd;
    uint32_t n;
    char     name[20];
} baton_cover_cmd_t;

enum { BCOV_OPEN, BCOV_CLOSE, BCOV_READ, BCOV_WRITE, BCOV_DEVCTL_OTHER, BCOV_NOPS };

typedef struct baton_cover {
    uint32_t n[BCOV_NOPS];  /* ops seen, by kind; devctls not in cmd[] go to OTHER */
    uint32_t has;           /* bit per BCOV_* the driver implements */
    uint32_t ncmds, nregs;
    baton_cover_cmd_t cmd[BATON_COVER_CMDS];
    baton_cover_reg_t reg[BATON_COVER_REGS];
} baton_cover_t;

/* A required range, from the policy (cover-range FORCE -2.5 2.5) or a push
 * (--cover FORCE=-2.5..2.5), in the register's engineering units. */
typedef struct baton_cover_need {
    char   reg[12];
    double lo, hi;
} baton_cover_need_t;

void baton_cover_init(baton_cover_t *c, const struct baton_driver *drv);
void baton_cover_add(baton_cover_t *c, const struct baton_rec *rec);

/* Operations the driver declares (open, close, read, write it implements,
 * plus each described devctl) and how many of them shadow saw. */
void baton_cover_count(const baton_cover_t *c, unsigned *seen, unsigned *declared);

/* "write 812, devctl GET_STATS 3" and "open, close, read, devctl ENABLE" */
void baton_cover_text(const baton_cover_t *c, char *seen, size_t seencap,
                      char *missing, size_t missingcap);

/* A raw register value in its units. */
double baton_cover_value(const baton_cover_reg_t *r, int64_t raw);

/* "FORCE -2.5 2.5", "FORCE=-2.5..2.5" or "FORCE -2.5..2.5". 0 or -1. */
int baton_cover_need_parse(const char *s, baton_cover_need_t *n);
/* "FORCE -2.5..2.5 N" style, for logs; unit from c if it knows the register */
void baton_cover_need_text(const baton_cover_need_t *n, const baton_cover_t *c,
                           char *out, size_t cap);

/* 0 if the coverage meets min_pct (percent of declared operations) and
 * every need; else -1 with the first shortfall, in plain words, in why. */
int baton_cover_check(const baton_cover_t *c, unsigned min_pct,
                      const baton_cover_need_t *need, int nneed, char *why, size_t cap);

#endif /* BATON_COVER_H */
