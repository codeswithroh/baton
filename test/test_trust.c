/*
 * Host tests for lib/trust.c and lib/trust_ossl.c: SHA-256, the audit
 * chain, the policy file and Ed25519 build signatures.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "../lib/trust.h"

extern int test_checks, test_failures;

#define CHECK(cond, ...) do {                                         \
    test_checks++;                                                    \
    if (!(cond)) {                                                    \
        test_failures++;                                              \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                 \
        printf(__VA_ARGS__);                                          \
        printf("\n");                                                 \
    }                                                                 \
} while (0)

static void hexof(const void *d, size_t n, char *out)
{
    uint8_t h[32];
    baton_sha256(d, n, h);
    baton_hex(out, h, 32);
}

static void test_sha256(void)
{
    printf("sha256 test vectors\n");
    char hx[65];
    hexof("", 0, hx);
    CHECK(!strcmp(hx, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "empty: %s", hx);
    hexof("abc", 3, hx);
    CHECK(!strcmp(hx, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "abc: %s", hx);
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    hexof(m, strlen(m), hx);
    CHECK(!strcmp(hx, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "448 bits: %s", hx);
    /* one million 'a', fed in odd-sized pieces */
    baton_sha256_t c;
    baton_sha256_init(&c);
    char a[997];
    memset(a, 'a', sizeof a);
    size_t left = 1000000;
    while (left) {
        size_t n = left < sizeof a ? left : sizeof a;
        baton_sha256_update(&c, a, n);
        left -= n;
    }
    uint8_t h[32];
    baton_sha256_final(&c, h);
    baton_hex(hx, h, 32);
    CHECK(!strcmp(hx, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "1M a: %s", hx);
    uint8_t u[3];
    CHECK(baton_unhex(u, 3, "a0B1c2") == 0 && u[0] == 0xa0 && u[1] == 0xb1 && u[2] == 0xc2, "unhex");
    CHECK(baton_unhex(u, 3, "a0b1c") != 0 && baton_unhex(u, 3, "a0b1c2d") != 0 &&
          baton_unhex(u, 3, "a0b1cz") != 0, "unhex must want exactly 2n hex digits");
}

/* a log of n records */
static size_t make_log(char *buf, size_t cap, int n)
{
    uint8_t prev[32] = { 0 };
    size_t off = 0;
    for (int i = 1; i <= n; i++) {
        baton_audit_rec_t r;
        memset(&r, 0, sizeof r);
        r.seq = (uint32_t)i;
        r.t_ms = 1764930000000ull + (uint64_t)i * 37;
        r.push = (uint32_t)(i / 2);
        snprintf(r.kind, sizeof r.kind, "%s", i % 2 ? "shadow" : "commit");
        snprintf(r.text, sizeof r.text, "event %d: clients held %d us", i, 300 + i);
        memcpy(r.prev, prev, 32);
        baton_audit_seal(&r);
        memcpy(prev, r.hash, 32);
        int w = baton_audit_format(&r, buf + off, cap - off);
        off += (size_t)w;
    }
    return off;
}

static void test_audit(void)
{
    printf("audit chain: intact, edited, removed, inserted, cut short\n");
    static char log[8192], t[8192];
    size_t len = make_log(log, sizeof log, 6);
    baton_audit_check_t c;
    CHECK(baton_audit_verify(log, len, &c) == 0 && c.records == 6 && c.last_seq == 6,
          "intact log: %u records, why %s", c.records, c.why);
    uint8_t head[32];
    memcpy(head, c.head, 32);

    /* parse round trip */
    baton_audit_rec_t r;
    CHECK(baton_audit_parse(log, &r) == 0 && r.seq == 1 && !strcmp(r.kind, "shadow") &&
          !strcmp(r.text, "event 1: clients held 301 us"), "parse first record");

    /* edit one digit in record 3's text */
    memcpy(t, log, len + 1);
    char *p = strstr(t, "held 303");
    p[6] = '9';
    CHECK(baton_audit_verify(t, len, &c) != 0 && c.bad_line == 3 && c.records == 2 &&
          strstr(c.why, "edited"), "edit: line %u why %s", c.bad_line, c.why);

    /* edit a record and re-seal it: the next record no longer follows */
    memcpy(t, log, len + 1);
    char *l3 = t;
    for (int i = 0; i < 2; i++)
        l3 = strchr(l3, '\n') + 1;
    baton_audit_parse(l3, &r);
    snprintf(r.text, sizeof r.text, "event 3: nothing happened");
    baton_audit_seal(&r);
    char line[BATON_AUDIT_LINE];
    int n = baton_audit_format(&r, line, sizeof line);
    char *l4 = strchr(l3, '\n') + 1;
    char rest[8192];
    strcpy(rest, l4);
    memcpy(l3, line, (size_t)n);
    strcpy(l3 + n, rest);
    CHECK(baton_audit_verify(t, strlen(t), &c) != 0 && c.bad_line == 4 && strstr(c.why, "follow"),
          "re-sealed edit: line %u why %s", c.bad_line, c.why);

    /* remove record 2 */
    memcpy(t, log, len + 1);
    char *l2 = strchr(t, '\n') + 1;
    memmove(l2, strchr(l2, '\n') + 1, strlen(strchr(l2, '\n') + 1) + 1);
    CHECK(baton_audit_verify(t, strlen(t), &c) != 0 && c.bad_line == 2, "removed: line %u why %s",
          c.bad_line, c.why);

    /* the tail cut off mid-record */
    CHECK(baton_audit_verify(log, len - 10, &c) != 0 && c.bad_line == 6 && c.records == 5,
          "cut short: line %u", c.bad_line);
    /* whole records removed from the end: the chain is intact but shorter;
     * the head hash (kept by batond, mirrored to slog2) tells */
    size_t five = len - 1;              /* the last newline */
    while (five && log[five - 1] != '\n')
        five--;                         /* start of the last record */
    CHECK(baton_audit_verify(log, five, &c) == 0 && c.records == 5 && memcmp(c.head, head, 32),
          "truncated log must show a different head");
    CHECK(baton_audit_verify("", 0, &c) == 0 && c.records == 0, "empty log");
    CHECK(baton_audit_parse("1 2 3 info 00 00 x", &r) != 0, "short hashes refused");
}

static void test_policy(void)
{
    printf("policy file\n");
    baton_policy_t p;
    baton_policy_defaults(&p);
    char err[200];
    const char *txt =
        "# demo\n"
        "[default]\n"
        "require-signature yes\n"
        "push-group baton\n"
        "run-as batondrv\n"
        "min-shadow-ops = 300   # pushes may ask for more\n"
        "\n"
        "[/dev/motor0]\n"
        "allow-no-shadow yes\n"
        "max-budget-us 5000\n"
        "[/dev/imu0]\n"
        "min-watch-ms 1000\n";
    CHECK(baton_policy_parse(&p, txt, err, sizeof err) == 0, "parse: %s", err);
    CHECK(p.n == 3, "sections %d", p.n);

    baton_rule_t m, i, other;
    baton_policy_for(&p, "/dev/motor0", &m);
    baton_policy_for(&p, "/dev/imu0", &i);
    baton_policy_for(&p, "/dev/other", &other);
    CHECK(m.allow_no_shadow && !i.allow_no_shadow && !other.allow_no_shadow, "allow-no-shadow per path");
    CHECK(!strcmp(m.run_as, "batondrv") && m.require_signature && i.min_watch_ms == 1000 &&
          m.min_watch_ms == 500, "merge with default");

    baton_push_ask_t a = { 0 };
    CHECK(baton_policy_check(&m, &a, err, sizeof err) == 0 && a.shadow_ops == 2000 &&
          a.watch_ms == 5000 && a.budget_us == 500, "defaults filled in");
    a = (baton_push_ask_t){ .no_shadow = 1, .watch_ms = 15000, .budget_us = 5000 };
    CHECK(baton_policy_check(&m, &a, err, sizeof err) == 0, "crash scenario allowed on motor: %s", err);
    a = (baton_push_ask_t){ .no_shadow = 1 };
    CHECK(baton_policy_check(&i, &a, err, sizeof err) == -EPERM && strstr(err, "allow-no-shadow"),
          "no-shadow refused on imu: %s", err);
    a = (baton_push_ask_t){ .shadow_ops = 100 };
    CHECK(baton_policy_check(&m, &a, err, sizeof err) == -EPERM && strstr(err, "min-shadow-ops"),
          "too few shadow ops: %s", err);
    a = (baton_push_ask_t){ .budget_us = 9000 };
    CHECK(baton_policy_check(&m, &a, err, sizeof err) == -EPERM && strstr(err, "max-budget-us"),
          "budget too loose: %s", err);
    a = (baton_push_ask_t){ .watch_ms = 600 };
    CHECK(baton_policy_check(&i, &a, err, sizeof err) == -EPERM && strstr(err, "min-watch-ms"),
          "watch too short on imu: %s", err);
    a = (baton_push_ask_t){ .relax_output = 1 };
    CHECK(baton_policy_check(&m, &a, err, sizeof err) == -EPERM, "relax-output off by default");

    /* mistakes are refused with the line number: a bad policy must never
     * silently mean "anything goes" */
    static const struct { const char *txt, *want; } bad[] = {
        { "[default]\nrequire-signature maybe\n", "line 2" },
        { "min-shadow-ops -5\n", "line 1" },
        { "\n\nshadow-opz 5\n", "line 3: unknown key" },
        { "[dev/motor0]\n", "line 1" },
        { "run-as root\n", "least privilege" },
        { "[/dev/a\n", "line 1" },
        { "watch-ms\n", "needs a value" },
        { "push-group a b\n", "bad name" },
    };
    for (size_t k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        baton_policy_defaults(&p);
        int rc = baton_policy_parse(&p, bad[k].txt, err, sizeof err);
        CHECK(rc == -EINVAL && strstr(err, bad[k].want), "bad policy %zu: rc %d err %s", k, rc, err);
    }
    baton_policy_defaults(&p);
    baton_policy_for(&p, "/dev/x", &m);
    CHECK(m.require_signature && !strcmp(m.push_group, "baton") && !m.allow_no_shadow,
          "built-in defaults are strict");

    /* shadow coverage: ranges replace the default's per path, and parse
     * mistakes are refused like any other */
    baton_policy_defaults(&p);
    const char *cov =
        "cover-range FORCE -1 1\n"
        "cover-range TEMP 0 80\n"
        "min-coverage 10\n"
        "[/dev/motor0]\n"
        "cover-range FORCE -2.5..2.5\n"
        "[/dev/imu0]\n"
        "min-coverage 0\n";
    CHECK(baton_policy_parse(&p, cov, err, sizeof err) == 0, "coverage policy: %s", err);
    baton_policy_for(&p, "/dev/motor0", &m);
    baton_policy_for(&p, "/dev/imu0", &i);
    baton_policy_for(&p, "/dev/other", &other);
    CHECK(m.ncover == 1 && !strcmp(m.cover[0].reg, "FORCE") && m.cover[0].lo == -2.5 &&
          m.cover[0].hi == 2.5 && m.min_coverage == 10, "motor0 coverage rule");
    CHECK(i.ncover == 2 && i.min_coverage == 0 && other.ncover == 2 && other.min_coverage == 10 &&
          !strcmp(other.cover[1].reg, "TEMP"), "default coverage rule");
    char d[400];
    CHECK(baton_policy_describe(&m, d, sizeof d) > 0 && strstr(d, "coverage >= 10%") &&
          strstr(d, "shadow must see FORCE -2.5..2.5"), "describe: %s", d);
    static const struct { const char *txt, *want; } badcov[] = {
        { "cover-range FORCE 2 1\n", "cover-range is REGISTER LOW HIGH" },
        { "cover-range FORCE\n", "cover-range is REGISTER LOW HIGH" },
        { "min-coverage 101\n", "percentage" },
        { "cover-range A 0 1\ncover-range B 0 1\ncover-range C 0 1\ncover-range D 0 1\n"
          "cover-range E 0 1\n", "at most 4" },
    };
    for (size_t k = 0; k < sizeof badcov / sizeof badcov[0]; k++) {
        baton_policy_defaults(&p);
        int rc = baton_policy_parse(&p, badcov[k].txt, err, sizeof err);
        CHECK(rc == -EINVAL && strstr(err, badcov[k].want), "bad coverage policy %zu: %s", k, err);
    }

    /* quiet moment: a path sets it, another turns the default's off */
    baton_policy_defaults(&p);
    const char *qt =
        "quiet FORCE 1.0 300\n"
        "[/dev/motor0]\n"
        "quiet FORCE 0.5 200 2500\n"
        "[/dev/imu0]\n"
        "quiet off\n";
    CHECK(baton_policy_parse(&p, qt, err, sizeof err) == 0, "quiet policy: %s", err);
    baton_policy_for(&p, "/dev/motor0", &m);
    baton_policy_for(&p, "/dev/imu0", &i);
    baton_policy_for(&p, "/dev/other", &other);
    CHECK(!strcmp(m.quiet.reg, "FORCE") && m.quiet.limit == 0.5 && m.quiet.window_ms == 200 &&
          m.quiet.max_wait_ms == 2500, "motor0 quiet rule");
    CHECK(!i.quiet.reg[0], "imu0 turned quiet off");
    CHECK(!strcmp(other.quiet.reg, "FORCE") && other.quiet.limit == 1.0 &&
          other.quiet.window_ms == 300 && other.quiet.max_wait_ms == BATON_QUIET_MAX_WAIT_MS,
          "default quiet rule, default max wait");
    CHECK(baton_policy_describe(&m, d, sizeof d) > 0 &&
          strstr(d, "hand over when FORCE within +-0.5 for 200 ms (wait at most 2500 ms)"),
          "describe: %s", d);
    static const char *badq[] = {
        "quiet FORCE\n", "quiet FORCE 1\n", "quiet FORCE 0 300\n", "quiet FORCE -1 300\n",
        "quiet FORCE 1 0\n", "quiet FORCE 1 300 100\n", "quiet FORCE 1 300x\n",
        "quiet FORCE 1x 300\n", "quiet FORCE 1 300 3000 9\n", "quiet FORCE 1 -300\n",
    };
    for (size_t k = 0; k < sizeof badq / sizeof badq[0]; k++) {
        baton_policy_defaults(&p);
        int rc = baton_policy_parse(&p, badq[k], err, sizeof err);
        CHECK(rc == -EINVAL && strstr(err, "quiet is REGISTER LIMIT WINDOW_MS"), "bad quiet %zu: %s", k,
              err);
    }
}

static void write_bytes(const char *path, const char *s, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd >= 0) {
        if (write(fd, s, n) != (ssize_t)n)
            printf("  short write %s\n", path);
        close(fd);
    }
}

static void test_signatures(void)
{
    printf("signed builds: sign, verify, tamper, unknown key, unsafe store\n");
    char dir[] = "/tmp/baton-test-XXXXXX";
    if (!mkdtemp(dir)) {
        CHECK(0, "mkdtemp");
        return;
    }
    char keys[256], trusted[256], other[256], bin[256], copy[256], cmd[600], err[200], kf[300];
    snprintf(keys, sizeof keys, "%s/keys", dir);
    snprintf(trusted, sizeof trusted, "%s/trusted", dir);
    snprintf(other, sizeof other, "%s/other", dir);
    snprintf(bin, sizeof bin, "%s/motor-2.0.0", dir);
    snprintf(copy, sizeof copy, "%s/verified", dir);
    mkdir(keys, 0700);
    mkdir(trusted, 0755);
    mkdir(other, 0700);

    CHECK(baton_keygen(keys, "release-2026", err, sizeof err) == 0, "keygen: %s", err);
    CHECK(baton_keygen(other, "release-2026", err, sizeof err) == 0, "keygen 2: %s", err);
    CHECK(baton_keygen(keys, "release-2026", err, sizeof err) != 0, "keygen must not overwrite");
    CHECK(baton_keygen(keys, "bad name", err, sizeof err) == -EINVAL, "bad key name");
    snprintf(cmd, sizeof cmd, "cp %s/release-2026.pub %s/", keys, trusted);
    CHECK(system(cmd) == 0, "copy pub");

    static char body[100000];
    for (size_t i = 0; i < sizeof body; i++)
        body[i] = (char)(i * 7 + 3);
    write_bytes(bin, body, sizeof body);

    baton_build_t b;
    CHECK(baton_build_check(bin, 1, trusted, NULL, &b, err, sizeof err) == -EPERM &&
          strstr(err, "not signed"), "unsigned refused: %s", err);
    CHECK(baton_build_check(bin, 0, trusted, NULL, &b, err, sizeof err) == 0 && b.size == sizeof body &&
          !b.signed_ok, "unsigned allowed when the policy says so");

    snprintf(kf, sizeof kf, "%s/release-2026.key", keys);
    CHECK(baton_build_sign(bin, kf, "release-2026", err, sizeof err) == 0, "sign: %s", err);
    CHECK(baton_build_check(bin, 1, trusted, copy, &b, err, sizeof err) == 0 && b.signed_ok &&
          !strcmp(b.key, "release-2026"), "signed build accepted: %s", err);
    struct stat st;
    CHECK(stat(copy, &st) == 0 && st.st_size == (off_t)sizeof body && (st.st_mode & 0777) == 0500,
          "verified copy written read+exec only");
    snprintf(cmd, sizeof cmd, "cmp -s %s %s", bin, copy);
    CHECK(system(cmd) == 0, "verified copy has the same bytes");

    /* one flipped bit in the binary */
    body[5000] ^= 1;
    write_bytes(bin, body, sizeof body);
    CHECK(baton_build_check(bin, 1, trusted, NULL, &b, err, sizeof err) == -EPERM &&
          strstr(err, "changed after it was signed"), "tampered binary: %s", err);
    body[5000] ^= 1;
    write_bytes(bin, body, sizeof body);

    /* a signature made by a different key with the same name */
    char kf2[300];
    snprintf(kf2, sizeof kf2, "%s/release-2026.key", other);
    CHECK(baton_build_sign(bin, kf2, "release-2026", err, sizeof err) == 0, "sign 2: %s", err);
    CHECK(baton_build_check(bin, 1, trusted, NULL, &b, err, sizeof err) == -EPERM &&
          strstr(err, "bad signature"), "impostor key: %s", err);

    /* a key nobody trusts */
    CHECK(baton_build_sign(bin, kf2, "intern-laptop", err, sizeof err) == 0, "sign 3: %s", err);
    CHECK(baton_build_check(bin, 1, trusted, NULL, &b, err, sizeof err) == -EPERM &&
          strstr(err, "not in"), "untrusted key: %s", err);

    /* good again, then make the trust store writable by others */
    CHECK(baton_build_sign(bin, kf, "release-2026", err, sizeof err) == 0, "re-sign");
    CHECK(baton_build_check(bin, 1, trusted, NULL, &b, err, sizeof err) == 0, "re-signed ok: %s", err);
    chmod(trusted, 0777);
    CHECK(baton_build_check(bin, 1, trusted, NULL, &b, err, sizeof err) == -EPERM &&
          strstr(err, "writable"), "unsafe trust store: %s", err);
    chmod(trusted, 0755);

    /* a corrupted signature file */
    char sig[300];
    snprintf(sig, sizeof sig, "%s.sig", bin);
    write_bytes(sig, "baton-signature 1\nkey x\n", 24);
    CHECK(baton_build_check(bin, 1, trusted, NULL, &b, err, sizeof err) == -EPERM &&
          strstr(err, "missing"), "truncated sig: %s", err);

    /* start in place only if nobody but root (or us) can swap the file */
    char res[512], why[200];
    chmod(dir, 0700);
    CHECK(baton_path_trusted(bin, res, sizeof res, why, sizeof why) == 1, "own file in own dir: %s", why);
    CHECK(strstr(res, "motor-2.0.0") != NULL, "resolved %s", res);
    chmod(bin, 0777);
    CHECK(baton_path_trusted(bin, res, sizeof res, why, sizeof why) == 0 && strstr(why, "motor-2.0.0"),
          "world-writable file: %s", why);
    chmod(bin, 0755);
    chmod(dir, 0777);
    CHECK(baton_path_trusted(bin, res, sizeof res, why, sizeof why) == 0 && strstr(why, "baton-test"),
          "world-writable directory: %s", why);
    chmod(dir, 0700);
    CHECK(baton_path_trusted("/no/such/file", res, sizeof res, why, sizeof why) == 0, "missing file");

    baton_pubkey_t k;
    CHECK(baton_pubkey_parse("ed25519 00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff k1", &k) == 0 &&
          !strcmp(k.name, "k1") && k.key[1] == 0x11, "pubkey parse");
    CHECK(baton_pubkey_parse("rsa 00 k1", &k) != 0, "non-ed25519 key refused");

    snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (system(cmd) != 0)
        printf("  could not remove %s\n", dir);
}

void test_trust(void)
{
    test_sha256();
    test_audit();
    test_policy();
    test_signatures();
}
