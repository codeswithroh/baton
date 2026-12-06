/*
 * Portable core of libbaton. See core.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "core.h"

/* ================================================================== TLV */

void baton_tlv_put(baton_tlv_w *w, uint16_t tag, const void *val, uint16_t len)
{
    if (w->overflow || w->len + 4u + len > w->cap) {
        w->overflow = 1;
        return;
    }
    uint8_t *p = w->buf + w->len;
    p[0] = (uint8_t)(tag & 0xff);
    p[1] = (uint8_t)(tag >> 8);
    p[2] = (uint8_t)(len & 0xff);
    p[3] = (uint8_t)(len >> 8);
    if (len)
        memcpy(p + 4, val, len);
    w->len += 4u + len;
}

void baton_tlv_put_u32(baton_tlv_w *w, uint16_t tag, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    baton_tlv_put(w, tag, b, 4);
}

void baton_tlv_put_i32(baton_tlv_w *w, uint16_t tag, int32_t v)
{
    baton_tlv_put_u32(w, tag, (uint32_t)v);
}

void baton_tlv_put_u64(baton_tlv_w *w, uint16_t tag, uint64_t v)
{
    uint8_t b[8];
    for (int i = 0; i < 8; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    baton_tlv_put(w, tag, b, 8);
}

int baton_tlv_next(baton_tlv_r *r, uint16_t *tag, const void **val, uint16_t *len)
{
    if (r->pos == r->len)
        return 0;
    if (r->len - r->pos < 4)
        return -1;
    const uint8_t *p = r->buf + r->pos;
    uint16_t l = (uint16_t)(p[2] | (p[3] << 8));
    if (r->len - r->pos - 4 < l)
        return -1;
    *tag = (uint16_t)(p[0] | (p[1] << 8));
    *len = l;
    *val = p + 4;
    r->pos += 4u + l;
    return 1;
}

int baton_tlv_u32(const void *val, uint16_t len, uint32_t *out)
{
    const uint8_t *b = val;
    if (len != 4)
        return -1;
    *out = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return 0;
}

int baton_tlv_i32(const void *val, uint16_t len, int32_t *out)
{
    uint32_t u;
    if (baton_tlv_u32(val, len, &u))
        return -1;
    *out = (int32_t)u;
    return 0;
}

int baton_tlv_u64(const void *val, uint16_t len, uint64_t *out)
{
    const uint8_t *b = val;
    if (len != 8)
        return -1;
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = (v << 8) | b[i];
    *out = v;
    return 0;
}

/* =============================================================== device */

void baton_dev_init_live(baton_dev_t *dev, volatile uint32_t *regs, size_t size)
{
    memset(dev, 0, sizeof *dev);
    dev->mode = BDEV_LIVE;
    dev->regs = regs;
    dev->size = size;
}

const char *baton_div_name(enum baton_div d)
{
    switch (d) {
    case BDIV_NONE:          return "none";
    case BDIV_STATUS:        return "return value differs";
    case BDIV_OUTPUT:        return "reply bytes differ";
    case BDIV_WRITE:         return "register write differs";
    case BDIV_EXTRA_WRITE:   return "extra register write";
    case BDIV_MISSING_WRITE: return "missing register write";
    case BDIV_UNSEEN_READ:   return "reads a register the live build never read";
    case BDIV_UNSHADOWABLE:  return "op too large to shadow";
    }
    return "?";
}

const char *baton_op_name(uint32_t op)
{
    static const char *ops[] = { "?", "open", "close", "read", "write", "devctl" };
    return op <= BOP_DEVCTL ? ops[op] : "?";
}

static void dev_diverge2(baton_dev_t *dev, enum baton_div d, uint32_t off,
                         uint32_t live_off, uint32_t want, uint32_t got)
{
    if (dev->div != BDIV_NONE)
        return;                         /* keep the first one */
    dev->div = d;
    dev->div_off = off;
    dev->div_live_off = live_off;
    dev->div_want = want;
    dev->div_got = got;
}

static void dev_diverge(baton_dev_t *dev, enum baton_div d, uint32_t off,
                        uint32_t want, uint32_t got)
{
    dev_diverge2(dev, d, off, off, want, got);
}

static void trace_add(baton_dev_t *dev, uint8_t kind, uint32_t off, uint32_t val)
{
    baton_rec_t *t = dev->trace;
    if (!t)
        return;
    if (t->nmmio >= BATON_REC_MMIO_MAX) {
        t->flags |= BREC_TRUNC_MMIO;
        return;
    }
    baton_mmio_ev_t *e = &t->mmio[t->nmmio++];
    e->off = off;
    e->val = val;
    e->kind = kind;
    e->used = 0;
}

uint32_t baton_rd32(baton_dev_t *dev, uint32_t off)
{
    switch (dev->mode) {
    case BDEV_LIVE: {
        if (off + 4 > dev->size || (off & 3))
            return 0xffffffffu;
        uint32_t v = dev->regs[off / 4];
        trace_add(dev, BMMIO_READ, off, v);
        return v;
    }
    case BDEV_REPLAY: {
        baton_rec_t *r = dev->replay;
        for (uint16_t i = 0; i < r->nmmio; i++) {
            baton_mmio_ev_t *e = &r->mmio[i];
            if (e->kind == BMMIO_READ && !e->used && e->off == off) {
                e->used = 1;
                return e->val;
            }
        }
        dev_diverge(dev, BDIV_UNSEEN_READ, off, 0, 0);
        return 0;
    }
    case BDEV_DETACHED:
    default:
        return 0xffffffffu;
    }
}

void baton_wr32(baton_dev_t *dev, uint32_t off, uint32_t val)
{
    switch (dev->mode) {
    case BDEV_LIVE:
        if (off + 4 > dev->size || (off & 3))
            return;
        dev->regs[off / 4] = val;
        trace_add(dev, BMMIO_WRITE, off, val);
        return;
    case BDEV_REPLAY: {
        baton_rec_t *r = dev->replay;
        uint16_t i = dev->replay_wpos;
        while (i < r->nmmio && r->mmio[i].kind != BMMIO_WRITE)
            i++;
        if (i >= r->nmmio) {
            dev_diverge(dev, BDIV_EXTRA_WRITE, off, 0, val);
            return;
        }
        baton_mmio_ev_t *e = &r->mmio[i];
        e->used = 1;
        dev->replay_wpos = (uint16_t)(i + 1);
        if (e->off != off || e->val != val)
            dev_diverge2(dev, BDIV_WRITE, off, e->off, e->val, val);
        return;
    }
    case BDEV_DETACHED:
    default:
        return;
    }
}

static void busy_wait_us(uint32_t us)
{
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t end = (uint64_t)t0.tv_sec * 1000000000ull + (uint64_t)t0.tv_nsec + (uint64_t)us * 1000ull;
    do {
        clock_gettime(CLOCK_MONOTONIC, &t);
    } while ((uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec < end);
}

void baton_delay_us(baton_dev_t *dev, uint32_t us)
{
    if (dev->mode == BDEV_REPLAY) {
        /* not waited, but counted: a build that busy-waits longer than the
         * watch budget allows shows up in shadow and in replay */
        dev->wait_us += us;
        return;
    }
    if (dev->mode != BDEV_LIVE)
        return;
    if (dev->trace)
        dev->trace->wait_us += us;
    if (dev->delay)
        dev->delay(us);
    else
        busy_wait_us(us);
}

/* ================================================================= ring */

size_t baton_ring_bytes(uint32_t cap)
{
    return sizeof(baton_ring_t) + (size_t)cap * sizeof(baton_rec_t);
}

void baton_ring_init(baton_ring_t *r, uint32_t cap)
{
    r->magic = BATON_RING_MAGIC;
    r->cap = cap;
    atomic_store(&r->head, 0);
    atomic_store(&r->tail, 0);
    atomic_store(&r->overflow, 0);
    atomic_store(&r->closed, 0);
}

int baton_ring_push(baton_ring_t *r, const baton_rec_t *rec)
{
    uint64_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (head - tail >= r->cap) {
        atomic_store_explicit(&r->overflow, 1, memory_order_release);
        return -1;
    }
    r->slot[head & (r->cap - 1)] = *rec;
    atomic_store_explicit(&r->head, head + 1, memory_order_release);
    return 0;
}

int baton_ring_pop(baton_ring_t *r, baton_rec_t *out)
{
    uint64_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    if (tail == head)
        return 0;
    *out = r->slot[tail & (r->cap - 1)];
    atomic_store_explicit(&r->tail, tail + 1, memory_order_release);
    return 1;
}

/* ======================================================= op execution */

static void rec_begin(baton_rec_t *rec, baton_dev_t *dev, uint32_t op, uint64_t id)
{
    if (!rec)
        return;
    memset(rec, 0, offsetof(baton_rec_t, in));
    rec->op = op;
    rec->ocb_id = id;
    dev->trace = rec;
}

static void rec_io(uint8_t *dst, uint16_t *dlen, uint16_t *flags, const void *src, size_t n)
{
    if (n > BATON_REC_IO_MAX) {
        *flags |= BREC_TRUNC_IO;
        n = BATON_REC_IO_MAX;
    }
    if (n)
        memcpy(dst, src, n);
    *dlen = (uint16_t)n;
}

int32_t baton_run_open(const baton_driver_t *drv, void *state, void *ocb,
                       baton_dev_t *dev, uint64_t ocb_id, baton_rec_t *rec)
{
    rec_begin(rec, dev, BOP_OPEN, ocb_id);
    int rc = drv->open ? drv->open(state, ocb, dev) : 0;
    if (rec) {
        rec->status = rc;
        dev->trace = NULL;
    }
    return rc;
}

void baton_run_close(const baton_driver_t *drv, void *state, void *ocb,
                     baton_dev_t *dev, uint64_t ocb_id, baton_rec_t *rec)
{
    rec_begin(rec, dev, BOP_CLOSE, ocb_id);
    if (drv->close)
        drv->close(state, ocb, dev);
    if (rec)
        dev->trace = NULL;
}

ssize_t baton_run_read(const baton_driver_t *drv, void *state, void *ocb,
                       baton_dev_t *dev, uint64_t ocb_id, void *buf, size_t n,
                       baton_rec_t *rec)
{
    rec_begin(rec, dev, BOP_READ, ocb_id);
    ssize_t rc = drv->read ? drv->read(state, ocb, dev, buf, n) : -ENOSYS;
    if (rec) {
        rec->arg = (uint32_t)n;
        rec->status = (int32_t)rc;
        if (rc > 0)
            rec_io(rec->out, &rec->out_len, &rec->flags, buf, (size_t)rc);
        dev->trace = NULL;
    }
    return rc;
}

ssize_t baton_run_write(const baton_driver_t *drv, void *state, void *ocb,
                        baton_dev_t *dev, uint64_t ocb_id, const void *buf,
                        size_t n, baton_rec_t *rec)
{
    rec_begin(rec, dev, BOP_WRITE, ocb_id);
    if (rec)
        rec_io(rec->in, &rec->in_len, &rec->flags, buf, n);
    ssize_t rc = drv->write ? drv->write(state, ocb, dev, buf, n) : -ENOSYS;
    if (rec) {
        rec->status = (int32_t)rc;
        dev->trace = NULL;
    }
    return rc;
}

int baton_run_devctl(const baton_driver_t *drv, void *state, void *ocb,
                     baton_dev_t *dev, uint64_t ocb_id, unsigned dcmd,
                     const void *in, size_t in_len, void *out,
                     size_t *out_len, baton_rec_t *rec)
{
    rec_begin(rec, dev, BOP_DEVCTL, ocb_id);
    if (rec) {
        rec->arg = dcmd;
        rec->cap = (uint32_t)*out_len;
        rec_io(rec->in, &rec->in_len, &rec->flags, in, in_len);
    }
    int rc;
    if (drv->devctl) {
        rc = drv->devctl(state, ocb, dev, dcmd, in, in_len, out, out_len);
    } else {
        *out_len = 0;
        rc = -ENOTTY;
    }
    if (rec) {
        rec->status = rc;
        if (rc >= 0)
            rec_io(rec->out, &rec->out_len, &rec->flags, out, *out_len);
        dev->trace = NULL;
    }
    return rc;
}

/* ============================================================ snapshots */

int baton_snapshot_begin(baton_tlv_w *w, const baton_driver_t *drv, const void *state)
{
    baton_tlv_put_u32(w, BSNAP_MAGIC, BATON_SNAP_MAGIC);
    baton_tlv_put_u32(w, BSNAP_ABI, drv->abi);
    baton_tlv_put(w, BSNAP_DRIVER, drv->name, (uint16_t)strlen(drv->name));

    uint8_t inner[BATON_STATE_MAX];
    baton_tlv_w iw = { inner, sizeof inner, 0, 0 };
    if (drv->export_state) {
        int rc = drv->export_state(state, &iw);
        if (rc)
            return rc;
    }
    if (iw.overflow)
        return -E2BIG;
    baton_tlv_put(w, BSNAP_STATE, inner, (uint16_t)iw.len);
    return w->overflow ? -E2BIG : 0;
}

void baton_snapshot_add_ocb(baton_tlv_w *w, uint64_t id, uint32_t origin,
                            const void *ocb, size_t len)
{
    uint8_t tmp[12 + 1024];
    if (len > 1024)
        len = 1024;
    for (int i = 0; i < 8; i++)
        tmp[i] = (uint8_t)(id >> (8 * i));
    for (int i = 0; i < 4; i++)
        tmp[8 + i] = (uint8_t)(origin >> (8 * i));
    if (len)
        memcpy(tmp + 12, ocb, len);
    baton_tlv_put(w, BSNAP_OCB, tmp, (uint16_t)(12 + len));
}

int baton_snapshot_import(const uint8_t *buf, size_t len, const baton_driver_t *drv,
                          void *state, uint32_t *from_abi,
                          int (*on_ocb)(void *ctx, const baton_snap_ocb_t *o),
                          void *ctx)
{
    baton_tlv_r r = { buf, len, 0 };
    uint16_t tag, l;
    const void *v;
    uint32_t magic = 0, abi = 0;
    int have_state = 0, rc;

    while ((rc = baton_tlv_next(&r, &tag, &v, &l)) == 1) {
        switch (tag) {
        case BSNAP_MAGIC:
            if (baton_tlv_u32(v, l, &magic) || magic != BATON_SNAP_MAGIC)
                return -EINVAL;
            break;
        case BSNAP_ABI:
            if (baton_tlv_u32(v, l, &abi))
                return -EINVAL;
            break;
        case BSNAP_DRIVER:
            if (l != strlen(drv->name) || memcmp(v, drv->name, l) != 0)
                return -EXDEV;          /* not the same driver */
            break;
        case BSNAP_STATE: {
            if (magic != BATON_SNAP_MAGIC)
                return -EINVAL;
            baton_tlv_r ir = { v, l, 0 };
            if (drv->import_state) {
                int irc = drv->import_state(state, &ir, abi);
                if (irc)
                    return irc;
            }
            have_state = 1;
            break;
        }
        case BSNAP_OCB: {
            if (l < 12)
                return -EINVAL;
            const uint8_t *p = v;
            baton_snap_ocb_t o;
            o.id = 0;
            for (int i = 7; i >= 0; i--)
                o.id = (o.id << 8) | p[i];
            o.origin = (uint32_t)p[8] | ((uint32_t)p[9] << 8) |
                       ((uint32_t)p[10] << 16) | ((uint32_t)p[11] << 24);
            o.data = p + 12;
            o.len = l - 12u;
            if (on_ocb) {
                int orc = on_ocb(ctx, &o);
                if (orc)
                    return orc;
            }
            break;
        }
        default:
            break;                      /* newer tag: ignore */
        }
    }
    if (rc < 0 || !have_state)
        return -EINVAL;
    if (from_abi)
        *from_abi = abi;
    return 0;
}

int baton_ocb_import(const baton_driver_t *drv, void *ocb,
                     const void *data, size_t len, uint32_t from_abi)
{
    if (drv->import_ocb)
        return drv->import_ocb(ocb, data, len, from_abi);
    memset(ocb, 0, drv->ocb_size);
    memcpy(ocb, data, len < drv->ocb_size ? len : drv->ocb_size);
    return 0;
}

/* =============================================================== shadow */

int baton_shadow_init(baton_shadow_t *sh, const baton_driver_t *drv)
{
    memset(sh, 0, sizeof *sh);
    sh->drv = drv;
    sh->state = calloc(1, drv->state_size ? drv->state_size : 1);
    if (!sh->state)
        return -ENOMEM;
    sh->dev.mode = BDEV_REPLAY;
    return 0;
}

static void shadow_drop_ocbs(baton_shadow_t *sh)
{
    for (size_t i = 0; i < sh->nocbs; i++)
        free(sh->ocbs[i].priv);
    sh->nocbs = 0;
}

void baton_shadow_free(baton_shadow_t *sh)
{
    shadow_drop_ocbs(sh);
    free(sh->ocbs);
    free(sh->state);
    memset(sh, 0, sizeof *sh);
}

static baton_shadow_ocb_t *shadow_ocb_add(baton_shadow_t *sh, uint64_t id)
{
    if (sh->nocbs == sh->cap) {
        size_t ncap = sh->cap ? sh->cap * 2 : 8;
        baton_shadow_ocb_t *n = realloc(sh->ocbs, ncap * sizeof *n);
        if (!n)
            return NULL;
        sh->ocbs = n;
        sh->cap = ncap;
    }
    void *priv = calloc(1, sh->drv->ocb_size ? sh->drv->ocb_size : 1);
    if (!priv)
        return NULL;
    baton_shadow_ocb_t *o = &sh->ocbs[sh->nocbs++];
    o->id = id;
    o->priv = priv;
    return o;
}

static baton_shadow_ocb_t *shadow_ocb_find(baton_shadow_t *sh, uint64_t id)
{
    for (size_t i = 0; i < sh->nocbs; i++)
        if (sh->ocbs[i].id == id)
            return &sh->ocbs[i];
    return NULL;
}

static void shadow_ocb_del(baton_shadow_t *sh, uint64_t id)
{
    for (size_t i = 0; i < sh->nocbs; i++) {
        if (sh->ocbs[i].id == id) {
            free(sh->ocbs[i].priv);
            sh->ocbs[i] = sh->ocbs[--sh->nocbs];
            return;
        }
    }
}

struct shadow_load_ctx {
    baton_shadow_t *sh;
    uint32_t        abi;
};

static int shadow_load_ocb(void *vctx, const baton_snap_ocb_t *o)
{
    struct shadow_load_ctx *c = vctx;
    baton_shadow_ocb_t *so = shadow_ocb_add(c->sh, o->id);
    if (!so)
        return -ENOMEM;
    return baton_ocb_import(c->sh->drv, so->priv, o->data, o->len, c->abi);
}

int baton_shadow_load(baton_shadow_t *sh, const uint8_t *snap, size_t len)
{
    shadow_drop_ocbs(sh);
    memset(sh->state, 0, sh->drv->state_size ? sh->drv->state_size : 1);

    /* The ocb callback needs the exporter's abi, which arrives in the header
     * before any ocb record; peek it first. */
    struct shadow_load_ctx c = { sh, 0 };
    baton_tlv_r r = { snap, len, 0 };
    uint16_t tag, l;
    const void *v;
    while (baton_tlv_next(&r, &tag, &v, &l) == 1)
        if (tag == BSNAP_ABI)
            baton_tlv_u32(v, l, &c.abi);

    int rc = baton_snapshot_import(snap, len, sh->drv, sh->state, NULL,
                                   shadow_load_ocb, &c);
    sh->expected_seq = 0;
    return rc;
}

static enum baton_div shadow_finish(baton_shadow_t *sh, const baton_rec_t *rec,
                                    int32_t status, const void *out, size_t out_len)
{
    baton_dev_t *dev = &sh->dev;
    enum baton_div d = dev->div;

    if (d == BDIV_NONE) {
        for (uint16_t i = 0; i < rec->nmmio; i++) {
            if (rec->mmio[i].kind == BMMIO_WRITE && !rec->mmio[i].used) {
                dev_diverge(dev, BDIV_MISSING_WRITE, rec->mmio[i].off, rec->mmio[i].val, 0);
                d = dev->div;
                break;
            }
        }
    }
    if (d == BDIV_NONE && status != rec->status) {
        dev_diverge(dev, BDIV_STATUS, 0, (uint32_t)rec->status, (uint32_t)status);
        d = dev->div;
    }
    if (d == BDIV_NONE && !(sh->relax & BRELAX_OUTPUT) && status >= 0) {
        size_t n = out_len > BATON_REC_IO_MAX ? BATON_REC_IO_MAX : out_len;
        if (n != rec->out_len || (n && memcmp(out, rec->out, n) != 0)) {
            dev_diverge(dev, BDIV_OUTPUT, 0, rec->out_len, (uint32_t)n);
            d = dev->div;
        }
    }

    if (dev->wait_us > sh->wait_new_max) {
        sh->wait_new_max = dev->wait_us;
        sh->wait_new_op = rec->op;
    }
    if (rec->wait_us > sh->wait_live_max)
        sh->wait_live_max = rec->wait_us;

    if (d != BDIV_NONE) {
        sh->diverged++;
        if (!sh->have_div) {
            sh->have_div = 1;
            sh->div_kind = d;
            sh->div_off = dev->div_off;
            sh->div_live_off = dev->div_live_off;
            sh->div_want = dev->div_want;
            sh->div_got = dev->div_got;
            sh->div_status = status;
        }
        if (!sh->first_div[0]) {
            snprintf(sh->first_div, sizeof sh->first_div,
                     "%s #%llu: %s (reg 0x%02x: live 0x%x, new 0x%x)",
                     baton_op_name(rec->op),
                     (unsigned long long)rec->seq, baton_div_name(d),
                     dev->div_off, dev->div_want, dev->div_got);
        }
    }
    sh->replayed++;
    return d;
}

static enum baton_div shadow_step1(baton_shadow_t *sh, const baton_rec_t *rec_in)
{
    /* The replayer marks mmio events as used, so work on a copy. */
    baton_rec_t rec = *rec_in;
    baton_dev_t *dev = &sh->dev;
    const baton_driver_t *drv = sh->drv;

    if (rec.seq != sh->expected_seq)
        sh->gaps++;
    sh->expected_seq = rec.seq + 1;

    if (rec.flags & (BREC_TRUNC_IO | BREC_TRUNC_MMIO)) {
        sh->skipped++;
        return BDIV_NONE;
    }

    dev->mode = BDEV_REPLAY;
    dev->replay = &rec;
    dev->replay_wpos = 0;
    dev->div = BDIV_NONE;
    dev->wait_us = 0;
    for (uint16_t i = 0; i < rec.nmmio; i++)
        rec.mmio[i].used = 0;

    baton_shadow_ocb_t *o = NULL;
    if (rec.op != BOP_OPEN) {
        o = shadow_ocb_find(sh, rec.ocb_id);
        if (!o) {
            sh->skipped++;
            return BDIV_NONE;
        }
    }

    switch (rec.op) {
    case BOP_OPEN: {
        o = shadow_ocb_add(sh, rec.ocb_id);
        if (!o)
            return BDIV_NONE;
        int rc = drv->open ? drv->open(sh->state, o->priv, dev) : 0;
        enum baton_div d = shadow_finish(sh, &rec, rc, NULL, 0);
        if (rc < 0)
            shadow_ocb_del(sh, rec.ocb_id);
        return d;
    }
    case BOP_CLOSE: {
        if (drv->close)
            drv->close(sh->state, o->priv, dev);
        enum baton_div d = shadow_finish(sh, &rec, rec.status, NULL, 0);
        shadow_ocb_del(sh, rec.ocb_id);
        return d;
    }
    case BOP_READ: {
        uint8_t buf[4096];
        size_t n = rec.arg > sizeof buf ? sizeof buf : rec.arg;
        ssize_t rc = drv->read ? drv->read(sh->state, o->priv, dev, buf, n) : -ENOSYS;
        return shadow_finish(sh, &rec, (int32_t)rc, buf, rc > 0 ? (size_t)rc : 0);
    }
    case BOP_WRITE: {
        ssize_t rc = drv->write ? drv->write(sh->state, o->priv, dev, rec.in, rec.in_len) : -ENOSYS;
        return shadow_finish(sh, &rec, (int32_t)rc, NULL, 0);
    }
    case BOP_DEVCTL: {
        uint8_t out[4096];
        size_t out_len = rec.cap > sizeof out ? sizeof out : rec.cap;
        int rc;
        if (drv->devctl) {
            rc = drv->devctl(sh->state, o->priv, dev, rec.arg, rec.in, rec.in_len, out, &out_len);
        } else {
            rc = -ENOTTY;
            out_len = 0;
        }
        return shadow_finish(sh, &rec, rc, out, rc >= 0 ? out_len : 0);
    }
    default:
        sh->skipped++;
        return BDIV_NONE;
    }
}

enum baton_div baton_shadow_step(baton_shadow_t *sh, const baton_rec_t *rec)
{
    int had = sh->have_div;
    enum baton_div d = shadow_step1(sh, rec);
    if (!had && sh->have_div)
        sh->div_rec = *rec;             /* the live build's record of the op */
    return d;
}

/* Everything the shadow rebuilt from the live build's traffic, in the same
 * format as a live snapshot. If the live build dies mid-shadow, the incoming
 * build becomes the owner from this (hot-standby promotion). */
int baton_shadow_export(const baton_shadow_t *sh, uint8_t *buf, size_t cap, size_t *len)
{
    baton_tlv_w w = { buf, cap, 0, 0 };
    int rc = baton_snapshot_begin(&w, sh->drv, sh->state);
    if (rc)
        return rc;
    for (size_t i = 0; i < sh->nocbs; i++)
        baton_snapshot_add_ocb(&w, sh->ocbs[i].id, 0, sh->ocbs[i].priv, sh->drv->ocb_size);
    if (w.overflow)
        return -E2BIG;
    *len = w.len;
    return 0;
}

/* ======================================================== fault injection */

int baton_fault_parse(const char *spec, baton_fault_t *f)
{
    memset(f, 0, sizeof *f);
    if (!spec || !*spec)
        return 0;
    const char *colon = strchr(spec, ':');
    if (!colon || colon == spec || (size_t)(colon - spec) >= sizeof f->phase)
        return -EINVAL;
    if (strncmp(spec, "in.", 3) && strncmp(spec, "out.", 4))
        return -EINVAL;
    memcpy(f->phase, spec, (size_t)(colon - spec));
    f->phase[colon - spec] = 0;
    const char *a = colon + 1;
    if (!strcmp(a, "kill")) {
        f->action = BFAULT_KILL;
    } else if (!strcmp(a, "exit")) {
        f->action = BFAULT_EXIT;
    } else if (!strncmp(a, "stall=", 6)) {
        char *end;
        unsigned long ms = strtoul(a + 6, &end, 10);
        if (end == a + 6 || *end || ms == 0 || ms > 60000)
            return -EINVAL;
        f->action = BFAULT_STALL;
        f->ms = (uint32_t)ms;
    } else {
        memset(f, 0, sizeof *f);
        return -EINVAL;
    }
    return 0;
}
