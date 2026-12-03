/*
 * libbaton QNX runtime: a resource manager that can hand itself, while
 * serving, to a newer build of the same driver.
 *
 * Roles
 *   PRIMARY   owns the pathname and the hardware, serves every op locally
 *   INCOMING  new build, started by batond with --takeover; shadows the
 *             primary, then receives its state and its pathname
 *   STANDBY   old build after a handoff: no hardware access, relays the
 *             connections it still has, keeps its state so batond can roll
 *             everything back to it
 *   RETIRED   push committed: relays until its last client closes, then exits
 *
 * Per-open (OCB) modes
 *   LOCAL     handled here
 *   RELAY     forwarded to the current owner over our own connection to it
 *   MOVED     the record lives in another build; the client is itself a
 *             relay and gets ESTALE, which makes it re-resolve the pathname
 *
 * Locking: g.lock (driver state, OCB list, role, and every mode change) is
 * taken before o->m. Nothing ever blocks on another process while holding
 * o->m, and the only cross-process calls made while holding g.lock go from
 * the outgoing build to the incoming one, never the other way round.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _QNX_SOURCE 1

struct bocb;
#define IOFUNC_OCB_T        struct bocb
#define RESMGR_OCB_T        struct bocb
#define THREAD_POOL_PARAM_T dispatch_context_t

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <devctl.h>

#include "baton/baton.h"
#include "baton/dcmd.h"
#include "core.h"
#include "proto.h"

/* ------------------------------------------------------------ types */

enum role { R_PRIMARY = 1, R_INCOMING, R_STANDBY, R_RETIRED };
enum omode { O_LOCAL = 1, O_RELAY, O_MOVED };

struct bocb {
    iofunc_ocb_t     hdr;           /* must be first */
    uint64_t         id;
    uint32_t         origin;        /* pid of the client that opened it */
    int              adopted;       /* created by DCMD_BATON_ADOPT: client relays */
    enum omode       mode;
    void            *priv;
    pthread_mutex_t  m;
    int              relay_fd;
    int              relay_busy;
    struct bocb     *next, *prev;
};

struct pending {
    uint64_t        id;
    uint32_t        origin;
    void           *priv;
    struct pending *next;
};

static struct {
    const baton_driver_t *drv;
    const char           *prog;
    int                   verbose;

    /* resource manager */
    dispatch_t             *dpp;
    resmgr_attr_t           rattr;
    resmgr_connect_funcs_t  cf;
    resmgr_io_funcs_t       io;
    iofunc_attr_t           attr;
    iofunc_mount_t          mount;
    iofunc_funcs_t          ocbfuncs;
    int                     path_id;          /* -1 when not attached */
    int                     stage_id;         /* incoming build's placeholder */
    char                    path[BATON_MAX_PATH];
    char                    name[BATON_MAX_NAME];
    name_attach_t          *na;

    /* driver */
    pthread_mutex_t lock;
    enum role       role;
    void           *state;
    baton_dev_t     dev;
    volatile uint32_t *map;
    size_t          map_len;
    struct bocb    *ocbs;
    unsigned        nocbs;
    uint32_t        next_id;
    struct pending *pending;
    /* records we handed to the next build whose clients are relays: kept
     * until the push commits, so a resume after a crash can re-bind them */
    struct pending *transferred;

    /* device options, reused by batond when it spawns a newer build */
    char        devargs[256];
    char        shm_name[64];
    uint64_t    phys;
    size_t      dev_off, dev_size;

    /* shadow producer (when a newer build is watching us) */
    baton_ring_t *ring;
    size_t        ring_bytes;
    char          ring_name[BATON_MAX_NAME];
    uint64_t      ring_seq;

    /* watch (after we took over) */
    int        watch;
    uint32_t   budget_us;
    uint64_t   cps;
    uint64_t   last_violation;

    int        batond;          /* coid, -1 if batond is not running */

    /* takeover options */
    char       peer[BATON_MAX_NAME];
    uint32_t   push_id;
    int        no_shadow;
    unsigned   relax;
} g = { .path_id = -1, .stage_id = -1, .batond = -1 };

static void transferred_free_locked(void);

/* ------------------------------------------------------------ logging */

static void logf_(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "[%s %s %d] ", g.drv ? g.drv->name : "baton",
            g.drv ? g.drv->version : "", getpid());
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
#define LOG(...)  logf_(__VA_ARGS__)
#define VLOG(...) do { if (g.verbose) logf_(__VA_ARGS__); } while (0)

static uint64_t now_us(void)
{
    return ClockCycles() * 1000000ull / g.cps;
}

/* ------------------------------------------------------------- OCBs */

static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr);
static void ocb_free(IOFUNC_OCB_T *o);

static void ocb_link(struct bocb *o)
{
    o->next = g.ocbs;
    o->prev = NULL;
    if (g.ocbs)
        g.ocbs->prev = o;
    g.ocbs = o;
    g.nocbs++;
}

static void ocb_unlink(struct bocb *o)
{
    if (o->prev)
        o->prev->next = o->next;
    else if (g.ocbs == o)
        g.ocbs = o->next;
    if (o->next)
        o->next->prev = o->prev;
    o->next = o->prev = NULL;
    g.nocbs--;
}

static struct bocb *ocb_find(uint64_t id, struct bocb *except)
{
    for (struct bocb *o = g.ocbs; o; o = o->next)
        if (o->id == id && o != except)
            return o;
    return NULL;
}

static void set_mode(struct bocb *o, enum omode m)
{
    pthread_mutex_lock(&o->m);
    o->mode = m;
    pthread_mutex_unlock(&o->m);
}

/* Close a relay connection once nobody is sending on it. Never call this
 * while the peer may be blocked on us (e.g. inside a BM_STATE handler). */
static void relay_reap(struct bocb *o)
{
    int fd = -1;
    pthread_mutex_lock(&o->m);
    if (o->mode != O_RELAY && o->relay_fd >= 0 && o->relay_busy == 0) {
        fd = o->relay_fd;
        o->relay_fd = -1;
    }
    pthread_mutex_unlock(&o->m);
    if (fd >= 0)
        close(fd);
}

/* Close relay fds of every connection that no longer relays. Holding g.lock
 * keeps the OCBs alive; the peer we close towards never waits on our lock. */
static void reap_all(void)
{
    pthread_mutex_lock(&g.lock);
    for (struct bocb *o = g.ocbs; o; o = o->next)
        relay_reap(o);
    pthread_mutex_unlock(&g.lock);
}

/* --------------------------------------------------- shadow producer */

static baton_rec_t *rec_slot(baton_rec_t *buf)
{
    return g.ring ? buf : NULL;
}

static void rec_commit(baton_rec_t *rec)
{
    if (!rec || !g.ring)
        return;
    rec->seq = g.ring_seq++;
    baton_ring_push(g.ring, rec);
}

static void shadow_stop_locked(void)
{
    if (!g.ring)
        return;
    atomic_store(&g.ring->closed, 1);
    munmap(g.ring, g.ring_bytes);
    shm_unlink(g.ring_name);
    g.ring = NULL;
}

/* --------------------------------------------------------- watch */

static void watch_check(uint64_t t0)
{
    if (!g.watch || g.budget_us == 0)
        return;
    uint64_t dt = now_us() - t0;
    if (dt <= g.budget_us)
        return;
    uint64_t t = now_us();
    if (t - g.last_violation < 10000)       /* at most one pulse per 10 ms */
        return;
    g.last_violation = t;
    if (g.batond >= 0)
        MsgSendPulse(g.batond, -1, BP_VIOLATION, (int)(dt > 0x7fffffff ? 0x7fffffff : dt));
}

/* ------------------------------------------------------ open / close */

static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    (void)attr;
    struct bocb *o = calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->priv = calloc(1, g.drv->ocb_size ? g.drv->ocb_size : 1);
    if (!o->priv) {
        free(o);
        return NULL;
    }
    pthread_mutex_init(&o->m, NULL);
    o->relay_fd = -1;
    o->origin = (uint32_t)ctp->info.pid;
    o->mode = O_LOCAL;

    pthread_mutex_lock(&g.lock);
    if (g.role != R_PRIMARY) {
        /* the pathname moved while this open was queued */
        pthread_mutex_unlock(&g.lock);
        free(o->priv);
        free(o);
        errno = EAGAIN;
        return NULL;
    }
    o->id = ((uint64_t)(uint32_t)getpid() << 32) | ++g.next_id;
    baton_rec_t rb, *rec = rec_slot(&rb);
    uint64_t t0 = now_us();
    int rc = baton_run_open(g.drv, g.state, o->priv, &g.dev, o->id, rec);
    rec_commit(rec);
    watch_check(t0);
    if (rc < 0) {
        pthread_mutex_unlock(&g.lock);
        free(o->priv);
        free(o);
        errno = -rc;
        return NULL;
    }
    ocb_link(o);
    pthread_mutex_unlock(&g.lock);
    return o;
}

static void ocb_free(IOFUNC_OCB_T *o)
{
    pthread_mutex_destroy(&o->m);
    free(o->priv);
    free(o);
}

static void *exit_later(void *arg)
{
    (void)arg;
    usleep(50000);
    LOG("retired and idle: exiting");
    exit(0);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *o)
{
    int retired_idle = 0;

    pthread_mutex_lock(&g.lock);
    if (o->mode == O_LOCAL && g.role == R_PRIMARY) {
        baton_rec_t rb, *rec = rec_slot(&rb);
        baton_run_close(g.drv, g.state, o->priv, &g.dev, o->id, rec);
        rec_commit(rec);
    }
    ocb_unlink(o);
    retired_idle = (g.role == R_RETIRED && g.nocbs == 0);
    pthread_mutex_unlock(&g.lock);

    pthread_mutex_lock(&o->m);
    o->mode = O_MOVED;
    pthread_mutex_unlock(&o->m);
    relay_reap(o);              /* busy == 0: this connection is closing */

    if (retired_idle) {
        pthread_t t;
        pthread_create(&t, NULL, exit_later, NULL);
        pthread_detach(t);
    }
    return iofunc_close_ocb_default(ctp, reserved, (void *)o);
}

/* ----------------------------------------------------------- relay */

static int relay_error(int err)
{
    return err == ESTALE || err == EBADF || err == ESRCH || err == ENXIO ||
           err == ECONNREFUSED || err == EHOSTDOWN || err == ENOENT;
}

/* Take a reference on the relay fd. Returns -1 if the OCB is no longer in
 * RELAY mode (the caller should re-dispatch). */
static int relay_get(struct bocb *o)
{
    int fd = -1;
    pthread_mutex_lock(&o->m);
    if (o->mode == O_RELAY && o->relay_fd >= 0) {
        o->relay_busy++;
        fd = o->relay_fd;
    }
    pthread_mutex_unlock(&o->m);
    return fd;
}

static void relay_put(struct bocb *o)
{
    pthread_mutex_lock(&o->m);
    o->relay_busy--;
    pthread_mutex_unlock(&o->m);
    relay_reap(o);
}

/* The build we relay to has gone away or handed off again: find the current
 * owner through the pathname and re-bind this connection there. */
static int relay_reresolve(struct bocb *o, int oldfd)
{
    pthread_mutex_lock(&g.lock);
    int owner_is_us = (g.role == R_PRIMARY);
    pthread_mutex_unlock(&g.lock);
    if (owner_is_us)
        return 0;               /* we took it back; mode is LOCAL by now */

    int fd = open(g.path, O_RDWR);
    if (fd < 0)
        return errno;
    uint64_t id = o->id;
    int err = devctl(fd, DCMD_BATON_ADOPT, &id, sizeof id, NULL);
    if (err != EOK) {
        close(fd);
        return err;
    }
    int stale = -1;
    pthread_mutex_lock(&o->m);
    if (o->mode == O_RELAY && o->relay_fd == oldfd) {
        stale = oldfd;
        o->relay_fd = fd;
        fd = -1;
    }
    pthread_mutex_unlock(&o->m);
    if (fd >= 0)
        close(fd);              /* someone else re-bound first */
    if (stale >= 0) {
        /* other threads may still hold oldfd; it is only closed by us when
         * nobody else is using it */
        pthread_mutex_lock(&o->m);
        int busy = o->relay_busy;
        pthread_mutex_unlock(&o->m);
        if (busy <= 1)
            close(stale);
    }
    VLOG("ocb %llx re-bound to the current owner", (unsigned long long)o->id);
    return EOK;
}

/* --------------------------------------------------------- I/O ops */

#define IOBUF 4096
/* While the owner changes (handoff, or a crash before the standby resumes)
 * the pathname can briefly resolve to nobody; relayed clients wait it out in
 * 1 ms steps rather than see an error. */
#define RELAY_TRIES 64

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *o)
{
    int st = iofunc_read_verify(ctp, msg, (void *)o, NULL);
    if (st != EOK)
        return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    size_t n = msg->i.nbytes > IOBUF ? IOBUF : msg->i.nbytes;
    uint8_t buf[IOBUF];

    for (int tries = 0; tries < RELAY_TRIES; tries++) {
        pthread_mutex_lock(&g.lock);
        if (o->mode == O_LOCAL && g.role == R_PRIMARY) {
            baton_rec_t rb, *rec = rec_slot(&rb);
            uint64_t t0 = now_us();
            ssize_t r = baton_run_read(g.drv, g.state, o->priv, &g.dev, o->id, buf, n, rec);
            rec_commit(rec);
            watch_check(t0);
            pthread_mutex_unlock(&g.lock);
            if (r < 0)
                return (int)-r;
            MsgReply(ctp->rcvid, r, buf, (size_t)r);
            return _RESMGR_NOREPLY;
        }
        int mode = o->mode;
        pthread_mutex_unlock(&g.lock);
        if (mode == O_MOVED)
            return ESTALE;

        int fd = relay_get(o);
        if (fd < 0)
            continue;
        ssize_t r = read(fd, buf, n);
        int err = r < 0 ? errno : EOK;
        relay_put(o);
        if (r >= 0) {
            MsgReply(ctp->rcvid, r, buf, (size_t)r);
            return _RESMGR_NOREPLY;
        }
        if (!relay_error(err))
            return err;
        if (relay_reresolve(o, fd) != EOK)
            usleep(1000);
    }
    return EAGAIN;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *o)
{
    int st = iofunc_write_verify(ctp, msg, (void *)o, NULL);
    if (st != EOK)
        return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    size_t n = _IO_WRITE_GET_NBYTES(msg);
    if (n > IOBUF)
        return EMSGSIZE;
    uint8_t buf[IOBUF];
    if (n && resmgr_msgread(ctp, buf, n, sizeof(msg->i)) != (ssize_t)n)
        return EFAULT;

    for (int tries = 0; tries < RELAY_TRIES; tries++) {
        pthread_mutex_lock(&g.lock);
        if (o->mode == O_LOCAL && g.role == R_PRIMARY) {
            baton_rec_t rb, *rec = rec_slot(&rb);
            uint64_t t0 = now_us();
            ssize_t r = baton_run_write(g.drv, g.state, o->priv, &g.dev, o->id, buf, n, rec);
            rec_commit(rec);
            watch_check(t0);
            pthread_mutex_unlock(&g.lock);
            if (r < 0)
                return (int)-r;
            _IO_SET_WRITE_NBYTES(ctp, r);
            return EOK;
        }
        int mode = o->mode;
        pthread_mutex_unlock(&g.lock);
        if (mode == O_MOVED)
            return ESTALE;

        int fd = relay_get(o);
        if (fd < 0)
            continue;
        ssize_t r = write(fd, buf, n);
        int err = r < 0 ? errno : EOK;
        relay_put(o);
        if (r >= 0) {
            _IO_SET_WRITE_NBYTES(ctp, r);
            return EOK;
        }
        if (!relay_error(err))
            return err;
        if (relay_reresolve(o, fd) != EOK)
            usleep(1000);
    }
    return EAGAIN;
}

/* DCMD_BATON_ADOPT: bind this fresh connection to a record handed over by a
 * peer build (pending), or steal it from one of our own connections (a
 * relay re-binding after a rollback). Called with g.lock held. */
static int adopt_locked(struct bocb *o, uint64_t id, pid_t client)
{
    void *priv = NULL;
    uint32_t origin = 0;

    struct pending **pp = &g.pending;
    while (*pp && (*pp)->id != id)
        pp = &(*pp)->next;
    if (*pp) {
        struct pending *p = *pp;
        *pp = p->next;
        priv = p->priv;
        origin = p->origin;
        free(p);
    } else {
        struct bocb *old = ocb_find(id, o);
        if (!old || old->mode == O_RELAY)
            return ENOENT;
        priv = old->priv;
        old->priv = calloc(1, g.drv->ocb_size ? g.drv->ocb_size : 1);
        origin = old->origin;
        set_mode(old, O_MOVED);
    }

    /* undo the fresh open this connection did, then take the record */
    baton_rec_t rb, *rec = rec_slot(&rb);
    baton_run_close(g.drv, g.state, o->priv, &g.dev, o->id, rec);
    rec_commit(rec);
    free(o->priv);
    o->priv = priv;
    o->id = id;
    o->origin = origin;
    o->adopted = 1;
    VLOG("adopted ocb %llx for pid %d", (unsigned long long)id, client);
    return EOK;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *o)
{
    int st = iofunc_devctl_default(ctp, msg, (void *)o);
    if (st != _RESMGR_DEFAULT)
        return st;

    unsigned dcmd = msg->i.dcmd;
    size_t nbytes = msg->i.nbytes;
    if (nbytes > IOBUF)
        return EMSGSIZE;
    uint8_t in[IOBUF], out[IOBUF];
    size_t in_n = (dcmd & _POSIX_DEVDIR_TO) ? nbytes : 0;
    if (in_n && resmgr_msgread(ctp, in, in_n, sizeof(msg->i)) != (ssize_t)in_n)
        return EFAULT;
    size_t cap = (dcmd & _POSIX_DEVDIR_FROM) ? nbytes : 0;

    if (dcmd == (unsigned)DCMD_BATON_ADOPT) {
        uint64_t id;
        if (in_n < sizeof id)
            return EINVAL;
        memcpy(&id, in, sizeof id);
        pthread_mutex_lock(&g.lock);
        int err = (g.role == R_PRIMARY) ? adopt_locked(o, id, ctp->info.pid) : EAGAIN;
        pthread_mutex_unlock(&g.lock);
        return err;
    }

    for (int tries = 0; tries < RELAY_TRIES; tries++) {
        int ret;
        size_t out_n = cap;
        pthread_mutex_lock(&g.lock);
        if (o->mode == O_LOCAL && g.role == R_PRIMARY) {
            baton_rec_t rb, *rec = rec_slot(&rb);
            uint64_t t0 = now_us();
            ret = baton_run_devctl(g.drv, g.state, o->priv, &g.dev, o->id, dcmd,
                                   in, in_n, out, &out_n, rec);
            rec_commit(rec);
            watch_check(t0);
            pthread_mutex_unlock(&g.lock);
            if (ret < 0)
                return -ret;
        } else {
            int mode = o->mode;
            pthread_mutex_unlock(&g.lock);
            if (mode == O_MOVED)
                return ESTALE;
            int fd = relay_get(o);
            if (fd < 0)
                continue;
            memcpy(out, in, in_n);
            int info = 0;
            int err = devctl(fd, (int)dcmd, out, nbytes, &info);
            relay_put(o);
            if (err != EOK) {
                if (!relay_error(err))
                    return err;
                if (relay_reresolve(o, fd) != EOK)
                    usleep(1000);
                continue;
            }
            ret = info;
            out_n = cap;
        }

        memset(&msg->o, 0, sizeof msg->o);
        msg->o.ret_val = ret;
        msg->o.nbytes = (uint32_t)out_n;
        iov_t iov[2];
        SETIOV(&iov[0], &msg->o, sizeof msg->o);
        SETIOV(&iov[1], out, out_n);
        MsgReplyv(ctp->rcvid, EOK, iov, out_n ? 2 : 1);
        return _RESMGR_NOREPLY;
    }
    return EAGAIN;
}

/* --------------------------------------------------- path & device */

/* Plain registrations of one pathname resolve newest first (LIFO), so the
 * build that attaches last wins every new open(). _RESMGR_FLAG_BEFORE would
 * be wrong here: BEFORE registrations resolve oldest first (FIFO), so a
 * second upgrade would keep resolving to the first build. */
static int path_attach(void)
{
    if (g.path_id >= 0)
        return 0;
    g.path_id = resmgr_attach(g.dpp, &g.rattr, g.path, _FTYPE_ANY,
                              0, &g.cf, &g.io, &g.attr);
    if (g.path_id < 0) {
        LOG("resmgr_attach(%s): %s", g.path, strerror(errno));
        return -errno;
    }
    return 0;
}

static void path_detach(void)
{
    if (g.path_id < 0)
        return;
    resmgr_detach(g.dpp, g.path_id, _RESMGR_DETACH_PATHNAME);
    g.path_id = -1;
}

static int dev_map(void)
{
    void *p;
    if (g.shm_name[0]) {
        int fd = shm_open(g.shm_name, O_RDWR, 0);
        if (fd < 0) {
            LOG("shm_open(%s): %s", g.shm_name, strerror(errno));
            return -errno;
        }
        g.map_len = g.dev_off + g.dev_size;
        p = mmap(NULL, g.map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) {
            LOG("mmap(%s): %s", g.shm_name, strerror(errno));
            return -errno;
        }
        g.map = p;
        baton_dev_init_live(&g.dev, (volatile uint32_t *)((uint8_t *)p + g.dev_off), g.dev_size);
    } else if (g.phys) {
        p = mmap_device_memory(NULL, g.dev_size, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, g.phys);
        if (p == MAP_FAILED) {
            LOG("mmap_device_memory(0x%llx): %s", (unsigned long long)g.phys, strerror(errno));
            return -errno;
        }
        g.map = p;
        g.map_len = g.dev_size;
        baton_dev_init_live(&g.dev, (volatile uint32_t *)p, g.dev_size);
    } else {
        LOG("no device: pass --shm NAME or --phys ADDR");
        return -EINVAL;
    }
    return 0;
}

static void dev_unmap(void)
{
    if (!g.map)
        return;
    if (g.shm_name[0])
        munmap((void *)g.map, g.map_len);
    else
        munmap_device_memory((void *)g.map, g.map_len);
    g.map = NULL;
    g.dev.mode = BDEV_DETACHED;
}

/* ----------------------------------------------------- snapshot I/O */

static int snapshot_locked(uint8_t *buf, size_t cap, size_t *len, unsigned *n)
{
    baton_tlv_w w = { buf, cap, 0, 0 };
    int rc = baton_snapshot_begin(&w, g.drv, g.state);
    if (rc)
        return rc;
    unsigned count = 0;
    for (struct bocb *o = g.ocbs; o; o = o->next) {
        if (o->mode != O_LOCAL)
            continue;
        baton_snapshot_add_ocb(&w, o->id, o->origin, o->priv, g.drv->ocb_size);
        count++;
    }
    if (w.overflow)
        return -E2BIG;
    *len = w.len;
    if (n)
        *n = count;
    return 0;
}

struct import_ctx {
    uint32_t abi;
    int      err;
};

/* Each record either belongs to one of our own connections (we are taking
 * back what we handed over) or waits for its client to DCMD_BATON_ADOPT it. */
static int import_ocb(void *vctx, const baton_snap_ocb_t *s)
{
    struct import_ctx *c = vctx;
    struct bocb *o = ocb_find(s->id, NULL);
    if (o) {
        baton_ocb_import(g.drv, o->priv, s->data, s->len, c->abi);
        set_mode(o, O_LOCAL);
        return 0;
    }
    struct pending *p = calloc(1, sizeof *p);
    if (!p)
        return -ENOMEM;
    p->priv = calloc(1, g.drv->ocb_size ? g.drv->ocb_size : 1);
    if (!p->priv) {
        free(p);
        return -ENOMEM;
    }
    baton_ocb_import(g.drv, p->priv, s->data, s->len, c->abi);
    p->id = s->id;
    p->origin = s->origin;
    p->next = g.pending;
    g.pending = p;
    return 0;
}

static uint32_t snap_abi(const uint8_t *buf, size_t len)
{
    baton_tlv_r r = { buf, len, 0 };
    uint16_t tag, l;
    const void *v;
    uint32_t abi = 0;
    while (baton_tlv_next(&r, &tag, &v, &l) == 1)
        if (tag == BSNAP_ABI)
            baton_tlv_u32(v, l, &abi);
    return abi;
}

/* ------------------------------------------ messages from peers/batond */

static int reply_status(message_context_t *ctp, int32_t status, uint32_t value)
{
    bm_status_reply_t r = { status, value };
    MsgReply(ctp->rcvid, EOK, &r, sizeof r);
    return 0;
}

static void on_shadow_begin(message_context_t *ctp, const bm_shadow_begin_t *m)
{
    static uint8_t snap[BATON_STATE_MAX + 8192];
    static unsigned serial;
    bm_shadow_begin_reply_t r = { 0 };
    uint32_t cap = m->ring_cap ? m->ring_cap : 4096;
    if (cap & (cap - 1))
        cap = 4096;

    pthread_mutex_lock(&g.lock);
    shadow_stop_locked();
    if (g.role != R_PRIMARY) {
        pthread_mutex_unlock(&g.lock);
        r.status = -EAGAIN;
        MsgReply(ctp->rcvid, EOK, &r, sizeof r);
        return;
    }
    snprintf(g.ring_name, sizeof g.ring_name, "/baton.%d.%u", getpid(), ++serial);
    g.ring_bytes = baton_ring_bytes(cap);
    int fd = shm_open(g.ring_name, O_RDWR | O_CREAT | O_EXCL, 0600);
    void *p = MAP_FAILED;
    if (fd >= 0 && ftruncate(fd, (off_t)g.ring_bytes) == 0)
        p = mmap(NULL, g.ring_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fd >= 0)
        close(fd);
    size_t len = 0;
    if (p == MAP_FAILED) {
        r.status = -errno;
        shm_unlink(g.ring_name);
    } else {
        r.status = snapshot_locked(snap, sizeof snap, &len, NULL);
        if (r.status == 0) {
            g.ring = p;
            baton_ring_init(g.ring, cap);
            g.ring_seq = 0;
        } else {
            munmap(p, g.ring_bytes);
            shm_unlink(g.ring_name);
        }
    }
    pthread_mutex_unlock(&g.lock);

    r.snap_len = (uint32_t)len;
    r.ring_bytes = g.ring_bytes;
    strlcpy(r.shm, g.ring_name, sizeof r.shm);
    iov_t iov[2];
    SETIOV(&iov[0], &r, sizeof r);
    SETIOV(&iov[1], snap, len);
    MsgReplyv(ctp->rcvid, EOK, iov, len ? 2 : 1);
    LOG("shadow started for a newer build (snapshot %zu bytes, ring %u ops)", len, cap);
}

static void on_shadow_end(message_context_t *ctp)
{
    pthread_mutex_lock(&g.lock);
    shadow_stop_locked();
    pthread_mutex_unlock(&g.lock);
    reply_status(ctp, 0, 0);
}

/* We are the outgoing build. Everything between taking g.lock and releasing
 * it is the hold window our clients see. */
static void on_quiesce(message_context_t *ctp, const bm_quiesce_t *m)
{
    static uint8_t snap[BATON_STATE_MAX + 8192];
    bm_quiesce_reply_t r = { 0 };
    size_t len = 0;
    unsigned n = 0;

    pthread_mutex_lock(&g.lock);
    uint64_t t0 = now_us();
    if (g.role != R_PRIMARY) {
        r.status = -EAGAIN;
        goto out;
    }
    shadow_stop_locked();
    r.status = snapshot_locked(snap, sizeof snap, &len, &n);
    if (r.status)
        goto out;

    /* hand the state over; the incoming build registers the pathname (newest
     * registration wins) before it replies, so no open() ever fails */
    int coid = name_open(m->name, 0);
    if (coid < 0) {
        r.status = -errno;
        goto out;
    }
    bm_state_t sm = { { BM_STATE, 0, (uint32_t)len }, getpid() };
    iov_t iov[2];
    SETIOV(&iov[0], &sm, sizeof sm);
    SETIOV(&iov[1], snap, len);
    bm_status_reply_t sr = { -EIO, 0 };
    if (MsgSendv(coid, iov, 2, &(iov_t){ .iov_base = &sr, .iov_len = sizeof sr }, 1) < 0)
        sr.status = -errno;
    name_close(coid);
    if (sr.status != 0) {
        r.status = sr.status;
        goto out;
    }

    /* from here on the incoming build owns the pathname and the hardware */
    path_detach();
    g.dev.mode = BDEV_DETACHED;
    g.role = R_STANDBY;
    for (struct bocb *o = g.ocbs; o; o = o->next) {
        if (o->mode != O_LOCAL)
            continue;
        if (o->adopted) {
            struct pending *keep = calloc(1, sizeof *keep);
            if (keep && (keep->priv = malloc(g.drv->ocb_size ? g.drv->ocb_size : 1))) {
                memcpy(keep->priv, o->priv, g.drv->ocb_size);
                keep->id = o->id;
                keep->origin = o->origin;
                keep->next = g.transferred;
                g.transferred = keep;
            } else {
                free(keep);
            }
            set_mode(o, O_MOVED);       /* its client is a relay: ESTALE */
            continue;
        }
        int fd = open(g.path, O_RDWR);
        uint64_t id = o->id;
        if (fd >= 0 && devctl(fd, DCMD_BATON_ADOPT, &id, sizeof id, NULL) == EOK) {
            pthread_mutex_lock(&o->m);
            o->relay_fd = fd;
            o->mode = O_RELAY;
            pthread_mutex_unlock(&o->m);
        } else {
            if (fd >= 0)
                close(fd);
            LOG("ocb %llx could not be re-bound; its client will see ESTALE",
                (unsigned long long)o->id);
            set_mode(o, O_MOVED);
        }
    }
    r.ocbs = n;
out:
    r.hold_us = (uint32_t)(now_us() - t0);
    pthread_mutex_unlock(&g.lock);
    MsgReply(ctp->rcvid, EOK, &r, sizeof r);
    if (r.status == 0)
        LOG("handed off to pid %d: %u connection(s), clients held %u us; now standby",
            m->pid, r.ocbs, r.hold_us);
    else
        LOG("handoff to pid %d failed: %s", m->pid, strerror(-r.status));
}

/* We are the incoming build (or a standby taking things back). */
static void on_state(message_context_t *ctp, const bm_state_t *m)
{
    static uint8_t snap[BATON_STATE_MAX + 8192];
    size_t len = m->hdr.len;
    if (len > sizeof snap) {
        reply_status(ctp, -E2BIG, 0);
        return;
    }
    if (MsgRead(ctp->rcvid, snap, len, sizeof *m) != (ssize_t)len) {
        reply_status(ctp, -EFAULT, 0);
        return;
    }

    pthread_mutex_lock(&g.lock);
    int rc = 0;
    if (g.role != R_INCOMING && g.role != R_STANDBY)
        rc = -EBUSY;
    if (rc == 0 && !g.map)
        rc = dev_map();
    if (rc == 0) {
        struct import_ctx c = { snap_abi(snap, len), 0 };
        void *fresh = calloc(1, g.drv->state_size ? g.drv->state_size : 1);
        rc = fresh ? baton_snapshot_import(snap, len, g.drv, fresh, NULL, import_ocb, &c) : -ENOMEM;
        if (rc == 0) {
            free(g.state);
            g.state = fresh;
        } else {
            free(fresh);
        }
    }
    if (rc == 0)
        rc = path_attach();
    if (rc == 0 && g.stage_id >= 0) {
        resmgr_detach(g.dpp, g.stage_id, _RESMGR_DETACH_PATHNAME);
        g.stage_id = -1;
    }
    if (rc == 0) {
        if (g.shm_name[0])
            baton_dev_init_live(&g.dev, (volatile uint32_t *)((uint8_t *)g.map + g.dev_off), g.dev_size);
        else
            baton_dev_init_live(&g.dev, g.map, g.dev_size);
        g.role = R_PRIMARY;
    }
    pthread_mutex_unlock(&g.lock);
    reply_status(ctp, rc, 0);
    if (rc)
        LOG("state import failed: %s", strerror(-rc));
}

/* Pull everything back from `owner` (live rollback) or from our peer on the
 * first takeover. Runs on a pool thread or the main thread, never holding
 * g.lock, so the owner's BM_STATE can reach another of our threads. */
static int pull_from(const char *owner, uint32_t *hold_us, uint32_t *ocbs, uint32_t *total_us)
{
    int coid = name_open(owner, 0);
    if (coid < 0)
        return -errno;
    bm_quiesce_t q = { { BM_QUIESCE, 0, 0 }, getpid(), { 0 } };
    strlcpy(q.name, g.name, sizeof q.name);
    bm_quiesce_reply_t r = { -EIO, 0, 0 };
    uint64_t t0 = now_us();
    int rc = MsgSend(coid, &q, sizeof q, &r, sizeof r) < 0 ? -errno : r.status;
    uint64_t t1 = now_us();
    name_close(coid);
    if (hold_us)
        *hold_us = r.hold_us;
    if (ocbs)
        *ocbs = r.ocbs;
    if (total_us)
        *total_us = (uint32_t)(t1 - t0);

    /* relay connections we no longer need can be closed now that the peer
     * is no longer blocked on us */
    reap_all();
    return rc;
}

static void on_takeback(message_context_t *ctp, const bm_simple_t *m)
{
    pthread_mutex_lock(&g.lock);
    int ok = (g.role == R_STANDBY);
    pthread_mutex_unlock(&g.lock);
    if (!ok) {
        reply_status(ctp, -EAGAIN, 0);
        return;
    }
    if (!g.map && dev_map() != 0) {
        reply_status(ctp, -EIO, 0);
        return;
    }
    uint32_t hold = 0, n = 0, total = 0;
    int rc = pull_from(m->name, &hold, &n, &total);
    if (rc == 0) {
        pthread_mutex_lock(&g.lock);
        transferred_free_locked();
        pthread_mutex_unlock(&g.lock);
    }
    reply_status(ctp, rc, hold);
    LOG(rc == 0 ? "took everything back (%u connection(s), clients held %u us)"
                : "take-back failed", n, hold);
}

static void on_resume(message_context_t *ctp)
{
    pthread_mutex_lock(&g.lock);
    int rc = 0;
    if (g.role != R_STANDBY) {
        rc = -EAGAIN;
    } else {
        if (!g.map)
            rc = dev_map();
        else if (g.shm_name[0])
            baton_dev_init_live(&g.dev, (volatile uint32_t *)((uint8_t *)g.map + g.dev_off), g.dev_size);
        else
            baton_dev_init_live(&g.dev, g.map, g.dev_size);
        if (rc == 0)
            rc = path_attach();
        if (rc == 0) {
            for (struct bocb *o = g.ocbs; o; o = o->next)
                set_mode(o, O_LOCAL);
            /* records whose relays re-bound to the build that died: make them
             * adoptable here again, unless the connection is still ours */
            while (g.transferred) {
                struct pending *t = g.transferred;
                g.transferred = t->next;
                if (ocb_find(t->id, NULL)) {
                    free(t->priv);
                    free(t);
                } else {
                    t->next = g.pending;
                    g.pending = t;
                }
            }
            g.role = R_PRIMARY;
        }
    }
    pthread_mutex_unlock(&g.lock);
    reply_status(ctp, rc, 0);
    if (rc == 0) {
        LOG("resumed from the state saved at cutover");
        reap_all();
    }
}

static void transferred_free_locked(void)
{
    while (g.transferred) {
        struct pending *t = g.transferred;
        g.transferred = t->next;
        free(t->priv);
        free(t);
    }
}

static void on_retire(message_context_t *ctp)
{
    pthread_mutex_lock(&g.lock);
    if (g.role == R_STANDBY) {
        g.role = R_RETIRED;
        dev_unmap();
        transferred_free_locked();
    }
    int idle = (g.role == R_RETIRED && g.nocbs == 0);
    pthread_mutex_unlock(&g.lock);
    reply_status(ctp, 0, 0);
    LOG("retired%s", idle ? "; no connections left" : "; relaying until clients close");
    if (idle) {
        pthread_t t;
        pthread_create(&t, NULL, exit_later, NULL);
        pthread_detach(t);
    }
}

static int msg_handler(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)flags; (void)handle;
    const void *msg = ctp->msg;
    switch (code) {
    case BM_SHADOW_BEGIN: on_shadow_begin(ctp, msg); break;
    case BM_SHADOW_END:   on_shadow_end(ctp); break;
    case BM_QUIESCE:      on_quiesce(ctp, msg); break;
    case BM_STATE:        on_state(ctp, msg); break;
    case BM_TAKEBACK:     on_takeback(ctp, msg); break;
    case BM_RESUME:       on_resume(ctp); break;
    case BM_RETIRE:       on_retire(ctp); break;
    case BM_WATCH_END:
        g.watch = 0;
        reply_status(ctp, 0, 0);
        LOG("watch window passed; upgrade committed");
        break;
    default:
        MsgError(ctp->rcvid, ENOSYS);
        break;
    }
    return 0;
}

/* -------------------------------------------------------- batond link */

static void hello(int takeover)
{
    g.batond = name_open(BATOND_NAME, 0);
    if (g.batond < 0) {
        LOG("batond is not running: serving without live-upgrade control");
        return;
    }
    bm_hello_t h;
    memset(&h, 0, sizeof h);
    h.hdr.type = BM_HELLO;
    h.pid = getpid();
    h.abi = g.drv->abi;
    h.flags = takeover ? HELLO_TAKEOVER : 0;
    h.push_id = g.push_id;
    strlcpy(h.path, g.path, sizeof h.path);
    strlcpy(h.name, g.name, sizeof h.name);
    strlcpy(h.driver, g.drv->name, sizeof h.driver);
    strlcpy(h.version, g.drv->version, sizeof h.version);
    strlcpy(h.devargs, g.devargs, sizeof h.devargs);
    bm_status_reply_t r;
    if (MsgSend(g.batond, &h, sizeof h, &r, sizeof r) < 0) {
        LOG("batond hello: %s", strerror(errno));
        name_close(g.batond);
        g.batond = -1;
    }
}

/* ---------------------------------------------------- incoming build */

static int shadow_open(int coid, baton_shadow_t *sh, baton_ring_t **ring, size_t *ring_bytes)
{
    static uint8_t buf[sizeof(bm_shadow_begin_reply_t) + BATON_STATE_MAX + 8192];
    bm_shadow_begin_t b = { { BM_SHADOW_BEGIN, 0, 0 }, 8192 };
    if (MsgSend(coid, &b, sizeof b, buf, sizeof buf) < 0)
        return -errno;
    bm_shadow_begin_reply_t *r = (void *)buf;
    if (r->status)
        return r->status;
    int rc = baton_shadow_load(sh, buf + sizeof *r, r->snap_len);
    if (rc)
        return rc;
    int fd = shm_open(r->shm, O_RDWR, 0);
    if (fd < 0)
        return -errno;
    void *p = mmap(NULL, r->ring_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return -errno;
    *ring = p;
    *ring_bytes = r->ring_bytes;
    return 0;
}

static void shadow_close(int coid, baton_ring_t **ring, size_t ring_bytes)
{
    bm_hdr_t e = { BM_SHADOW_END, 0, 0 };
    bm_status_reply_t r;
    MsgSend(coid, &e, sizeof e, &r, sizeof r);
    if (*ring) {
        munmap(*ring, ring_bytes);
        *ring = NULL;
    }
}

static int report(const baton_shadow_t *sh, uint32_t overflow, bm_decision_t *d)
{
    bm_shadow_report_t rep;
    memset(&rep, 0, sizeof rep);
    rep.hdr.type = BM_SHADOW_REPORT;
    rep.push_id = g.push_id;
    rep.overflow = overflow;
    rep.replayed = sh->replayed;
    rep.diverged = sh->diverged;
    rep.skipped = sh->skipped;
    rep.gaps = sh->gaps;
    strlcpy(rep.first_div, sh->first_div, sizeof rep.first_div);
    if (g.batond < 0) {
        /* standalone: accept after 1000 clean ops */
        d->decision = sh->diverged ? DECIDE_ABORT : sh->replayed >= 1000 ? DECIDE_GO : DECIDE_CONTINUE;
        d->budget_us = 0;
        return 0;
    }
    if (MsgSend(g.batond, &rep, sizeof rep, d, sizeof *d) < 0)
        return -errno;
    return 0;
}

static int incoming_run(void)
{
    int coid = name_open(g.peer, 0);
    if (coid < 0) {
        LOG("cannot reach the running build '%s': %s", g.peer, strerror(errno));
        return -errno;
    }

    bm_decision_t d = { DECIDE_GO, 0, "" };
    if (!g.no_shadow) {
        baton_shadow_t sh;
        baton_shadow_init(&sh, g.drv);
        sh.relax = g.relax;
        baton_ring_t *ring = NULL;
        size_t ring_bytes = 0;
        int rc = shadow_open(coid, &sh, &ring, &ring_bytes);
        if (rc) {
            LOG("shadow start failed: %s", strerror(-rc));
            name_close(coid);
            return rc;
        }
        LOG("shadowing the running build");
        uint64_t last_report = now_us();
        for (;;) {
            baton_rec_t rec;
            while (baton_ring_pop(ring, &rec))
                baton_shadow_step(&sh, &rec);
            uint32_t overflow = atomic_load(&ring->overflow);
            if (overflow) {
                /* we fell behind: start over from a fresh snapshot */
                LOG("shadow ring overflowed; resynchronising");
                shadow_close(coid, &ring, ring_bytes);
                rc = shadow_open(coid, &sh, &ring, &ring_bytes);
                if (rc)
                    break;
                continue;
            }
            if (sh.diverged || now_us() - last_report >= 50000) {
                last_report = now_us();
                if (report(&sh, 0, &d) < 0) {
                    d.decision = DECIDE_ABORT;
                    strlcpy(d.reason, "lost batond", sizeof d.reason);
                }
                if (d.decision != DECIDE_CONTINUE)
                    break;
            }
            usleep(2000);
        }
        shadow_close(coid, &ring, ring_bytes);
        LOG("shadow done: %llu ops replayed, %llu diverged%s%s",
            (unsigned long long)sh.replayed, (unsigned long long)sh.diverged,
            sh.first_div[0] ? ": " : "", sh.first_div);
        baton_shadow_free(&sh);
        if (rc) {
            name_close(coid);
            return rc;
        }
    } else if (g.batond >= 0) {
        baton_shadow_t none;
        memset(&none, 0, sizeof none);
        report(&none, 0, &d);
        if (d.decision == DECIDE_CONTINUE)
            d.decision = DECIDE_GO;
    }
    name_close(coid);

    if (d.decision != DECIDE_GO) {
        LOG("upgrade refused: %s", d.reason);
        return -ECANCELED;
    }

    uint32_t hold = 0, n = 0, total = 0;
    int rc = pull_from(g.peer, &hold, &n, &total);
    if (rc) {
        LOG("handoff failed: %s", strerror(-rc));
        return rc;
    }
    g.budget_us = d.budget_us;
    g.watch = d.budget_us > 0;
    LOG("now serving %s (%u connection(s) moved, clients held %u us)", g.path, n, hold);

    if (g.batond >= 0) {
        bm_cutover_t c = { { BM_CUTOVER, 0, 0 }, g.push_id, hold, n };
        bm_status_reply_t r;
        MsgSend(g.batond, &c, sizeof c, &r, sizeof r);
    }
    return 0;
}

/* ------------------------------------------------------------- main */

void baton_usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --path /dev/NAME (--shm NAME | --phys ADDR) [--offset N] --size N\n"
        "          [--threads N] [-v]\n"
        "       started by batond for a live upgrade:\n"
        "          ... --takeover CHANNEL --push ID [--no-shadow] [--relax-output]\n",
        prog);
}

static int parse_args(int argc, char **argv)
{
    char *dv = g.devargs;
    size_t dvcap = sizeof g.devargs;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        int devopt = 1;
        if (!strcmp(a, "--path") && v)            { strlcpy(g.path, v, sizeof g.path); i++; }
        else if (!strcmp(a, "--shm") && v)        { strlcpy(g.shm_name, v, sizeof g.shm_name); i++; }
        else if (!strcmp(a, "--phys") && v)       { g.phys = strtoull(v, NULL, 0); i++; }
        else if (!strcmp(a, "--offset") && v)     { g.dev_off = strtoul(v, NULL, 0); i++; }
        else if (!strcmp(a, "--size") && v)       { g.dev_size = strtoul(v, NULL, 0); i++; }
        else if (!strcmp(a, "-v"))                { g.verbose = 1; }
        else {
            devopt = 0;
            if (!strcmp(a, "--takeover") && v)    { strlcpy(g.peer, v, sizeof g.peer); i++; }
            else if (!strcmp(a, "--push") && v)   { g.push_id = (uint32_t)strtoul(v, NULL, 0); i++; }
            else if (!strcmp(a, "--no-shadow"))   { g.no_shadow = 1; }
            else if (!strcmp(a, "--relax-output")){ g.relax |= BRELAX_OUTPUT; }
            else if (!strcmp(a, "--threads") && v){ i++; }
            else { baton_usage(g.prog); return -1; }
        }
        if (devopt) {
            /* remember device options so batond can start newer builds the
             * same way */
            size_t used = strlen(g.devargs);
            snprintf(dv + used, dvcap - used, "%s%s", used ? " " : "", a);
            if (strcmp(a, "-v")) {
                used = strlen(g.devargs);
                snprintf(dv + used, dvcap - used, " %s", argv[i]);
            }
        }
    }
    if (!g.path[0] || !g.dev_size || (!g.shm_name[0] && !g.phys)) {
        baton_usage(g.prog);
        return -1;
    }
    return 0;
}

int baton_main(const baton_driver_t *drv, int argc, char **argv)
{
    g.drv = drv;
    g.prog = argv[0];
    g.cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    signal(SIGPIPE, SIG_IGN);
    pthread_mutex_init(&g.lock, NULL);

    if (parse_args(argc, argv))
        return 1;
    int takeover = g.peer[0] != 0;

    g.state = calloc(1, drv->state_size ? drv->state_size : 1);
    if (!g.state)
        return 1;

    g.dpp = dispatch_create();
    if (!g.dpp) {
        LOG("dispatch_create: %s", strerror(errno));
        return 1;
    }
    memset(&g.rattr, 0, sizeof g.rattr);
    g.rattr.nparts_max = 2;
    g.rattr.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g.cf, _RESMGR_IO_NFUNCS, &g.io);
    g.io.read = io_read;
    g.io.write = io_write;
    g.io.devctl = io_devctl;
    g.io.close_ocb = io_close_ocb;
    iofunc_attr_init(&g.attr, S_IFCHR | 0666, NULL, NULL);
    memset(&g.ocbfuncs, 0, sizeof g.ocbfuncs);
    g.ocbfuncs.nfuncs = _IOFUNC_NFUNCS;
    g.ocbfuncs.ocb_calloc = ocb_calloc;
    g.ocbfuncs.ocb_free = ocb_free;
    memset(&g.mount, 0, sizeof g.mount);
    g.mount.funcs = &g.ocbfuncs;
    g.attr.mount = &g.mount;

    /* our private channel for batond and peer builds: /dev/name/local/baton.PID */
    snprintf(g.name, sizeof g.name, "baton.%d", getpid());
    g.na = name_attach(g.dpp, g.name, 0);
    if (!g.na) {
        LOG("name_attach(%s): %s", g.name, strerror(errno));
        return 1;
    }
    if (message_attach(g.dpp, NULL, BM_BASE, BM_LAST, msg_handler, NULL) == -1) {
        LOG("message_attach: %s", strerror(errno));
        return 1;
    }

    if (!takeover) {
        if (dev_map())
            return 1;
        if (drv->init && drv->init(g.state, &g.dev) != 0) {
            LOG("driver init failed");
            return 1;
        }
        g.role = R_PRIMARY;
        if (path_attach())
            return 1;
    } else {
        if (dev_map())          /* mapped now, touched only after BM_STATE */
            return 1;
        g.dev.mode = BDEV_DETACHED;
        g.role = R_INCOMING;
        /* The dispatch layer sizes its receive contexts from the attachments
         * present when the thread pool starts; a later resmgr_attach() with a
         * larger message size fails with EINVAL. Register a staging path with
         * the same attributes now; it is dropped once we own the real path. */
        char stage[BATON_MAX_PATH];
        snprintf(stage, sizeof stage, "/dev/baton/%s.%d", drv->name, getpid());
        g.stage_id = resmgr_attach(g.dpp, &g.rattr, stage, _FTYPE_ANY, 0,
                                   &g.cf, &g.io, &g.attr);
        if (g.stage_id < 0) {
            LOG("resmgr_attach(%s): %s", stage, strerror(errno));
            return 1;
        }
    }

    thread_pool_attr_t pa;
    memset(&pa, 0, sizeof pa);
    pa.handle = g.dpp;
    pa.context_alloc = dispatch_context_alloc;
    pa.block_func = dispatch_block;
    pa.unblock_func = dispatch_unblock;
    pa.handler_func = dispatch_handler;
    pa.context_free = dispatch_context_free;
    pa.lo_water = 2;
    pa.increment = 1;
    pa.hi_water = 4;
    pa.maximum = 8;
    thread_pool_t *tp = thread_pool_create(&pa, 0);
    if (!tp || thread_pool_start(tp) == -1) {
        LOG("thread pool: %s", strerror(errno));
        return 1;
    }

    hello(takeover);
    LOG("%s %s on %s (abi %u)", takeover ? "incoming build for" : "serving",
        drv->version, g.path, drv->abi);

    if (takeover && incoming_run() != 0)
        exit(3);                /* batond reports why */

    for (;;)
        pause();
}
