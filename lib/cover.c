/*
 * Shadow coverage. See cover.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core.h"
#include "cover.h"

void baton_cover_init(baton_cover_t *c, const baton_driver_t *drv)
{
    memset(c, 0, sizeof *c);
    if (drv->open)  c->has |= 1u << BCOV_OPEN;
    if (drv->close) c->has |= 1u << BCOV_CLOSE;
    if (drv->read)  c->has |= 1u << BCOV_READ;
    if (drv->write) c->has |= 1u << BCOV_WRITE;
    if (drv->devctl && (!drv->cmds || !drv->cmds[0].name))
        c->has |= 1u << BCOV_DEVCTL_OTHER;      /* devctl, undescribed: one op */
    for (const baton_cmd_desc_t *d = drv->cmds; d && d->name && c->ncmds < BATON_COVER_CMDS; d++) {
        baton_cover_cmd_t *k = &c->cmd[c->ncmds++];
        k->dcmd = d->dcmd;
        snprintf(k->name, sizeof k->name, "%s", d->name);
    }
    for (const baton_reg_desc_t *d = drv->regs; d && d->name && c->nregs < BATON_COVER_REGS; d++) {
        baton_cover_reg_t *r = &c->reg[c->nregs++];
        snprintf(r->name, sizeof r->name, "%s", d->name);
        snprintf(r->unit, sizeof r->unit, "%s", d->unit ? d->unit : "");
        r->off = d->off;
        r->scale = d->scale;
        r->is_signed = d->is_signed ? 1 : 0;
    }
}

static void range_add(int64_t v, uint32_t *n, int64_t *lo, int64_t *hi)
{
    if (*n == 0 || v < *lo) *lo = v;
    if (*n == 0 || v > *hi) *hi = v;
    if (*n < UINT32_MAX)
        (*n)++;
}

void baton_cover_add(baton_cover_t *c, const baton_rec_t *rec)
{
    switch (rec->op) {
    case BOP_OPEN:  c->n[BCOV_OPEN]++; break;
    case BOP_CLOSE: c->n[BCOV_CLOSE]++; break;
    case BOP_READ:  c->n[BCOV_READ]++; break;
    case BOP_WRITE: c->n[BCOV_WRITE]++; break;
    case BOP_DEVCTL: {
        uint32_t i;
        for (i = 0; i < c->ncmds; i++)
            if (c->cmd[i].dcmd == rec->arg)
                break;
        if (i < c->ncmds)
            c->cmd[i].n++;
        else
            c->n[BCOV_DEVCTL_OTHER]++;
        break;
    }
    default:
        break;
    }
    for (uint16_t i = 0; i < rec->nmmio && i < BATON_REC_MMIO_MAX; i++) {
        const baton_mmio_ev_t *e = &rec->mmio[i];
        for (uint32_t k = 0; k < c->nregs; k++) {
            baton_cover_reg_t *r = &c->reg[k];
            if (r->off != e->off)
                continue;
            int64_t v = r->is_signed ? (int64_t)(int32_t)e->val : (int64_t)e->val;
            if (e->kind == BMMIO_WRITE)
                range_add(v, &r->nw, &r->wmin, &r->wmax);
            else
                range_add(v, &r->nr, &r->rmin, &r->rmax);
            break;
        }
    }
}

static const char *const op_names[BCOV_NOPS] = { "open", "close", "read", "write", "devctl" };

void baton_cover_count(const baton_cover_t *c, unsigned *seen, unsigned *declared)
{
    unsigned s = 0, d = 0;
    for (int i = 0; i < BCOV_NOPS; i++) {
        if (!(c->has & (1u << i)))
            continue;
        d++;
        if (c->n[i])
            s++;
    }
    for (uint32_t i = 0; i < c->ncmds; i++) {
        d++;
        if (c->cmd[i].n)
            s++;
    }
    *seen = s;
    *declared = d;
}

static void append(char *buf, size_t cap, const char *fmt, const char *name, uint32_t n)
{
    size_t len = strlen(buf);
    if (len + 1 >= cap)
        return;
    snprintf(buf + len, cap - len, fmt, len ? ", " : "", name, n);
}

void baton_cover_text(const baton_cover_t *c, char *seen, size_t seencap,
                      char *missing, size_t missingcap)
{
    if (seencap) seen[0] = 0;
    if (missingcap) missing[0] = 0;
    for (int i = 0; i < BCOV_NOPS; i++) {
        int has = !!(c->has & (1u << i));
        if (c->n[i] && seencap)
            append(seen, seencap, "%s%s %u",
                   i == BCOV_DEVCTL_OTHER && c->ncmds ? "devctl (other)" : op_names[i], c->n[i]);
        else if (has && !c->n[i] && missingcap)
            append(missing, missingcap, "%s%s", op_names[i], 0);   /* n unused */
    }
    for (uint32_t i = 0; i < c->ncmds; i++) {
        if (c->cmd[i].n && seencap)
            append(seen, seencap, "%sdevctl %s %u", c->cmd[i].name, c->cmd[i].n);
        else if (!c->cmd[i].n && missingcap)
            append(missing, missingcap, "%sdevctl %s", c->cmd[i].name, 0);
    }
}

double baton_cover_value(const baton_cover_reg_t *r, int64_t raw)
{
    return r->scale > 1 ? (double)raw / (double)r->scale : (double)raw;
}

static int parse_num(const char *s, char **end, double *v)
{
    *v = strtod(s, end);
    return *end == s ? -1 : 0;
}

int baton_cover_need_parse(const char *s, baton_cover_need_t *n)
{
    memset(n, 0, sizeof *n);
    while (*s == ' ' || *s == '\t')
        s++;
    size_t k = 0;
    while (*s && *s != ' ' && *s != '\t' && *s != '=' && k + 1 < sizeof n->reg)
        n->reg[k++] = *s++;
    if (!k || (*s && *s != ' ' && *s != '\t' && *s != '='))
        return -1;
    while (*s == ' ' || *s == '\t' || *s == '=')
        s++;
    /* "LO..HI" or "LO HI"; split first, since strtod would read "30." */
    char lo[32], hi[32];
    const char *dots = strstr(s, "..");
    const char *sp = s + strcspn(s, " \t");
    const char *cut = dots ? dots : sp;
    if (!*cut || (size_t)(cut - s) >= sizeof lo)
        return -1;
    memcpy(lo, s, (size_t)(cut - s));
    lo[cut - s] = 0;
    s = dots ? dots + 2 : cut;
    while (*s == ' ' || *s == '\t')
        s++;
    size_t hl = strcspn(s, " \t");
    if (!hl || hl >= sizeof hi)
        return -1;
    memcpy(hi, s, hl);
    hi[hl] = 0;
    s += hl;
    while (*s == ' ' || *s == '\t')
        s++;
    char *end;
    if (*s || parse_num(lo, &end, &n->lo) || *end || parse_num(hi, &end, &n->hi) || *end ||
        n->lo > n->hi)
        return -1;
    return 0;
}

static const baton_cover_reg_t *find_reg(const baton_cover_t *c, const char *name)
{
    for (uint32_t i = 0; c && i < c->nregs; i++)
        if (!strcmp(c->reg[i].name, name))
            return &c->reg[i];
    return NULL;
}

/* %g without exponents or trailing noise: 3.5, -2, 0.125 */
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
        strcpy(out, "0");
}

void baton_cover_need_text(const baton_cover_need_t *n, const baton_cover_t *c,
                           char *out, size_t cap)
{
    const baton_cover_reg_t *r = find_reg(c, n->reg);
    char lo[32], hi[32];
    num(lo, sizeof lo, n->lo);
    num(hi, sizeof hi, n->hi);
    snprintf(out, cap, "%s %s..%s%s%s", n->reg, lo, hi, r && r->unit[0] ? " " : "",
             r ? r->unit : "");
}

int baton_cover_check(const baton_cover_t *c, unsigned min_pct,
                      const baton_cover_need_t *need, int nneed, char *why, size_t cap)
{
    if (cap)
        why[0] = 0;
    if (min_pct) {
        unsigned seen, declared;
        baton_cover_count(c, &seen, &declared);
        if (declared && seen * 100u < min_pct * declared) {
            char miss[160];
            baton_cover_text(c, NULL, 0, miss, sizeof miss);
            snprintf(why, cap, "shadow saw %u of %u operations (%u%% needed); never saw %s",
                     seen, declared, min_pct, miss);
            return -1;
        }
    }
    for (int i = 0; i < nneed; i++) {
        const baton_cover_need_t *n = &need[i];
        const baton_cover_reg_t *r = find_reg(c, n->reg);
        char lo[32], hi[32], a[32], b[32];
        num(lo, sizeof lo, n->lo);
        num(hi, sizeof hi, n->hi);
        if (!r) {
            snprintf(why, cap, "this driver describes no register %s, so its range cannot be checked",
                     n->reg);
            return -1;
        }
        const char *u = r->unit[0] ? " " : "";
        if (!r->nw && !r->nr) {
            snprintf(why, cap, "shadow saw no %s accesses, needs %s to %s%s%s",
                     n->reg, lo, hi, u, r->unit);
            return -1;
        }
        /* writes are commands, reads are measurements: judge on whichever
         * the traffic has (writes if both) */
        int w = r->nw > 0;
        double vlo = baton_cover_value(r, w ? r->wmin : r->rmin);
        double vhi = baton_cover_value(r, w ? r->wmax : r->rmax);
        if (vlo > n->lo || vhi < n->hi) {
            num(a, sizeof a, vlo);
            num(b, sizeof b, vhi);
            snprintf(why, cap, "shadow saw %s%s from %s to %s%s%s, needs %s to %s%s%s",
                     n->reg, w ? "" : " reads", a, b, u, r->unit, lo, hi, u, r->unit);
            return -1;
        }
    }
    return 0;
}
