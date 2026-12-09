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

/* ------------------------------------------------------ quiet moment
 *
 * A handoff freezes a driver's clients for a moment. Right after a big
 * command (a pendulum catching a gust) that moment hurts most. A quiet rule
 * (policy "quiet FORCE 1.0 300 3000") makes batond hand over only once the
 * live writes to FORCE stayed within +-1.0 units for 300 ms, waiting at most
 * 3000 ms for that before handing over anyway. */
typedef struct baton_quiet_rule {
    char     reg[12];
    double   limit;         /* units, > 0: quiet while |value| <= limit */
    uint32_t window_ms;     /* how long it must stay quiet */
    uint32_t max_wait_ms;   /* then hand over anyway */
} baton_quiet_rule_t;

#define BATON_QUIET_MAX_WAIT_MS 3000u

/* "FORCE 1.0 300" or "FORCE 1.0 300 3000". 0 or -1. */
int  baton_quiet_parse(const char *s, baton_quiet_rule_t *q);
/* "FORCE within +-1 N for 300 ms (wait at most 3000 ms)"; unit from c */
void baton_quiet_text(const baton_quiet_rule_t *q, const baton_cover_t *c, char *out, size_t cap);

/* What the incoming build tracks while it shadows: the live time of the
 * last write to the rule's register that was outside the limit. */
typedef struct baton_quiet {
    int      armed;         /* 0 not yet, 1 tracking, -1 no such register */
    uint32_t reg;           /* index into baton_cover_t.reg */
    double   limit;
    uint64_t t_since_us;    /* last loud write, or when tracking started */
    double   last_loud;     /* its value, in units */
    uint32_t nloud;         /* loud writes seen since armed */
} baton_quiet_t;

/* Start tracking REG at time now_us (no loud write seen yet). 0, or -1 if
 * the driver describes no such register (q->armed = -1). */
int  baton_quiet_arm(baton_quiet_t *q, const baton_cover_t *c, const char *reg, double limit,
                     uint64_t now_us);
/* Feed one replayed op (uses rec->t_us, the live build's clock). */
void baton_quiet_add(baton_quiet_t *q, const baton_cover_t *c, const struct baton_rec *rec);
/* ms the register has stayed quiet as of now_us; 0 if not tracking. */
uint32_t baton_quiet_ms(const baton_quiet_t *q, uint64_t now_us);

#endif /* BATON_COVER_H */
