/*
 * Trust: signed builds, the tamper-evident audit chain and the upgrade
 * policy. The first part is portable C (no QNX, no OpenSSL); the build
 * signing and checking at the end uses OpenSSL's libcrypto (trust_ossl.c).
 * Both are tested on the host.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BATON_TRUST_H
#define BATON_TRUST_H

#include <stddef.h>
#include <stdint.h>
#include "cover.h"

/* ------------------------------------------------------------ SHA-256 */

typedef struct baton_sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    size_t   n;
} baton_sha256_t;

void baton_sha256_init(baton_sha256_t *c);
void baton_sha256_update(baton_sha256_t *c, const void *data, size_t len);
void baton_sha256_final(baton_sha256_t *c, uint8_t out[32]);
void baton_sha256(const void *data, size_t len, uint8_t out[32]);

/* lower-case hex; dst needs 2*len+1 bytes */
void baton_hex(char *dst, const uint8_t *src, size_t len);
/* exactly 2*len hex digits; 0 or -1 */
int  baton_unhex(uint8_t *dst, size_t len, const char *src);

/* ----------------------------------------------------- signed builds */

/* A build's signature lives next to it as BINARY.sig, a short text file:
 *
 *   baton-signature 1
 *   key <name>
 *   sha256 <64 hex>
 *   size <bytes>
 *   sig <128 hex>
 *
 * The Ed25519 signature covers the canonical message
 * "baton-signature 1\nsha256 <hex>\nsize <n>\n", so the binary is hashed
 * once, by whoever verifies it, and a shell script with `openssl pkeyutl`
 * can sign on any host. */
#define BATON_SIG_KEYNAME 32

typedef struct baton_sig {
    char     key[BATON_SIG_KEYNAME];
    uint8_t  sha256[32];
    uint64_t size;
    uint8_t  sig[64];
} baton_sig_t;

/* 0, or -EINVAL with a reason in err */
int    baton_sig_parse(const char *text, baton_sig_t *s, char *err, size_t errcap);
/* the signature file's text; returns its length or -1 */
int    baton_sig_format(const baton_sig_t *s, char *out, size_t cap);
/* the signed message; returns its length or -1 */
int    baton_sig_message(const uint8_t sha256[32], uint64_t size, char *out, size_t cap);

/* A trusted key: a file /etc/baton/trusted/<anything>.pub with one line
 * "ed25519 <64 hex> <name>". */
typedef struct baton_pubkey {
    char    name[BATON_SIG_KEYNAME];
    uint8_t key[32];
} baton_pubkey_t;

int baton_pubkey_parse(const char *line, baton_pubkey_t *k);

/* key, user and group names: 1..31 of [A-Za-z0-9._-] */
int baton_name_ok(const char *s);

/* ------------------------------------------------------- audit chain */

/* One audit record per batond event, one line each:
 *
 *   <seq> <t_ms> <push> <kind> <prev 64 hex> <hash 64 hex> <text>
 *
 * t_ms is wall-clock time in ms since the epoch. kind has no spaces; text
 * has no newline.
 * hash = SHA-256 of "<prev hex>\n<seq> <t_ms> <push> <kind> <text>". The
 * first record's prev is 64 zeros. Changing, inserting or deleting any
 * record breaks every hash after it; deleting records from the end is
 * caught by comparing the head hash with the one batond reported
 * (slog2, dashboard). */
#define BATON_AUDIT_LINE 400

typedef struct baton_audit_rec {
    uint32_t seq;
    uint64_t t_ms;
    uint32_t push;
    char     kind[16];
    char     text[256];
    uint8_t  prev[32];
    uint8_t  hash[32];
} baton_audit_rec_t;

/* Fill r->hash from the other fields. */
void baton_audit_seal(baton_audit_rec_t *r);
/* The line for r, with '\n'; returns its length or -1. */
int  baton_audit_format(const baton_audit_rec_t *r, char *out, size_t cap);
/* Parse the first line of line. 0 or -1. */
int  baton_audit_parse(const char *line, baton_audit_rec_t *r);

typedef struct baton_audit_check {
    uint32_t records;
    uint32_t last_seq;          /* seq of the last good record */
    uint32_t bad_line;          /* first broken line (1-based), 0 if intact */
    char     why[96];
    uint8_t  head[32];          /* hash of the last good record */
} baton_audit_check_t;

/* Walk a log held in memory. Returns 0 if intact, -1 if broken. */
int baton_audit_verify(const char *buf, size_t len, baton_audit_check_t *c);

/* --------------------------------------------------------- policy */

/* /etc/baton/policy.conf: a [default] section and one section per path;
 * a path section overrides only the keys it sets.
 *
 *   [default]
 *   require-signature yes
 *   push-group baton           # who may push (root always may)
 *   min-shadow-ops 300         # pushes may ask for more, never fewer
 *   min-watch-ms 500
 *   max-budget-us 5000         # the loosest budget a push may ask for
 *   allow-no-shadow no
 *   allow-relax-output no
 *   shadow-ops 2000            # defaults when the push does not say
 *   watch-ms 5000
 *   budget-us 500
 *   run-as batondrv            # drivers must drop root to this user
 *   min-coverage 0             # percent of the driver's operations shadow must see
 *   cover-range FORCE -2 2     # shadow must see FORCE span at least -2..2 (its units);
 *                              # repeat for more registers (up to 4)
 *
 *   [/dev/motor0]
 *   allow-no-shadow yes
 */
#define BATON_POLICY_MAX 16
#define BATON_POLICY_COVER 4

typedef struct baton_rule {
    char     path[64];          /* "" = default */
    uint32_t set;               /* BPOL_* bits this section sets */
    int      require_signature;
    int      allow_no_shadow;
    int      allow_relax_output;
    char     push_group[32];
    char     run_as[32];        /* "" = not enforced */
    uint32_t min_shadow_ops, min_watch_ms, max_budget_us;
    uint32_t shadow_ops, watch_ms, budget_us;
    uint32_t min_coverage;      /* percent, 0 = off */
    int      ncover;
    baton_cover_need_t cover[BATON_POLICY_COVER];
    baton_quiet_rule_t quiet;   /* reg "" = no quiet rule */
} baton_rule_t;

enum {
    BPOL_SIG = 1u << 0, BPOL_NOSHADOW = 1u << 1, BPOL_RELAX = 1u << 2,
    BPOL_GROUP = 1u << 3, BPOL_MINOPS = 1u << 4, BPOL_MINWATCH = 1u << 5,
    BPOL_MAXBUDGET = 1u << 6, BPOL_OPS = 1u << 7, BPOL_WATCH = 1u << 8,
    BPOL_BUDGET = 1u << 9, BPOL_RUNAS = 1u << 10, BPOL_MINCOV = 1u << 11,
    BPOL_COVER = 1u << 12, BPOL_QUIET = 1u << 13,
};

typedef struct baton_policy {
    int          n;
    baton_rule_t rule[BATON_POLICY_MAX];    /* rule[0] is [default] */
} baton_policy_t;

/* Built-in defaults: signatures required, group "baton", no shadow skip. */
void baton_policy_defaults(baton_policy_t *p);
/* Parse a whole file over the defaults. 0, or -EINVAL with "line N: why". */
int  baton_policy_parse(baton_policy_t *p, const char *text, char *err, size_t errcap);
/* The effective rule for one path (default merged with its section). */
void baton_policy_for(const baton_policy_t *p, const char *path, baton_rule_t *out);

/* What a push asks for; 0 means "not given". */
typedef struct baton_push_ask {
    int      no_shadow, relax_output;
    uint32_t shadow_ops, watch_ms, budget_us;
} baton_push_ask_t;

/* Fill defaults into *a and check it against the rule. 0, or -EPERM with
 * the reason (naming the policy key) in err. */
int baton_policy_check(const baton_rule_t *r, baton_push_ask_t *a, char *err, size_t errcap);

/* One line describing a rule, for logs: "signature required, push group
 * baton, run as batondrv, shadow >= 300 ops, ...". */
int baton_policy_describe(const baton_rule_t *r, char *out, size_t cap);

/* ------------------------------------------- builds (trust_ossl.c) */

typedef struct baton_build {
    uint8_t  sha256[32];
    uint64_t size;
    char     key[BATON_SIG_KEYNAME];    /* signer, "" if not checked */
    int      signed_ok;                 /* signature checked and good */
} baton_build_t;

#define BATON_BUILD_MAX (64u << 20)

/* Read BINARY once, hash it and, if require_sig, check BINARY.sig against
 * the keys in trusted_dir (*.pub, owned by root or us, not writable by
 * others). If copy_to is set, the very bytes that were checked are written
 * there (mode 0500), so what gets started is what was verified even if
 * BINARY changes afterwards. 0, or -errno with a reason in err. */
int baton_build_check(const char *binary, int require_sig, const char *trusted_dir,
                      const char *copy_to, baton_build_t *b, char *err, size_t errcap);

/* Can only root (or we) change what is at path? realpath() into resolved,
 * then the file and every directory up to / must be owned by root or us and
 * not writable by group or others (a sticky root-owned directory such as
 * /tmp is fine). 1 if so, 0 if not, with the first unsafe component in why.
 * batond starts such a binary in place after checking it, since nobody it
 * does not already trust can swap it between the check and the start;
 * anything else is started from a private copy of the checked bytes. */
int baton_path_trusted(const char *path, char *resolved, size_t cap, char *why, size_t whycap);

/* Write BINARY.sig with the Ed25519 private key in key_pem (PKCS#8 PEM, as
 * `openssl genpkey -algorithm ed25519` writes). */
int baton_build_sign(const char *binary, const char *key_pem, const char *keyname,
                     char *err, size_t errcap);

/* New key pair: DIR/NAME.key (PEM, 0600) and DIR/NAME.pub. */
int baton_keygen(const char *dir, const char *name, char *err, size_t errcap);

/* Raw Ed25519 check: 0 if sig is good. */
int baton_ed25519_verify(const uint8_t pub[32], const void *msg, size_t len,
                         const uint8_t sig[64]);

#endif /* BATON_TRUST_H */
