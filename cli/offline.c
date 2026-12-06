/*
 * baton commands that need no batond, so they run on the target and on a
 * development host alike (build/host/baton):
 *
 *   baton keygen DIR NAME            DIR/NAME.key (private) + DIR/NAME.pub
 *   baton sign KEYFILE BINARY...     write BINARY.sig; the key's name is
 *                                    KEYFILE's name without .key
 *   baton verify [-k DIR] BINARY...  check BINARY.sig against trusted keys
 *   baton audit verify [FILE]        walk the audit chain
 *   baton policy check [FILE]        parse a policy file, print each rule
 *   baton incidents [DIR]            list the incidents refused and rolled-back
 *                                    pushes left (default /var/baton/incidents)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

#include "offline.h"
#include "../lib/trust.h"

static char *read_all(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    size_t cap = 1 << 16, n = 0;
    char *b = malloc(cap + 1);
    for (;;) {
        if (!b)
            break;
        size_t r = fread(b + n, 1, cap - n, f);
        n += r;
        if (n < cap)
            break;
        char *nb = cap < (256u << 20) ? realloc(b, cap * 2 + 1) : NULL;
        if (!nb) {
            free(b);
            b = NULL;
            break;
        }
        b = nb;
        cap *= 2;
    }
    int bad = ferror(f);
    fclose(f);
    if (!b || bad) {
        free(b);
        errno = bad ? EIO : ENOMEM;
        return NULL;
    }
    b[n] = 0;
    *len = n;
    return b;
}

static int cmd_keygen(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: baton keygen DIR NAME\n");
        return 4;
    }
    char err[200];
    if (baton_keygen(argv[0], argv[1], err, sizeof err)) {
        fprintf(stderr, "baton keygen: %s\n", err);
        return 4;
    }
    printf("wrote %s/%s.key (keep it secret) and %s/%s.pub (copy it to %s)\n", argv[0], argv[1],
           argv[0], argv[1], BATON_TRUSTED_DIR);
    return 0;
}

static int cmd_sign(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: baton sign KEYFILE BINARY...\n");
        return 4;
    }
    const char *slash = strrchr(argv[0], '/');
    char name[BATON_SIG_KEYNAME];
    strlcpy(name, slash ? slash + 1 : argv[0], sizeof name);
    size_t n = strlen(name);
    if (n > 4 && !strcmp(name + n - 4, ".key"))
        name[n - 4] = 0;
    for (int i = 1; i < argc; i++) {
        char err[200];
        if (baton_build_sign(argv[i], argv[0], name, err, sizeof err)) {
            fprintf(stderr, "baton sign: %s\n", err);
            return 4;
        }
        printf("signed %s with key %s\n", argv[i], name);
    }
    return 0;
}

static int cmd_verify(int argc, char **argv)
{
    const char *dir = BATON_TRUSTED_DIR;
    int i = 0;
    if (argc >= 2 && !strcmp(argv[0], "-k")) {
        dir = argv[1];
        i = 2;
    }
    if (i >= argc) {
        fprintf(stderr, "usage: baton verify [-k TRUSTED_DIR] BINARY...\n");
        return 4;
    }
    int rc = 0;
    for (; i < argc; i++) {
        baton_build_t b;
        char err[200], hx[65];
        if (baton_build_check(argv[i], 1, dir, NULL, &b, err, sizeof err)) {
            printf("REFUSED  %s: %s\n", argv[i], err);
            rc = 2;
            continue;
        }
        baton_hex(hx, b.sha256, 32);
        printf("ok       %s: signed by %s, sha256 %.16s, %llu bytes\n", argv[i], b.key, hx,
               (unsigned long long)b.size);
    }
    return rc;
}

int baton_audit_verify_file(const char *path, baton_audit_check_t *c, int quiet)
{
    size_t len = 0;
    char *buf = read_all(path, &len);
    if (!buf) {
        fprintf(stderr, "baton audit: %s: %s\n", path, strerror(errno));
        return 4;
    }
    int rc = baton_audit_verify(buf, len, c);
    free(buf);
    char hx[65];
    baton_hex(hx, c->head, 32);
    if (rc) {
        printf("BROKEN   %s line %u: %s\n", path, c->bad_line, c->why);
        if (c->records)
            printf("         the first %u records are intact (up to seq %u, hash %.16s)\n",
                   c->records, c->last_seq, hx);
        return 2;
    }
    if (!quiet)
        printf("intact   %s: %u records, seq %u, head %.16s\n", path, c->records, c->last_seq, hx);
    return 0;
}

static int cmd_policy(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : BATON_POLICY_FILE;
    if (argc < 1 || strcmp(argv[0], "check")) {
        fprintf(stderr, "usage: baton policy check [FILE]\n");
        return 4;
    }
    baton_policy_t p;
    baton_policy_defaults(&p);
    size_t len;
    char *txt = read_all(path, &len);
    if (!txt) {
        fprintf(stderr, "baton policy: %s: %s\n", path, strerror(errno));
        return 4;
    }
    char err[200], d[300];
    int rc = baton_policy_parse(&p, txt, err, sizeof err);
    free(txt);
    if (rc) {
        printf("REFUSED  %s: %s\n", path, err);
        return 2;
    }
    for (int i = 0; i < p.n; i++) {
        baton_rule_t r;
        baton_policy_for(&p, i ? p.rule[i].path : NULL, &r);
        baton_policy_describe(&r, d, sizeof d);
        printf("%-14s %s\n", i ? p.rule[i].path : "[default]", d);
    }
    return 0;
}

void baton_incident_path(const char *arg, char *out, size_t cap)
{
    size_t n = strspn(arg, "0123456789");
    if (n && !arg[n])
        snprintf(out, cap, "%s/%s", BATON_INCIDENT_DIR, arg);
    else
        snprintf(out, cap, "%s", arg);
}

int baton_incident_field(const char *dir, const char *key, char *out, size_t cap)
{
    char path[512], line[512];
    snprintf(path, sizeof path, "%s/incident.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    size_t kl = strlen(key);
    int rc = -1;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, key, kl) && line[kl] == ':' && line[kl + 1] == ' ') {
            line[strcspn(line, "\n")] = 0;
            snprintf(out, cap, "%s", line + kl + 2);
            rc = 0;
            break;
        }
    }
    fclose(f);
    return rc;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static int cmd_incidents(int argc, char **argv)
{
    const char *root = argc > 0 ? argv[0] : BATON_INCIDENT_DIR;
    DIR *d = opendir(root);
    if (!d) {
        fprintf(stderr, "baton incidents: %s: %s\n", root, strerror(errno));
        return 4;
    }
    uint32_t ids[256];
    size_t n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < sizeof ids / sizeof ids[0]) {
        char *end;
        unsigned long id = strtoul(e->d_name, &end, 10);
        if (*end == 0 && e->d_name[0])
            ids[n++] = (uint32_t)id;
    }
    closedir(d);
    qsort(ids, n, sizeof ids[0], cmp_u32);
    if (!n) {
        printf("no incidents in %s\n", root);
        return 0;
    }
    printf("%-4s %-19s %-12s %-24s %-5s %s\n", "ID", "TIME", "OUTCOME", "BUILD", "REC", "REASON");
    for (size_t i = 0; i < n; i++) {
        char dir[512], t[64] = "?", oc[32] = "?", from[32] = "?", to[40] = "?", rec[64] = "",
             why[512] = "";
        snprintf(dir, sizeof dir, "%s/%u", root, ids[i]);
        baton_incident_field(dir, "time", t, sizeof t);
        baton_incident_field(dir, "outcome", oc, sizeof oc);
        baton_incident_field(dir, "from", from, sizeof from);
        baton_incident_field(dir, "to", to, sizeof to);
        baton_incident_field(dir, "recording", rec, sizeof rec);
        if (baton_incident_field(dir, "detail", why, sizeof why))
            baton_incident_field(dir, "reason", why, sizeof why);
        char build[80];
        snprintf(build, sizeof build, "%s -> %s", from, to);
        if (strlen(why) > 70)
            strcpy(why + 66, " ...");
        printf("%-4u %-19s %-12s %-24s %-5s %s\n", ids[i], t, oc, build,
               strncmp(rec, "none", 4) && rec[0] ? "yes" : "no", why);
    }
    return 0;
}

int baton_offline(int argc, char **argv)
{
    if (argc < 2)
        return -1;
    const char *c = argv[1];
    if (!strcmp(c, "keygen"))
        return cmd_keygen(argc - 2, argv + 2);
    if (!strcmp(c, "sign"))
        return cmd_sign(argc - 2, argv + 2);
    if (!strcmp(c, "verify"))
        return cmd_verify(argc - 2, argv + 2);
    if (!strcmp(c, "policy"))
        return cmd_policy(argc - 2, argv + 2);
    if (!strcmp(c, "incidents"))
        return cmd_incidents(argc - 2, argv + 2);
    return -1;
}
