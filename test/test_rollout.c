/*
 * Host tests for the staged-rollout planner (lib/rollout.c): every way a
 * rollout can end.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include "../lib/rollout.h"

extern int test_checks, test_failures;

#define CHECK(cond, ...) do {                                         \
    test_checks++;                                                    \
    if (!(cond)) {                                                    \
        test_failures++;                                              \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                 \
        printf(__VA_ARGS__);                                          \
        printf("\n");                                                 \
    }                                                                 \
} while (0)

static const char *const P2[] = { "/dev/motor0", "/dev/motor1" };
static const char *const P3[] = { "/dev/motor0", "/dev/motor1", "/dev/motor2" };
static const char *const F3[] = { "1.0.0", "1.0.0", "2.0.0" };

static void plan(baton_rollout_t *r, int n, int canary)
{
    char why[128] = "";
    int rc = baton_rollout_init(r, n == 2 ? P2 : P3, F3, n, canary, why, sizeof why);
    CHECK(rc == 0, "init: %s", why);
}

static void test_rollout_all_commit(void)
{
    printf("rollout: canary then the rest, all committed\n");
    baton_rollout_t r;
    plan(&r, 3, 1);
    baton_ra_t a = baton_rollout_next(&r);
    CHECK(a.kind == RA_PUSH && a.idx == 0 && a.canary, "first is the canary push: %d %d %d",
          a.kind, a.idx, a.canary);
    /* nothing new until the push is reported */
    baton_ra_t b = baton_rollout_next(&r);
    CHECK(b.kind == RA_DONE && b.idx == -1, "a second next() before the result must wait");
    CHECK(baton_rollout_result(&r) == RR_RUNNING, "running");
    baton_rollout_pushed(&r, 0, RO_COMMITTED, 1);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_PUSH && a.idx == 1 && !a.canary, "second, not a canary");
    baton_rollout_pushed(&r, 1, RO_COMMITTED, 1);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_PUSH && a.idx == 2, "third");
    baton_rollout_pushed(&r, 2, RO_COMMITTED, 1);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_DONE, "done");
    char s[160];
    baton_rollout_summary(&r, s, sizeof s);
    CHECK(baton_rollout_result(&r) == RR_COMMITTED && !strcmp(s, "committed on 3 paths") &&
          baton_rollout_exit_code(&r) == 0, "result: %s", s);
}

static void test_rollout_canary_refused(void)
{
    printf("rollout: canary refused in shadow, nothing else touched\n");
    baton_rollout_t r;
    plan(&r, 3, 1);
    baton_ra_t a = baton_rollout_next(&r);
    baton_rollout_pushed(&r, a.idx, RO_REFUSED, 0);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_DONE, "no revert, no further push: %d", a.kind);
    CHECK(r.t[1].state == RT_SKIPPED && r.t[2].state == RT_SKIPPED && r.t[0].state == RT_NOT_APPLIED,
          "states %d %d %d", r.t[0].state, r.t[1].state, r.t[2].state);
    char s[160];
    baton_rollout_summary(&r, s, sizeof s);
    CHECK(baton_rollout_result(&r) == RR_UNCHANGED && !strcmp(s, "stopped; nothing changed") &&
          baton_rollout_exit_code(&r) == 2 && r.failed_idx == 0, "result: %s", s);
}

static void test_rollout_second_refused(void)
{
    printf("rollout: canary committed, next refused: canary reverted\n");
    baton_rollout_t r;
    plan(&r, 2, 1);
    baton_ra_t a = baton_rollout_next(&r);
    baton_rollout_pushed(&r, a.idx, RO_COMMITTED, 1);
    a = baton_rollout_next(&r);
    baton_rollout_pushed(&r, a.idx, RO_REFUSED, 0);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_REVERT && a.idx == 0 && a.attempt == 1, "revert the canary: %d %d %d",
          a.kind, a.idx, a.attempt);
    CHECK(baton_rollout_result(&r) == RR_RUNNING, "still running while reverting");
    baton_rollout_reverted(&r, 0, 1);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_DONE, "done after the revert");
    char s[160];
    baton_rollout_summary(&r, s, sizeof s);
    CHECK(baton_rollout_result(&r) == RR_REVERTED &&
          !strcmp(s, "stopped; 1 path reverted, 1 untouched") && baton_rollout_exit_code(&r) == 3,
          "result: %s", s);
    CHECK(!strcmp(r.t[0].from_version, "1.0.0"), "from version kept");
}

static void test_rollout_revert_order_and_live_failure(void)
{
    printf("rollout: third fails with the new build serving: all three reverted, newest first\n");
    baton_rollout_t r;
    plan(&r, 3, 1);
    for (int i = 0; i < 2; i++) {
        baton_ra_t a = baton_rollout_next(&r);
        baton_rollout_pushed(&r, a.idx, RO_COMMITTED, 1);
    }
    baton_ra_t a = baton_rollout_next(&r);
    baton_rollout_pushed(&r, a.idx, RO_UNHEALTHY, 1);
    int order[3], k = 0;
    while ((a = baton_rollout_next(&r)).kind == RA_REVERT && k < 3) {
        order[k++] = a.idx;
        baton_rollout_reverted(&r, a.idx, 1);
    }
    CHECK(k == 3 && order[0] == 2 && order[1] == 1 && order[2] == 0, "order %d %d %d (k %d)",
          order[0], order[1], order[2], k);
    char s[160];
    baton_rollout_summary(&r, s, sizeof s);
    CHECK(baton_rollout_result(&r) == RR_REVERTED && !strcmp(s, "stopped; 3 paths reverted, 0 untouched"),
          "result: %s", s);
}

static void test_rollout_revert_retry_and_stuck(void)
{
    printf("rollout: a revert that fails is retried, then reported stuck (mixed)\n");
    baton_rollout_t r;
    plan(&r, 3, 2);
    baton_ra_t a = baton_rollout_next(&r);
    CHECK(a.canary, "first canary");
    baton_rollout_pushed(&r, a.idx, RO_COMMITTED, 1);
    a = baton_rollout_next(&r);
    CHECK(a.canary && a.idx == 1, "two canaries");
    baton_rollout_pushed(&r, a.idx, RO_COMMITTED, 1);
    a = baton_rollout_next(&r);
    CHECK(!a.canary && a.idx == 2, "third is not a canary");
    baton_rollout_pushed(&r, a.idx, RO_ROLLED_BACK, 0);
    /* idx 1: fails twice -> stuck; idx 0: fails once then works */
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_REVERT && a.idx == 1 && a.attempt == 1, "revert 1 first");
    baton_rollout_reverted(&r, 1, 0);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_REVERT && a.idx == 1 && a.attempt == 2, "retry 1: %d %d", a.idx, a.attempt);
    baton_rollout_reverted(&r, 1, 0);
    CHECK(r.t[1].state == RT_STUCK, "1 stuck after %d attempts", BATON_ROLLOUT_RETRIES);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_REVERT && a.idx == 0 && a.attempt == 1, "then 0");
    baton_rollout_reverted(&r, 0, 0);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_REVERT && a.idx == 0 && a.attempt == 2, "retry 0");
    baton_rollout_reverted(&r, 0, 1);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_DONE, "done");
    char s[160];
    baton_rollout_summary(&r, s, sizeof s);
    CHECK(baton_rollout_result(&r) == RR_MIXED && baton_rollout_exit_code(&r) == 5 &&
          !strcmp(s, "MIXED; 1 path still on the new build: /dev/motor1"), "result: %s", s);
}

static void test_rollout_failed_states(void)
{
    printf("rollout: batond 'failed' with the old build serving needs no revert\n");
    baton_rollout_t r;
    plan(&r, 2, 1);
    baton_ra_t a = baton_rollout_next(&r);
    baton_rollout_pushed(&r, a.idx, RO_FAILED, 0);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_DONE && baton_rollout_result(&r) == RR_UNCHANGED, "unchanged");

    printf("rollout: canary 'failed' with the new build serving is reverted\n");
    plan(&r, 2, 1);
    a = baton_rollout_next(&r);
    baton_rollout_pushed(&r, a.idx, RO_FAILED, 1);
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_REVERT && a.idx == 0, "revert the failed canary");
    /* results for the wrong index or twice are ignored */
    baton_rollout_reverted(&r, 1, 1);
    baton_rollout_pushed(&r, 0, RO_COMMITTED, 1);
    CHECK(r.t[0].state == RT_REVERTING && r.t[1].state == RT_SKIPPED, "stray results ignored");
    baton_rollout_reverted(&r, 0, 1);
    CHECK(baton_rollout_result(&r) == RR_REVERTED, "reverted");
}

static void test_rollout_abort(void)
{
    printf("rollout: operator stops it after the canary: canary reverted\n");
    baton_rollout_t r;
    plan(&r, 3, 1);
    baton_ra_t a = baton_rollout_next(&r);
    baton_rollout_pushed(&r, a.idx, RO_COMMITTED, 1);
    baton_rollout_abort(&r);
    baton_rollout_abort(&r);            /* twice is harmless */
    a = baton_rollout_next(&r);
    CHECK(a.kind == RA_REVERT && a.idx == 0, "revert the canary after an abort");
    baton_rollout_reverted(&r, 0, 1);
    char s[160];
    baton_rollout_summary(&r, s, sizeof s);
    CHECK(baton_rollout_result(&r) == RR_REVERTED && r.failed_idx == -1 &&
          !strcmp(s, "stopped; 1 path reverted, 2 untouched"), "result: %s", s);
}

static void test_rollout_bad_plans(void)
{
    printf("rollout: unusable plans are refused\n");
    baton_rollout_t r;
    char why[128];
    const char *const dup[] = { "/dev/motor0", "/dev/motor0" };
    const char *const empty[] = { "/dev/motor0", "" };
    const char *const many[9] = { "/a", "/b", "/c", "/d", "/e", "/f", "/g", "/h", "/i" };
    CHECK(baton_rollout_init(&r, dup, NULL, 2, 1, why, sizeof why) == -1 && strstr(why, "twice"),
          "duplicate: %s", why);
    CHECK(baton_rollout_init(&r, empty, NULL, 2, 1, why, sizeof why) == -1, "empty path accepted");
    CHECK(baton_rollout_init(&r, P2, NULL, 0, 1, why, sizeof why) == -1, "no paths accepted");
    CHECK(baton_rollout_init(&r, many, NULL, 9, 1, why, sizeof why) == -1 && strstr(why, "at most"),
          "too many: %s", why);
    CHECK(baton_rollout_init(&r, P2, NULL, 2, 0, why, sizeof why) == -1 &&
          baton_rollout_init(&r, P2, NULL, 2, 3, why, sizeof why) == -1, "canary out of range");
    CHECK(baton_rollout_init(&r, P2, NULL, 2, 2, why, sizeof why) == 0 && !r.t[1].from_version[0],
          "all canaries, no versions");
}

void test_rollout(void)
{
    test_rollout_all_commit();
    test_rollout_canary_refused();
    test_rollout_second_refused();
    test_rollout_revert_order_and_live_failure();
    test_rollout_revert_retry_and_stuck();
    test_rollout_failed_states();
    test_rollout_abort();
    test_rollout_bad_plans();
}
