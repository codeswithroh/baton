/*
 * Trust, crypto half: Ed25519 build signatures with OpenSSL's libcrypto
 * (libcrypto.so.3 from the QNX SDP on the target, any OpenSSL 3 on the
 * host). POSIX file I/O only, so it is tested on the host too.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include "trust.h"

#define ERR(rc, ...) do { if (err && errcap) snprintf(err, errcap, __VA_ARGS__); return (rc); } while (0)

int baton_ed25519_verify(const uint8_t pub[32], const void *msg, size_t len, const uint8_t sig[64])
{
    EVP_PKEY *k = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, pub, 32);
    if (!k)
        return -1;
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    int ok = c && EVP_DigestVerifyInit(c, NULL, NULL, NULL, k) == 1 &&
             EVP_DigestVerify(c, sig, 64, msg, len) == 1;
    EVP_MD_CTX_free(c);
    EVP_PKEY_free(k);
    return ok ? 0 : -1;
}

/* Whole file into memory (at most max bytes). */
static int slurp(const char *path, size_t max, uint8_t **out, size_t *len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;
    struct stat st;
    int e = 0;
    if (fstat(fd, &st))
        e = errno;
    else if (!S_ISREG(st.st_mode))
        e = EINVAL;
    else if ((uint64_t)st.st_size > max)
        e = EFBIG;
    if (e) {
        close(fd);
        return -e;
    }
    size_t cap = (size_t)st.st_size + 1, n = 0;
    uint8_t *b = malloc(cap);
    if (!b) {
        close(fd);
        return -ENOMEM;
    }
    for (;;) {
        if (n == cap) {         /* grew since fstat */
            close(fd);
            free(b);
            return -EFBIG;
        }
        ssize_t r = read(fd, b + n, cap - n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            int e = errno;
            close(fd);
            free(b);
            return -e;
        }
        if (r == 0)
            break;
        n += (size_t)r;
    }
    close(fd);
    b[n < cap ? n : cap - 1] = 0;
    *out = b;
    *len = n;
    return 0;
}

/* A trust store entry must not be writable by anyone but its owner, and the
 * owner must be root or whoever runs this. */
static int safe_owner(const struct stat *st)
{
    return (st->st_uid == 0 || st->st_uid == geteuid()) && !(st->st_mode & (S_IWGRP | S_IWOTH));
}

static int find_key(const char *dir, const char *name, baton_pubkey_t *out, char *err, size_t errcap)
{
    struct stat st;
    if (stat(dir, &st) || !S_ISDIR(st.st_mode))
        ERR(-ENOENT, "no trusted key directory %s", dir);
    if (!safe_owner(&st))
        ERR(-EPERM, "%s is writable by others; not trusting it", dir);
    DIR *d = opendir(dir);
    if (!d)
        ERR(-errno, "%s: %s", dir, strerror(errno));
    struct dirent *de;
    int found = 0;
    while (!found && (de = readdir(d))) {
        size_t n = strlen(de->d_name);
        if (n < 5 || strcmp(de->d_name + n - 4, ".pub"))
            continue;
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        if (lstat(path, &st) || !S_ISREG(st.st_mode) || !safe_owner(&st))
            continue;
        uint8_t *txt;
        size_t len;
        if (slurp(path, 4096, &txt, &len))
            continue;
        baton_pubkey_t k;
        if (!baton_pubkey_parse((char *)txt, &k) && !strcmp(k.name, name)) {
            *out = k;
            found = 1;
        }
        free(txt);
    }
    closedir(d);
    if (!found)
        ERR(-EPERM, "key \"%s\" is not in %s", name, dir);
    return 0;
}

static int write_file(const char *path, const void *buf, size_t len, mode_t mode)
{
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp%d", path, (int)getpid());
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, mode);
    if (fd < 0)
        return -errno;
    const uint8_t *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0) {
            int e = errno;
            close(fd);
            unlink(tmp);
            return -e;
        }
        off += (size_t)w;
    }
    if (fchmod(fd, mode) || fsync(fd) || close(fd)) {
        int e = errno;
        unlink(tmp);
        return -e;
    }
    if (rename(tmp, path)) {
        int e = errno;
        unlink(tmp);
        return -e;
    }
    return 0;
}

int baton_build_check(const char *binary, int require_sig, const char *trusted_dir,
                      const char *copy_to, baton_build_t *b, char *err, size_t errcap)
{
    memset(b, 0, sizeof *b);
    uint8_t *bin;
    size_t len;
    int rc = slurp(binary, BATON_BUILD_MAX, &bin, &len);
    if (rc)
        ERR(rc, "%s: %s", binary, strerror(-rc));
    baton_sha256(bin, len, b->sha256);
    b->size = len;

    if (require_sig) {
        char sigpath[600];
        snprintf(sigpath, sizeof sigpath, "%s.sig", binary);
        uint8_t *txt;
        size_t tlen;
        rc = slurp(sigpath, 4096, &txt, &tlen);
        if (rc) {
            free(bin);
            ERR(-EPERM, "not signed (no .sig next to it)");
        }
        baton_sig_t sig;
        char why[160];
        rc = baton_sig_parse((char *)txt, &sig, why, sizeof why);
        free(txt);
        if (rc) {
            free(bin);
            ERR(-EPERM, "%s", why);
        }
        strlcpy(b->key, sig.key, sizeof b->key);
        if (sig.size != len || memcmp(sig.sha256, b->sha256, 32)) {
            free(bin);
            ERR(-EPERM, "changed after it was signed (sha256 differs from its .sig)");
        }
        baton_pubkey_t key;
        rc = find_key(trusted_dir, sig.key, &key, err, errcap);
        if (rc) {
            free(bin);
            return rc;
        }
        char msg[160];
        int mlen = baton_sig_message(b->sha256, b->size, msg, sizeof msg);
        if (mlen < 0 || baton_ed25519_verify(key.key, msg, (size_t)mlen, sig.sig)) {
            free(bin);
            ERR(-EPERM, "bad signature (key %s)", sig.key);
        }
        b->signed_ok = 1;
    }
    if (copy_to) {
        rc = write_file(copy_to, bin, len, 0500);
        if (rc) {
            free(bin);
            ERR(rc, "%s: %s", copy_to, strerror(-rc));
        }
    }
    free(bin);
    return 0;
}

int baton_path_trusted(const char *path, char *resolved, size_t cap, char *why, size_t whycap)
{
    char real[PATH_MAX];
    if (!realpath(path, real)) {
        if (why && whycap)
            snprintf(why, whycap, "%s: %s", path, strerror(errno));
        return 0;
    }
    if (strlen(real) >= cap) {
        if (why && whycap)
            snprintf(why, whycap, "path too long");
        return 0;
    }
    strcpy(resolved, real);
    char cur[PATH_MAX];
    strcpy(cur, real);
    for (;;) {
        struct stat st;
        if (lstat(cur, &st)) {
            if (why && whycap)
                snprintf(why, whycap, "%s: %s", cur, strerror(errno));
            return 0;
        }
        int owner_ok = st.st_uid == 0 || st.st_uid == geteuid();
        int sticky_root_dir = S_ISDIR(st.st_mode) && (st.st_mode & S_ISVTX) && st.st_uid == 0;
        if (!owner_ok || ((st.st_mode & (S_IWGRP | S_IWOTH)) && !sticky_root_dir)) {
            if (why && whycap)
                snprintf(why, whycap, "%s can be changed by uid %d or others", cur, (int)st.st_uid);
            return 0;
        }
        if (!strcmp(cur, "/"))
            return 1;
        char *slash = strrchr(cur, '/');
        if (slash == cur)
            cur[1] = 0;
        else
            *slash = 0;
    }
}

int baton_build_sign(const char *binary, const char *key_pem, const char *keyname,
                     char *err, size_t errcap)
{
    baton_sig_t s;
    memset(&s, 0, sizeof s);
    if (strlen(keyname) >= sizeof s.key)
        ERR(-EINVAL, "key name too long");
    strcpy(s.key, keyname);

    FILE *f = fopen(key_pem, "r");
    if (!f)
        ERR(-errno, "%s: %s", key_pem, strerror(errno));
    EVP_PKEY *k = PEM_read_PrivateKey(f, NULL, NULL, NULL);
    fclose(f);
    if (!k || EVP_PKEY_get_id(k) != EVP_PKEY_ED25519) {
        EVP_PKEY_free(k);
        ERR(-EINVAL, "%s is not an Ed25519 private key", key_pem);
    }
    baton_build_t b;
    int rc = baton_build_check(binary, 0, NULL, NULL, &b, err, errcap);
    if (rc) {
        EVP_PKEY_free(k);
        return rc;
    }
    memcpy(s.sha256, b.sha256, 32);
    s.size = b.size;
    char msg[160];
    int mlen = baton_sig_message(s.sha256, s.size, msg, sizeof msg);
    size_t slen = sizeof s.sig;
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    int ok = c && mlen > 0 && EVP_DigestSignInit(c, NULL, NULL, NULL, k) == 1 &&
             EVP_DigestSign(c, s.sig, &slen, (const uint8_t *)msg, (size_t)mlen) == 1 &&
             slen == 64;
    EVP_MD_CTX_free(c);
    EVP_PKEY_free(k);
    if (!ok)
        ERR(-EIO, "signing failed");
    char txt[400];
    int n = baton_sig_format(&s, txt, sizeof txt);
    char sigpath[600];
    snprintf(sigpath, sizeof sigpath, "%s.sig", binary);
    rc = n < 0 ? -EIO : write_file(sigpath, txt, (size_t)n, 0644);
    if (rc)
        ERR(rc, "%s: %s", sigpath, strerror(-rc));
    return 0;
}

int baton_keygen(const char *dir, const char *name, char *err, size_t errcap)
{
    char line[160];
    if (!baton_name_ok(name))
        ERR(-EINVAL, "bad key name \"%s\" (letters, digits, . _ -)", name);

    EVP_PKEY *k = NULL;
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, NULL);
    if (!c || EVP_PKEY_keygen_init(c) != 1 || EVP_PKEY_keygen(c, &k) != 1) {
        EVP_PKEY_CTX_free(c);
        ERR(-EIO, "key generation failed");
    }
    EVP_PKEY_CTX_free(c);
    uint8_t pub[32];
    size_t plen = sizeof pub;
    if (EVP_PKEY_get_raw_public_key(k, pub, &plen) != 1 || plen != 32) {
        EVP_PKEY_free(k);
        ERR(-EIO, "key generation failed");
    }
    char kpath[512], ppath[512];
    snprintf(kpath, sizeof kpath, "%s/%s.key", dir, name);
    snprintf(ppath, sizeof ppath, "%s/%s.pub", dir, name);
    int fd = open(kpath, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        EVP_PKEY_free(k);
        ERR(-errno, "%s: %s", kpath, strerror(errno));
    }
    FILE *f = fdopen(fd, "w");
    int ok = f && PEM_write_PrivateKey(f, k, NULL, NULL, 0, NULL, NULL) == 1;
    if (f)
        ok = (fclose(f) == 0) && ok;
    else
        close(fd);
    EVP_PKEY_free(k);
    if (!ok) {
        unlink(kpath);
        ERR(-EIO, "%s: write failed", kpath);
    }
    char hx[65];
    baton_hex(hx, pub, 32);
    int n = snprintf(line, sizeof line, "ed25519 %s %s\n", hx, name);
    int rc = write_file(ppath, line, (size_t)n, 0644);
    if (rc)
        ERR(rc, "%s: %s", ppath, strerror(-rc));
    return 0;
}
