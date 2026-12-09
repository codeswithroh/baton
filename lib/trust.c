/*
 * Trust, portable half: SHA-256, signature files, the audit chain and the
 * upgrade policy. No QNX and no OpenSSL here; tested on the host.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "trust.h"

static int good_name(const char *s, size_t n);

/* ============================================================ SHA-256 */

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(baton_sha256_t *c, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
               (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void baton_sha256_init(baton_sha256_t *c)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(c->h, iv, sizeof iv);
    c->len = 0;
    c->n = 0;
}

void baton_sha256_update(baton_sha256_t *c, const void *data, size_t len)
{
    const uint8_t *p = data;
    c->len += len;
    if (c->n) {
        size_t take = 64 - c->n < len ? 64 - c->n : len;
        memcpy(c->buf + c->n, p, take);
        c->n += take;
        p += take;
        len -= take;
        if (c->n < 64)
            return;
        sha256_block(c, c->buf);
        c->n = 0;
    }
    for (; len >= 64; p += 64, len -= 64)
        sha256_block(c, p);
    memcpy(c->buf, p, len);
    c->n = len;
}

void baton_sha256_final(baton_sha256_t *c, uint8_t out[32])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    baton_sha256_update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->n != 56)
        baton_sha256_update(c, &zero, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++)
        lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    baton_sha256_update(c, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(c->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)c->h[i];
    }
}

void baton_sha256(const void *data, size_t len, uint8_t out[32])
{
    baton_sha256_t c;
    baton_sha256_init(&c);
    baton_sha256_update(&c, data, len);
    baton_sha256_final(&c, out);
}

void baton_hex(char *dst, const uint8_t *src, size_t len)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        dst[2 * i] = hx[src[i] >> 4];
        dst[2 * i + 1] = hx[src[i] & 15];
    }
    dst[2 * len] = 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int baton_unhex(uint8_t *dst, size_t len, const char *src)
{
    for (size_t i = 0; i < len; i++) {
        int hi = hexval(src[2 * i]);
        int lo = hi < 0 ? -1 : hexval(src[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return -1;
        dst[i] = (uint8_t)(hi << 4 | lo);
    }
    return hexval(src[2 * len]) >= 0 ? -1 : 0;     /* exactly 2*len digits */
}

/* ===================================================== signature file */

static void seterr(char *err, size_t cap, const char *fmt, const char *a)
{
    if (err && cap)
        snprintf(err, cap, fmt, a);
}

int baton_name_ok(const char *s)
{
    return good_name(s, strlen(s));
}

/* a name: 1..31 of [A-Za-z0-9._-] */
static int good_name(const char *s, size_t n)
{
    if (n == 0 || n >= BATON_SIG_KEYNAME)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '.' && s[i] != '_' && s[i] != '-')
            return 0;
    return 1;
}

int baton_sig_message(const uint8_t sha256[32], uint64_t size, char *out, size_t cap)
{
    char hx[65];
    baton_hex(hx, sha256, 32);
    int n = snprintf(out, cap, "baton-signature 1\nsha256 %s\nsize %" PRIu64 "\n", hx, size);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

int baton_sig_format(const baton_sig_t *s, char *out, size_t cap)
{
    char hsha[65], hsig[129];
    baton_hex(hsha, s->sha256, 32);
    baton_hex(hsig, s->sig, 64);
    int n = snprintf(out, cap, "baton-signature 1\nkey %s\nsha256 %s\nsize %" PRIu64 "\nsig %s\n",
                     s->key, hsha, s->size, hsig);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

int baton_sig_parse(const char *text, baton_sig_t *s, char *err, size_t errcap)
{
    memset(s, 0, sizeof *s);
    unsigned have = 0;
    const char *p = text;
    int line = 0;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char l[256];
        line++;
        if (n >= sizeof l) {
            seterr(err, errcap, "signature: line too long%s", "");
            return -EINVAL;
        }
        memcpy(l, p, n);
        l[n] = 0;
        p = e ? e + 1 : p + n;
        if (n && l[n - 1] == '\r')
            l[--n] = 0;
        if (!n)
            continue;
        char *v = strchr(l, ' ');
        if (!v) {
            seterr(err, errcap, "signature: bad line \"%s\"", l);
            return -EINVAL;
        }
        *v++ = 0;
        if (line == 1) {
            if (strcmp(l, "baton-signature") || strcmp(v, "1")) {
                seterr(err, errcap, "signature: not a baton signature (v1)%s", "");
                return -EINVAL;
            }
            have |= 1;
        } else if (!strcmp(l, "key")) {
            if (!good_name(v, strlen(v))) {
                seterr(err, errcap, "signature: bad key name \"%s\"", v);
                return -EINVAL;
            }
            strcpy(s->key, v);
            have |= 2;
        } else if (!strcmp(l, "sha256")) {
            if (baton_unhex(s->sha256, 32, v)) {
                seterr(err, errcap, "signature: bad sha256%s", "");
                return -EINVAL;
            }
            have |= 4;
        } else if (!strcmp(l, "size")) {
            char *end;
            errno = 0;
            unsigned long long z = strtoull(v, &end, 10);
            if (errno || *end || end == v || *v == '-') {
                seterr(err, errcap, "signature: bad size%s", "");
                return -EINVAL;
            }
            s->size = z;
            have |= 8;
        } else if (!strcmp(l, "sig")) {
            if (baton_unhex(s->sig, 64, v)) {
                seterr(err, errcap, "signature: bad sig%s", "");
                return -EINVAL;
            }
            have |= 16;
        } else {
            seterr(err, errcap, "signature: unknown field \"%s\"", l);
            return -EINVAL;
        }
    }
    if (have != 31) {
        seterr(err, errcap, "signature: missing fields%s", "");
        return -EINVAL;
    }
    return 0;
}

int baton_pubkey_parse(const char *line, baton_pubkey_t *k)
{
    memset(k, 0, sizeof *k);
    char kind[16], hx[80], name[64];
    if (sscanf(line, "%15s %79s %63s", kind, hx, name) != 3)
        return -1;
    if (strcmp(kind, "ed25519") || strlen(hx) != 64 || baton_unhex(k->key, 32, hx))
        return -1;
    if (!good_name(name, strlen(name)))
        return -1;
    strcpy(k->name, name);
    return 0;
}

/* ======================================================== audit chain */

static int audit_body(const baton_audit_rec_t *r, char *out, size_t cap)
{
    char prev[65];
    baton_hex(prev, r->prev, 32);
    int n = snprintf(out, cap, "%s\n%u %" PRIu64 " %u %s %s", prev, r->seq, r->t_ms, r->push,
                     r->kind, r->text);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

void baton_audit_seal(baton_audit_rec_t *r)
{
    char body[BATON_AUDIT_LINE + 80];
    int n = audit_body(r, body, sizeof body);
    baton_sha256(body, n < 0 ? 0 : (size_t)n, r->hash);
}

int baton_audit_format(const baton_audit_rec_t *r, char *out, size_t cap)
{
    char prev[65], hash[65];
    baton_hex(prev, r->prev, 32);
    baton_hex(hash, r->hash, 32);
    int n = snprintf(out, cap, "%u %" PRIu64 " %u %s %s %s %s\n", r->seq, r->t_ms, r->push,
                     r->kind, prev, hash, r->text);
    return n < 0 || (size_t)n >= cap ? -1 : n;
}

/* next space-separated field of *p; NULL at end */
static char *field(char **p)
{
    char *s = *p;
    if (!s || !*s)
        return NULL;
    char *sp = strchr(s, ' ');
    if (sp) {
        *sp = 0;
        *p = sp + 1;
    } else {
        *p = s + strlen(s);
    }
    return s;
}

static int parse_u64(const char *s, uint64_t max, uint64_t *v)
{
    if (!s || !*s || !isdigit((unsigned char)*s))
        return -1;
    char *end;
    errno = 0;
    unsigned long long x = strtoull(s, &end, 10);
    if (errno || *end || x > max)
        return -1;
    *v = x;
    return 0;
}

int baton_audit_parse(const char *line, baton_audit_rec_t *r)
{
    memset(r, 0, sizeof *r);
    char buf[BATON_AUDIT_LINE + 8];
    size_t n = strcspn(line, "\n");      /* the first line only */
    if (n >= sizeof buf)
        return -1;
    memcpy(buf, line, n);
    buf[n] = 0;
    char *p = buf;
    uint64_t seq, t, push;
    char *f_seq = field(&p), *f_t = field(&p), *f_push = field(&p), *f_kind = field(&p);
    char *f_prev = field(&p), *f_hash = field(&p);
    if (parse_u64(f_seq, UINT32_MAX, &seq) || parse_u64(f_t, UINT64_MAX, &t) ||
        parse_u64(f_push, UINT32_MAX, &push) || !f_kind || !f_prev || !f_hash)
        return -1;
    if (!*f_kind || strlen(f_kind) >= sizeof r->kind || strlen(p) >= sizeof r->text)
        return -1;
    if (strlen(f_prev) != 64 || strlen(f_hash) != 64 || baton_unhex(r->prev, 32, f_prev) ||
        baton_unhex(r->hash, 32, f_hash))
        return -1;
    r->seq = (uint32_t)seq;
    r->t_ms = t;
    r->push = (uint32_t)push;
    strcpy(r->kind, f_kind);
    strcpy(r->text, p);
    return 0;
}

int baton_audit_verify(const char *buf, size_t len, baton_audit_check_t *c)
{
    memset(c, 0, sizeof *c);
    uint8_t prev[32] = { 0 };
    size_t off = 0;
    uint32_t line = 0;
    while (off < len) {
        const char *s = buf + off;
        const char *e = memchr(s, '\n', len - off);
        size_t n = e ? (size_t)(e - s) : len - off;
        off += n + (e ? 1 : 0);
        line++;
        char l[BATON_AUDIT_LINE + 8];
        baton_audit_rec_t r;
        if (!e) {
            c->bad_line = line;
            snprintf(c->why, sizeof c->why, "last record is cut short (no newline)");
            return -1;
        }
        if (n >= sizeof l || memchr(s, 0, n)) {
            c->bad_line = line;
            snprintf(c->why, sizeof c->why, "not a record");
            return -1;
        }
        memcpy(l, s, n);
        l[n] = 0;
        if (baton_audit_parse(l, &r)) {
            c->bad_line = line;
            snprintf(c->why, sizeof c->why, "not a record");
            return -1;
        }
        if (memcmp(r.prev, prev, 32)) {
            c->bad_line = line;
            if (c->records)
                snprintf(c->why, sizeof c->why,
                         "does not follow record %u (a record was removed, added or changed)",
                         c->last_seq);
            else
                snprintf(c->why, sizeof c->why, "first record does not start a chain");
            return -1;
        }
        if (c->records && r.seq != c->last_seq + 1) {
            c->bad_line = line;
            snprintf(c->why, sizeof c->why, "sequence jumps from %u to %u", c->last_seq, r.seq);
            return -1;
        }
        uint8_t want[32];
        memcpy(want, r.hash, 32);
        baton_audit_seal(&r);
        if (memcmp(want, r.hash, 32)) {
            c->bad_line = line;
            snprintf(c->why, sizeof c->why, "record %u was edited (hash does not match)", r.seq);
            return -1;
        }
        memcpy(prev, r.hash, 32);
        memcpy(c->head, r.hash, 32);
        c->last_seq = r.seq;
        c->records++;
    }
    return 0;
}

/* ============================================================= policy */

void baton_policy_defaults(baton_policy_t *p)
{
    memset(p, 0, sizeof *p);
    p->n = 1;
    baton_rule_t *d = &p->rule[0];
    d->require_signature = 1;
    strcpy(d->push_group, "baton");
    d->min_shadow_ops = 300;
    d->min_watch_ms = 500;
    d->max_budget_us = 5000;
    d->shadow_ops = 2000;
    d->watch_ms = 5000;
    d->budget_us = 500;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = 0;
    return s;
}

static int parse_bool(const char *v, int *out)
{
    if (!strcmp(v, "yes") || !strcmp(v, "true") || !strcmp(v, "1"))  { *out = 1; return 0; }
    if (!strcmp(v, "no") || !strcmp(v, "false") || !strcmp(v, "0"))  { *out = 0; return 0; }
    return -1;
}

static int parse_u32(const char *v, uint32_t *out)
{
    uint64_t x;
    if (parse_u64(v, UINT32_MAX, &x))
        return -1;
    *out = (uint32_t)x;
    return 0;
}

#define PERR(...) do { if (err && errcap) snprintf(err, errcap, __VA_ARGS__); return -EINVAL; } while (0)

int baton_policy_parse(baton_policy_t *p, const char *text, char *err, size_t errcap)
{
    baton_rule_t *cur = &p->rule[0];
    int line = 0;
    const char *s = text;
    while (*s) {
        const char *e = strchr(s, '\n');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        char buf[256];
        line++;
        if (n >= sizeof buf)
            PERR("line %d: too long", line);
        memcpy(buf, s, n);
        buf[n] = 0;
        s = e ? e + 1 : s + n;
        char *h = strchr(buf, '#');
        if (h)
            *h = 0;
        char *l = trim(buf);
        if (!*l)
            continue;
        if (*l == '[') {
            char *r = strchr(l, ']');
            if (!r || r[1])
                PERR("line %d: bad section header", line);
            *r = 0;
            char *name = trim(l + 1);
            if (!strcmp(name, "default")) {
                cur = &p->rule[0];
                continue;
            }
            if (name[0] != '/' || strlen(name) >= sizeof cur->path || strchr(name, ' '))
                PERR("line %d: a section is [default] or a path like [/dev/motor0]", line);
            cur = NULL;
            for (int i = 1; i < p->n; i++)
                if (!strcmp(p->rule[i].path, name))
                    cur = &p->rule[i];
            if (!cur) {
                if (p->n == BATON_POLICY_MAX)
                    PERR("line %d: more than %d sections", line, BATON_POLICY_MAX - 1);
                cur = &p->rule[p->n++];
                memset(cur, 0, sizeof *cur);
                strcpy(cur->path, name);
            }
            continue;
        }
        /* "key value" or "key = value" */
        char *v = l;
        while (*v && !isspace((unsigned char)*v) && *v != '=')
            v++;
        char *kend = v;
        while (isspace((unsigned char)*v))
            v++;
        if (*v == '=')
            v = trim(v + 1);
        *kend = 0;
        const char *k = l;
        if (!*v)
            PERR("line %d: %s needs a value", line, k);
        int b;
        uint32_t u;
        if (!strcmp(k, "require-signature")) {
            if (parse_bool(v, &b)) PERR("line %d: %s is yes or no", line, k);
            cur->require_signature = b; cur->set |= BPOL_SIG;
        } else if (!strcmp(k, "allow-no-shadow")) {
            if (parse_bool(v, &b)) PERR("line %d: %s is yes or no", line, k);
            cur->allow_no_shadow = b; cur->set |= BPOL_NOSHADOW;
        } else if (!strcmp(k, "allow-relax-output")) {
            if (parse_bool(v, &b)) PERR("line %d: %s is yes or no", line, k);
            cur->allow_relax_output = b; cur->set |= BPOL_RELAX;
        } else if (!strcmp(k, "push-group") || !strcmp(k, "run-as")) {
            int grp = k[0] == 'p';
            char *dst = grp ? cur->push_group : cur->run_as;
            size_t cap = grp ? sizeof cur->push_group : sizeof cur->run_as;
            if (strlen(v) >= cap || !good_name(v, strlen(v)))
                PERR("line %d: bad name for %s", line, k);
            if (!grp && !strcmp(v, "root"))
                PERR("line %d: run-as root is not least privilege; leave run-as out instead", line);
            strcpy(dst, v);
            cur->set |= grp ? BPOL_GROUP : BPOL_RUNAS;
        } else if (!strcmp(k, "cover-range")) {
            if (!(cur->set & BPOL_COVER))
                cur->ncover = 0;        /* a section's ranges replace the default's */
            if (cur->ncover == BATON_POLICY_COVER)
                PERR("line %d: at most %d cover-range lines per section", line, BATON_POLICY_COVER);
            if (baton_cover_need_parse(v, &cur->cover[cur->ncover]))
                PERR("line %d: cover-range is REGISTER LOW HIGH, like cover-range FORCE -2 2", line);
            cur->ncover++;
            cur->set |= BPOL_COVER;
        } else if (!strcmp(k, "quiet")) {
            if (!strcmp(v, "off") || !strcmp(v, "no")) {
                memset(&cur->quiet, 0, sizeof cur->quiet);
            } else if (baton_quiet_parse(v, &cur->quiet)) {
                PERR("line %d: quiet is REGISTER LIMIT WINDOW_MS [MAX_WAIT_MS], like quiet FORCE 1.0 300 3000",
                     line);
            }
            cur->set |= BPOL_QUIET;
        } else if (!strcmp(k, "min-coverage")) {
            if (parse_u32(v, &u) || u > 100)
                PERR("line %d: min-coverage is a percentage, 0 to 100", line);
            cur->min_coverage = u;
            cur->set |= BPOL_MINCOV;
        } else {
            static const struct { const char *k; size_t off; uint32_t bit; } nums[] = {
                { "min-shadow-ops", offsetof(baton_rule_t, min_shadow_ops), BPOL_MINOPS },
                { "min-watch-ms",   offsetof(baton_rule_t, min_watch_ms),   BPOL_MINWATCH },
                { "max-budget-us",  offsetof(baton_rule_t, max_budget_us),  BPOL_MAXBUDGET },
                { "shadow-ops",     offsetof(baton_rule_t, shadow_ops),     BPOL_OPS },
                { "watch-ms",       offsetof(baton_rule_t, watch_ms),       BPOL_WATCH },
                { "budget-us",      offsetof(baton_rule_t, budget_us),      BPOL_BUDGET },
            };
            size_t i;
            for (i = 0; i < sizeof nums / sizeof nums[0]; i++)
                if (!strcmp(k, nums[i].k))
                    break;
            if (i == sizeof nums / sizeof nums[0])
                PERR("line %d: unknown key \"%s\"", line, k);
            if (parse_u32(v, &u))
                PERR("line %d: %s needs a whole number", line, k);
            *(uint32_t *)((char *)cur + nums[i].off) = u;
            cur->set |= nums[i].bit;
        }
    }
    return 0;
}

void baton_policy_for(const baton_policy_t *p, const char *path, baton_rule_t *out)
{
    *out = p->rule[0];
    strcpy(out->path, path ? path : "");
    for (int i = 1; i < p->n; i++) {
        const baton_rule_t *r = &p->rule[i];
        if (!path || strcmp(r->path, path))
            continue;
        if (r->set & BPOL_SIG)       out->require_signature = r->require_signature;
        if (r->set & BPOL_NOSHADOW)  out->allow_no_shadow = r->allow_no_shadow;
        if (r->set & BPOL_RELAX)     out->allow_relax_output = r->allow_relax_output;
        if (r->set & BPOL_GROUP)     strcpy(out->push_group, r->push_group);
        if (r->set & BPOL_RUNAS)     strcpy(out->run_as, r->run_as);
        if (r->set & BPOL_MINOPS)    out->min_shadow_ops = r->min_shadow_ops;
        if (r->set & BPOL_MINWATCH)  out->min_watch_ms = r->min_watch_ms;
        if (r->set & BPOL_MAXBUDGET) out->max_budget_us = r->max_budget_us;
        if (r->set & BPOL_OPS)       out->shadow_ops = r->shadow_ops;
        if (r->set & BPOL_WATCH)     out->watch_ms = r->watch_ms;
        if (r->set & BPOL_BUDGET)    out->budget_us = r->budget_us;
        if (r->set & BPOL_MINCOV)    out->min_coverage = r->min_coverage;
        if (r->set & BPOL_QUIET)     out->quiet = r->quiet;
        if (r->set & BPOL_COVER) {
            out->ncover = r->ncover;
            memcpy(out->cover, r->cover, sizeof out->cover);
        }
        out->set |= r->set;
    }
}

int baton_policy_check(const baton_rule_t *r, baton_push_ask_t *a, char *err, size_t errcap)
{
#define DENY(...) do { if (err && errcap) snprintf(err, errcap, __VA_ARGS__); return -EPERM; } while (0)
    if (a->no_shadow && !r->allow_no_shadow)
        DENY("policy: %s may not skip shadow (allow-no-shadow no)", r->path);
    if (a->relax_output && !r->allow_relax_output)
        DENY("policy: %s may not relax output checks (allow-relax-output no)", r->path);
    if (!a->shadow_ops) a->shadow_ops = r->shadow_ops;
    if (!a->watch_ms)   a->watch_ms = r->watch_ms;
    if (!a->budget_us)  a->budget_us = r->budget_us;
    if (!a->no_shadow && a->shadow_ops < r->min_shadow_ops)
        DENY("policy: %u shadow ops is below the minimum of %u for %s (min-shadow-ops)",
             a->shadow_ops, r->min_shadow_ops, r->path);
    if (a->watch_ms < r->min_watch_ms)
        DENY("policy: a %u ms watch is below the minimum of %u ms for %s (min-watch-ms)",
             a->watch_ms, r->min_watch_ms, r->path);
    if (a->budget_us > r->max_budget_us)
        DENY("policy: a %u us budget is above the maximum of %u us for %s (max-budget-us)",
             a->budget_us, r->max_budget_us, r->path);
    return 0;
#undef DENY
}

int baton_policy_describe(const baton_rule_t *r, char *out, size_t cap)
{
    int n = snprintf(out, cap,
                     "%s, push group %s, run as %s, shadow >= %u ops, watch >= %u ms, "
                     "budget <= %u us, skip shadow %s",
                     r->require_signature ? "signature required" : "signature not required",
                     r->push_group[0] ? r->push_group : "(root only)",
                     r->run_as[0] ? r->run_as : "(any)", r->min_shadow_ops, r->min_watch_ms,
                     r->max_budget_us, r->allow_no_shadow ? "allowed" : "forbidden");
    if (n >= 0 && (size_t)n < cap && r->min_coverage)
        n += snprintf(out + n, cap - (size_t)n, ", coverage >= %u%%", r->min_coverage);
    for (int i = 0; i < r->ncover && n >= 0 && (size_t)n < cap; i++) {
        char t[64];
        baton_cover_need_text(&r->cover[i], NULL, t, sizeof t);
        n += snprintf(out + n, cap - (size_t)n, ", shadow must see %s", t);
    }
    if (n >= 0 && (size_t)n < cap && r->quiet.reg[0]) {
        char t[96];
        baton_quiet_text(&r->quiet, NULL, t, sizeof t);
        n += snprintf(out + n, cap - (size_t)n, ", hand over when %s", t);
    }
    return n < 0 || (size_t)n >= cap ? -1 : n;
}
