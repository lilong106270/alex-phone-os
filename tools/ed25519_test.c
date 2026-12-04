/* ed25519_test.c - host-side gate for the SEC-S1 in-kernel
   Ed25519 verifier. Compiles the exact header the kernel
   uses (arm64-p1/ed25519.h) and checks it against:
     - SHA-512 digests from an independent implementation
     - field-arithmetic edge cases with known answers
     - the RFC 8032 section 7.1 vectors (inside the header)
     - every real package in examples/repo, verified under
       the publisher public key with the INDEX.TXT signatures
     - a 100 KB message signed by openssl with the publisher
       private key (and a 1-byte mutation that must fail)
   Usage: ed25519_test <repo-dir> <bigmsg> <bigmsg.sig>
   Exit 0 and a final "ED25519 HOST TEST PASS" line on success. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

#include "../arm64-p1/ed25519.h"

static int g_pass, g_fail;
#define CHECK(cond, what)                                                  \
    do {                                                                   \
        if (cond) {                                                        \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            printf("FAIL: %s\n", what);                                    \
        }                                                                  \
    } while (0)

static int hexv(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void unhex(const char *hex, unsigned char *out, int n)
{
    int i;
    for (i = 0; i < n; i++)
        out[i] = (unsigned char)(hexv(hex[2 * i]) * 16 +
                                 hexv(hex[2 * i + 1]));
}

/* the publisher public key (tools/publisher_ed25519.pub.pem) */
static const u8 PUBKEY[32] = {
    0x65, 0x81, 0x49, 0xc3, 0xc9, 0x41, 0x31, 0x6f,
    0xad, 0xf7, 0x5a, 0x3d, 0xa8, 0xc4, 0xee, 0x2b,
    0x69, 0xcb, 0x14, 0x2d, 0x0c, 0xec, 0x53, 0x27,
    0xb3, 0xd0, 0x46, 0x30, 0x36, 0xbb, 0x17, 0xaa
};

static void test_sha512(void)
{
    static const struct {
        int kind; /* 0 empty, 1 "abc", 2 bytes 0..255, 3 1000*'a' */
        const char *digest;
    } V[] = {
        {0, "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce"
            "47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e"},
        {1, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
            "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"},
        {2, "1e7b80bc8edc552c8feeb2780e111477e5bc70465fac1a77b29b35980c3f0ce4"
            "a036a6c9462036824bd56801e62af7e9feba5c22ed8a5af877bf7de117dcac6d"},
        {3, "67ba5535a46e3f86dbfbed8cbbaf0125c76ed549ff8b0b9e03e0c88cf90fa634"
            "fa7b12b47d77b694de488ace8d9a65967dc96df599727d3292a8d9d447709c97"},
    };
    unsigned char msg[1000], out[64], want[64];
    int i;
    for (i = 0; i < 4; i++) {
        long len;
        sha512_ctx c;
        int off;
        if (V[i].kind == 0)
            len = 0;
        else if (V[i].kind == 1) {
            memcpy(msg, "abc", 3);
            len = 3;
        } else if (V[i].kind == 2) {
            int j;
            for (j = 0; j < 256; j++)
                msg[j] = (unsigned char)j;
            len = 256;
        } else {
            memset(msg, 'a', 1000);
            len = 1000;
        }
        unhex(V[i].digest, want, 64);
        sha512(msg, len, out);
        CHECK(memcmp(out, want, 64) == 0, "sha512 one-shot");
        /* streaming in 7-byte crumbs must agree */
        sha512_init(&c);
        off = 0;
        while (off < len) {
            long n = len - off > 7 ? 7 : len - off;
            sha512_update(&c, msg + off, n);
            off += n;
        }
        sha512_final(&c, out);
        CHECK(memcmp(out, want, 64) == 0, "sha512 streaming");
    }
}

static void test_fe(void)
{
    static const u8 PM1[32] = {
        0xec, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f
    };
    static const u8 PM2[32] = {
        0xeb, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f
    };
    static const u8 PENC[32] = {
        0xed, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f
    };
    fe a, b, r;
    unsigned char out[32], allff[32];
    int i;
    /* roundtrips and canonicalization */
    fe_frombytes(a, PM1);
    fe_tobytes(out, a);
    CHECK(memcmp(out, PM1, 32) == 0, "fe roundtrip p-1");
    fe_frombytes(a, PENC); /* the value p itself */
    fe_tobytes(out, a);
    for (i = 0; i < 32; i++)
        if (out[i] != 0)
            break;
    CHECK(i == 32, "fe canonicalizes p to 0");
    memset(allff, 0xff, 32);
    fe_frombytes(a, allff); /* loads bits 0..254 (bit 255 is the
                               encoding sign slot): 2^255-1 mod p
                               = 18 */
    fe_tobytes(out, a);
    CHECK(out[0] == 18 && out[1] == 0 && out[31] == 0,
          "fe canonicalizes 2^255-1 to 18");
    /* (p-1)^2 = 1, (p-1)*2 = p-2 */
    fe_frombytes(a, PM1);
    fe_mul(r, a, a);
    fe_tobytes(out, r);
    CHECK(out[0] == 1 && out[1] == 0 && out[31] == 0, "fe (p-1)^2=1");
    fe_zero(b);
    b[0] = 2;
    fe_mul(r, a, b);
    fe_tobytes(out, r);
    CHECK(memcmp(out, PM2, 32) == 0, "fe (p-1)*2=p-2");
    /* invert: inv(2)*2 = 1 and inv(p-1) = p-1 */
    fe_invert(r, b);
    fe_mul(r, r, b);
    fe_tobytes(out, r);
    CHECK(out[0] == 1 && out[1] == 0 && out[31] == 0, "fe inv(2)*2=1");
    fe_invert(r, a);
    fe_tobytes(out, r);
    CHECK(memcmp(out, PM1, 32) == 0, "fe inv(p-1)=p-1");
    /* subtraction underflow path: 0 - 1 = p-1, 1 - 2 = p-1 */
    fe_zero(a);
    fe_one(b);
    fe_sub(r, a, b);
    fe_tobytes(out, r);
    CHECK(memcmp(out, PM1, 32) == 0, "fe 0-1=p-1");
    fe_zero(a);
    a[0] = 2;
    fe_sub(r, b, a);
    fe_tobytes(out, r);
    CHECK(memcmp(out, PM1, 32) == 0, "fe 1-2=p-1");
}

static unsigned char *slurp(const char *path, long *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc(n ? n : 1);
    if (fread(buf, 1, n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    *len = n;
    return buf;
}

int main(int argc, char **argv)
{
    int p, f, i;
    if (argc < 4) {
        fprintf(stderr, "usage: %s <repo> <bigmsg> <bigmsg.sig>\n",
                argv[0]);
        return 2;
    }
    test_sha512();
    test_fe();
    ed25519_selftest(&p, &f);
    printf("rfc8032 selftest: pass=%d fail=%d\n", p, f);
    g_pass += p;
    g_fail += f;

    /* every real package in the repo must verify under the
       publisher key with its INDEX signature */
    {
        char path[1024];
        long ilen, plen;
        unsigned char *idx, *pkg;
        snprintf(path, sizeof(path), "%s/INDEX.TXT", argv[1]);
        idx = slurp(path, &ilen);
        CHECK(idx != NULL, "read INDEX.TXT");
        if (idx) {
            char *save = NULL, *line;
            char *text = malloc(ilen + 1);
            memcpy(text, idx, ilen);
            text[ilen] = 0;
            for (line = strtok_r(text, "\n", &save); line;
                 line = strtok_r(NULL, "\n", &save)) {
                char name[64], file[64], sighex[129];
                unsigned char sig[64];
                if (sscanf(line, "pkg %63s %*s %63s %*s %*s %128s",
                           name, file, sighex) != 3)
                    continue;
                snprintf(path, sizeof(path), "%s/%s", argv[1], file);
                pkg = slurp(path, &plen);
                CHECK(pkg != NULL, "read package");
                if (!pkg)
                    continue;
                unhex(sighex, sig, 64);
                if (ed25519_verify(sig, PUBKEY, pkg, plen) == 0) {
                    g_pass++;
                    printf("pkg %-12s verify ok (%ld bytes)\n",
                           name, plen);
                } else {
                    g_fail++;
                    printf("FAIL: pkg %s verify\n", name);
                }
                /* and one flipped content byte must break it */
                pkg[plen / 2] ^= 0x01;
                CHECK(ed25519_verify(sig, PUBKEY, pkg, plen) != 0,
                      "pkg tamper rejected");
                free(pkg);
            }
            free(text);
            free(idx);
        }
    }

    /* the openssl-signed 100 KB message */
    {
        long mlen, slen;
        unsigned char *msg = slurp(argv[2], &mlen);
        unsigned char *sig = slurp(argv[3], &slen);
        CHECK(msg && sig && slen == 64, "read bigmsg + sig");
        if (msg && sig && slen == 64) {
            CHECK(ed25519_verify(sig, PUBKEY, msg, mlen) == 0,
                  "openssl 100K signature verifies");
            msg[mlen - 1] ^= 0x80;
            CHECK(ed25519_verify(sig, PUBKEY, msg, mlen) != 0,
                  "openssl 100K tamper rejected");
        }
        free(msg);
        free(sig);
    }

    printf("host checks: pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("ED25519 HOST TEST PASS\n");
        return 0;
    }
    printf("ED25519 HOST TEST FAIL\n");
    (void)i;
    return 1;
}
