/*
 * Staged rollout decisions. See rollout.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include "rollout.h"

static void copy(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

int baton_rollout_init(baton_rollout_t *r, const char *const *paths,
                       const char *const *from, int n, int canary,
                       char *why, size_t whylen)
{
    memset(r, 0, sizeof *r);
    r->failed_idx = -1;
    if (n < 1) {
        snprintf(why, whylen, "no paths to roll out to");
        return -1;
    }
    if (n > BATON_ROLLOUT_MAX) {
        snprintf(why, whylen, "%d paths; at most %d per rollout", n, BATON_ROLLOUT_MAX);
        return -1;
    }
    if (canary < 1 || canary > n) {
        snprintf(why, whylen, "canary count %d: must be 1 to %d", canary, n);
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (!paths[i] || !paths[i][0] || strlen(paths[i]) >= sizeof r->t[i].path) {
            snprintf(why, whylen, "path %d is empty or too long", i + 1);
            return -1;
        }
        for (int j = 0; j < i; j++)
            if (!strcmp(paths[i], paths[j])) {
                snprintf(why, whylen, "%s is listed twice", paths[i]);
                return -1;
            }
        copy(r->t[i].path, sizeof r->t[i].path, paths[i]);
        copy(r->t[i].from_version, sizeof r->t[i].from_version, from && from[i] ? from[i] : "");
    }
    r->n = n;
    r->canary = canary;
    return 0;
}

/* a path where the new build serves and has to go back if we stop */
static int needs_revert(const baton_rt_t *t)
{
    return t->state == RT_COMMITTED || t->state == RT_FAILED_LIVE || t->state == RT_REVERTING;
}

baton_ra_t baton_rollout_next(baton_rollout_t *r)
{
    baton_ra_t a = { RA_DONE, -1, 0, 0 };
    if (!r->stopped) {
        for (int i = 0; i < r->n; i++) {
            if (r->t[i].state == RT_PUSHING)
                return a;       /* caller has not reported it: do nothing */
            if (r->t[i].state == RT_PENDING) {
                r->t[i].state = RT_PUSHING;
                a.kind = RA_PUSH;
                a.idx = i;
                a.canary = i < r->canary;
                return a;
            }
        }
        return a;               /* every path committed */
    }
    /* stopped: newest change first, one attempt at a time */
    for (int i = r->n - 1; i >= 0; i--) {
        baton_rt_t *t = &r->t[i];
        if (!needs_revert(t))
            continue;
        if (t->attempts >= BATON_ROLLOUT_RETRIES) {
            t->state = RT_STUCK;
            continue;
        }
        t->state = RT_REVERTING;
        t->attempts++;
        a.kind = RA_REVERT;
        a.idx = i;
        a.attempt = t->attempts;
        return a;
    }
    return a;
}

void baton_rollout_pushed(baton_rollout_t *r, int idx, baton_ro_outcome_t outcome,
                          int new_serving)
{
    if (idx < 0 || idx >= r->n || r->t[idx].state != RT_PUSHING)
        return;
    baton_rt_t *t = &r->t[idx];
    t->outcome = outcome;
    if (outcome == RO_COMMITTED) {
        t->state = RT_COMMITTED;
        return;
    }
    t->state = new_serving ? RT_FAILED_LIVE : RT_NOT_APPLIED;
    r->stopped = 1;
    r->failed_idx = idx;
    for (int i = 0; i < r->n; i++)
        if (r->t[i].state == RT_PENDING)
            r->t[i].state = RT_SKIPPED;
}

void baton_rollout_abort(baton_rollout_t *r)
{
    if (r->stopped)
        return;
    r->stopped = 1;
    for (int i = 0; i < r->n; i++)
        if (r->t[i].state == RT_PENDING)
            r->t[i].state = RT_SKIPPED;
}

void baton_rollout_reverted(baton_rollout_t *r, int idx, int ok)
{
    if (idx < 0 || idx >= r->n || r->t[idx].state != RT_REVERTING)
        return;
    if (ok)
        r->t[idx].state = RT_REVERTED;
    else if (r->t[idx].attempts >= BATON_ROLLOUT_RETRIES)
        r->t[idx].state = RT_STUCK;
    else
        r->t[idx].state = RT_FAILED_LIVE;   /* next() tries again */
}

baton_rr_t baton_rollout_result(const baton_rollout_t *r)
{
    int changed = 0, stuck = 0;
    for (int i = 0; i < r->n; i++) {
        switch (r->t[i].state) {
        case RT_PENDING:
        case RT_PUSHING:
        case RT_REVERTING:
            return RR_RUNNING;
        case RT_COMMITTED:
        case RT_FAILED_LIVE:
            if (r->stopped)
                return RR_RUNNING;      /* still to be reverted */
            break;
        case RT_STUCK:
            stuck++;
            break;
        case RT_REVERTED:
            changed++;
            break;
        default:
            break;
        }
    }
    if (!r->stopped)
        return RR_COMMITTED;
    if (stuck)
        return RR_MIXED;
    return changed ? RR_REVERTED : RR_UNCHANGED;
}

const char *baton_rollout_state_name(baton_rt_state_t s)
{
    switch (s) {
    case RT_PENDING:     return "pending";
    case RT_PUSHING:     return "pushing";
    case RT_COMMITTED:   return "committed";
    case RT_NOT_APPLIED: return "not applied";
    case RT_FAILED_LIVE: return "failed, new build serving";
    case RT_SKIPPED:     return "untouched";
    case RT_REVERTING:   return "reverting";
    case RT_REVERTED:    return "reverted";
    case RT_STUCK:       return "STUCK on the new build";
    }
    return "?";
}

const char *baton_rollout_outcome_name(baton_ro_outcome_t o)
{
    switch (o) {
    case RO_COMMITTED:   return "committed";
    case RO_REFUSED:     return "refused";
    case RO_ROLLED_BACK: return "rolled back";
    case RO_FAILED:      return "failed";
    case RO_UNHEALTHY:   return "unhealthy";
    }
    return "?";
}

static const char *paths_word(int n)
{
    return n == 1 ? "path" : "paths";
}

void baton_rollout_summary(const baton_rollout_t *r, char *buf, size_t len)
{
    int reverted = 0, untouched = 0, stuck = 0, committed = 0;
    for (int i = 0; i < r->n; i++) {
        switch (r->t[i].state) {
        case RT_REVERTED:    reverted++; break;
        case RT_SKIPPED:
        case RT_NOT_APPLIED: untouched++; break;
        case RT_STUCK:       stuck++; break;
        case RT_COMMITTED:   committed++; break;
        default: break;
        }
    }
    switch (baton_rollout_result(r)) {
    case RR_COMMITTED:
        snprintf(buf, len, "committed on %d %s", committed, paths_word(committed));
        break;
    case RR_UNCHANGED:
        snprintf(buf, len, "stopped; nothing changed");
        break;
    case RR_REVERTED:
        snprintf(buf, len, "stopped; %d %s reverted, %d untouched", reverted,
                 paths_word(reverted), untouched);
        break;
    case RR_MIXED: {
        size_t o = (size_t)snprintf(buf, len, "MIXED; %d %s still on the new build:", stuck,
                                    paths_word(stuck));
        for (int i = 0; i < r->n && o < len; i++)
            if (r->t[i].state == RT_STUCK)
                o += (size_t)snprintf(buf + o, len - o, " %s", r->t[i].path);
        break;
    }
    default:
        snprintf(buf, len, "running");
        break;
    }
}

int baton_rollout_exit_code(const baton_rollout_t *r)
{
    switch (baton_rollout_result(r)) {
    case RR_COMMITTED: return 0;
    case RR_UNCHANGED: return 2;
    case RR_REVERTED:  return 3;
    default:           return 5;
    }
}
