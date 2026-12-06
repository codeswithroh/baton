/*
 * Flight recorder, recording format, replay and plain-words explanations.
 * See flight.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "flight.h"

/* ============================================================ recorder */

int baton_flight_init(baton_flight_t *f, size_t cap)
{
    memset(f, 0, sizeof *f);
    f->cap = cap ? cap : 1024;
    f->rec = malloc(f->cap * sizeof *f->rec);
    f->snap_cap = BATON_STATE_MAX + 8192;
    f->snap = malloc(f->snap_cap);
    if (!f->rec || !f->snap) {
        baton_flight_free(f);
        return -ENOMEM;
    }
    return 0;
}

void baton_flight_free(baton_flight_t *f)
{
    free(f->rec);
    free(f->snap);
    memset(f, 0, sizeof *f);
}

int baton_flight_start(baton_flight_t *f, const uint8_t *snap, size_t len)
{
    if (!f->snap || len > f->snap_cap)
        return -E2BIG;
    memcpy(f->snap, snap, len);
    f->snap_len = len;
    f->checkpoint = 0;
    f->n = 0;
    f->folded = 0;
    return 0;
}

int baton_flight_add(baton_flight_t *f, const baton_shadow_t *sh, const baton_rec_t *rec)
{
    if (!f->rec)
        return -EINVAL;
    if (f->n == f->cap) {
        size_t len = 0;
        int rc = baton_shadow_export(sh, f->snap, f->snap_cap, &len);
        if (rc)
            return rc;
        f->snap_len = len;
        f->checkpoint = 1;
        f->folded += f->n;
        f->n = 0;
    }
    f->rec[f->n++] = *rec;
    return 0;
}

/* ========================================================= file format */

typedef struct wbuf { uint8_t *p; size_t cap, len; int bad; } wbuf_t;

static void put(wbuf_t *w, const void *v, size_t n)
{
    if (w->bad || w->len + n > w->cap) {
        w->bad = 1;
        return;
    }
    memcpy(w->p + w->len, v, n);
    w->len += n;
}
static void put_u8(wbuf_t *w, uint8_t v) { put(w, &v, 1); }
static void put_u16(wbuf_t *w, uint16_t v) { uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; put(w, b, 2); }
static void put_u32(wbuf_t *w, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    put(w, b, 4);
}
static void put_u64(wbuf_t *w, uint64_t v) { put_u32(w, (uint32_t)v); put_u32(w, (uint32_t)(v >> 32)); }
static void put_str(wbuf_t *w, const char *s, size_t n)
{
    char tmp[64] = { 0 };
    snprintf(tmp, n < sizeof tmp ? n : sizeof tmp, "%s", s);
    put(w, tmp, n);
}

typedef struct rbuf { const uint8_t *p; size_t len, pos; int bad; } rbuf_t;

static const uint8_t *get(rbuf_t *r, size_t n)
{
    if (r->bad || r->len - r->pos < n) {
        r->bad = 1;
        return NULL;
    }
    const uint8_t *p = r->p + r->pos;
    r->pos += n;
    return p;
}
static uint8_t get_u8(rbuf_t *r) { const uint8_t *p = get(r, 1); return p ? p[0] : 0; }
static uint16_t get_u16(rbuf_t *r) { const uint8_t *p = get(r, 2); return p ? (uint16_t)(p[0] | (p[1] << 8)) : 0; }
static uint32_t get_u32(rbuf_t *r)
{
    const uint8_t *p = get(r, 4);
    return p ? (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24) : 0;
}
static uint64_t get_u64(rbuf_t *r) { uint64_t lo = get_u32(r); return lo | ((uint64_t)get_u32(r) << 32); }
static void get_str(rbuf_t *r, char *out, size_t n)
{
    const uint8_t *p = get(r, n);
    if (p) {
        memcpy(out, p, n);
        out[n - 1] = 0;
    } else {
        out[0] = 0;
    }
}

/* FNV-1a over everything before it: catches a damaged or cut-short file */
static uint32_t fnv1a(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

#define HDR_BYTES  (4 * 5 + 8 + 32 * 3 + 4 * 2)
#define REC_MAX    (8 * 3 + 4 * 5 + 2 * 4 + 2 * BATON_REC_IO_MAX + 9 * BATON_REC_MMIO_MAX)

size_t baton_flight_encoded_max(const baton_flight_t *f)
{
    return HDR_BYTES + f->snap_len + f->n * (size_t)REC_MAX + 4;
}

size_t baton_flight_encode(const baton_flight_t *f, const baton_flight_meta_t *m,
                           uint8_t *buf, size_t cap)
{
    wbuf_t w = { buf, cap, 0, 0 };
    put_u32(&w, BATON_FLIGHT_MAGIC);
    put_u32(&w, BATON_FLIGHT_VERSION);
    put_u32(&w, f->checkpoint ? 1u : 0u);
    put_u32(&w, m->relax);
    put_u32(&w, m->push_id);
    put_u64(&w, f->folded);
    put_str(&w, m->driver, 32);
    put_str(&w, m->live_version, 32);
    put_str(&w, m->new_version, 32);
    put_u32(&w, (uint32_t)f->snap_len);
    put_u32(&w, (uint32_t)f->n);
    put(&w, f->snap, f->snap_len);
    for (size_t i = 0; i < f->n; i++) {
        const baton_rec_t *r = &f->rec[i];
        uint16_t in_len = r->in_len > BATON_REC_IO_MAX ? BATON_REC_IO_MAX : r->in_len;
        uint16_t out_len = r->out_len > BATON_REC_IO_MAX ? BATON_REC_IO_MAX : r->out_len;
        uint16_t nmmio = r->nmmio > BATON_REC_MMIO_MAX ? BATON_REC_MMIO_MAX : r->nmmio;
        put_u64(&w, r->seq);
        put_u64(&w, r->ocb_id);
        put_u64(&w, r->t_us);
        put_u32(&w, r->op);
        put_u32(&w, r->arg);
        put_u32(&w, r->cap);
        put_u32(&w, (uint32_t)r->status);
        put_u32(&w, r->wait_us);
        put_u16(&w, in_len);
        put_u16(&w, out_len);
        put_u16(&w, nmmio);
        put_u16(&w, r->flags);
        put(&w, r->in, in_len);
        put(&w, r->out, out_len);
        for (uint16_t k = 0; k < nmmio; k++) {
            put_u32(&w, r->mmio[k].off);
            put_u32(&w, r->mmio[k].val);
            put_u8(&w, r->mmio[k].kind);
        }
    }
    if (w.bad)
        return 0;
    put_u32(&w, fnv1a(buf, w.len));
    return w.bad ? 0 : w.len;
}

int baton_flight_decode(const uint8_t *buf, size_t len, baton_flight_t *f,
                        baton_flight_meta_t *m)
{
    memset(f, 0, sizeof *f);
    memset(m, 0, sizeof *m);
    if (len < HDR_BYTES + 4 || fnv1a(buf, len - 4) !=
        ((uint32_t)buf[len - 4] | ((uint32_t)buf[len - 3] << 8) |
         ((uint32_t)buf[len - 2] << 16) | ((uint32_t)buf[len - 1] << 24)))
        return -EINVAL;
    rbuf_t r = { buf, len - 4, 0, 0 };
    if (get_u32(&r) != BATON_FLIGHT_MAGIC || get_u32(&r) != BATON_FLIGHT_VERSION)
        return -EINVAL;
    uint32_t flags = get_u32(&r);
    m->relax = get_u32(&r);
    m->push_id = get_u32(&r);
    uint64_t folded = get_u64(&r);
    get_str(&r, m->driver, 32);
    get_str(&r, m->live_version, 32);
    get_str(&r, m->new_version, 32);
    uint32_t snap_len = get_u32(&r);
    uint32_t n = get_u32(&r);
    if (r.bad || snap_len > BATON_STATE_MAX + 8192 || n > (len / 44) + 1)
        return -EINVAL;
    int rc = baton_flight_init(f, n ? n : 1);
    if (rc)
        return rc;
    const uint8_t *snap = get(&r, snap_len);
    if (!snap) {
        baton_flight_free(f);
        return -EINVAL;
    }
    memcpy(f->snap, snap, snap_len);
    f->snap_len = snap_len;
    f->checkpoint = flags & 1u;
    f->folded = folded;
    for (uint32_t i = 0; i < n && !r.bad; i++) {
        baton_rec_t *x = &f->rec[i];
        memset(x, 0, sizeof *x);
        x->seq = get_u64(&r);
        x->ocb_id = get_u64(&r);
        x->t_us = get_u64(&r);
        x->op = get_u32(&r);
        x->arg = get_u32(&r);
        x->cap = get_u32(&r);
        x->status = (int32_t)get_u32(&r);
        x->wait_us = get_u32(&r);
        x->in_len = get_u16(&r);
        x->out_len = get_u16(&r);
        x->nmmio = get_u16(&r);
        x->flags = get_u16(&r);
        if (x->in_len > BATON_REC_IO_MAX || x->out_len > BATON_REC_IO_MAX ||
            x->nmmio > BATON_REC_MMIO_MAX) {
            r.bad = 1;
            break;
        }
        const uint8_t *p = get(&r, x->in_len);
        if (p && x->in_len)
            memcpy(x->in, p, x->in_len);
        p = get(&r, x->out_len);
        if (p && x->out_len)
            memcpy(x->out, p, x->out_len);
        for (uint16_t k = 0; k < x->nmmio; k++) {
            x->mmio[k].off = get_u32(&r);
            x->mmio[k].val = get_u32(&r);
            x->mmio[k].kind = get_u8(&r);
        }
        f->n = i + 1;
    }
    if (r.bad || r.pos != r.len) {
        baton_flight_free(f);
        return -EINVAL;
    }
    return 0;
}

/* ======================================================== explanations */

static void num(char *out, size_t cap, double v)
{
    snprintf(out, cap, "%.3f", v);
    char *dot = strchr(out, '.');
    if (dot) {
        char *e = out + strlen(out) - 1;
        while (e > dot && *e == '0')
            *e-- = 0;
        if (e == dot)
            *e = 0;
    }
    if (!strcmp(out, "-0"))
        snprintf(out, cap, "0");
}

static const baton_reg_desc_t *reg_at(const baton_driver_t *drv, uint32_t off)
{
    for (const baton_reg_desc_t *d = drv->regs; d && d->name; d++)
        if (d->off == off)
            return d;
    return NULL;
}

static const baton_reg_desc_t *reg_named(const baton_driver_t *drv, const char *name)
{
    for (const baton_reg_desc_t *d = drv->regs; name && d && d->name; d++)
        if (!strcmp(d->name, name))
            return d;
    return NULL;
}

static double reg_value(const baton_reg_desc_t *d, uint32_t raw)
{
    double v = d->is_signed ? (double)(int32_t)raw : (double)raw;
    return d->scale > 1 ? v / d->scale : v;
}

/* "3.5 N" with a description, "0x00000dac" without */
static void fmt_reg(char *out, size_t cap, const baton_reg_desc_t *d, uint32_t raw)
{
    if (!d) {
        snprintf(out, cap, "0x%x", raw);
        return;
    }
    char v[32];
    num(v, sizeof v, reg_value(d, raw));
    snprintf(out, cap, "%s%s%s", v, d->unit && d->unit[0] ? " " : "", d->unit ? d->unit : "");
}

static void reg_label(char *out, size_t cap, const baton_reg_desc_t *d, uint32_t off)
{
    if (d)
        snprintf(out, cap, "%s", d->name);
    else
        snprintf(out, cap, "reg 0x%02x", off);
}

static const char *errname(int32_t st, char *buf, size_t cap)
{
    if (st >= 0)
        snprintf(buf, cap, "%d", st);
    else
        snprintf(buf, cap, "-%s", strerror(-st));
    return buf;
}

void baton_explain(const baton_shadow_t *sh, const char *new_version, baton_explain_t *x)
{
    memset(x, 0, sizeof *x);
    if (!sh->have_div)
        return;
    const baton_driver_t *drv = sh->drv;
    const baton_rec_t *rec = &sh->div_rec;
    const char *nv = new_version && new_version[0] ? new_version : "the new build";
    x->have = 1;
    snprintf(x->op, sizeof x->op, "%s", baton_op_name(rec->op));
    x->seq = rec->seq;
    x->t_us = rec->t_us;

    char pre[64] = "";
    const baton_reg_desc_t *wd = reg_named(drv, drv->write_as);
    if (rec->op == BOP_WRITE && rec->in_len == 4 && wd) {
        uint32_t raw = (uint32_t)rec->in[0] | ((uint32_t)rec->in[1] << 8) |
                       ((uint32_t)rec->in[2] << 16) | ((uint32_t)rec->in[3] << 24);
        char v[40];
        fmt_reg(v, sizeof v, wd, raw);
        x->has_input = 1;
        x->input = reg_value(wd, raw);
        snprintf(pre, sizeof pre, "command %s; ", v);
    }

    const baton_reg_desc_t *d = reg_at(drv, sh->div_off);
    const baton_reg_desc_t *dl = reg_at(drv, sh->div_live_off);
    char name[24], lname[24], a[40], b[40], s1[64], s2[64];
    reg_label(name, sizeof name, d, sh->div_off);
    reg_label(lname, sizeof lname, dl, sh->div_live_off);
    if (d) {
        snprintf(x->reg, sizeof x->reg, "%s", d->name);
        snprintf(x->unit, sizeof x->unit, "%s", d->unit ? d->unit : "");
    }

    switch (sh->div_kind) {
    case BDIV_WRITE:
        if (sh->div_off == sh->div_live_off) {
            fmt_reg(a, sizeof a, d, sh->div_want);
            fmt_reg(b, sizeof b, d, sh->div_got);
            snprintf(x->text, sizeof x->text, "%s%s: live wrote %s, %s wrote %s", pre, name, a, nv, b);
            if (d) {
                x->has_values = 1;
                x->live = reg_value(d, sh->div_want);
                x->nev = reg_value(d, sh->div_got);
            }
        } else {
            fmt_reg(a, sizeof a, dl, sh->div_want);
            fmt_reg(b, sizeof b, d, sh->div_got);
            snprintf(x->text, sizeof x->text, "%slive wrote %s = %s; %s wrote %s = %s instead",
                     pre, lname, a, nv, name, b);
        }
        break;
    case BDIV_EXTRA_WRITE:
        fmt_reg(b, sizeof b, d, sh->div_got);
        snprintf(x->text, sizeof x->text, "%s%s also wrote %s = %s; the live build did not",
                 pre, nv, name, b);
        break;
    case BDIV_MISSING_WRITE:
        fmt_reg(a, sizeof a, d, sh->div_want);
        snprintf(x->text, sizeof x->text, "%s%s skipped the live build's write %s = %s",
                 pre, nv, name, a);
        break;
    case BDIV_UNSEEN_READ:
        snprintf(x->text, sizeof x->text, "%s%s read %s, which the live build did not read on this op",
                 pre, nv, name);
        break;
    case BDIV_STATUS:
        snprintf(x->text, sizeof x->text, "%s%s returned %s; the live build returned %s", pre, nv,
                 errname((int32_t)sh->div_got, s2, sizeof s2),
                 errname((int32_t)sh->div_want, s1, sizeof s1));
        break;
    case BDIV_OUTPUT:
        snprintf(x->text, sizeof x->text, "%sreply bytes differ (live %u bytes, %s %u bytes)", pre,
                 sh->div_want, nv, sh->div_got);
        break;
    default:
        snprintf(x->text, sizeof x->text, "%s%s", pre, baton_div_name(sh->div_kind));
        break;
    }
    /* trailing "; " when only the command is known */
    size_t l = strlen(x->text);
    if (l >= 2 && !strcmp(x->text + l - 2, "; "))
        x->text[l - 2] = 0;
}

/* ============================================================== replay */

int baton_replay(const baton_driver_t *drv, const baton_flight_t *f, unsigned relax,
                 const char *version, baton_replay_result_t *r)
{
    memset(r, 0, sizeof *r);
    baton_shadow_t sh;
    int rc = baton_shadow_init(&sh, drv);
    if (rc)
        return rc;
    sh.relax = relax;
    rc = baton_shadow_load(&sh, f->snap, f->snap_len);
    if (rc) {
        baton_shadow_free(&sh);
        return rc;
    }
    if (f->n)
        sh.expected_seq = f->rec[0].seq;
    r->records = f->n;
    for (size_t i = 0; i < f->n; i++) {
        if (baton_shadow_step(&sh, &f->rec[i]) != BDIV_NONE) {
            r->diverged = 1;
            r->div_index = i;
            break;
        }
    }
    r->replayed = sh.replayed;
    r->skipped = sh.skipped;
    snprintf(r->first_div, sizeof r->first_div, "%s", sh.first_div);
    baton_explain(&sh, version, &r->why);
    r->wait_new_max = sh.wait_new_max;
    r->wait_live_max = sh.wait_live_max;
    r->wait_new_op = sh.wait_new_op;
    baton_shadow_free(&sh);
    return 0;
}

void baton_replay_print(FILE *out, const baton_flight_meta_t *m, const char *version,
                        const baton_flight_t *f, const baton_replay_result_t *r)
{
    fprintf(out, "recording  %s traffic served by %s, shadowed by %s (push %u)\n",
            m->driver, m->live_version, m->new_version, m->push_id);
    if (f->checkpoint)
        fprintf(out, "           %zu ops, from a checkpoint after %llu earlier ops\n", f->n,
                (unsigned long long)f->folded);
    else
        fprintf(out, "           %zu ops, from the live build's snapshot\n", f->n);
    fprintf(out, "replaying  with %s%s\n", version,
            strcmp(version, m->new_version) ? " (not the build that was pushed)" : "");
    if (r->diverged) {
        fprintf(out, "DIVERGED   at op %zu of %llu: %s #%llu\n", r->div_index + 1,
                (unsigned long long)r->records, r->why.op, (unsigned long long)r->why.seq);
        fprintf(out, "           %s\n", r->why.text);
        fprintf(out, "           %s\n", r->first_div);
    } else {
        fprintf(out, "clean      %llu ops replayed, 0 diverged%s\n", (unsigned long long)r->replayed,
                r->skipped ? " (some skipped: too large to record)" : "");
    }
    if (r->wait_new_max || r->wait_live_max)
        fprintf(out, "waits      %s busy-waits up to %u us in one %s; the live build up to %u us\n",
                version, r->wait_new_max, baton_op_name(r->wait_new_op), r->wait_live_max);
    fprintf(out, "result: %s\n", r->diverged ? "diverged" : "clean");
}

int baton_flight_load(const char *path, baton_flight_t *f, baton_flight_meta_t *m)
{
    char file[512];
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
        snprintf(file, sizeof file, "%s/recording.bin", path);
    else
        snprintf(file, sizeof file, "%s", path);
    FILE *fp = fopen(file, "rb");
    if (!fp) {
        int e = errno;
        fprintf(stderr, "baton replay: %s: %s%s\n", file, strerror(e),
                e == ENOENT ? " (this incident has no recording: shadow did not run)" : "");
        return -e;
    }
    uint8_t *buf = NULL;
    long n = -1;
    if (fseek(fp, 0, SEEK_END) == 0 && (n = ftell(fp)) > 0 && n < (64L << 20) &&
        fseek(fp, 0, SEEK_SET) == 0 && (buf = malloc((size_t)n)) &&
        fread(buf, 1, (size_t)n, fp) == (size_t)n) {
        fclose(fp);
        int rc = baton_flight_decode(buf, (size_t)n, f, m);
        free(buf);
        if (rc)
            fprintf(stderr, "baton replay: %s is damaged or not a recording\n", file);
        return rc;
    }
    fclose(fp);
    free(buf);
    fprintf(stderr, "baton replay: cannot read %s\n", file);
    return -EIO;
}

int baton_replay_main(const baton_driver_t *drv, const char *path)
{
    baton_flight_t f;
    baton_flight_meta_t m;
    if (baton_flight_load(path, &f, &m))
        return 4;
    if (strcmp(m.driver, drv->name)) {
        fprintf(stderr, "baton replay: the recording is of driver %s; this build is %s %s\n",
                m.driver, drv->name, drv->version);
        baton_flight_free(&f);
        return 4;
    }
    baton_replay_result_t r;
    int rc = baton_replay(drv, &f, m.relax, drv->version, &r);
    if (rc) {
        fprintf(stderr, "baton replay: %s %s cannot load the recording's snapshot: %s\n",
                drv->name, drv->version, strerror(-rc));
        baton_flight_free(&f);
        return 4;
    }
    baton_replay_print(stdout, &m, drv->version, &f, &r);
    baton_flight_free(&f);
    return r.diverged ? 2 : 0;
}
