/*
 * baton: command line for batond.
 *
 *   baton ls
 *   baton push PATH BINARY [--shadow-ops N] [--shadow-ms N] [--watch-ms N]
 *                          [--budget-us N] [--max-misses N]
 *                          [--no-shadow] [--relax-output] [--cover REG=LO..HI]
 *   baton rollout BINARY PATH... [--canary N] [--bake-ms N] [--revert-to BIN]
 *                          [--health CMD] [push options]
 *                                   push one build to several paths: the first
 *                                   N (canary, default 1) watched for --bake-ms
 *                                   (default 10000), then the rest one at a
 *                                   time. The first push that does not end
 *                                   committed (and healthy, with --health)
 *                                   stops it, and every changed path is pushed
 *                                   back to the build it ran before. Exit 0
 *                                   committed, 2 stopped with nothing changed,
 *                                   3 stopped and reverted, 5 mixed.
 *   baton log                       follow every event
 *   baton incidents                 refused and rolled-back pushes, newest last
 *   baton replay ID [--with BIN]    run the pushed build (or BIN) against the
 *                                   incident's flight recording; reproduces
 *                                   the divergence offline (exit 0 clean,
 *                                   2 diverged)
 *   baton note KIND TEXT            add a line to the audit log (scripts)
 *   baton audit verify [FILE]       walk the hash-chained audit log and
 *                                   compare its end with batond's head
 *   baton keygen | sign | verify | policy check    see cli/offline.c
 *
 * Options a push leaves out come from the policy file
 * (/etc/baton/policy.conf), which also sets the limits a push may ask for.
 *
 * Chaos tests only (batond -F): push ... --fault SPEC, where SPEC is
 * in.<step>:<kill|exit|stall=MS> or out.<step>:..., see target/chaos.sh.
 *
 * `push` blocks until the upgrade is committed, refused or rolled back and
 * exits 0, 2, 3 (or 4 on failure), so scripts and CI can gate on it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pwd.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "../lib/proto.h"
#include "../lib/rollout.h"
#include "../lib/trust.h"
#include "offline.h"

static volatile sig_atomic_t interrupted;
static void on_interrupt(int sig)
{
    (void)sig;
    interrupted = 1;
}

static int connect_batond(void)
{
    int coid = name_open(BATOND_NAME, 0);
    if (coid < 0) {
        fprintf(stderr, "baton: batond is not running (%s)\n", strerror(errno));
        exit(4);
    }
    return coid;
}

static void print_event(const bm_event_t *e)
{
    printf("%6u.%03u  %s\n", e->t_ms / 1000, e->t_ms % 1000, e->text);
    fflush(stdout);
}

static int follow(int coid, uint32_t push_id)
{
    bm_wait_t w = { { BM_WAIT, 0, 0 }, push_id, 0 };
    for (;;) {
        bm_wait_reply_t r;
        if (MsgSend(coid, &w, sizeof w, &r, sizeof r) < 0) {
            if (errno == EINTR)
                continue;           /* rollout: finish following this push */
            fprintf(stderr, "baton: %s\n", strerror(errno));
            return 4;
        }
        for (uint32_t i = 0; i < r.nevents; i++)
            print_event(&r.ev[i]);
        w.since = r.next;
        if (push_id && r.outcome != PUSH_RUNNING && r.nevents == 0) {
            switch (r.outcome) {
            case PUSH_COMMITTED:   printf("result: committed\n");   return 0;
            case PUSH_REFUSED:     printf("result: refused\n");     return 2;
            case PUSH_ROLLED_BACK: printf("result: rolled back\n"); return 3;
            default:               printf("result: failed\n");      return 4;
            }
        }
    }
}

static int get_list(int coid, bm_list_reply_t *r)
{
    bm_hdr_t m = { BM_LIST, 0, 0 };
    while (MsgSend(coid, &m, sizeof m, r, sizeof *r) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "baton: %s\n", strerror(errno));
            return -1;
        }
    }
    return 0;
}

static int cmd_ls(int coid)
{
    bm_list_reply_t r;
    if (get_list(coid, &r))
        return 4;
    static const char *roles[] = { "?", "owner", "standby", "incoming", "relay" };
    printf("%-16s %-8s %-14s %-8s %-9s %s\n", "PATH", "DRIVER", "VERSION", "PID", "ROLE", "USER");
    for (uint32_t i = 0; i < r.n; i++) {
        struct passwd *pw = r.e[i].uid >= 0 ? getpwuid((uid_t)r.e[i].uid) : NULL;
        char u[32];
        if (pw)
            strlcpy(u, pw->pw_name, sizeof u);
        else
            snprintf(u, sizeof u, "%d", r.e[i].uid);
        printf("%-16s %-8s %-14s %-8d %-9s %s\n", r.e[i].path, r.e[i].driver, r.e[i].version,
               r.e[i].pid, roles[r.e[i].role <= 4 ? r.e[i].role : 0], u);
    }
    return 0;
}

/* BINARY as an absolute path (batond starts it from its own cwd) */
static int abs_binary(const char *bin, char *out, size_t cap)
{
    if (bin[0] == '/') {
        if (strlcpy(out, bin, cap) < cap)
            return 0;
    } else {
        char cwd[BATON_MAX_PATH];
        if (!getcwd(cwd, sizeof cwd))
            return -1;
        if ((size_t)snprintf(out, cap, "%s/%s", cwd, bin) < cap)
            return 0;
    }
    fprintf(stderr, "baton: path too long: %s\n", bin);
    return -1;
}

/* One push option at argv[i]: the number of arguments it used, 0 if it is
 * not a push option. */
static int push_opt(bm_push_t *m, int argc, char **argv, int i)
{
    const char *a = argv[i];
    const char *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!strcmp(a, "--no-shadow"))              { m->flags |= PUSH_NO_SHADOW; return 1; }
    if (!strcmp(a, "--relax-output"))           { m->flags |= PUSH_RELAX_OUTPUT; return 1; }
    if (!v)
        return 0;
    if (!strcmp(a, "--shadow-ops"))             m->shadow_min = (uint32_t)atoi(v);
    else if (!strcmp(a, "--shadow-ms"))         m->shadow_ms = (uint32_t)atoi(v);
    else if (!strcmp(a, "--watch-ms"))          m->watch_ms = (uint32_t)atoi(v);
    else if (!strcmp(a, "--budget-us"))         m->budget_us = (uint32_t)atoi(v);
    else if (!strcmp(a, "--max-misses"))        m->max_violations = (uint32_t)atoi(v);
    else if (!strcmp(a, "--fault"))             strlcpy(m->fault, v, sizeof m->fault);
    else if (!strcmp(a, "--cover"))             strlcpy(m->cover, v, sizeof m->cover);
    else
        return 0;
    return 2;
}

/* Send one push and follow it to the end: 0 committed, 2 refused,
 * 3 rolled back, 4 failed. */
static int run_push(int coid, bm_push_t *m)
{
    bm_push_reply_t r;
    while (MsgSend(coid, m, sizeof *m, &r, sizeof r) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "baton: %s\n", strerror(errno));
            return 4;
        }
    }
    if (r.status == -EPERM) {
        printf("baton push: refused %s: %s\n", m->binary, r.error);
        printf("result: refused\n");
        return 2;
    }
    if (r.status) {
        fprintf(stderr, "baton push: %s\n", r.error);
        return 4;
    }
    return follow(coid, r.push_id);
}

static int cmd_push(int coid, int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: baton push PATH BINARY [options]\n");
        return 4;
    }
    bm_push_t m;
    memset(&m, 0, sizeof m);
    m.hdr.type = BM_PUSH;
    strlcpy(m.path, argv[0], sizeof m.path);
    if (abs_binary(argv[1], m.binary, sizeof m.binary))
        return 4;
    for (int i = 2; i < argc; i++) {
        int used = push_opt(&m, argc, argv, i);
        if (!used) {
            fprintf(stderr, "baton push: unknown option %s\n", argv[i]);
            return 4;
        }
        i += used - 1;
    }
    return run_push(coid, &m);
}

/* ------------------------------------------------------------- rollout */

static int note(int coid, const char *kind, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* An audit-log line (and a dashboard event); the rollout's own record. */
static int note(int coid, const char *kind, const char *fmt, ...)
{
    bm_note_t n;
    memset(&n, 0, sizeof n);
    n.hdr.type = BM_NOTE;
    strlcpy(n.kind, kind, sizeof n.kind);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(n.text, sizeof n.text, fmt, ap);
    va_end(ap);
    printf("== %s\n", n.text);
    fflush(stdout);
    while (MsgSend(coid, &n, sizeof n, NULL, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "baton: audit note refused: %s\n", strerror(errno));
            return -1;
        }
    }
    return 0;
}

static const bm_list_entry_t *find_role(const bm_list_reply_t *l, const char *path, uint32_t role,
                                        int *count)
{
    const bm_list_entry_t *e = NULL;
    int n = 0;
    for (uint32_t i = 0; i < l->n; i++)
        if (l->e[i].role == role && !strcmp(l->e[i].path, path)) {
            e = &l->e[i];
            n++;
        }
    if (count)
        *count = n;
    return e;
}

static char *read_text(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap + 1);
    ssize_t n;
    while (buf && (n = read(fd, buf + len, cap - len)) > 0) {
        len += (size_t)n;
        if (len == cap) {
            char *b = cap < (1u << 20) ? realloc(buf, cap * 2 + 1) : NULL;
            if (!b) {
                free(buf);
                buf = NULL;
                break;
            }
            buf = b;
            cap *= 2;
        }
    }
    close(fd);
    if (buf)
        buf[len] = 0;
    return buf;
}

/* "motor-2.1.0" -> "2.1.0" for a driver named "motor"; else the basename */
static const char *build_label(const char *binary, const char *driver)
{
    const char *b = strrchr(binary, '/');
    b = b ? b + 1 : binary;
    size_t dl = strlen(driver);
    if (dl && !strncmp(b, driver, dl) && b[dl] == '-' && b[dl + 1])
        return b + dl + 1;
    return b;
}

static void usage_rollout(void)
{
    fprintf(stderr, "usage: baton rollout BINARY PATH... [--canary N] [--bake-ms MS]\n"
                    "                     [--revert-to BINARY] [--health CMD] [push options]\n");
}

static int cmd_rollout(int coid, int argc, char **argv)
{
    if (argc < 2) {
        usage_rollout();
        return 4;
    }
    bm_push_t base;
    memset(&base, 0, sizeof base);
    base.hdr.type = BM_PUSH;
    if (abs_binary(argv[0], base.binary, sizeof base.binary))
        return 4;
    if (access(base.binary, X_OK)) {
        fprintf(stderr, "baton rollout: %s: %s\n", base.binary, strerror(errno));
        return 4;
    }
    const char *paths[BATON_ROLLOUT_MAX + 1];
    int npaths = 0, canary = 1;
    uint32_t bake_ms = 10000;
    const char *revert_to = NULL, *health = NULL;
    int i = 1;
    for (; i < argc && argv[i][0] != '-'; i++) {
        if (npaths > BATON_ROLLOUT_MAX) {
            fprintf(stderr, "baton rollout: at most %d paths\n", BATON_ROLLOUT_MAX);
            return 4;
        }
        paths[npaths++] = argv[i];
    }
    for (; i < argc; i++) {
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(argv[i], "--canary") && v)          { canary = atoi(v); i++; }
        else if (!strcmp(argv[i], "--bake-ms") && v)    { bake_ms = (uint32_t)atoi(v); i++; }
        else if (!strcmp(argv[i], "--revert-to") && v)  { revert_to = v; i++; }
        else if (!strcmp(argv[i], "--health") && v)     { health = v; i++; }
        else {
            int used = push_opt(&base, argc, argv, i);
            if (!used) {
                fprintf(stderr, "baton rollout: unknown option %s\n", argv[i]);
                usage_rollout();
                return 4;
            }
            i += used - 1;
        }
    }
    if (base.fault[0]) {
        fprintf(stderr, "baton rollout: --fault is for single pushes (chaos tests)\n");
        return 4;
    }

    /* Preflight: every path has exactly one owner, nothing in flight, all
     * run the same driver, and there is a build to go back to. A rollout
     * that could not be undone is not started. */
    bm_list_reply_t l;
    if (get_list(coid, &l))
        return 4;
    const char *from[BATON_ROLLOUT_MAX];
    char revert_bin[BATON_ROLLOUT_MAX][BATON_MAX_PATH];
    int32_t owner_pid[BATON_ROLLOUT_MAX];
    char driver[32] = "";
    for (int k = 0; k < npaths; k++) {
        int owners, busy1, busy2;
        const bm_list_entry_t *o = find_role(&l, paths[k], LIST_OWNER, &owners);
        find_role(&l, paths[k], LIST_STANDBY, &busy1);
        find_role(&l, paths[k], LIST_INCOMING, &busy2);
        if (owners != 1) {
            fprintf(stderr, "baton rollout: %s has %d owners; nothing pushed\n", paths[k], owners);
            return 4;
        }
        if (busy1 || busy2) {
            fprintf(stderr, "baton rollout: an upgrade of %s is in progress; nothing pushed\n",
                    paths[k]);
            return 4;
        }
        if (!driver[0])
            strlcpy(driver, o->driver, sizeof driver);
        else if (strcmp(driver, o->driver)) {
            fprintf(stderr, "baton rollout: %s runs %s, %s runs %s; one driver per rollout\n",
                    paths[0], driver, paths[k], o->driver);
            return 4;
        }
        from[k] = o->version;
        owner_pid[k] = o->pid;
        if (revert_to) {
            if (abs_binary(revert_to, revert_bin[k], sizeof revert_bin[k]))
                return 4;
        } else {
            /* the build it runs now, next to the new one: DIR/DRIVER-VERSION */
            const char *slash = strrchr(base.binary, '/');
            int dl = (int)(slash - base.binary);
            if ((size_t)snprintf(revert_bin[k], sizeof revert_bin[k], "%.*s/%s-%s", dl, base.binary,
                                 o->driver, o->version) >= sizeof revert_bin[k])
                return 4;
        }
        if (access(revert_bin[k], X_OK)) {
            fprintf(stderr, "baton rollout: no way back for %s (%s %s): %s: %s\n"
                            "               pass --revert-to BINARY; nothing pushed\n",
                    paths[k], o->driver, o->version, revert_bin[k], strerror(errno));
            return 4;
        }
    }
    baton_rollout_t ro;
    char why[160];
    if (baton_rollout_init(&ro, paths, from, npaths, canary, why, sizeof why)) {
        fprintf(stderr, "baton rollout: %s\n", why);
        return 4;
    }

    /* reverts take the quickest route the policy allows: they go back to
     * the build that ran before */
    baton_policy_t pol;
    baton_policy_defaults(&pol);
    char *pt = read_text(BATON_POLICY_FILE);
    if (pt) {
        char perr[200];
        if (baton_policy_parse(&pol, pt, perr, sizeof perr))
            baton_policy_defaults(&pol);    /* batond will refuse anyway */
        free(pt);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_interrupt;   /* no SA_RESTART: we see EINTR */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    const char *label = build_label(base.binary, driver);
    {
        char list[200];
        size_t o = 0;
        for (int k = 0; k < npaths && o < sizeof list; k++)
            o += (size_t)snprintf(list + o, sizeof list - o, "%s%s%s", k ? ", " : "", paths[k],
                                  k < canary ? " (canary)" : "");
        if (note(coid, "rollout", "rollout plan %s: %s", label, list))
            return 4;
    }

    for (;;) {
        if (interrupted && !ro.stopped) {
            printf("== interrupted: stopping the rollout\n");
            baton_rollout_abort(&ro);
        }
        baton_ra_t a = baton_rollout_next(&ro);
        if (a.kind == RA_DONE)
            break;
        baton_rt_t *t = &ro.t[a.idx];
        bm_push_t m = base;
        strlcpy(m.path, t->path, sizeof m.path);
        if (a.kind == RA_PUSH) {
            baton_rule_t rule;
            baton_policy_for(&pol, t->path, &rule);
            uint32_t watch = m.watch_ms ? m.watch_ms : rule.watch_ms;
            if (a.canary && watch < bake_ms)
                watch = bake_ms;
            m.watch_ms = watch;
            note(coid, "rollout", "rollout push %s %s: %swatch %u ms", t->path, label,
                 a.canary ? "canary, " : "", watch);
            int rc = run_push(coid, &m);
            baton_ro_outcome_t out = rc == 0 ? RO_COMMITTED : rc == 2 ? RO_REFUSED :
                                     rc == 3 ? RO_ROLLED_BACK : RO_FAILED;
            if (out == RO_COMMITTED && health) {
                char cmd[600];
                snprintf(cmd, sizeof cmd, "BATON_PATH='%s' %s", t->path, health);
                int hs = system(cmd);
                if (hs != 0) {
                    printf("== health check failed on %s (status %d)\n", t->path, hs);
                    out = RO_UNHEALTHY;
                }
            }
            /* which build serves now? only the new one has a new pid */
            int new_serving = out == RO_COMMITTED || out == RO_UNHEALTHY;
            if (!new_serving && get_list(coid, &l) == 0) {
                int owners;
                const bm_list_entry_t *o = find_role(&l, t->path, LIST_OWNER, &owners);
                new_serving = !o || o->pid != owner_pid[a.idx];
            }
            baton_rollout_pushed(&ro, a.idx, out, new_serving);
            if (out == RO_COMMITTED) {
                note(coid, "rollout", "rollout ok %s %s: committed", t->path, label);
            } else {
                int back = 0;
                for (int k = 0; k < ro.n; k++)
                    back += ro.t[k].state == RT_COMMITTED || ro.t[k].state == RT_FAILED_LIVE;
                note(coid, "rollout", "rollout fail %s %s: %s; reverting %d %s", t->path, label,
                     baton_rollout_outcome_name(out), back, back == 1 ? "path" : "paths");
            }
        } else {
            baton_rule_t rule;
            baton_policy_for(&pol, t->path, &rule);
            memset(&m, 0, sizeof m);
            m.hdr.type = BM_PUSH;
            strlcpy(m.path, t->path, sizeof m.path);
            strlcpy(m.binary, revert_bin[a.idx], sizeof m.binary);
            m.shadow_min = rule.min_shadow_ops;
            m.watch_ms = rule.min_watch_ms;
            m.budget_us = rule.max_budget_us;
            note(coid, "rollout", "rollout revert %s %s: from %s%s", t->path, t->from_version, label,
                 a.attempt > 1 ? " (second attempt)" : "");
            int rc = run_push(coid, &m);
            baton_rollout_reverted(&ro, a.idx, rc == 0);
            if (rc == 0)
                note(coid, "rollout", "rollout reverted %s %s", t->path, t->from_version);
            else if (ro.t[a.idx].state == RT_STUCK)
                note(coid, "rollout", "rollout stuck %s %s: revert failed", t->path, label);
        }
    }

    char sum[160];
    baton_rollout_summary(&ro, sum, sizeof sum);
    note(coid, "rollout", "rollout done %s: %s", label, sum);
    printf("\n%-16s %-12s %s\n", "PATH", "WAS", "NOW");
    for (int k = 0; k < ro.n; k++)
        printf("%-16s %-12s %s\n", ro.t[k].path, ro.t[k].from_version,
               baton_rollout_state_name(ro.t[k].state));
    printf("result: %s\n", sum);
    return baton_rollout_exit_code(&ro);
}

/* Walk the log, then compare where it ends with where batond says it ends:
 * the chain alone cannot show records cut off the end. */
static int cmd_audit(int argc, char **argv)
{
    if (argc < 1 || strcmp(argv[0], "verify")) {
        fprintf(stderr, "usage: baton audit verify [FILE]\n");
        return 4;
    }
    const char *path = argc > 1 ? argv[1] : BATON_AUDIT_FILE;
    baton_audit_check_t c;
    int rc = baton_audit_verify_file(path, &c, 1);
    if (rc)
        return rc;
    char hx[65], live[65];
    baton_hex(hx, c.head, 32);
    int coid = name_open(BATOND_NAME, 0);
    bm_hdr_t m = { BM_AUDIT, 0, 0 };
    bm_audit_reply_t r;
    if (coid < 0 || MsgSend(coid, &m, sizeof m, &r, sizeof r) < 0) {
        printf("intact   %s: %u records, seq %u, head %.16s (batond not running: end not compared)\n",
               path, c.records, c.last_seq, hx);
        return 0;
    }
    baton_hex(live, r.head, 32);
    if (r.seq != c.last_seq || memcmp(r.head, c.head, 32)) {
        printf("BROKEN   %s ends at seq %u (%.16s) but batond wrote up to seq %u (%.16s):\n"
               "         records were cut off the end%s\n", path, c.last_seq, hx, r.seq, live,
               strcmp(path, r.path) ? " (or this copy is older than the log)" : "");
        return 2;
    }
    printf("intact   %s: %u records, seq %u, head %.16s = batond's head\n", path, c.records,
           c.last_seq, hx);
    printf("         at start batond found: %s\n", r.opened);
    return 0;
}

/* Replay needs the driver's own code, so run the build itself with
 * --replay: the one that was pushed, or another (a fix) with --with. It
 * maps no device and needs no root. */
static int cmd_replay(int argc, char **argv)
{
    if (argc < 1) {
        fprintf(stderr, "usage: baton replay ID|DIR [--with BINARY]\n");
        return 4;
    }
    char dir[BATON_MAX_PATH], bin[BATON_MAX_PATH] = "";
    baton_incident_path(argv[0], dir, sizeof dir);
    if (argc >= 3 && !strcmp(argv[1], "--with"))
        strlcpy(bin, argv[2], sizeof bin);
    else if (baton_incident_field(dir, "binary", bin, sizeof bin)) {
        fprintf(stderr, "baton replay: %s/incident.txt: no binary recorded\n", dir);
        return 4;
    }
    if (access(bin, X_OK)) {
        fprintf(stderr, "baton replay: %s: %s (name another build with --with)\n", bin, strerror(errno));
        return 4;
    }
    printf("incident   %s\n", dir);
    fflush(stdout);
    char *args[] = { bin, "--replay", dir, NULL };
    execv(bin, args);
    fprintf(stderr, "baton replay: %s: %s\n", bin, strerror(errno));
    return 4;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: baton ls | push PATH BINARY [options] | log | note KIND TEXT\n"
                        "             | rollout BINARY PATH... [--canary N] [--bake-ms MS] [...]\n"
                        "             | audit verify [FILE] | keygen DIR NAME | sign KEYFILE BINARY...\n"
                        "             | verify [-k DIR] BINARY... | policy check [FILE]\n"
                        "             | incidents [DIR] | replay ID [--with BINARY]\n");
        return 4;
    }
    int off = baton_offline(argc, argv);
    if (off >= 0)
        return off;
    if (!strcmp(argv[1], "audit"))
        return cmd_audit(argc - 2, argv + 2);
    if (!strcmp(argv[1], "replay"))
        return cmd_replay(argc - 2, argv + 2);
    int coid = connect_batond();
    if (!strcmp(argv[1], "ls"))
        return cmd_ls(coid);
    if (!strcmp(argv[1], "push"))
        return cmd_push(coid, argc - 2, argv + 2);
    if (!strcmp(argv[1], "rollout"))
        return cmd_rollout(coid, argc - 2, argv + 2);
    if (!strcmp(argv[1], "log"))
        return follow(coid, 0);
    if (!strcmp(argv[1], "note") && argc >= 4) {
        bm_note_t n;
        memset(&n, 0, sizeof n);
        n.hdr.type = BM_NOTE;
        strlcpy(n.kind, argv[2], sizeof n.kind);
        strlcpy(n.text, argv[3], sizeof n.text);
        if (MsgSend(coid, &n, sizeof n, NULL, 0) < 0) {
            fprintf(stderr, "baton note: %s\n", strerror(errno));
            return 4;
        }
        return 0;
    }
    fprintf(stderr, "baton: unknown command %s\n", argv[1]);
    return 4;
}
