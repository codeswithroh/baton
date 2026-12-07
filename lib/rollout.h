/*
 * Staged rollout: the decisions behind `baton rollout`, kept free of QNX so
 * the host tests can drive every path through them.
 *
 * A rollout pushes one build to several paths in order. The first `canary`
 * paths go first (with a longer watch window); the rest follow one at a
 * time. The first push that does not end with the new build healthy and
 * serving stops the rollout: the paths not yet touched are skipped, and
 * every path where the new build is serving is pushed back to the build it
 * ran before, newest first. A revert that fails is retried; one that still
 * fails leaves the fleet mixed, which is reported as such.
 *
 * The caller runs the pushes; this module only says what to do next and
 * keeps the record.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BATON_ROLLOUT_H
#define BATON_ROLLOUT_H

#include <stddef.h>
#include <stdint.h>

#define BATON_ROLLOUT_MAX      8
#define BATON_ROLLOUT_RETRIES  2    /* attempts per revert */

typedef enum {
    RT_PENDING = 0,     /* not pushed yet */
    RT_PUSHING,
    RT_COMMITTED,       /* new build serving and healthy */
    RT_NOT_APPLIED,     /* push refused or rolled back by batond: old build serving */
    RT_FAILED_LIVE,     /* push ended badly but the new build is serving: revert it */
    RT_SKIPPED,         /* never pushed: the rollout stopped first */
    RT_REVERTING,
    RT_REVERTED,        /* back on the build it ran before */
    RT_STUCK,           /* revert failed every attempt: still on the new build */
} baton_rt_state_t;

/* how one push ended, as the caller saw it */
typedef enum {
    RO_COMMITTED = 0,   /* batond committed it */
    RO_REFUSED,         /* refused before cutover */
    RO_ROLLED_BACK,     /* batond rolled it back */
    RO_FAILED,          /* error; check which build serves */
    RO_UNHEALTHY,       /* committed, then the health check failed */
} baton_ro_outcome_t;

typedef enum {
    RA_PUSH = 1,        /* push the new build to target[idx] */
    RA_REVERT,          /* push target[idx]'s previous build back */
    RA_DONE,
} baton_ra_kind_t;

typedef struct baton_ra {
    baton_ra_kind_t kind;
    int             idx;
    int             canary;     /* RA_PUSH: this push is a canary */
    int             attempt;    /* RA_REVERT: 1, 2, ... */
} baton_ra_t;

typedef enum {
    RR_RUNNING = 0,
    RR_COMMITTED,       /* every path runs the new build */
    RR_UNCHANGED,       /* stopped before the new build served anywhere */
    RR_REVERTED,        /* stopped; every changed path is back */
    RR_MIXED,           /* stopped; some revert failed */
} baton_rr_t;

typedef struct baton_rt {
    char             path[64];
    char             from_version[32];
    baton_rt_state_t state;
    baton_ro_outcome_t outcome;   /* of the forward push, once pushed */
    int              attempts;    /* revert attempts made */
} baton_rt_t;

typedef struct baton_rollout {
    int        n, canary;
    int        stopped;           /* a push failed: reverting / done */
    int        failed_idx;        /* which one, or -1 */
    baton_rt_t t[BATON_ROLLOUT_MAX];
} baton_rollout_t;

/* Set up a rollout over paths[0..n-1] (their current versions in from[]).
 * Returns 0, or -1 with a reason when the plan is unusable: no paths, too
 * many, a path twice, or canary not in 1..n. */
int baton_rollout_init(baton_rollout_t *r, const char *const *paths,
                       const char *const *from, int n, int canary,
                       char *why, size_t whylen);

/* What to do next. Call baton_rollout_pushed()/reverted() with the result
 * of each RA_PUSH/RA_REVERT before asking again. */
baton_ra_t baton_rollout_next(baton_rollout_t *r);

/* The forward push of target idx ended with `outcome`; new_serving says
 * whether the new build serves the path now (the caller checks: batond's
 * "failed" can leave either build serving). */
void baton_rollout_pushed(baton_rollout_t *r, int idx, baton_ro_outcome_t outcome,
                          int new_serving);

/* Stop the rollout without a failed push (operator interrupt): untouched
 * paths are skipped and changed ones reverted. A push in flight must be
 * reported with baton_rollout_pushed() first. */
void baton_rollout_abort(baton_rollout_t *r);

/* The revert of target idx ended; ok: its previous build serves again. */
void baton_rollout_reverted(baton_rollout_t *r, int idx, int ok);

baton_rr_t  baton_rollout_result(const baton_rollout_t *r);
const char *baton_rollout_state_name(baton_rt_state_t s);
const char *baton_rollout_outcome_name(baton_ro_outcome_t o);

/* "committed on 2 paths", "stopped; 1 path reverted, 1 untouched", ... */
void baton_rollout_summary(const baton_rollout_t *r, char *buf, size_t len);

/* Exit code for `baton rollout`: 0 committed, 2 stopped with nothing
 * changed, 3 stopped and every changed path reverted, 5 mixed. */
int baton_rollout_exit_code(const baton_rollout_t *r);

#endif
