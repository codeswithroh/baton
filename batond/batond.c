/*
 * batond: runs live upgrades of libbaton drivers on QNX 8.0.
 *
 *   PUSH      spawn the new build with --takeover pointing at the running one
 *   SHADOW    the new build replays live traffic; batond decides GO / ABORT
 *   CUTOVER   the new build owns the pathname; the old one is standby
 *   WATCH     budget misses (pulses) or a crash roll everything back
 *   COMMIT    after the watch window the old build retires
 *
 * Single receive loop on /dev/name/local/batond. Clients waiting for push
 * events are answered later (reply-driven blocking). Child exits and the
 * 10 ms tick arrive as pulses, so nothing here ever polls. Every decision is
 * written to slog2 (buffer set "batond") as an audit trail.
 *
 * usage: batond [-t HOST:PORT] [-F] [-v]
 *   -t  send events as UDP JSON lines (dashboard)
 *   -F  allow fault injection (chaos tests); never on a production system
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "../lib/proto.h"

extern char **environ;

/* ----------------------------------------------------------- registry */

enum { E_OWNER = LIST_OWNER, E_STANDBY = LIST_STANDBY, E_INCOMING = LIST_INCOMING,
       E_RELAY = LIST_RELAY };

typedef struct entry {
    int      used;
    int      role;
    pid_t    pid;
    int      scoid;         /* its connection to us: a disconnect means it died */
    uint32_t abi;
    char     path[BATON_MAX_PATH];
    char     name[BATON_MAX_NAME];
    char     driver[32];
    char     version[32];
    char     devargs[256];
} entry_t;

#define MAX_ENTRIES 32
static entry_t reg[MAX_ENTRIES];

static entry_t *reg_find_pid(pid_t pid)
{
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (reg[i].used && reg[i].pid == pid)
            return &reg[i];
    return NULL;
}

static entry_t *reg_find_scoid(int scoid)
{
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (reg[i].used && reg[i].scoid == scoid)
            return &reg[i];
    return NULL;
}

static entry_t *reg_find_role(const char *path, int role)
{
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (reg[i].used && reg[i].role == role && !strcmp(reg[i].path, path))
            return &reg[i];
    return NULL;
}

static entry_t *reg_alloc(void)
{
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (!reg[i].used) {
            memset(&reg[i], 0, sizeof reg[i]);
            reg[i].used = 1;
            return &reg[i];
        }
    return NULL;
}

/* -------------------------------------------------------------- pushes */

/* RECOVER: the incoming build died before it reported cutover; batond asks
 * the outgoing build to resume until it answers (it may have handed over) */
enum pstate { P_SPAWNED = 1, P_SHADOW, P_WATCH, P_RECOVER, P_DONE };

/* After GO the handoff must report cutover within this time, or the
 * incoming build is killed, which unblocks the outgoing one. */
#define HANDOFF_DEADLINE_MS 500
/* An incoming build that stops reporting during shadow is killed. */
#define REPORT_TIMEOUT_MS   2000

typedef struct push {
    int         used;
    uint32_t    id;
    enum pstate st;
    uint32_t    outcome;
    bm_push_t   req;
    pid_t       incoming;
    pid_t       outgoing;
    char        in_version[32], out_version[32];
    uint64_t    t_start, t_shadow, t_cutover, t_last_report, t_last_progress;
    uint64_t    t_go, t_recover;
    uint64_t    replayed, diverged;
    uint32_t    violations;
    uint32_t    worst_us;
    int         owner_lost;     /* outgoing died during shadow: promote */
    char        out_name[BATON_MAX_NAME];
} push_t;

#define MAX_PUSHES 16
static push_t pushes[MAX_PUSHES];
static uint32_t next_push = 1;

static push_t *push_find(uint32_t id)
{
    for (int i = 0; i < MAX_PUSHES; i++)
        if (pushes[i].used && pushes[i].id == id)
            return &pushes[i];
    return NULL;
}

static push_t *push_by_incoming(pid_t pid)
{
    for (int i = 0; i < MAX_PUSHES; i++)
        if (pushes[i].used && pushes[i].incoming == pid && pushes[i].st != P_DONE)
            return &pushes[i];
    return NULL;
}

static push_t *push_active_on(const char *path)
{
    for (int i = 0; i < MAX_PUSHES; i++)
        if (pushes[i].used && pushes[i].st != P_DONE && !strcmp(pushes[i].req.path, path))
            return &pushes[i];
    return NULL;
}

static push_t *push_alloc(void)
{
    push_t *oldest = NULL;
    for (int i = 0; i < MAX_PUSHES; i++) {
        if (!pushes[i].used)
            return &pushes[i];
        if (pushes[i].st == P_DONE && (!oldest || pushes[i].id < oldest->id))
            oldest = &pushes[i];
    }
    return oldest;
}

/* ------------------------------------------------------------- events */

#define MAX_EVENTS 512
static bm_event_t events[MAX_EVENTS];
static uint32_t   next_event = 1;

typedef struct waiter {
    int      rcvid;
    uint32_t push_id;
    uint32_t since;
} waiter_t;
#define MAX_WAITERS 16
static waiter_t waiters[MAX_WAITERS];
static int nwaiters;

static uint64_t t0_ms;
static int verbose;
static int chaos_ok;
static slog2_buffer_t audit;
static int udp = -1;
static struct sockaddr_in udp_to;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void json_escape(char *dst, size_t cap, const char *src)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 2 < cap; i++) {
        char c = src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = c;
        } else if ((unsigned char)c >= 0x20) {
            dst[j++] = c;
        }
    }
    dst[j] = 0;
}

static void udp_send(const char *line)
{
    if (udp < 0)
        return;
    sendto(udp, line, strlen(line), 0, (struct sockaddr *)&udp_to, sizeof udp_to);
}

static void answer_waiters(void);

/* kind is a short tag the dashboard uses for colour: spawn, shadow, refused,
 * cutover, budget, rollback, commit, error, info */
static void emit(push_t *p, const char *kind, const char *fmt, ...)
{
    bm_event_t *e = &events[next_event % MAX_EVENTS];
    e->seq = next_event++;
    e->push_id = p ? p->id : 0;
    e->t_ms = (uint32_t)(mono_ms() - t0_ms);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->text, sizeof e->text, fmt, ap);
    va_end(ap);

    fprintf(stderr, "[batond] push %u: %s\n", e->push_id, e->text);
    if (audit)
        slog2f(audit, 0, SLOG2_INFO, "push %u [%s] %s", e->push_id, kind, e->text);

    char esc[2 * BM_EVENT_TEXT];
    json_escape(esc, sizeof esc, e->text);
    char line[512];
    snprintf(line, sizeof line,
             "{\"src\":\"batond\",\"type\":\"event\",\"t\":%u,\"push\":%u,\"kind\":\"%s\",\"text\":\"%s\"}\n",
             e->t_ms, e->push_id, kind, esc);
    udp_send(line);
    answer_waiters();
}

static void send_registry(void)
{
    char line[1400];
    size_t n = (size_t)snprintf(line, sizeof line, "{\"src\":\"batond\",\"type\":\"registry\",\"drivers\":[");
    int first = 1;
    static const char *roles[] = { "?", "owner", "standby", "incoming", "relay" };
    for (int i = 0; i < MAX_ENTRIES && n < sizeof line - 200; i++) {
        if (!reg[i].used)
            continue;
        n += (size_t)snprintf(line + n, sizeof line - n,
                              "%s{\"path\":\"%s\",\"driver\":\"%s\",\"version\":\"%s\",\"pid\":%d,\"role\":\"%s\"}",
                              first ? "" : ",", reg[i].path, reg[i].driver, reg[i].version,
                              reg[i].pid, roles[reg[i].role <= 4 ? reg[i].role : 0]);
        first = 0;
    }
    snprintf(line + n, sizeof line - n, "]}\n");
    udp_send(line);
}

/* One handoff's hold window, for the dashboard's late-cycle attribution. */
static void send_handoff(push_t *p, const char *what, const bm_hold_t *h)
{
    char line[400];
    snprintf(line, sizeof line,
             "{\"src\":\"batond\",\"type\":\"handoff\",\"t\":%u,\"push\":%u,\"what\":\"%s\","
             "\"hold_us\":%u,\"snap_us\":%u,\"state_us\":%u,\"detach_us\":%u,"
             "\"rebind_us\":%u,\"prebound\":%u}\n",
             (uint32_t)(mono_ms() - t0_ms), p ? p->id : 0, what, h->hold_us, h->snap_us,
             h->state_us, h->detach_us, h->rebind_us, h->prebound);
    udp_send(line);
}

static int push_outcome(uint32_t id)
{
    push_t *p = push_find(id);
    return p ? (int)p->outcome : PUSH_FAILED;
}

static int fill_wait(const waiter_t *w, bm_wait_reply_t *r)
{
    memset(r, 0, sizeof *r);
    uint32_t first = next_event > MAX_EVENTS ? next_event - MAX_EVENTS : 1;
    uint32_t s = w->since < first ? first : w->since;
    for (; s < next_event && r->nevents < 8; s++) {
        bm_event_t *e = &events[s % MAX_EVENTS];
        if (w->push_id && e->push_id != w->push_id)
            continue;
        r->ev[r->nevents++] = *e;
    }
    r->next = s;
    r->outcome = w->push_id ? (uint32_t)push_outcome(w->push_id) : PUSH_RUNNING;
    /* a finished push with nothing left to report also completes the wait */
    return r->nevents > 0 || (w->push_id && r->outcome != PUSH_RUNNING && s >= next_event);
}

static void answer_waiters(void)
{
    for (int i = 0; i < nwaiters;) {
        bm_wait_reply_t r;
        if (fill_wait(&waiters[i], &r)) {
            MsgReply(waiters[i].rcvid, EOK, &r, sizeof r);
            waiters[i] = waiters[--nwaiters];
        } else {
            i++;
        }
    }
}

/* -------------------------------------------------------- child reaper */

static int self_coid = -1;
static pthread_mutex_t exits_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { pid_t pid; int status; } exits[32];
static int nexits;

static void *reaper(void *arg)
{
    (void)arg;
    for (;;) {
        int st;
        pid_t pid = waitpid(-1, &st, 0);
        if (pid < 0) {
            usleep(100000);
            continue;
        }
        pthread_mutex_lock(&exits_lock);
        if (nexits < 32) {
            exits[nexits].pid = pid;
            exits[nexits].status = st;
            nexits++;
        }
        pthread_mutex_unlock(&exits_lock);
        MsgSendPulse(self_coid, -1, BP_CHILD, pid);
    }
    return NULL;
}

static int take_exit_status(pid_t pid, int *status)
{
    int found = 0;
    pthread_mutex_lock(&exits_lock);
    for (int i = 0; i < nexits; i++) {
        if (exits[i].pid == pid) {
            *status = exits[i].status;
            exits[i] = exits[--nexits];
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&exits_lock);
    return found;
}

/* ------------------------------------------------------- driver calls */

static int call_driver(const char *name, uint16_t type, const char *arg)
{
    int coid = name_open(name, 0);
    if (coid < 0)
        return -errno;
    bm_simple_t m;
    memset(&m, 0, sizeof m);
    m.hdr.type = type;
    if (arg)
        strlcpy(m.name, arg, sizeof m.name);
    bm_status_reply_t r = { -EIO, 0 };
    /* never wait long on a driver: a stuck one must not stop batond */
    uint64_t ns = 2000000000ull;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
    int rc = MsgSend(coid, &m, sizeof m, &r, sizeof r) < 0 ? -errno : r.status;
    name_close(coid);
    return rc;
}

/* Disarm any chaos fault left on the drivers of a finished push. */
static void disarm(push_t *p)
{
    if (!p->req.fault[0])
        return;
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (reg[i].used && !strcmp(reg[i].path, p->req.path))
            call_driver(reg[i].name, BM_FAULT, "");
}

static void finish(push_t *p, uint32_t outcome)
{
    p->st = P_DONE;
    p->outcome = outcome;
    disarm(p);
    answer_waiters();
}

/* Live rollback: the standby pulls state, connections and the pathname back
 * from the incoming build, which then retires. */
static void rollback(push_t *p, const char *why)
{
    entry_t *in = reg_find_pid(p->incoming);
    entry_t *sb = reg_find_role(p->req.path, E_STANDBY);
    if (!in || !sb) {
        emit(p, "error", "cannot roll back: %s missing", in ? "standby" : "incoming");
        finish(p, PUSH_FAILED);
        return;
    }
    emit(p, "rollback", "rolling back to %s: %s", sb->version, why);
    uint64_t t = mono_ms();
    int rc;
    {
        int coid = name_open(sb->name, 0);
        bm_simple_t m;
        memset(&m, 0, sizeof m);
        m.hdr.type = BM_TAKEBACK;
        strlcpy(m.name, in->name, sizeof m.name);
        bm_status_reply_t r = { -EIO, 0 };
        uint64_t ns = 3000000000ull;
        if (coid >= 0)
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
        rc = coid < 0 ? -errno : MsgSend(coid, &m, sizeof m, &r, sizeof r) < 0 ? -errno : r.status;
        if (coid >= 0)
            name_close(coid);
        if (rc == 0) {
            bm_hold_t h = { .hold_us = r.value };
            send_handoff(p, "takeback", &h);
            emit(p, "rollback", "took back in %u ms; clients held %u us",
                 (unsigned)(mono_ms() - t), r.value);
        }
    }
    if (rc) {
        emit(p, "error", "take-back failed: %s", strerror(-rc));
        finish(p, PUSH_FAILED);
        return;
    }
    sb->role = E_OWNER;
    in->role = E_STANDBY;
    call_driver(in->name, BM_RETIRE, NULL);
    in->role = E_RELAY;
    emit(p, "rollback", "rolled back: %s is serving %s again; %s retired",
         sb->version, p->req.path, in->version);
    finish(p, PUSH_ROLLED_BACK);
    send_registry();
}

static void commit(push_t *p)
{
    entry_t *in = reg_find_pid(p->incoming);
    entry_t *sb = reg_find_role(p->req.path, E_STANDBY);
    if (in)
        call_driver(in->name, BM_WATCH_END, NULL);
    if (sb) {
        call_driver(sb->name, BM_RETIRE, NULL);
        sb->role = E_RELAY;
    }
    emit(p, "commit", "committed: %s is live on %s (%u budget miss%s in %u ms watch)",
         p->in_version, p->req.path, p->violations, p->violations == 1 ? "" : "es",
         p->req.watch_ms);
    finish(p, PUSH_COMMITTED);
    send_registry();
}

/* ------------------------------------------------------------ handlers */

static void on_hello(int rcvid, const bm_hello_t *h, int scoid)
{
    bm_status_reply_t r = { 0, 0 };
    entry_t *e = reg_find_pid(h->pid);
    if (!e)
        e = reg_alloc();
    if (!e) {
        r.status = -ENOSPC;
        MsgReply(rcvid, EOK, &r, sizeof r);
        return;
    }
    e->pid = h->pid;
    e->scoid = scoid;
    e->abi = h->abi;
    strlcpy(e->path, h->path, sizeof e->path);
    strlcpy(e->name, h->name, sizeof e->name);
    strlcpy(e->driver, h->driver, sizeof e->driver);
    strlcpy(e->version, h->version, sizeof e->version);
    strlcpy(e->devargs, h->devargs, sizeof e->devargs);
    MsgReply(rcvid, EOK, &r, sizeof r);

    if (h->flags & HELLO_TAKEOVER) {
        e->role = E_INCOMING;
        push_t *p = push_find(h->push_id);
        if (p && p->st == P_SPAWNED) {
            p->st = P_SHADOW;
            p->t_shadow = mono_ms();
            strlcpy(p->in_version, h->version, sizeof p->in_version);
            if (p->req.flags & PUSH_NO_SHADOW)
                emit(p, "shadow", "%s (abi %u) is up; shadow skipped by operator", h->version, h->abi);
            else
                emit(p, "shadow", "%s (abi %u) is up; replaying live traffic from %s",
                     h->version, h->abi, p->out_version);
        }
    } else {
        /* a fresh driver owns its path; an older owner entry is stale */
        for (int i = 0; i < MAX_ENTRIES; i++)
            if (reg[i].used && &reg[i] != e && reg[i].role == E_OWNER &&
                !strcmp(reg[i].path, h->path))
                reg[i].used = 0;
        e->role = E_OWNER;
        emit(NULL, "info", "%s %s registered on %s (pid %d)", h->driver, h->version, h->path, h->pid);
    }
    send_registry();
}

static void on_push(int rcvid, const bm_push_t *m)
{
    bm_push_reply_t r;
    memset(&r, 0, sizeof r);

    entry_t *owner = reg_find_role(m->path, E_OWNER);
    if (!owner) {
        r.status = -ENOENT;
        snprintf(r.error, sizeof r.error, "no baton driver owns %s", m->path);
    } else if (push_active_on(m->path)) {
        r.status = -EBUSY;
        snprintf(r.error, sizeof r.error, "an upgrade of %s is already running", m->path);
    } else if (access(m->binary, X_OK) != 0) {
        r.status = -errno;
        snprintf(r.error, sizeof r.error, "%s: %s", m->binary, strerror(errno));
    } else if (m->fault[0] && !chaos_ok) {
        r.status = -EPERM;
        snprintf(r.error, sizeof r.error, "fault injection is off (start batond with -F)");
    } else if (m->fault[0] && strncmp(m->fault, "in.", 3) && strncmp(m->fault, "out.", 4)) {
        r.status = -EINVAL;
        snprintf(r.error, sizeof r.error, "bad fault spec %s", m->fault);
    }
    push_t *p = r.status ? NULL : push_alloc();
    if (!r.status && !p) {
        r.status = -ENOSPC;
        snprintf(r.error, sizeof r.error, "too many pushes");
    }
    if (r.status) {
        MsgReply(rcvid, EOK, &r, sizeof r);
        return;
    }

    memset(p, 0, sizeof *p);
    p->used = 1;
    p->id = next_push++;
    p->req = *m;
    if (!p->req.shadow_min) p->req.shadow_min = 2000;
    if (!p->req.shadow_ms) p->req.shadow_ms = 15000;
    if (!p->req.watch_ms) p->req.watch_ms = 5000;
    if (!p->req.max_violations) p->req.max_violations = 1;
    p->outgoing = owner->pid;
    strlcpy(p->out_name, owner->name, sizeof p->out_name);
    strlcpy(p->out_version, owner->version, sizeof p->out_version);
    p->req.fault[sizeof p->req.fault - 1] = 0;
    if (!strncmp(p->req.fault, "out.", 4))
        call_driver(owner->name, BM_FAULT, p->req.fault);
    p->t_start = mono_ms();

    /* argv: binary <owner's device options> --takeover CH --push ID [...] */
    char args[256];
    strlcpy(args, owner->devargs, sizeof args);
    char *argv[48];
    int argc = 0;
    argv[argc++] = p->req.binary;
    for (char *save = NULL, *t = strtok_r(args, " ", &save); t && argc < 38; t = strtok_r(NULL, " ", &save))
        argv[argc++] = t;
    char idbuf[16];
    snprintf(idbuf, sizeof idbuf, "%u", p->id);
    argv[argc++] = "--takeover";
    argv[argc++] = owner->name;
    argv[argc++] = "--push";
    argv[argc++] = idbuf;
    if (m->flags & PUSH_NO_SHADOW)
        argv[argc++] = "--no-shadow";
    if (m->flags & PUSH_RELAX_OUTPUT)
        argv[argc++] = "--relax-output";
    argv[argc] = NULL;

    /* the incoming build inherits our environment, plus its fault if any */
    char *envp[256];
    int envc = 0;
    static char fault_env[96];
    for (char **e = environ; *e && envc < 250; e++)
        if (strncmp(*e, "BATON_FAULT=", 12))
            envp[envc++] = *e;
    if (!strncmp(p->req.fault, "in.", 3)) {
        snprintf(fault_env, sizeof fault_env, "BATON_FAULT=%s", p->req.fault);
        envp[envc++] = fault_env;
    }
    envp[envc] = NULL;

    pid_t pid;
    int err = posix_spawn(&pid, p->req.binary, NULL, NULL, argv, envp);
    if (err) {
        r.status = -err;
        snprintf(r.error, sizeof r.error, "spawn %s: %s", p->req.binary, strerror(err));
        p->used = 0;
        MsgReply(rcvid, EOK, &r, sizeof r);
        return;
    }
    p->incoming = pid;
    p->st = P_SPAWNED;
    r.push_id = p->id;
    MsgReply(rcvid, EOK, &r, sizeof r);
    emit(p, "spawn", "push %s -> %s: started %s (pid %d)", p->out_version, p->req.path,
         p->req.binary, pid);
    if (p->req.fault[0])
        emit(p, "chaos", "fault armed: %s", p->req.fault);
}

static void on_report(int rcvid, const bm_shadow_report_t *m, pid_t sender)
{
    bm_decision_t d;
    memset(&d, 0, sizeof d);
    push_t *p = push_find(m->push_id);
    if (!p || p->st != P_SHADOW || p->incoming != sender) {
        d.decision = DECIDE_ABORT;
        strlcpy(d.reason, "no such push", sizeof d.reason);
        MsgReply(rcvid, EOK, &d, sizeof d);
        return;
    }
    uint64_t now = mono_ms();
    p->replayed = m->replayed;
    p->diverged = m->diverged;
    p->t_last_report = now;
    d.budget_us = p->req.budget_us;

    if (p->owner_lost) {
        d.decision = DECIDE_PROMOTE;
    } else if (p->req.flags & PUSH_NO_SHADOW) {
        d.decision = DECIDE_GO;
    } else if (m->diverged) {
        d.decision = DECIDE_ABORT;
        snprintf(d.reason, sizeof d.reason, "%s", m->first_div);
    } else if (m->replayed >= p->req.shadow_min) {
        d.decision = DECIDE_GO;
    } else if (now - p->t_shadow > p->req.shadow_ms) {
        d.decision = DECIDE_ABORT;
        snprintf(d.reason, sizeof d.reason, "only %llu ops in %u ms; not enough traffic to judge",
                 (unsigned long long)m->replayed, p->req.shadow_ms);
    } else {
        d.decision = DECIDE_CONTINUE;
    }
    MsgReply(rcvid, EOK, &d, sizeof d);

    if (d.decision == DECIDE_ABORT) {
        emit(p, "refused", "refused %s: %s", p->in_version, d.reason);
        emit(p, "refused", "%s never stopped serving %s", p->out_version, p->req.path);
        finish(p, PUSH_REFUSED);
    } else if (d.decision == DECIDE_PROMOTE) {
        p->t_go = now;
        emit(p, "promote", "promoting %s: it has replayed all %llu ops %s served",
             p->in_version, (unsigned long long)m->replayed, p->out_version);
    } else if (d.decision == DECIDE_GO) {
        p->t_go = now;
        if (!(p->req.flags & PUSH_NO_SHADOW))
            emit(p, "shadow", "shadow clean: %llu ops replayed, 0 diverged; handing over",
                 (unsigned long long)m->replayed);
    } else if (now - p->t_last_progress >= 1000) {
        p->t_last_progress = now;
        emit(p, "shadow", "shadow: %llu ops replayed, 0 diverged", (unsigned long long)m->replayed);
    }
}

static void on_cutover(int rcvid, const bm_cutover_t *m, pid_t sender)
{
    bm_status_reply_t r = { 0, 0 };
    MsgReply(rcvid, EOK, &r, sizeof r);
    push_t *p = push_find(m->push_id);
    if (!p || p->incoming != sender)
        return;
    entry_t *in = reg_find_pid(p->incoming);
    entry_t *out = reg_find_pid(p->outgoing);
    if (out)
        out->role = E_STANDBY;
    if (in)
        in->role = E_OWNER;
    p->st = P_WATCH;
    p->t_cutover = mono_ms();
    if (m->flags & CUTOVER_PROMOTED) {
        emit(p, "promote", "promoted: %s owns %s with the state it rebuilt by replay",
             p->in_version, p->req.path);
        emit(p, "cutover", "watching %s for %u ms (budget %u us per op); no standby",
             p->in_version, p->req.watch_ms, p->req.budget_us);
    } else {
        emit(p, "cutover", "cutover: %s owns %s; %u connection(s) moved; clients held %u us",
             p->in_version, p->req.path, m->ocbs, m->hold.hold_us);
        emit(p, "hold", "held %u us = snapshot %u + state %u + detach %u + re-bind %u (%u pre-bound)",
             m->hold.hold_us, m->hold.snap_us, m->hold.state_us, m->hold.detach_us,
             m->hold.rebind_us, m->hold.prebound);
        send_handoff(p, "cutover", &m->hold);
        emit(p, "cutover", "watching %s for %u ms (budget %u us per op); %s on standby",
             p->in_version, p->req.watch_ms, p->req.budget_us, p->out_version);
    }
    send_registry();
}

static void on_violation(int scoid, int us)
{
    /* a pulse carries only the sender's server connection id */
    struct _client_info *ci = NULL;
    if (ConnectClientInfoExt(scoid, &ci, 0) == -1)
        return;
    pid_t pid = ci->pid;
    ClientInfoExtFree(&ci);
    push_t *p = push_by_incoming(pid);
    if (!p || p->st != P_WATCH)
        return;
    p->violations++;
    if ((uint32_t)us > p->worst_us)
        p->worst_us = (uint32_t)us;
    emit(p, "budget", "budget miss: an op on %s took %d us (budget %u us)",
         p->req.path, us, p->req.budget_us);
    if (p->violations >= p->req.max_violations)
        rollback(p, "over budget");
}

/* The incoming build is gone before it reported cutover. It may have
 * handed over already, or the outgoing build may be stuck in the handoff:
 * ask the outgoing build to resume until it says it is serving. */
static void try_resume(push_t *p)
{
    entry_t *out = reg_find_pid(p->outgoing);
    if (!out) {
        emit(p, "error", "%s is gone too; nothing serves %s", p->out_version, p->req.path);
        finish(p, PUSH_FAILED);
        return;
    }
    int rc = call_driver(out->name, BM_RESUME, NULL);
    if (rc == 0) {
        out->role = E_OWNER;
        emit(p, "rollback", "rolled back: %s resumed %s from its cutover state",
             p->out_version, p->req.path);
        finish(p, PUSH_ROLLED_BACK);
    } else if (rc == -EAGAIN) {
        emit(p, "refused", "%s kept serving %s", p->out_version, p->req.path);
        finish(p, PUSH_FAILED);
    } else if ((rc == -EBUSY || rc == -ETIMEDOUT) && mono_ms() - p->t_recover < 5000) {
        return;     /* stuck in the handoff: ask again on the next tick */
    } else {
        emit(p, "error", "%s could not resume %s: %s", p->out_version, p->req.path,
             strerror(-rc));
        finish(p, PUSH_FAILED);
    }
    send_registry();
}

/* A registered driver died that is not the incoming build of a running
 * push (those are reaped in on_child). */
static void driver_lost(entry_t *e, const char *how)
{
    pid_t pid = e->pid;
    push_t *p = push_active_on(e->path);
    if (p && p->incoming == pid)
        return;
    if (p && p->outgoing == pid && (p->st == P_SPAWNED || p->st == P_SHADOW)) {
        emit(p, "error", "%s %s (pid %d) %s during the upgrade", e->driver, e->version, pid, how);
        if (p->req.flags & PUSH_NO_SHADOW) {
            emit(p, "error", "no shadow to promote from (--no-shadow); nothing serves %s",
                 p->req.path);
        } else {
            p->owner_lost = 1;      /* the next shadow report gets PROMOTE */
        }
    } else if (p && p->outgoing == pid && p->st == P_RECOVER) {
        emit(p, "error", "%s %s during recovery; nothing serves %s", e->version, how, p->req.path);
        finish(p, PUSH_FAILED);
    } else if (p && p->st == P_WATCH && e->role == E_STANDBY) {
        emit(p, "error", "standby %s %s; this upgrade can no longer roll back", e->version, how);
    } else if (e->role == E_OWNER) {
        emit(NULL, "error", "%s %s (pid %d) %s; nothing serves %s", e->driver, e->version,
             pid, how, e->path);
    } else if (verbose) {
        emit(NULL, "info", "%s %s (pid %d) %s", e->driver, e->version, pid, how);
    }
    e->used = 0;
    send_registry();
}

static void on_child(pid_t pid)
{
    int st = 0;
    take_exit_status(pid, &st);
    entry_t *e = reg_find_pid(pid);
    push_t *p = push_by_incoming(pid);
    char how[48];
    if (WIFSIGNALED(st))
        snprintf(how, sizeof how, "killed by signal %d", WTERMSIG(st));
    else
        snprintf(how, sizeof how, "exited with status %d", WEXITSTATUS(st));

    if (p && p->st == P_WATCH) {
        if (e)
            e->used = 0;
        entry_t *sb = reg_find_role(p->req.path, E_STANDBY);
        emit(p, "rollback", "%s %s during the watch window", p->in_version, how);
        if (sb && call_driver(sb->name, BM_RESUME, NULL) == 0) {
            sb->role = E_OWNER;
            emit(p, "rollback", "rolled back: %s resumed %s from its cutover state",
                 sb->version, p->req.path);
            finish(p, PUSH_ROLLED_BACK);
        } else {
            emit(p, "error", "no standby could resume %s", p->req.path);
            finish(p, PUSH_FAILED);
        }
    } else if (p && (p->st == P_SPAWNED || p->st == P_SHADOW)) {
        if (e)
            e->used = 0;
        emit(p, "error", "%s %s before cutover", p->in_version[0] ? p->in_version : p->req.binary, how);
        if (p->owner_lost) {
            emit(p, "error", "nothing serves %s", p->req.path);
            finish(p, PUSH_FAILED);
        } else {
            p->st = P_RECOVER;
            p->t_recover = mono_ms();
            try_resume(p);
        }
    } else if (e) {
        driver_lost(e, how);
        return;
    }
    send_registry();
}

static void on_note(int rcvid, const bm_note_t *m)
{
    MsgReply(rcvid, EOK, NULL, 0);
    char kind[16], text[200];
    strlcpy(kind, m->kind, sizeof kind);
    strlcpy(text, m->text, sizeof text);
    emit(NULL, kind[0] ? kind : "info", "%s", text);
}

static void on_tick(void)
{
    uint64_t now = mono_ms();
    for (int i = 0; i < MAX_PUSHES; i++) {
        push_t *p = &pushes[i];
        if (!p->used)
            continue;
        if (p->st == P_WATCH && now - p->t_cutover >= p->req.watch_ms) {
            commit(p);
        } else if (p->st == P_SPAWNED && now - p->t_start > 5000) {
            emit(p, "error", "%s did not start within 5 s; stopping it", p->req.binary);
            kill(p->incoming, SIGKILL);
            p->t_start = now;           /* reaped in on_child */
        } else if (p->st == P_SHADOW && p->t_go && now - p->t_go > HANDOFF_DEADLINE_MS) {
            emit(p, "error", "handoff did not finish within %u ms; stopping %s",
                 HANDOFF_DEADLINE_MS, p->in_version);
            kill(p->incoming, SIGKILL);
            p->t_go = 0;
        } else if (p->st == P_SHADOW && !p->t_go && p->t_last_report &&
                   now - p->t_last_report > REPORT_TIMEOUT_MS) {
            emit(p, "error", "%s stopped reporting for %u ms; stopping it", p->in_version,
                 REPORT_TIMEOUT_MS);
            kill(p->incoming, SIGKILL);
            p->t_last_report = now;
        } else if (p->st == P_RECOVER) {
            try_resume(p);
        }
    }
    static uint64_t last_reg;
    if (now - last_reg >= 1000) {
        last_reg = now;
        send_registry();
    }
}

static void on_wait(int rcvid, const bm_wait_t *m)
{
    waiter_t w = { rcvid, m->push_id, m->since };
    bm_wait_reply_t r;
    if (fill_wait(&w, &r)) {
        MsgReply(rcvid, EOK, &r, sizeof r);
        return;
    }
    if (nwaiters == MAX_WAITERS) {
        MsgError(rcvid, EAGAIN);
        return;
    }
    waiters[nwaiters++] = w;   /* answered by emit() or finish() */
}

static void on_list(int rcvid)
{
    bm_list_reply_t r;
    memset(&r, 0, sizeof r);
    for (int i = 0; i < MAX_ENTRIES && r.n < 16; i++) {
        if (!reg[i].used)
            continue;
        bm_list_entry_t *e = &r.e[r.n++];
        strlcpy(e->path, reg[i].path, sizeof e->path);
        strlcpy(e->driver, reg[i].driver, sizeof e->driver);
        strlcpy(e->version, reg[i].version, sizeof e->version);
        e->pid = reg[i].pid;
        e->role = (uint32_t)reg[i].role;
    }
    MsgReply(rcvid, EOK, &r, sizeof r);
}

/* ---------------------------------------------------------------- main */

static void setup_udp(const char *spec)
{
    char host[64];
    strlcpy(host, spec, sizeof host);
    char *colon = strchr(host, ':');
    if (!colon)
        return;
    *colon = 0;
    memset(&udp_to, 0, sizeof udp_to);
    udp_to.sin_family = AF_INET;
    udp_to.sin_port = htons((uint16_t)atoi(colon + 1));
    if (inet_pton(AF_INET, host, &udp_to.sin_addr) != 1)
        return;
    udp = socket(AF_INET, SOCK_DGRAM, 0);
}

static void setup_slog2(void)
{
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.buffer_set_name = "batond";
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "audit";
    cfg.buffer_config[0].num_pages = 4;
    if (slog2_register(&cfg, &audit, 0) == -1)
        audit = 0;
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "t:Fv")) != -1) {
        if (opt == 't')
            setup_udp(optarg);
        else if (opt == 'F')
            chaos_ok = 1;
        else if (opt == 'v')
            verbose = 1;
        else {
            fprintf(stderr, "usage: batond [-t HOST:PORT] [-F] [-v]\n");
            return 1;
        }
    }
    t0_ms = mono_ms();
    signal(SIGPIPE, SIG_IGN);
    setup_slog2();

    name_attach_t *na = name_attach(NULL, BATOND_NAME, 0);
    if (!na) {
        perror("batond: name_attach");
        return 1;
    }
    self_coid = ConnectAttach(0, 0, na->chid, _NTO_SIDE_CHANNEL, 0);

    pthread_t rt;
    pthread_create(&rt, NULL, reaper, NULL);

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self_coid, SIGEV_PULSE_PRIO_INHERIT, BP_TICK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { { 0, 10000000 }, { 0, 10000000 } };
    timer_settime(tid, 0, &its, NULL);

    emit(NULL, "info", "batond ready on /dev/name/local/%s%s", BATOND_NAME,
         chaos_ok ? " (fault injection allowed)" : "");

    union {
        struct _pulse      pulse;
        bm_hdr_t           hdr;
        bm_hello_t         hello;
        bm_shadow_report_t report;
        bm_cutover_t       cutover;
        bm_push_t          push;
        bm_wait_t          wait;
        bm_note_t          note;
        uint8_t            raw[1024];
    } msg;

    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(na->chid, &msg, sizeof msg, &info);
        if (rcvid < 0)
            continue;
        if (rcvid == 0) {
            switch (msg.pulse.code) {
            case _PULSE_CODE_DISCONNECT: {
                entry_t *e = reg_find_scoid(msg.pulse.scoid);
                if (e)
                    driver_lost(e, "died");
                ConnectDetach(msg.pulse.scoid);
                break;
            }
            case _PULSE_CODE_UNBLOCK:
                break;
            case BP_VIOLATION:
                on_violation(msg.pulse.scoid, msg.pulse.value.sival_int);
                break;
            case BP_CHILD:
                on_child((pid_t)msg.pulse.value.sival_int);
                break;
            case BP_TICK:
                on_tick();
                break;
            }
            continue;
        }
        if (msg.hdr.type == _IO_CONNECT) {         /* name_open() */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.hdr.type > _IO_BASE && msg.hdr.type <= _IO_MAX) {
            MsgError(rcvid, ENOSYS);
            continue;
        }
        switch (msg.hdr.type) {
        case BM_HELLO:         on_hello(rcvid, &msg.hello, info.scoid); break;
        case BM_NOTE:          on_note(rcvid, &msg.note); break;
        case BM_SHADOW_REPORT: on_report(rcvid, &msg.report, info.pid); break;
        case BM_CUTOVER:       on_cutover(rcvid, &msg.cutover, info.pid); break;
        case BM_PUSH:          on_push(rcvid, &msg.push); break;
        case BM_WAIT:          on_wait(rcvid, &msg.wait); break;
        case BM_LIST:          on_list(rcvid); break;
        default:               MsgError(rcvid, ENOSYS); break;
        }
    }
}
