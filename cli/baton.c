/*
 * baton: command line for batond.
 *
 *   baton ls
 *   baton push PATH BINARY [--shadow-ops N] [--shadow-ms N] [--watch-ms N]
 *                          [--budget-us N] [--max-misses N]
 *                          [--no-shadow] [--relax-output] [--cover REG=LO..HI]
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pwd.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "../lib/proto.h"
#include "offline.h"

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

static int cmd_ls(int coid)
{
    bm_hdr_t m = { BM_LIST, 0, 0 };
    bm_list_reply_t r;
    if (MsgSend(coid, &m, sizeof m, &r, sizeof r) < 0) {
        fprintf(stderr, "baton: %s\n", strerror(errno));
        return 4;
    }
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
    if (argv[1][0] == '/') {
        strlcpy(m.binary, argv[1], sizeof m.binary);
    } else {
        char cwd[BATON_MAX_PATH];
        if (!getcwd(cwd, sizeof cwd))
            return 4;
        if ((size_t)snprintf(m.binary, sizeof m.binary, "%s/%s", cwd, argv[1]) >= sizeof m.binary) {
            fprintf(stderr, "baton push: path too long: %s/%s\n", cwd, argv[1]);
            return 4;
        }
    }
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--no-shadow"))              m.flags |= PUSH_NO_SHADOW;
        else if (!strcmp(a, "--relax-output"))      m.flags |= PUSH_RELAX_OUTPUT;
        else if (!strcmp(a, "--shadow-ops") && v)   { m.shadow_min = (uint32_t)atoi(v); i++; }
        else if (!strcmp(a, "--shadow-ms") && v)    { m.shadow_ms = (uint32_t)atoi(v); i++; }
        else if (!strcmp(a, "--watch-ms") && v)     { m.watch_ms = (uint32_t)atoi(v); i++; }
        else if (!strcmp(a, "--budget-us") && v)    { m.budget_us = (uint32_t)atoi(v); i++; }
        else if (!strcmp(a, "--max-misses") && v)   { m.max_violations = (uint32_t)atoi(v); i++; }
        else if (!strcmp(a, "--fault") && v)        { strlcpy(m.fault, v, sizeof m.fault); i++; }
        else if (!strcmp(a, "--cover") && v)        { strlcpy(m.cover, v, sizeof m.cover); i++; }
        else {
            fprintf(stderr, "baton push: unknown option %s\n", a);
            return 4;
        }
    }
    bm_push_reply_t r;
    if (MsgSend(coid, &m, sizeof m, &r, sizeof r) < 0) {
        fprintf(stderr, "baton: %s\n", strerror(errno));
        return 4;
    }
    if (r.status == -EPERM) {
        printf("baton push: refused %s: %s\n", argv[1], r.error);
        printf("result: refused\n");
        return 2;
    }
    if (r.status) {
        fprintf(stderr, "baton push: %s\n", r.error);
        return 4;
    }
    return follow(coid, r.push_id);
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
