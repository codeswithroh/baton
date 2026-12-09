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
 * Trust: every push is checked against the policy file (who may push, how
 * much shadow, which budgets, whether shadow may be skipped, which user the
 * driver must run as); a signed build's Ed25519 signature is checked before
 * the binary is ever started, and what starts is a private copy of the very
 * bytes that were checked. Every event is also appended to a hash-chained
 * audit log (`baton audit verify` walks it).
 *
 * usage: batond [-t HOST:PORT] [-F] [-v] [-p POLICY] [-k TRUSTED_DIR] [-s STATE_DIR]
 *   -t  send events as UDP JSON lines (dashboard)
 *   -F  allow fault injection (chaos tests); never on a production system
 *   -p  policy file (default /etc/baton/policy.conf)
 *   -k  trusted public keys (default /etc/baton/trusted)
 *   -s  audit log and verified builds (default /var/baton)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <pwd.h>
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
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>

#include "../lib/proto.h"
#include "../lib/trust.h"
#include "../cli/offline.h"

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
    int      uid;           /* effective uid, from the kernel */
    char     user[32];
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
    int         policy_refused; /* stopped by batond on a policy check */
    char        out_name[BATON_MAX_NAME];
    baton_rule_t  rule;         /* the policy that applied to this push */
    baton_build_t build;        /* what was checked */
    char        copy[BATON_MAX_PATH];   /* our private verified copy, if any */
    char        run[BATON_MAX_PATH];    /* what was started: copy or binary */
    char        reason[200];    /* why it was refused or rolled back */
    /* shadow coverage: what the push needs, what the last report showed */
    baton_cover_need_t need[BATON_POLICY_COVER + 1];
    int         nneed;
    int         have_cover;
    baton_cover_t cover;
    uint64_t    t_cover_note;
    uint32_t    wait_new_us, wait_live_us, wait_new_op;
    /* quiet moment: when shadow was otherwise done, and the last note */
    uint64_t    t_ready, t_quiet_note;
    int         quiet_noted_bad;    /* "no such register" said once */
    /* the incident a refusal or rollback leaves behind */
    uint32_t    incident;       /* id, 0 = none */
    int         inc_pending;    /* waiting for the build's flight recording */
    uint64_t    t_incident;
    int         have_inc;
    bm_incident_t inc;
    int         have_rec;       /* recording.bin written */
    uint32_t    rec_ops;        /* ops in it */
    char        driver[32];
    int         promoted;       /* became owner from its shadow's state */
    int         took_back;      /* rolled back by a take-back (it retires) */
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
        if (pushes[i].st == P_DONE && !pushes[i].inc_pending &&
            (!oldest || pushes[i].id < oldest->id))
            oldest = &pushes[i];
    }
    return oldest;
}

/* between GO (or PROMOTE) and the cutover report, or a rollback */
static int takeback_running;
static int handoff_running(void)
{
    if (takeback_running)
        return 1;
    for (int i = 0; i < MAX_PUSHES; i++)
        if (pushes[i].used && pushes[i].st == P_SHADOW && pushes[i].t_go)
            return 1;
    return 0;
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

/* trust */
static const char *policy_file = BATON_POLICY_FILE;
static const char *trusted_dir = BATON_TRUSTED_DIR;
static const char *state_dir = BATON_STATE_DIR;
static char     audit_path[BATON_MAX_PATH];
static int      audit_fd = -1;
static uint32_t audit_seq;
static uint8_t  audit_head[32];
static char     audit_opened[160];

static uint64_t wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* Records are sealed into the chain at once but written to disk outside
 * handoff windows: a disk write while clients are held stretches the hold
 * (measured on the emulated target: median 294 -> 1102 us). They wait at
 * most one handoff (500 ms deadline). */
static char   audit_pending[32768];
static size_t audit_pending_len;
static int    handoff_running(void);

static void audit_flush(int force)
{
    if (!audit_pending_len || (!force && handoff_running()))
        return;
    if (audit_fd >= 0) {
        size_t off = 0;
        while (off < audit_pending_len) {
            ssize_t w = write(audit_fd, audit_pending + off, audit_pending_len - off);
            if (w < 0 && errno == EINTR)
                continue;
            if (w <= 0) {
                fprintf(stderr, "[batond] audit log %s: write failed: %s\n", audit_path,
                        strerror(errno));
                break;
            }
            off += (size_t)w;
        }
    }
    audit_pending_len = 0;
}

/* Append one record to the hash chain. The chain continues in memory even
 * if the disk write fails; the next `baton audit verify` then shows the gap
 * against the head batond reports. */
static void audit_append(uint32_t push, const char *kind, const char *text)
{
    baton_audit_rec_t r;
    memset(&r, 0, sizeof r);
    r.seq = audit_seq + 1;
    r.t_ms = wall_ms();
    r.push = push;
    size_t i;
    for (i = 0; kind[i] && i < sizeof r.kind - 1; i++)
        r.kind[i] = kind[i] == ' ' ? '-' : kind[i];
    if (!i)
        r.kind[i++] = '-';
    for (i = 0; text[i] && i < sizeof r.text - 1; i++)
        r.text[i] = (text[i] == '\n' || text[i] == '\r') ? ' ' : text[i];
    memcpy(r.prev, audit_head, 32);
    baton_audit_seal(&r);
    char line[BATON_AUDIT_LINE + 64];
    int n = baton_audit_format(&r, line, sizeof line);
    if (n > 0) {
        if (audit_pending_len + (size_t)n > sizeof audit_pending)
            audit_flush(1);
        memcpy(audit_pending + audit_pending_len, line, (size_t)n);
        audit_pending_len += (size_t)n;
    }
    audit_seq = r.seq;
    memcpy(audit_head, r.hash, 32);
}

static char *read_text(const char *path, size_t *len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) || st.st_size > (64 << 20)) {
        close(fd);
        errno = EFBIG;
        return NULL;
    }
    char *b = malloc((size_t)st.st_size + 1);
    size_t n = 0;
    while (b && n < (size_t)st.st_size) {
        ssize_t r = read(fd, b + n, (size_t)st.st_size - n);
        if (r <= 0)
            break;
        n += (size_t)r;
    }
    close(fd);
    if (b)
        b[n] = 0;
    *len = n;
    return b;
}

/* Continue the existing chain if it verifies; otherwise keep the old file
 * aside, untouched, and start a new chain whose first record says why. */
static void audit_open(void)
{
    mkdir(state_dir, 0700);
    snprintf(audit_path, sizeof audit_path, "%s/audit.log", state_dir);
    size_t len = 0;
    char *old = read_text(audit_path, &len);
    if (!old || !len) {
        snprintf(audit_opened, sizeof audit_opened, "new log");
    } else {
        baton_audit_check_t c;
        if (baton_audit_verify(old, len, &c) == 0) {
            audit_seq = c.last_seq;
            memcpy(audit_head, c.head, 32);
            snprintf(audit_opened, sizeof audit_opened, "continued after %u intact records", c.records);
        } else {
            char aside[BATON_MAX_PATH + 32];
            snprintf(aside, sizeof aside, "%s.broken.%llu", audit_path,
                     (unsigned long long)(wall_ms() / 1000));
            rename(audit_path, aside);
            snprintf(audit_opened, sizeof audit_opened,
                     "TAMPERED: old log fails at line %u (%.60s); kept as %s", c.bad_line, c.why,
                     strrchr(aside, '/') + 1);
        }
    }
    free(old);
    audit_fd = open(audit_path, O_WRONLY | O_APPEND | O_CREAT, 0600);
    if (audit_fd < 0)
        fprintf(stderr, "[batond] audit log %s: %s\n", audit_path, strerror(errno));
}

/* The policy file; built-in strict defaults if it does not exist. 0 read,
 * 1 no file, -1 unreadable or invalid (err says why). */
static int policy_load(baton_policy_t *p, char *err, size_t errcap)
{
    baton_policy_defaults(p);
    size_t len;
    char *txt = read_text(policy_file, &len);
    if (!txt) {
        if (errno == ENOENT)
            return 1;
        snprintf(err, errcap, "%s: %s", policy_file, strerror(errno));
        return -1;
    }
    char why[200];
    int rc = baton_policy_parse(p, txt, why, sizeof why);
    free(txt);
    if (rc) {
        snprintf(err, errcap, "%s %s", policy_file, why);
        return -1;
    }
    return 0;
}

static int client_cred(int scoid, struct _cred_info *out)
{
    struct _client_info *ci = NULL;
    if (ConnectClientInfoExt(scoid, &ci, _NTO_CLIENTINFO_GETGROUPS) == -1)
        return -1;
    *out = ci->cred;
    ClientInfoExtFree(&ci);
    return 0;
}

/* root, or a member of the policy's push group */
static int may_push(const struct _cred_info *c, const char *group)
{
    if (c->euid == 0)
        return 1;
    if (!group[0])
        return 0;
    struct group *g = getgrnam(group);
    if (!g)
        return 0;
    if (c->egid == g->gr_gid || c->rgid == g->gr_gid)
        return 1;
    for (uint32_t i = 0; i < c->ngroups && i < __NGROUPS_MAX; i++)
        if (c->grouplist[i] == g->gr_gid)
            return 1;
    struct passwd *pw = getpwuid(c->euid);
    for (char **m = g->gr_mem; pw && m && *m; m++)
        if (!strcmp(*m, pw->pw_name))
            return 1;
    return 0;
}

static void user_name(int uid, char *out, size_t cap)
{
    struct passwd *pw = getpwuid((uid_t)uid);
    if (pw)
        strlcpy(out, pw->pw_name, cap);
    else
        snprintf(out, cap, "uid %d", uid);
}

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
    if (p && !p->reason[0] && p->st != P_DONE &&
        (!strcmp(kind, "refused") || !strcmp(kind, "rollback") || !strcmp(kind, "error")))
        snprintf(p->reason, sizeof p->reason, "%s", e->text);

    fprintf(stderr, "[batond] push %u: %s\n", e->push_id, e->text);
    audit_append(e->push_id, kind, e->text);
    char hx[65];
    baton_hex(hx, audit_head, 32);
    /* slog2 keeps its own copy of every record's hash: cutting records off
     * the end of the audit file shows up against it */
    if (audit)
        slog2f(audit, 0, SLOG2_INFO, "push %u [%s] %s (audit #%u %.16s)", e->push_id, kind,
               e->text, audit_seq, hx);

    char esc[2 * BM_EVENT_TEXT];
    json_escape(esc, sizeof esc, e->text);
    char line[600];
    snprintf(line, sizeof line,
             "{\"src\":\"batond\",\"type\":\"event\",\"t\":%u,\"push\":%u,\"kind\":\"%s\",\"text\":\"%s\","
             "\"seq\":%u,\"hash\":\"%.16s\"}\n",
             e->t_ms, e->push_id, kind, esc, audit_seq, hx);
    udp_send(line);
    answer_waiters();
    audit_flush(0);
}

static void send_registry(void)
{
    char line[1800];
    size_t n = (size_t)snprintf(line, sizeof line, "{\"src\":\"batond\",\"type\":\"registry\",\"drivers\":[");
    int first = 1;
    static const char *roles[] = { "?", "owner", "standby", "incoming", "relay" };
    for (int i = 0; i < MAX_ENTRIES && n < sizeof line - 240; i++) {
        if (!reg[i].used)
            continue;
        n += (size_t)snprintf(line + n, sizeof line - n,
                              "%s{\"path\":\"%s\",\"driver\":\"%s\",\"version\":\"%s\",\"pid\":%d,"
                              "\"role\":\"%s\",\"user\":\"%s\"}",
                              first ? "" : ",", reg[i].path, reg[i].driver, reg[i].version,
                              reg[i].pid, roles[reg[i].role <= 4 ? reg[i].role : 0], reg[i].user);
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
    /* `baton push` waits for the incident too, so it can print its id */
    return p ? (p->inc_pending ? PUSH_RUNNING : (int)p->outcome) : PUSH_FAILED;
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

static void incident_open(push_t *p);

static void finish(push_t *p, uint32_t outcome)
{
    p->st = P_DONE;
    p->outcome = outcome;
    disarm(p);
    if (outcome != PUSH_COMMITTED)
        incident_open(p);
    /* the build is loaded (or gone) by now; a running build keeps its
     * image, so the private copy can go */
    if (p->copy[0]) {
        unlink(p->copy);
        char *slash = strrchr(p->copy, '/');
        *slash = 0;
        rmdir(p->copy);
        p->copy[0] = 0;
    }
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
    takeback_running = 1;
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
    takeback_running = 0;
    if (rc) {
        emit(p, "error", "take-back failed: %s", strerror(-rc));
        finish(p, PUSH_FAILED);
        return;
    }
    sb->role = E_OWNER;
    in->role = E_STANDBY;
    p->took_back = 1;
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

/* ----------------------------------------------------------- incidents */

/* A refused or rolled-back push leaves an incident in STATE_DIR/incidents/ID:
 *   incident.txt   what happened, one "key: value" per line
 *   events.txt     the push's timeline
 *   recording.bin  the new build's flight recording, when it shadowed;
 *                  `baton replay ID` runs any build against it
 * The newest INCIDENTS_KEPT are kept. */
#define INCIDENTS_KEPT 32
static uint32_t next_incident = 1;

static const char *op_name(uint32_t op)
{
    static const char *ops[] = { "op", "open", "close", "read", "write", "devctl" };
    return op <= 5 ? ops[op] : "op";
}

static void incident_dir(char *out, size_t cap, uint32_t id)
{
    snprintf(out, cap, "%s/incidents/%u", state_dir, id);
}

static void incident_remove(uint32_t id)
{
    char dir[BATON_MAX_PATH], f[BATON_MAX_PATH + 32];
    incident_dir(dir, sizeof dir, id);
    static const char *files[] = { "incident.txt", "events.txt", "recording.bin" };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(f, sizeof f, "%s/%s", dir, files[i]);
        unlink(f);
    }
    rmdir(dir);
}

static void incidents_init(void)
{
    char dir[BATON_MAX_PATH];
    snprintf(dir, sizeof dir, "%s/incidents", state_dir);
    mkdir(dir, 0700);
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        char *end;
        unsigned long id = strtoul(e->d_name, &end, 10);
        if (*end == 0 && id >= next_incident && id < 1000000000ul)
            next_incident = (uint32_t)id + 1;
    }
    closedir(d);
}

static int write_file(const char *path, const void *buf, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return -errno;
    const uint8_t *b = buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, b + done, len - done);
        if (n <= 0) {
            close(fd);
            return -EIO;
        }
        done += (size_t)n;
    }
    return close(fd) ? -errno : 0;
}

static const char *outcome_name(uint32_t o)
{
    switch (o) {
    case PUSH_REFUSED:     return "refused";
    case PUSH_ROLLED_BACK: return "rolled back";
    case PUSH_COMMITTED:   return "committed";
    default:               return "failed";
    }
}

static void incident_close(push_t *p);

static void incident_open(push_t *p)
{
    p->incident = next_incident++;
    if (p->incident > INCIDENTS_KEPT)
        incident_remove(p->incident - INCIDENTS_KEPT);
    char dir[BATON_MAX_PATH];
    snprintf(dir, sizeof dir, "%s/incidents", state_dir);
    mkdir(dir, 0700);
    incident_dir(dir, sizeof dir, p->incident);
    if (mkdir(dir, 0700) && errno != EEXIST) {
        emit(p, "error", "incident %u: %s: %s", p->incident, dir, strerror(errno));
        p->incident = 0;
        return;
    }
    /* a build that shadowed and is still alive sends its flight recording
     * (BM_INCIDENT) when it was refused, or rolled back by a take-back; a
     * promoted build or one that died has nothing to send */
    int alive = p->incoming > 0 && reg_find_pid(p->incoming) && kill(p->incoming, 0) == 0;
    int sends = p->outcome == PUSH_REFUSED || (p->outcome == PUSH_ROLLED_BACK && p->took_back);
    if (!(p->req.flags & PUSH_NO_SHADOW) && p->t_shadow && alive && sends && !p->promoted) {
        p->inc_pending = 1;
        p->t_incident = mono_ms();
        return;
    }
    incident_close(p);
}

static void incident_close(push_t *p)
{
    p->inc_pending = 0;
    if (!p->incident)
        return;
    uint32_t id = p->incident;
    char dir[BATON_MAX_PATH], path[BATON_MAX_PATH + 32];
    incident_dir(dir, sizeof dir, id);
    const bm_incident_t *x = p->have_inc ? &p->inc : NULL;
    int div = x && x->have;

    if (p->have_rec)
        emit(p, "incident", "incident %u saved in %s; replay it with: baton replay %u", id, dir, id);
    else
        emit(p, "incident", "incident %u saved in %s (no flight recording: %s)", id, dir,
             (p->req.flags & PUSH_NO_SHADOW) ? "shadow was skipped" : "the build sent none");

    /* incident.txt */
    char txt[4096], hx[65];
    size_t n = 0;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char when[40];
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
    baton_hex(hx, p->build.sha256, 32);
#define T(...) do { if (n < sizeof txt) n += (size_t)snprintf(txt + n, sizeof txt - n, __VA_ARGS__); } while (0)
    T("incident: %u\n", id);
    T("time: %s\n", when);
    T("push: %u\n", p->id);
    T("path: %s\n", p->req.path);
    T("from: %s\n", p->out_version);
    T("to: %s\n", p->in_version[0] ? p->in_version : "(never started)");
    T("binary: %s\n", p->req.binary);
    T("sha256: %s\n", hx);
    T("signed-by: %s\n", p->build.signed_ok ? p->build.key : "(not signed)");
    T("outcome: %s\n", outcome_name(p->outcome));
    T("reason: %s\n", p->reason[0] ? p->reason : "(none recorded)");
    if (div) {
        T("op: %s #%llu\n", x->op, (unsigned long long)x->seq);
        T("detail: %s\n", x->text);
    }
    if (x)
        T("ops-replayed: %llu\n", (unsigned long long)x->replayed);
    if (p->have_cover) {
        unsigned seen, declared;
        char ops[200], miss[200];
        baton_cover_count(&p->cover, &seen, &declared);
        baton_cover_text(&p->cover, ops, sizeof ops, miss, sizeof miss);
        T("coverage: %u of %u operations (%s); never: %s\n", seen, declared, ops[0] ? ops : "none",
          miss[0] ? miss : "nothing");
    }
    if (p->wait_new_us || p->wait_live_us)
        T("waits: %s up to %u us in one %s; %s up to %u us; budget %u us\n", p->in_version,
          p->wait_new_us, op_name(p->wait_new_op), p->out_version, p->wait_live_us, p->req.budget_us);
    if (p->worst_us)
        T("slowest-op: %u us (budget %u us, %u miss%s)\n", p->worst_us, p->req.budget_us,
          p->violations, p->violations == 1 ? "" : "es");
    if (p->have_rec)
        T("recording: recording.bin (%u ops)\nreplay: baton replay %u\n", p->rec_ops, id);
    else
        T("recording: none\n");
#undef T
    snprintf(path, sizeof path, "%s/incident.txt", dir);
    int wrc = write_file(path, txt, n < sizeof txt ? n : sizeof txt - 1);

    /* events.txt: this push's timeline, oldest first */
    static char ev[MAX_EVENTS * (BM_EVENT_TEXT + 32)];
    size_t el = 0;
    uint32_t first = next_event > MAX_EVENTS ? next_event - MAX_EVENTS : 1;
    for (uint32_t q = first; q < next_event; q++) {
        const bm_event_t *e = &events[q % MAX_EVENTS];
        if (e->seq == q && e->push_id == p->id && el < sizeof ev)
            el += (size_t)snprintf(ev + el, sizeof ev - el, "%6u.%03u  %s\n", e->t_ms / 1000,
                                   e->t_ms % 1000, e->text);
    }
    snprintf(path, sizeof path, "%s/events.txt", dir);
    if (wrc == 0)
        wrc = write_file(path, ev, el < sizeof ev ? el : sizeof ev - 1);
    if (wrc)
        emit(p, "error", "incident %u: writing %s: %s", id, dir, strerror(-wrc));

    /* the dashboard's incident report */
    char reason[400], detail[400], line[2600], replay[48] = "";
    if (p->have_rec)
        snprintf(replay, sizeof replay, "baton replay %u", id);
    json_escape(reason, sizeof reason, p->reason);
    json_escape(detail, sizeof detail, div ? x->text : "");
    uint64_t now_us = mono_ms() * 1000ull;
    uint32_t age_ms = 0;
    if (div && x->t_us && x->t_us <= now_us)
        age_ms = (uint32_t)((now_us - x->t_us) / 1000ull);
    snprintf(line, sizeof line,
             "{\"src\":\"batond\",\"type\":\"incident\",\"id\":%u,\"push\":%u,\"t\":%u,"
             "\"path\":\"%s\",\"driver\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",\"outcome\":\"%s\","
             "\"reason\":\"%s\",\"op\":\"%s\",\"seq\":%llu,\"detail\":\"%s\",\"reg\":\"%s\","
             "\"unit\":\"%s\",\"live\":%.6g,\"new\":%.6g,\"has_values\":%u,\"age_ms\":%u,"
             "\"ops\":%llu,\"recording\":%u,\"dir\":\"%s\",\"replay\":\"%s\","
             "\"wait_new_us\":%u,\"wait_live_us\":%u,\"budget_us\":%u,\"worst_us\":%u}\n",
             id, p->id, (uint32_t)(mono_ms() - t0_ms), p->req.path, p->driver, p->out_version,
             p->in_version, outcome_name(p->outcome), reason, div ? x->op : "",
             div ? (unsigned long long)x->seq : 0ull, detail, div ? x->reg : "", div ? x->unit : "",
             div ? x->live : 0.0, div ? x->nev : 0.0, div ? x->has_values : 0u, age_ms,
             x ? (unsigned long long)x->replayed : 0ull, p->have_rec ? 1u : 0u, dir,
             replay, p->wait_new_us, p->wait_live_us,
             p->req.budget_us, p->worst_us);
    udp_send(line);
    answer_waiters();
}

/* The new build's flight recording, after a refusal or a rollback. */
static void on_incident(int rcvid, const bm_incident_t *m, pid_t sender)
{
    bm_status_reply_t r = { 0, 0 };
    push_t *p = push_find(m->push_id);
    if (!p || p->incoming != sender || !p->inc_pending) {
        r.status = -ENOENT;
        MsgReply(rcvid, EOK, &r, sizeof r);
        return;
    }
    size_t len = m->hdr.len;
    uint8_t *buf = len && len <= (64u << 20) ? malloc(len) : NULL;
    if (len && (!buf || MsgRead(rcvid, buf, len, sizeof *m) != (ssize_t)len)) {
        r.status = -EIO;
        free(buf);
        buf = NULL;
        len = 0;
    }
    MsgReply(rcvid, EOK, &r, sizeof r);
    p->inc = *m;
    p->inc.text[sizeof p->inc.text - 1] = 0;
    p->inc.op[sizeof p->inc.op - 1] = 0;
    p->inc.reg[sizeof p->inc.reg - 1] = 0;
    p->inc.unit[sizeof p->inc.unit - 1] = 0;
    p->have_inc = 1;
    if (len && p->incident) {
        char path[BATON_MAX_PATH + 32];
        incident_dir(path, sizeof path, p->incident);
        strlcat(path, "/recording.bin", sizeof path);
        int rc = write_file(path, buf, len);
        if (rc == 0) {
            p->have_rec = 1;
            p->rec_ops = m->nrec;
        } else {
            emit(p, "error", "incident %u: %s: %s", p->incident, path, strerror(-rc));
        }
    }
    free(buf);
    incident_close(p);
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
    struct _cred_info cred;
    e->uid = client_cred(scoid, &cred) == 0 ? (int)cred.euid : -1;
    user_name(e->uid, e->user, sizeof e->user);
    strlcpy(e->path, h->path, sizeof e->path);
    strlcpy(e->name, h->name, sizeof e->name);
    strlcpy(e->driver, h->driver, sizeof e->driver);
    strlcpy(e->version, h->version, sizeof e->version);
    strlcpy(e->devargs, h->devargs, sizeof e->devargs);
    MsgReply(rcvid, EOK, &r, sizeof r);

    if (h->flags & HELLO_TAKEOVER) {
        e->role = E_INCOMING;
        push_t *p = push_find(h->push_id);
        if (p && p->st == P_SPAWNED && p->rule.run_as[0] && strcmp(e->user, p->rule.run_as)) {
            /* least privilege is part of the policy: a build that kept root
             * (or runs as anyone else) never gets near the device */
            p->policy_refused = 1;
            emit(p, "refused", "refused %s: it runs as %s; policy for %s says run-as %s",
                 h->version, e->user, p->req.path, p->rule.run_as);
            kill(h->pid, SIGKILL);
        } else if (p && p->st == P_SPAWNED) {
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
        emit(NULL, "info", "%s %s registered on %s (pid %d, runs as %s)", h->driver, h->version,
             h->path, h->pid, e->user);
        baton_policy_t pol;
        baton_rule_t rule;
        char perr[200];
        policy_load(&pol, perr, sizeof perr);
        baton_policy_for(&pol, h->path, &rule);
        if (rule.run_as[0] && strcmp(e->user, rule.run_as))
            emit(NULL, "error", "%s %s on %s runs as %s; policy says run-as %s (start it with --user)",
                 h->driver, h->version, h->path, e->user, rule.run_as);
    }
    send_registry();
}

static void send_trust(push_t *p)
{
    char hx[65], pol[400], bin[2 * BATON_MAX_PATH], line[1200];
    baton_hex(hx, p->build.sha256, 32);
    baton_policy_describe(&p->rule, pol, sizeof pol);
    json_escape(bin, sizeof bin, p->req.binary);
    snprintf(line, sizeof line,
             "{\"src\":\"batond\",\"type\":\"trust\",\"push\":%u,\"path\":\"%s\",\"binary\":\"%s\","
             "\"sha256\":\"%s\",\"size\":%llu,\"signed\":%d,\"key\":\"%s\",\"policy\":\"%s\","
             "\"run_as\":\"%s\"}\n",
             p->id, p->req.path, bin, hx, (unsigned long long)p->build.size, p->build.signed_ok,
             p->build.key, pol, p->rule.run_as);
    udp_send(line);
}

static void on_push(int rcvid, const bm_push_t *m, int scoid)
{
    bm_push_reply_t r;
    memset(&r, 0, sizeof r);

    struct _cred_info cred;
    int have_cred = client_cred(scoid, &cred) == 0;
    char who[40];
    user_name(have_cred ? (int)cred.euid : -1, who, sizeof who);
    baton_policy_t pol;
    baton_rule_t rule;
    char perr[240];
    int pl = policy_load(&pol, perr, sizeof perr);
    baton_policy_for(&pol, m->path, &rule);
    baton_push_ask_t ask = {
        .no_shadow = !!(m->flags & PUSH_NO_SHADOW),
        .relax_output = !!(m->flags & PUSH_RELAX_OUTPUT),
        .shadow_ops = m->shadow_min, .watch_ms = m->watch_ms, .budget_us = m->budget_us,
    };
    baton_build_t build;
    memset(&build, 0, sizeof build);
    char copy[BATON_MAX_PATH] = "", run[BATON_MAX_PATH] = "";
    const char *base = strrchr(m->binary, '/') ? strrchr(m->binary, '/') + 1 : m->binary;

    entry_t *owner = reg_find_role(m->path, E_OWNER);
    if (pl < 0) {
        r.status = -EPERM;
        snprintf(r.error, sizeof r.error, "%s; every push is refused until it is fixed", perr);
    } else if (!have_cred || !may_push(&cred, rule.push_group)) {
        r.status = -EPERM;
        snprintf(r.error, sizeof r.error, "%s may not push to %s (policy push-group %s)", who,
                 m->path, rule.push_group[0] ? rule.push_group : "none: root only");
    } else if (baton_policy_check(&rule, &ask, r.error, sizeof r.error)) {
        r.status = -EPERM;
    } else if (!owner) {
        r.status = -ENOENT;
        snprintf(r.error, sizeof r.error, "no baton driver owns %s", m->path);
    } else if (push_active_on(m->path)) {
        r.status = -EBUSY;
        snprintf(r.error, sizeof r.error, "an upgrade of %s is already running", m->path);
    } else if (access(m->binary, X_OK) != 0) {
        r.status = -errno;
        snprintf(r.error, sizeof r.error, "%s: %s", m->binary, strerror(errno));
    } else if (m->cover[0] && (memchr(m->cover, 0, sizeof m->cover) == NULL ||
                               baton_cover_need_parse(m->cover, &(baton_cover_need_t){ 0 }))) {
        r.status = -EINVAL;
        snprintf(r.error, sizeof r.error, "bad --cover %.60s (want REG=LOW..HIGH, like FORCE=-2..2)",
                 m->cover);
    } else if (m->fault[0] && !chaos_ok) {
        r.status = -EPERM;
        snprintf(r.error, sizeof r.error, "fault injection is off (start batond with -F)");
    } else if (m->fault[0] && strncmp(m->fault, "in.", 3) && strncmp(m->fault, "out.", 4)) {
        r.status = -EINVAL;
        snprintf(r.error, sizeof r.error, "bad fault spec %s", m->fault);
    } else if (baton_path_trusted(m->binary, run, sizeof run, NULL, 0)) {
        /* only root can change it: check it and start it where it is (its
         * code pages are then shared with any build already running from
         * the same file) */
        int rc = baton_build_check(run, rule.require_signature, trusted_dir, NULL, &build,
                                   r.error, sizeof r.error);
        if (rc)
            r.status = rc;
    } else {
        /* someone else could swap it after the check: start a private copy
         * of exactly the bytes that were checked */
        char dir[BATON_MAX_PATH];
        int rc = -ENAMETOOLONG;
        if (snprintf(dir, sizeof dir, "%s/builds", state_dir) < (int)sizeof dir &&
            snprintf(copy, sizeof copy, "%s/%u/%s", dir, next_push, base) < (int)sizeof copy) {
            /* builds/<push>/<name>: the process keeps its usual name */
            mkdir(dir, 0700);
            char *slash = strrchr(copy, '/');
            *slash = 0;
            mkdir(copy, 0700);
            *slash = '/';
            rc = baton_build_check(m->binary, rule.require_signature, trusted_dir, copy, &build,
                                   r.error, sizeof r.error);
        } else {
            snprintf(r.error, sizeof r.error, "state directory path too long");
        }
        if (rc) {
            r.status = rc;
            copy[0] = 0;
        } else {
            strlcpy(run, copy, sizeof run);
        }
    }
    push_t *p = r.status ? NULL : push_alloc();
    if (!r.status && !p) {
        r.status = -ENOSPC;
        snprintf(r.error, sizeof r.error, "too many pushes");
    }
    if (r.status) {
        if (copy[0]) {
            unlink(copy);
            *strrchr(copy, '/') = 0;
            rmdir(copy);
        }
        MsgReply(rcvid, EOK, &r, sizeof r);
        /* refusals are audited too, with who asked */
        emit(NULL, "refused", "push of %.40s to %s by %s refused: %s", base, m->path, who, r.error);
        return;
    }

    memset(p, 0, sizeof *p);
    p->used = 1;
    p->id = next_push++;
    p->req = *m;
    p->rule = rule;
    p->build = build;
    strlcpy(p->copy, copy, sizeof p->copy);
    strlcpy(p->run, run, sizeof p->run);
    p->req.shadow_min = ask.shadow_ops;
    p->req.watch_ms = ask.watch_ms;
    p->req.budget_us = ask.budget_us;
    /* coverage: the policy's ranges, plus one the push may add (stricter only) */
    p->nneed = rule.ncover;
    memcpy(p->need, rule.cover, sizeof rule.cover);
    if (m->cover[0] && baton_cover_need_parse(m->cover, &p->need[p->nneed]) == 0)
        p->nneed++;
    if (!p->req.shadow_ms) p->req.shadow_ms = 15000;
    if (!p->req.max_violations) p->req.max_violations = 1;
    p->outgoing = owner->pid;
    strlcpy(p->out_name, owner->name, sizeof p->out_name);
    strlcpy(p->out_version, owner->version, sizeof p->out_version);
    strlcpy(p->driver, owner->driver, sizeof p->driver);
    p->req.fault[sizeof p->req.fault - 1] = 0;
    if (!strncmp(p->req.fault, "out.", 4))
        call_driver(owner->name, BM_FAULT, p->req.fault);
    p->t_start = mono_ms();

    /* argv: binary <owner's device options> --takeover CH --push ID [...] */
    char args[256];
    strlcpy(args, owner->devargs, sizeof args);
    char *argv[48];
    int argc = 0;
    argv[argc++] = p->run;
    for (char *save = NULL, *t = strtok_r(args, " ", &save); t && argc < 38; t = strtok_r(NULL, " ", &save))
        argv[argc++] = t;
    char idbuf[16];
    snprintf(idbuf, sizeof idbuf, "%u", p->id);
    argv[argc++] = "--takeover";
    argv[argc++] = owner->name;
    argv[argc++] = "--push";
    argv[argc++] = idbuf;
    argv[argc++] = "--from";
    argv[argc++] = p->out_version;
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
    int err = posix_spawn(&pid, p->run, NULL, NULL, argv, envp);
    if (err) {
        r.status = -err;
        snprintf(r.error, sizeof r.error, "spawn %s: %s", p->req.binary, strerror(err));
        if (p->copy[0]) {
            unlink(p->copy);
            *strrchr(p->copy, '/') = 0;
            rmdir(p->copy);
        }
        p->used = 0;
        MsgReply(rcvid, EOK, &r, sizeof r);
        emit(NULL, "error", "push of %.40s to %s: %s", base, m->path, r.error);
        return;
    }
    p->incoming = pid;
    p->st = P_SPAWNED;
    r.push_id = p->id;
    MsgReply(rcvid, EOK, &r, sizeof r);
    char hx[65];
    baton_hex(hx, p->build.sha256, 32);
    if (p->build.signed_ok)
        emit(p, "trust", "%s by %s: signature good (key %s, sha256 %.16s)%s", base, who,
             p->build.key, hx, p->copy[0] ? "; started from a private copy" : "");
    else
        emit(p, "trust", "%s by %s: not signed; policy for %s allows that (sha256 %.16s)", base,
             who, p->req.path, hx);
    send_trust(p);
    emit(p, "spawn", "push %s -> %s: started %s (pid %d)", p->out_version, p->req.path,
         p->req.binary, pid);
    if (p->req.fault[0])
        emit(p, "chaos", "fault armed: %s", p->req.fault);
}

/* One line for people, one JSON line for the dashboard, and a warning if
 * the new build busy-waits longer than the watch budget allows (shadow
 * cannot fail a build for time, but it can see it coming). */
static void report_coverage(push_t *p, int ok, const char *why)
{
    const baton_cover_t *c = &p->cover;
    unsigned seen, declared;
    baton_cover_count(c, &seen, &declared);
    char ops[200], miss[200];
    baton_cover_text(c, ops, sizeof ops, miss, sizeof miss);

    /* ranges worth showing: the ones a need names, then written registers,
     * then (if none) a few read ones */
    int pick[BATON_COVER_REGS], np = 0;
    for (uint32_t i = 0; i < c->nregs; i++) {
        int needed = 0;
        for (int k = 0; k < p->nneed; k++)
            needed |= !strcmp(p->need[k].reg, c->reg[i].name);
        if (needed || c->reg[i].nw)
            pick[np++] = (int)i;
    }
    for (uint32_t i = 0; np == 0 && i < c->nregs; i++)
        if (c->reg[i].nr && c->reg[i].unit[0] && np < 4)
            pick[np++] = (int)i;

    char rtxt[200] = "", json[900] = "";
    size_t rl = 0, jl = 0;
    for (int k = 0; k < np; k++) {
        const baton_cover_reg_t *r = &c->reg[pick[k]];
        int w = r->nw > 0;
        uint32_t n = w ? r->nw : r->nr;
        double lo = n ? baton_cover_value(r, w ? r->wmin : r->rmin) : 0;
        double hi = n ? baton_cover_value(r, w ? r->wmax : r->rmax) : 0;
        if (n && rl < sizeof rtxt)
            rl += (size_t)snprintf(rtxt + rl, sizeof rtxt - rl, "; %s %s %.3g..%.3g%s%s", r->name,
                                   w ? "written" : "read", lo, hi, r->unit[0] ? " " : "", r->unit);
        if (jl < sizeof json)
            jl += (size_t)snprintf(json + jl, sizeof json - jl,
                                   "%s{\"reg\":\"%s\",\"kind\":\"%s\",\"lo\":%.6g,\"hi\":%.6g,"
                                   "\"unit\":\"%s\",\"n\":%u}", k ? "," : "", r->name, w ? "w" : "r",
                                   lo, hi, r->unit, n);
    }
    emit(p, "coverage", "coverage: %u of %u operations seen (%s)%s", seen, declared,
         ops[0] ? ops : "none", rtxt);
    if (p->wait_new_us > p->req.budget_us && p->req.budget_us)
        emit(p, "warning", "%s busy-waits up to %u us in one %s (%s: %u us); the watch budget is %u us",
             p->in_version, p->wait_new_us, op_name(p->wait_new_op), p->out_version,
             p->wait_live_us, p->req.budget_us);

    char need[160] = "";
    size_t nl = 0;
    for (int k = 0; k < p->nneed && nl < sizeof need; k++) {
        char t[64];
        baton_cover_need_text(&p->need[k], c, t, sizeof t);
        nl += (size_t)snprintf(need + nl, sizeof need - nl, "%s%s", k ? ", " : "", t);
    }
    char eops[400], emiss[400], ewhy[400], eneed[320];
    json_escape(eops, sizeof eops, ops);
    json_escape(emiss, sizeof emiss, miss);
    json_escape(ewhy, sizeof ewhy, ok ? "" : why);
    json_escape(eneed, sizeof eneed, need);
    char line[2400];
    snprintf(line, sizeof line,
             "{\"src\":\"batond\",\"type\":\"coverage\",\"push\":%u,\"t\":%u,\"path\":\"%s\","
             "\"to\":\"%s\",\"seen\":%u,\"declared\":%u,\"ops\":\"%s\",\"missing\":\"%s\","
             "\"ranges\":[%s],\"need\":\"%s\",\"ok\":%s,\"why\":\"%s\",\"wait_new_us\":%u,"
             "\"budget_us\":%u}\n",
             p->id, (uint32_t)(mono_ms() - t0_ms), p->req.path, p->in_version, seen, declared, eops,
             emiss, json, eneed, ok ? "true" : "false", ewhy, p->wait_new_us, p->req.budget_us);
    udp_send(line);
}

/* Shadow is clean and covered: hand over now, or wait for a quiet moment?
 * With a quiet rule for the path, the handoff waits until the live writes
 * to the rule's register stayed within its limit for its window, so the
 * clients are not held right after a big command. It never waits longer
 * than the rule's max wait: then it hands over anyway and says so. */
static uint32_t quiet_gate(push_t *p, const bm_shadow_report_t *m, uint64_t now)
{
    const baton_quiet_rule_t *q = &p->rule.quiet;
    if (!q->reg[0])
        return DECIDE_GO;
    char rule[128], lim[48];
    baton_quiet_text(q, &p->cover, rule, sizeof rule);
    const char *u = "";
    for (uint32_t i = 0; i < p->cover.nregs; i++)
        if (!strcmp(p->cover.reg[i].name, q->reg))
            u = p->cover.reg[i].unit;
    snprintf(lim, sizeof lim, "+-%g%s%s", q->limit, u[0] ? " " : "", u);
    if (m->quiet_armed < 0) {
        if (!p->quiet_noted_bad) {
            p->quiet_noted_bad = 1;
            emit(p, "quiet", "quiet rule not applied: %s describes no register %s", p->in_version,
                 q->reg);
        }
        return DECIDE_GO;
    }
    if (!p->t_ready) {
        p->t_ready = now;
        p->t_quiet_note = now;
        if (m->quiet_armed > 0 && m->quiet_ms >= q->window_ms) {
            emit(p, "quiet", "quiet: %s has stayed within %s for %u ms", q->reg, lim, m->quiet_ms);
            return DECIDE_GO;
        }
        emit(p, "quiet", "shadow clean; waiting for a quiet moment: %s", rule);
        return DECIDE_CONTINUE;
    }
    uint64_t waited = now - p->t_ready;
    if (m->quiet_armed > 0 && m->quiet_ms >= q->window_ms) {
        emit(p, "quiet", "quiet moment after waiting %llu ms: %s within %s for %u ms",
             (unsigned long long)waited, q->reg, lim, m->quiet_ms);
        return DECIDE_GO;
    }
    if (waited >= q->max_wait_ms) {
        if (m->quiet_armed > 0 && m->quiet_nloud)
            emit(p, "quiet", "no quiet moment in %llu ms (last %s %.2f%s%s, %u ms ago); handing over anyway",
                 (unsigned long long)waited, q->reg, m->quiet_last, u[0] ? " " : "", u, m->quiet_ms);
        else
            emit(p, "quiet", "no quiet moment in %llu ms; handing over anyway",
                 (unsigned long long)waited);
        return DECIDE_GO;
    }
    if (now - p->t_quiet_note >= 1000) {
        p->t_quiet_note = now;
        if (m->quiet_nloud)
            emit(p, "quiet", "waiting for a quiet moment: %s was %.2f%s%s %u ms ago", q->reg,
                 m->quiet_last, u[0] ? " " : "", u, m->quiet_ms);
    }
    return DECIDE_CONTINUE;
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
    int shadowed = !(p->req.flags & PUSH_NO_SHADOW);
    if (shadowed) {
        p->cover = m->cover;
        p->have_cover = 1;
        p->wait_new_us = m->wait_new_us;
        p->wait_live_us = m->wait_live_us;
        p->wait_new_op = m->wait_new_op;
    }
    /* enough ops is not enough: the ops must also have reached what the
     * policy (and the push) say a build has to be judged on */
    char cwhy[200] = "";
    int covered = 1;
    int timed_out = now - p->t_shadow > p->req.shadow_ms;
    if (shadowed && !m->diverged && (m->replayed >= p->req.shadow_min || timed_out))
        covered = baton_cover_check(&m->cover, p->rule.min_coverage, p->need, p->nneed,
                                    cwhy, sizeof cwhy) == 0;

    if (p->owner_lost) {
        d.decision = DECIDE_PROMOTE;
    } else if (!shadowed) {
        d.decision = DECIDE_GO;
    } else if (m->diverged) {
        d.decision = DECIDE_ABORT;
        snprintf(d.reason, sizeof d.reason, "%s", m->first_div);
    } else if (m->replayed >= p->req.shadow_min && covered) {
        d.decision = quiet_gate(p, m, now);
    } else if (timed_out) {
        d.decision = DECIDE_ABORT;
        if (!covered)
            snprintf(d.reason, sizeof d.reason, "not enough coverage in %u ms: %s",
                     p->req.shadow_ms, cwhy);
        else
            snprintf(d.reason, sizeof d.reason, "only %llu ops in %u ms; not enough traffic to judge",
                     (unsigned long long)m->replayed, p->req.shadow_ms);
    } else {
        d.decision = DECIDE_CONTINUE;
    }
    if (shadowed && p->rule.quiet.reg[0]) {
        strlcpy(d.quiet_reg, p->rule.quiet.reg, sizeof d.quiet_reg);
        d.quiet_limit = p->rule.quiet.limit;
    }
    MsgReply(rcvid, EOK, &d, sizeof d);

    if (shadowed && (d.decision == DECIDE_ABORT || d.decision == DECIDE_GO))
        report_coverage(p, d.decision == DECIDE_GO || covered, cwhy);
    if (d.decision == DECIDE_ABORT)
        snprintf(p->reason, sizeof p->reason, "%s", d.reason);
    if (d.decision == DECIDE_CONTINUE && !covered && now - p->t_cover_note >= 1000) {
        p->t_cover_note = now;
        emit(p, "coverage", "shadow: %llu ops, 0 diverged; waiting for coverage: %s",
             (unsigned long long)m->replayed, cwhy);
    }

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
    } else if (!p->t_ready && now - p->t_last_progress >= 1000) {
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
    p->promoted = !!(m->flags & CUTOVER_PROMOTED);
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

static void on_violation(int rcvid, const bm_violation_t *m, pid_t pid)
{
    bm_status_reply_t r = { 0, 0 };
    MsgReply(rcvid, EOK, &r, sizeof r);
    int us = (int)m->us;
    push_t *p = push_by_incoming(pid);
    if (!p || p->st != P_WATCH) {
        if (verbose)
            fprintf(stderr, "[batond] budget miss (%d us) from pid %d: no push watching it\n", us, pid);
        return;
    }
    p->violations++;
    if ((uint32_t)us > p->worst_us)
        p->worst_us = (uint32_t)us;
    emit(p, "budget", "budget miss: an op on %s took %d us (budget %u us)",
         p->req.path, us, p->req.budget_us);
    if (p->violations >= p->req.max_violations) {
        char why[sizeof p->reason];
        snprintf(why, sizeof why, "budget miss: an op took %u us; the budget is %u us",
                 p->worst_us, p->req.budget_us);
        strlcpy(p->reason, why, sizeof p->reason);
        rollback(p, "over budget");
    }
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
        finish(p, p->policy_refused ? PUSH_REFUSED : PUSH_FAILED);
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

static void on_note(int rcvid, const bm_note_t *m, int scoid)
{
    /* only those who may push may write to the audit log */
    struct _cred_info cred;
    baton_policy_t pol;
    char perr[200];
    policy_load(&pol, perr, sizeof perr);
    if (client_cred(scoid, &cred) || !may_push(&cred, pol.rule[0].push_group)) {
        MsgError(rcvid, EPERM);
        return;
    }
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
        } else if (p->inc_pending && now - p->t_incident > 3000) {
            incident_close(p);          /* the build never sent its recording */
        }
    }
    audit_flush(0);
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
        e->uid = reg[i].uid;
    }
    MsgReply(rcvid, EOK, &r, sizeof r);
}

static void on_audit(int rcvid)
{
    bm_audit_reply_t r;
    memset(&r, 0, sizeof r);
    r.seq = audit_seq;
    memcpy(r.head, audit_head, 32);
    strlcpy(r.path, audit_path, sizeof r.path);
    strlcpy(r.opened, audit_opened, sizeof r.opened);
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
    while ((opt = getopt(argc, argv, "t:Fvp:k:s:")) != -1) {
        if (opt == 't')
            setup_udp(optarg);
        else if (opt == 'F')
            chaos_ok = 1;
        else if (opt == 'v')
            verbose = 1;
        else if (opt == 'p')
            policy_file = optarg;
        else if (opt == 'k')
            trusted_dir = optarg;
        else if (opt == 's')
            state_dir = optarg;
        else {
            fprintf(stderr, "usage: batond [-t HOST:PORT] [-F] [-v] [-p POLICY] [-k TRUSTED_DIR] [-s STATE_DIR]\n");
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

    audit_open();
    incidents_init();
    emit(NULL, "info", "batond ready on /dev/name/local/%s%s", BATOND_NAME,
         chaos_ok ? " (fault injection allowed)" : "");
    emit(NULL, audit_opened[0] == 'T' ? "error" : "audit", "audit log %s: %s", audit_path, audit_opened);
    {
        baton_policy_t pol;
        baton_rule_t def;
        char perr[240], d[400];
        int pl = policy_load(&pol, perr, sizeof perr);
        baton_policy_for(&pol, NULL, &def);
        baton_policy_describe(&def, d, sizeof d);
        (void)d;
        if (pl < 0)
            emit(NULL, "error", "%s; every push will be refused until it is fixed", perr);
        else {
            emit(NULL, "policy", "%s: signature %s, push group %s, run as %s",
                 pl ? "no policy file, built-in defaults" : policy_file,
                 def.require_signature ? "required" : "not required",
                 def.push_group[0] ? def.push_group : "(root only)", def.run_as[0] ? def.run_as : "any user");
            emit(NULL, "policy", "limits: shadow >= %u ops, watch >= %u ms, budget <= %u us, skip shadow %s",
                 def.min_shadow_ops, def.min_watch_ms, def.max_budget_us,
                 def.allow_no_shadow ? "allowed" : "forbidden");
        }
        for (int i = 1; pl >= 0 && i < pol.n; i++) {
            baton_rule_t r;
            baton_policy_for(&pol, pol.rule[i].path, &r);
            emit(NULL, "policy", "%s: shadow %s, run as %s", r.path,
                 r.allow_no_shadow ? "may be skipped" : "required", r.run_as[0] ? r.run_as : "any user");
        }
    }

    union {
        struct _pulse      pulse;
        bm_hdr_t           hdr;
        bm_hello_t         hello;
        bm_shadow_report_t report;
        bm_cutover_t       cutover;
        bm_push_t          push;
        bm_wait_t          wait;
        bm_note_t          note;
        bm_violation_t     violation;
        bm_incident_t      incident;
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
        case BM_NOTE:          on_note(rcvid, &msg.note, info.scoid); break;
        case BM_SHADOW_REPORT: on_report(rcvid, &msg.report, info.pid); break;
        case BM_CUTOVER:       on_cutover(rcvid, &msg.cutover, info.pid); break;
        case BM_PUSH:          on_push(rcvid, &msg.push, info.scoid); break;
        case BM_AUDIT:         on_audit(rcvid); break;
        case BM_VIOLATION:     on_violation(rcvid, &msg.violation, info.pid); break;
        case BM_WAIT:          on_wait(rcvid, &msg.wait); break;
        case BM_LIST:          on_list(rcvid); break;
        case BM_INCIDENT:      on_incident(rcvid, &msg.incident, info.pid); break;
        default:               MsgError(rcvid, ENOSYS); break;
        }
    }
}
