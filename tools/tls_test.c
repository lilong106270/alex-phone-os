/* tls_test.c - host-side validation for arm64-p1/tls.h
   (TLS-S1). The guest runs the identical header; this
   harness checks it on the host first, per the step's
   host-first rule:
     vectors     published test vectors: SHA-256/384/512,
                 HMAC (RFC 4231), HKDF (RFC 5869), AES
                 (FIPS-197), AES-GCM (McGrew-Viega), P-256
                 group laws + ECDH symmetry
     certinfo    parse a certificate (PEM or DER), dump the
                 fields the verifier uses
     verifychain <root> <leaf> [more...]  chain + signature
                 verification against openssl-issued certs
     rsaverify / ecdsaverify <cert> <msg> <sig>
                 verify an openssl-produced signature
     live <port> <root> <name> <now|-1>
                 full TLS 1.2 handshake against openssl
                 s_server, GET /page.html, body to stdout;
                 failures print "ERR <class>" to stderr and
                 exit nonzero
   Build: gcc -O2 -Wall -Wno-unused-function -o tls_test \
          tools/tls_test.c
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/tls.h"

static int fails;

static void check(const char *name, int ok)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok)
        fails++;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

static int unhex(const char *s, u8 *out, int max)
{
    int n = 0;
    while (s[2 * n] && s[2 * n + 1] && n < max) {
        out[n] = (u8)(hexval(s[2 * n]) * 16 + hexval(s[2 * n + 1]));
        n++;
    }
    return n;
}

static int bytes_eq_hex(const u8 *b, const char *hex, int len)
{
    u8 want[600];
    int wl = unhex(hex, want, (int)sizeof want);
    return wl == len && memcmp(b, want, len) == 0;
}

/* ---------------- vectors ---------------- */

static int test_vectors(void)
{
    u8 out[64];
    /* SHA-256 "abc" (FIPS 180-4 example) */
    tls_sha256((const u8 *)"abc", 3, out);
    check("sha256 abc",
          bytes_eq_hex(out,
                       "ba7816bf8f01cfea414140de5dae2223"
                       "b00361a396177a9cb410ff61f20015ad",
                       32));
    /* SHA-256 of 1,000,000 'a' */
    {
        tls_sha256_ctx c;
        u8 buf[1000];
        int i;
        memset(buf, 'a', sizeof buf);
        tls_sha256_init(&c);
        for (i = 0; i < 1000; i++)
            tls_sha256_update(&c, buf, sizeof buf);
        tls_sha256_final(&c, out);
        check("sha256 1e6 a",
              bytes_eq_hex(out,
                           "cdc76e5c9914fb9281a1c7e284d73e67"
                           "f1809a48a497200e046d39ccc7112cd0",
                           32));
    }
    /* SHA-512 / SHA-384 "abc" */
    {
        tls_sha512_ctx c;
        tls_sha512_init(&c, 0);
        tls_sha512_update(&c, (const u8 *)"abc", 3);
        tls_sha512_final(&c, out);
        check("sha512 abc",
              bytes_eq_hex(out,
                           "ddaf35a193617abacc417349ae204131"
                           "12e6fa4e89a97ea20a9eeee64b55d39a"
                           "2192992a274fc1a836ba3c23a3feebbd"
                           "454d4423643ce80e2a9ac94fa54ca49f",
                           64));
        tls_sha512_init(&c, 1);
        tls_sha512_update(&c, (const u8 *)"abc", 3);
        tls_sha512_final(&c, out);
        check("sha384 abc",
              bytes_eq_hex(out,
                           "cb00753f45a35e8bb5a03d699ac65007"
                           "272c32ab0eded1631a8b605a43ff5bed"
                           "8086072ba1e7cc2358baeca134c825a7",
                           48));
    }
    /* HMAC-SHA256 RFC 4231 case 1 */
    {
        u8 key[20];
        memset(key, 0x0b, 20);
        tls_hmac_sha256(key, 20, (const u8 *)"Hi There", 8, out);
        check("hmac rfc4231-1",
              bytes_eq_hex(out,
                           "b0344c61d8db38535ca8afceaf0bf12b"
                           "881dc200c9833da726e9376c2e32cff7",
                           32));
    }
    /* HMAC-SHA256 RFC 4231 case 2 */
    tls_hmac_sha256((const u8 *)"Jefe", 4,
                    (const u8 *)"what do ya want for nothing?",
                    28, out);
    check("hmac rfc4231-2",
          bytes_eq_hex(out,
                       "5bdcc146bf60754e6a042426089575c7"
                       "5a003f089d2739839dec58b964ec3843",
                       32));
    /* HKDF RFC 5869 test case 1 */
    {
        u8 ikm[22], salt[13], info[10], okm[42], prk[32];
        memset(ikm, 0x0b, 22);
        unhex("000102030405060708090a0b0c", salt, 13);
        unhex("f0f1f2f3f4f5f6f7f8f9", info, 10);
        tls_hmac_sha256(salt, 13, ikm, 22, prk);
        check("hkdf prk",
              bytes_eq_hex(prk,
                           "077709362c2e32df0ddc3f0dc47bba63"
                           "90b6c73bb50f9c3122ec844ad7c2b3e5",
                           32));
        tls_hkdf(salt, 13, ikm, 22, info, 10, okm, 42);
        check("hkdf okm",
              bytes_eq_hex(okm,
                           "3cb25f25faacd57a90434f64d0362f2a"
                           "2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
                           "34007208d5b887185865",
                           42));
    }
    /* TLS PRF: cross-checked against the HKDF-style manual
       expansion for one block (P_SHA256 first block is
       HMAC(secret, A(1) || label || seed)); the end-to-end
       check is the live handshake's Finished verify. Here:
       determinism + length only. */
    {
        u8 a[48], b[48];
        tls_prf((const u8 *)"secret", 6, "master secret",
                (const u8 *)"seed", 4, a, 48);
        tls_prf((const u8 *)"secret", 6, "master secret",
                (const u8 *)"seed", 4, b, 48);
        check("prf deterministic", memcmp(a, b, 48) == 0);
    }
    /* AES-128 FIPS-197 example */
    {
        tls_aes_ctx c;
        u8 key[16], pt[16], ct[16];
        unhex("000102030405060708090a0b0c0d0e0f", key, 16);
        unhex("00112233445566778899aabbccddeeff", pt, 16);
        tls_aes_expand(&c, key, 16);
        tls_aes_encrypt(&c, pt, ct);
        check("aes128 fips197",
              bytes_eq_hex(ct, "69c4e0d86a7b0430d8cdb78070b4c55a",
                           16));
    }
    /* AES-256 FIPS-197 example */
    {
        tls_aes_ctx c;
        u8 key[32], pt[16], ct[16];
        unhex("000102030405060708090a0b0c0d0e0f"
              "101112131415161718191a1b1c1d1e1f",
              key, 32);
        unhex("00112233445566778899aabbccddeeff", pt, 16);
        tls_aes_expand(&c, key, 32);
        tls_aes_encrypt(&c, pt, ct);
        check("aes256 fips197",
              bytes_eq_hex(ct, "8ea2b7ca516745bfeafc49904b496089",
                           16));
    }
    /* AES-GCM McGrew-Viega case 2 */
    {
        tls_gcm_ctx g;
        u8 key[16] = {0}, iv[12] = {0}, pt[16] = {0}, ct[16],
           tag[16], back[16];
        tls_gcm_init(&g, key, 16);
        check("gcm case2 enc",
              tls_gcm_crypt(&g, iv, 0, 0, pt, 16, ct, tag, 1) == 0 &&
                  bytes_eq_hex(ct,
                               "0388dace60b6a392f328c2b971b2fe78",
                               16) &&
                  bytes_eq_hex(tag,
                               "ab6e47d42cec13bdf53a67b21257bddf",
                               16));
        check("gcm case2 dec",
              tls_gcm_crypt(&g, iv, 0, 0, ct, 16, back, tag, 0) ==
                      0 &&
                  memcmp(back, pt, 16) == 0);
        tag[0] ^= 1;
        check("gcm bad tag rejected",
              tls_gcm_crypt(&g, iv, 0, 0, ct, 16, back, tag, 0) !=
                  0);
    }
    /* AES-GCM McGrew-Viega case 3 (with AAD) */
    {
        tls_gcm_ctx g;
        u8 key[16], iv[12], pt[64], aad[20], ct[64], tag[16];
        unhex("feffe9928665731c6d6a8f9467308308", key, 16);
        unhex("cafebabefacedbaddecaf888", iv, 12);
        unhex("d9313225f88406e5a55909c5aff5269a"
              "86a7a9531534f7da2e4c303d8a318a72"
              "1c3c0c95956809532fcf0e2449a6b525"
              "b16aedf5aa0de657ba637b391aafd255",
              pt, 64);
        unhex("feedfacedeadbeeffeedfacedeadbeefabaddad2", aad,
              20);
        tls_gcm_init(&g, key, 16);
        check("gcm case3 enc",
              tls_gcm_crypt(&g, iv, aad, 20, pt, 64, ct, tag, 1) ==
                      0 &&
                  bytes_eq_hex(ct,
                               "42831ec2217774244b7221b784d0d49c"
                               "e3aa212f2c02a4e035c17e2329aca12e"
                               "21d514b25466931c7d8f6a5aac84aa05"
                               "1ba30b396a0aac973d58e091473f5985",
                               64) &&
                  bytes_eq_hex(tag,
                               "da80ce830cfda02da2a218a1744f4c76",
                               16));
    }
    /* P-256 group laws: G on curve, 1*G = G, n*G = infinity,
       (n-1)*G = -G, 2*G (double) = 2*G (scalarmult) */
    {
        tls_ec_point G, R;
        tls_u256 n, k;
        u8 xy[64], gxy[64];
        tls_ec_set_g(&G);
        memcpy(gxy, TLS_P256_GX, 32);
        memcpy(gxy + 32, TLS_P256_GY, 32);
        check("p256 G on curve", tls_p256_on_curve(gxy));
        check("p256 (0,0) not on curve",
              !tls_p256_on_curve((const u8 *)"\0\0\0\0\0\0\0\0"
                                             "\0\0\0\0\0\0\0\0"
                                             "\0\0\0\0\0\0\0\0"
                                             "\0\0\0\0\0\0\0\0"
                                             "\0\0\0\0\0\0\0\0"
                                             "\0\0\0\0\0\0\0\0"
                                             "\0\0\0\0\0\0\0\0"
                                             "\0\0\0\0\0\0\0\0"));
        tls_p256_ord(&n);
        tls_ec_scalarmult(&R, &n, &G);
        check("p256 n*G = infinity", R.inf);
        /* (n-1)*G = -G */
        {
            tls_u256 nm1;
            u64 bor = 1;
            int i;
            for (i = 0; i < 8; i++) {
                u64 dd = (u64)n.v[i] - bor;
                nm1.v[i] = (u32)dd;
                bor = (dd >> 63) & 1;
            }
            tls_ec_scalarmult(&R, &nm1, &G);
            check("p256 (n-1)*G = -G",
                  tls_ec_affine(&R, xy) == 0 &&
                      memcmp(xy, TLS_P256_GX, 32) == 0 &&
                      ({
                          tls_u256 y, p, negy;
                          tls_u256_from_bytes(&y, xy + 32);
                          tls_p256_mod(&p);
                          tls_u256_submod(&negy, &p, &y, &p);
                          u8 nb[32];
                          tls_u256_to_bytes(&negy, nb);
                          memcmp(nb, TLS_P256_GY, 32) == 0;
                      }));
        }
        tls_u256_zero(&k);
        k.v[0] = 2;
        {
            tls_ec_point D, S;
            u8 a[64], b[64];
            tls_ec_double(&D, &G);
            tls_ec_scalarmult(&S, &k, &G);
            check("p256 double == scalarmult 2",
                  tls_ec_affine(&D, a) == 0 &&
                      tls_ec_affine(&S, b) == 0 &&
                      memcmp(a, b, 64) == 0);
        }
        /* add: G + 2G == 3G via scalarmult */
        {
            tls_ec_point T, U;
            tls_u256 three;
            u8 a[64], b[64];
            tls_ec_point two;
            tls_ec_scalarmult(&two, &k, &G);
            tls_ec_add(&T, &G, &two);
            tls_u256_zero(&three);
            three.v[0] = 3;
            tls_ec_scalarmult(&U, &three, &G);
            check("p256 G + 2G == 3G",
                  tls_ec_affine(&T, a) == 0 &&
                      tls_ec_affine(&U, b) == 0 &&
                      memcmp(a, b, 64) == 0);
        }
        /* ECDH symmetry: dA*(dB*G) == dB*(dA*G) */
        {
            u8 ra[32], rb[32], pa[65], pb[65], s1[32], s2[32];
            memset(ra, 0x11, 32);
            memset(rb, 0x77, 32);
            tls_p256_keypair(ra, ra, pa);
            tls_p256_keypair(rb, rb, pb);
            check("p256 ecdh symmetry",
                  tls_p256_ecdh(ra, pb, s1) == 0 &&
                      tls_p256_ecdh(rb, pa, s2) == 0 &&
                      memcmp(s1, s2, 32) == 0 &&
                      ({ int nz = 0, i;
                         for (i = 0; i < 32; i++) nz |= s1[i];
                         nz != 0; }));
        }
    }
    /* X25519 (RFC 7748): the two section 5.2 test vectors
       and the section 6.1 Diffie-Hellman example. Expected
       values cross-checked against both a pure-python
       reference implementation and openssl pkeyutl. */
    {
        u8 k[32], u[32], o[32], ap[32], bp[32];
        unhex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc"
              "5a18506a2244ba449ac4", k, 32);
        unhex("e6db6867583030db3594c1a424b15f7c726624ec26b3"
              "353b10a903a6d0ab1c4c", u, 32);
        check("x25519 rfc7748 vec1",
              tls_x25519(k, u, o) == 0 &&
                  bytes_eq_hex(o,
                               "c3da55379de9c6908e94ea4df28d08"
                               "4f32eccf03491c71f754b4075577"
                               "a28552",
                               32));
        unhex("4b66e9d4d1b4673c5ad22691957d6af5c11b6421e0"
              "ea01d42ca4169e7918ba0d", k, 32);
        unhex("e5210f12786811d3f4b7959d0538ae2c31dbe7106f"
              "c03c3efc4cd549c715a493", u, 32);
        check("x25519 rfc7748 vec2",
              tls_x25519(k, u, o) == 0 &&
                  bytes_eq_hex(o,
                               "95cbde9476e8907d7aade45cb4b873"
                               "f88b595a68799fa152e6f8f7647aac"
                               "7957",
                               32));
        /* section 6.1: base point is u = 9 */
        memset(u, 0, 32);
        u[0] = 9;
        unhex("77076d0a7318a57d3c16c17251b26645df4c2f87eb"
              "c0992ab177fba51db92c2a", k, 32);
        check("x25519 rfc7748 alice pub",
              tls_x25519(k, u, ap) == 0 &&
                  bytes_eq_hex(ap,
                               "8520f0098930a754748b7ddcb43ef7"
                               "5a0dbf3a0d26381af4eba4a98eaa9b"
                               "4e6a",
                               32));
        unhex("5dab087eb51ab2ac6505e15eae43ed4ed31a2d7295"
              "2a3011de2a284c20745a1e", k, 32);
        {
            u8 ka[32];
            unhex("77076d0a7318a57d3c16c17251b26645df4c2f87"
                  "ebc0992ab177fba51db92c2a", ka, 32);
            check("x25519 rfc7748 bob pub + shared",
                  tls_x25519(k, u, bp) == 0 &&
                      bytes_eq_hex(bp,
                                   "1a9b1a32a3204842dfb4898645"
                                   "9f0ae663262f5bb1d884cf2304"
                                   "cdf3f18d6109",
                                   32) &&
                      tls_x25519(ka, bp, o) == 0 &&
                      bytes_eq_hex(o,
                                   "507b2580ccdad5baf474f9d373"
                                   "b478d5e27ac33d9f4699e6c445"
                                   "fe71db1e4134",
                                   32));
        }
        /* small-order peer key must be rejected (all-zero
           shared secret): u = 0 */
        memset(u, 0, 32);
        check("x25519 small-order rejected",
              tls_x25519(k, u, o) != 0);
    }
    /* HKDF-Expand-Label (RFC 8446 7.1): expected values
       computed independently in python (hmac/hashlib) */
    {
        u8 sec[48], o[48], ctx[32];
        int i;
        for (i = 0; i < 48; i++)
            sec[i] = (u8)i;
        for (i = 0; i < 32; i++)
            ctx[i] = 0xa5;
        tls13_expand_label(4, sec, "key", 0, 0, o, 16);
        check("expand-label sha256 key",
              bytes_eq_hex(o, "9c9783cf77ea32d44f369da41f19f3cc",
                           16));
        tls13_expand_label(4, sec, "iv", 0, 0, o, 12);
        check("expand-label sha256 iv",
              bytes_eq_hex(o, "2f41c846a431a163814bcd71", 12));
        tls13_expand_label(5, sec, "finished", 0, 0, o, 48);
        check("expand-label sha384 finished",
              bytes_eq_hex(o,
                           "fcbe325d88fe0a23ac276c591cdbfe90"
                           "895612d7c0cbcdb21e3d1ffc20d96ed81"
                           "48a1610d115f29b6771bccdf7a29fe2",
                           48));
        tls13_expand_label(4, sec, "c hs traffic", ctx, 32, o,
                           32);
        check("expand-label sha256 ctx",
              bytes_eq_hex(o,
                           "47af3afe9f77c2a35a51e63399493647"
                           "1d447b2aacddc13d371168bd07239206",
                           32));
    }
    /* ChaCha20-Poly1305 (RFC 8439, TLS-S5): the block
       function vector of 2.3.2, the Poly1305 authenticator
       vector of 2.5.2, and the full AEAD vector of A.5
       (encrypt + decrypt + tampered-tag rejection). The
       expected bytes were cross-checked against
       tools/chacha_ref.py, a from-the-RFC python
       implementation anchored on the same published
       vectors. */
    {
        u8 key[32], nonce[12], blk[64];
        int i;
        static const char *blk_hex =
            "10f1e7e4d13b5915500fdd1fa32071c4"
            "c7d1f4c733c068030422aa9ac3d46c4e"
            "d2826446079faa0914c2d705d98b02a2"
            "b5129cd1de164eb9cbd083e8a2503c4e";
        for (i = 0; i < 32; i++)
            key[i] = (u8)i;
        unhex("000000090000004a00000000", nonce, 12);
        tls_chacha20_block(key, 1, nonce, blk);
        check("chacha20 block rfc8439 2.3.2",
              bytes_eq_hex(blk, blk_hex, 64));
    }
    {
        u8 pkey[32], tag[16];
        static const char *msg =
            "Cryptographic Forum Research Group";
        unhex("85d6be7857556d337f4452fe42d506a8"
              "0103808afb0db2fd4abff6af4149f51b",
              pkey, 32);
        tls_poly1305_mac(pkey, (const u8 *)msg, 34, tag);
        check("poly1305 rfc8439 2.5.2",
              bytes_eq_hex(tag,
                           "a8061dc1305136c6c22b8baf"
                           "0c0127a9",
                           16));
    }
    {
        u8 key[32], nonce[12], aad[12], out[114], tag[16];
        u8 back[114], btag[16];
        int i;
        static const char *pt =
            "Ladies and Gentlemen of the class of '99: "
            "If I could offer you only one tip for the "
            "future, sunscreen would be it.";
        static const char *ct_hex =
            "d31a8d34648e60db7b86afbc53ef7ec2"
            "a4aded51296e08fea9e2b5a736ee62d6"
            "3dbea45e8ca9671282fafb69da92728b"
            "1a71de0a9e060b2905d6a5b67ecd3b36"
            "92ddbd7f2d778b8c9803aee328091b58"
            "fab324e4fad675945585808b4831d7bc"
            "3ff4def08e4b7a9de576d26586cec64b"
            "6116";
        for (i = 0; i < 32; i++)
            key[i] = (u8)(0x80 + i);
        unhex("070000004041424344454647", nonce, 12);
        unhex("50515253c0c1c2c3c4c5c6c7", aad, 12);
        check("chacha aead rfc8439 A.5 encrypt",
              tls_chacha_aead_crypt(key, nonce, aad, 12,
                                    (const u8 *)pt, 114,
                                    out, tag, 1) == 0 &&
              bytes_eq_hex(out, ct_hex, 114) &&
              bytes_eq_hex(tag,
                           "1ae10b594f09e26a7e902ecb"
                           "d0600691",
                           16));
        for (i = 0; i < 16; i++)
            btag[i] = tag[i];
        check("chacha aead rfc8439 A.5 decrypt",
              tls_chacha_aead_crypt(key, nonce, aad, 12,
                                    out, 114, back, btag,
                                    0) == 0 &&
              memcmp(back, pt, 114) == 0);
        tag[0] ^= 1;
        check("chacha aead bad tag rejected",
              tls_chacha_aead_crypt(key, nonce, aad, 12,
                                    out, 114, back, tag,
                                    0) != 0);
        out[57] ^= 1;
        check("chacha aead tampered ct rejected",
              tls_chacha_aead_crypt(key, nonce, aad, 12,
                                    out, 114, back, btag,
                                    0) != 0);
        out[57] ^= 1;
        /* empty plaintext + empty aad edge */
        check("chacha aead empty",
              tls_chacha_aead_crypt(key, nonce, aad, 0,
                                    (const u8 *)"", 0, back,
                                    btag, 1) == 0 &&
              tls_chacha_aead_crypt(key, nonce, aad, 0,
                                    back, 0, back, btag,
                                    0) == 0);
    }
    return fails;
}

/* aead <key-hex> <nonce-hex> <aad-hex|-> <pt-hex|->
   ChaCha20-Poly1305 encrypt; prints "<ct-hex> <tag-hex>"
   on stdout. Feeds the randomized cross-check against
   tools/chacha_ref.py in run-tls-host-tests.sh. */
static int cmd_aead(const char *khex, const char *nhex,
                    const char *ahex, const char *phex)
{
    u8 key[32], nonce[12], aad[4096], pt[8192], ct[8192],
        tag[16];
    int alen = 0, plen = 0, i;
    memset(aad, 0, sizeof aad);
    memset(pt, 0, sizeof pt);
    if (unhex(khex, key, 32) != 32 ||
        unhex(nhex, nonce, 12) != 12) {
        fprintf(stderr, "bad key/nonce\n");
        return 2;
    }
    if (strcmp(ahex, "-") != 0)
        alen = unhex(ahex, aad, (int)sizeof aad);
    if (strcmp(phex, "-") != 0)
        plen = unhex(phex, pt, (int)sizeof pt);
    if (tls_chacha_aead_crypt(key, nonce, aad, alen, pt,
                              plen, ct, tag, 1) != 0)
        return 1;
    for (i = 0; i < plen; i++)
        printf("%02x", ct[i]);
    printf(" ");
    for (i = 0; i < 16; i++)
        printf("%02x", tag[i]);
    printf("\n");
    return 0;
}

/* ---------------- TLS 1.2 ChaCha record shape --------
   rec12 (TLS-S7): drive the REAL TLS 1.2 record layer
   in its RFC 7905 shape with a fixed key/salt - write
   an application-data record (seq 0) and a handshake
   record (seq 1) through tls_write_record, print the
   wire bytes as hex, read them back through
   tls_read_record, and require a flipped ciphertext
   byte to be refused. run-tls-host-tests.sh compares
   the printed bytes against an independent python
   construction (tools/chacha_ref.py): nonce = the
   12-byte fixed IV XOR seq, AAD = seq || type ||
   0x0303 || plaintext len, payload = ct || tag with
   NO explicit nonce. (The IV-XOR-seq construction is
   the one OpenSSL interop proved; an earlier
   salt||seq reading of RFC 7905 was self-consistent
   in this very test and still wrong on the wire.) */
struct mem_io {
    u8 buf[40960];
    int len; /* bytes written */
    int off; /* read cursor */
};

static int mem_write(void *io, const u8 *buf, int len)
{
    struct mem_io *m = io;
    if (m->len + len > (int)sizeof m->buf)
        return -1;
    memcpy(m->buf + m->len, buf, (size_t)len);
    m->len += len;
    return 0;
}

static int mem_read(void *io, u8 *buf, int cap)
{
    struct mem_io *m = io;
    int n = m->len - m->off;
    if (n <= 0)
        return 0;
    if (n > cap)
        n = cap;
    memcpy(buf, m->buf + m->off, (size_t)n);
    m->off += n;
    return n;
}

static int cmd_rec12(void)
{
    static const char pt1[] = "hello tls12 chacha";
    static const char pt2[] = "second record, seq one";
    static struct mem_io mem;
    static u8 raw[18432], app[16640];
    tls_config cfg;
    tls_conn *conn;
    u8 key[32], iv[12], out[256];
    int i, type, outlen, r;

    for (i = 0; i < 32; i++)
        key[i] = (u8)i;
    for (i = 0; i < 12; i++)
        iv[i] = (u8)(0xa0 + i);
    memset(&mem, 0, sizeof mem);
    memset(&cfg, 0, sizeof cfg);
    cfg.io = &mem;
    cfg.write_all = mem_write;
    cfg.read_some = mem_read;
    cfg.max_empty = 10;
    conn = calloc(1, sizeof(tls_conn));
    tls_init_conn(conn, &cfg);
    tls_set_buffers(conn, raw, sizeof raw, app, sizeof app);
    conn->ver = 12;
    conn->suite = TLS_SUITE_ECDHE_RSA_CHACHA;
    for (i = 0; i < 32; i++) {
        conn->wck12[i] = key[i];
        conn->rck12[i] = key[i];
    }
    for (i = 0; i < 12; i++) {
        conn->wiv12[i] = iv[i];
        conn->riv12[i] = iv[i];
    }
    conn->wenc = 1;
    if (tls_write_record(conn, 23, (const u8 *)pt1,
                         (int)sizeof(pt1) - 1) != TLS_OK ||
        tls_write_record(conn, 22, (const u8 *)pt2,
                         (int)sizeof(pt2) - 1) != TLS_OK) {
        fprintf(stderr, "rec12: write failed\n");
        return 1;
    }
    for (i = 0; i < mem.len; i++)
        printf("%02x", mem.buf[i]);
    printf("\n");
    /* read both records back */
    conn->renc = 1;
    r = tls_read_record(conn, &type, out, sizeof out,
                        &outlen);
    if (r != TLS_OK || type != 23 ||
        outlen != (int)sizeof(pt1) - 1 ||
        memcmp(out, pt1, (size_t)outlen) != 0) {
        fprintf(stderr, "rec12: readback 1 failed r=%d\n",
                r);
        return 1;
    }
    r = tls_read_record(conn, &type, out, sizeof out,
                        &outlen);
    if (r != TLS_OK || type != 22 ||
        outlen != (int)sizeof(pt2) - 1 ||
        memcmp(out, pt2, (size_t)outlen) != 0) {
        fprintf(stderr, "rec12: readback 2 failed r=%d\n",
                r);
        return 1;
    }
    /* a flipped ciphertext byte must be refused */
    mem.buf[8] ^= 0x01;
    mem.off = 0;
    conn->rseq = 0;
    conn->raw_len = conn->raw_off = 0;
    r = tls_read_record(conn, &type, out, sizeof out,
                        &outlen);
    if (r == TLS_OK) {
        fprintf(stderr, "rec12: tampered record accepted\n");
        return 1;
    }
    fprintf(stderr, "REC12 OK (readback + tamper refusal)\n");
    return 0;
}

/* kb12 (TLS-S7 debug): print the TLS 1.2 key block
   material installed for a fixed master/randoms, for
   the ChaCha suite and (keys only, via a GCM decrypt
   probe not needed) - used once to isolate the key
   schedule against an independent PRF implementation;
   kept as a regression probe. */
static int cmd_kb12(void)
{
    tls_config cfg;
    tls_conn *conn;
    int i;
    memset(&cfg, 0, sizeof cfg);
    conn = calloc(1, sizeof(tls_conn));
    tls_init_conn(conn, &cfg);
    for (i = 0; i < 48; i++)
        conn->master[i] = (u8)i;
    for (i = 0; i < 32; i++) {
        conn->crand[i] = (u8)(0x20 + i);
        conn->srand[i] = (u8)(0x40 + i);
    }
    conn->suite = TLS_SUITE_ECDHE_RSA_CHACHA;
    tls12_install_keys(conn);
    for (i = 0; i < 32; i++)
        printf("%02x", conn->wck12[i]);
    printf(" ");
    for (i = 0; i < 32; i++)
        printf("%02x", conn->rck12[i]);
    printf(" ");
    for (i = 0; i < 12; i++)
        printf("%02x", conn->wiv12[i]);
    printf(" ");
    for (i = 0; i < 12; i++)
        printf("%02x", conn->riv12[i]);
    printf("\n");
    return 0;
}

/* ---------------- file loading ---------------- */

static u8 *read_file(const char *path, int *len)
{
    FILE *f = fopen(path, "rb");
    u8 *buf;
    long n;
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc(n + 1);
    if (fread(buf, 1, n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return 0;
    }
    fclose(f);
    *len = (int)n;
    return buf;
}

static int b64val(int ch)
{
    if (ch >= 'A' && ch <= 'Z')
        return ch - 'A';
    if (ch >= 'a' && ch <= 'z')
        return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9')
        return ch - '0' + 52;
    if (ch == '+')
        return 62;
    if (ch == '/')
        return 63;
    return -1;
}

/* load a certificate file, PEM or DER, into a DER buffer */
static u8 *load_cert(const char *path, int *len)
{
    int n;
    u8 *raw = read_file(path, &n);
    u8 *der;
    int i, dn = 0, acc = 0, nbits = 0;
    if (!raw)
        return 0;
    /* openssl's .crt output prefixes a human-readable dump
       before the PEM block; find the block (or treat the
       file as raw DER when there is none) */
    {
        int start = -1, j;
        for (j = 0; j + 10 < n; j++)
            if (memcmp(raw + j, "-----BEGIN", 10) == 0) {
                start = j;
                break;
            }
        if (start < 0) {
            *len = n;
            return raw;
        }
        if (start > 0) {
            memmove(raw, raw + start, n - start);
            n -= start;
        }
    }
    der = malloc(n);
    /* skip the rest of the -----BEGIN ...----- header line:
       its letters are in the base64 alphabet and would
       otherwise be decoded into the stream */
    for (i = 0; i < n && raw[i] != '\n'; i++)
        ;
    for (; i < n; i++) {
        int v;
        if (raw[i] == '-')
            break; /* -----END */
        v = b64val(raw[i]);
        if (v < 0)
            continue;
        acc = (acc << 6) | v;
        nbits += 6;
        if (nbits >= 8) {
            nbits -= 8;
            der[dn++] = (u8)(acc >> nbits);
        }
    }
    free(raw);
    *len = dn;
    return der;
}

/* ---------------- cert subcommands ---------------- */

static int cmd_certinfo(const char *path)
{
    int len;
    u8 *der = load_cert(path, &len);
    tls_cert c;
    if (!der || tls_cert_parse(der, len, &c) != 0) {
        printf("parse FAILED\n");
        return 1;
    }
    printf("key_kind=%d sig_kind=%d sig_hash=%d\n", c.key_kind,
           c.sig_kind, c.sig_hash);
    printf("not_before=%lld not_after=%lld\n", c.not_before,
           c.not_after);
    printf("issuer_len=%d subject_len=%d san=%s\n", c.issuer_len,
           c.subject_len, c.san ? "present" : "absent");
    if (c.key_kind == 1)
        printf("rsa_mod_len=%d rsa_exp_len=%d\n", c.rsa_mod_len,
               c.rsa_exp_len);
    printf("san_match 127.0.0.1: %d\n",
           tls_cert_san_match(&c, "127.0.0.1", 9));
    printf("san_match localhost: %d\n",
           tls_cert_san_match(&c, "localhost", 9));
    printf("san_match example.com: %d\n",
           tls_cert_san_match(&c, "example.com", 11));
    return 0;
}

static int cmd_verifychain(int argc, char **argv)
{
    /* argv: root leaf [mid...] - chain order leaf first */
    int rl, i, n = argc - 1;
    u8 *root_der = load_cert(argv[0], &rl);
    tls_cert root, prev;
    if (!root_der || tls_cert_parse(root_der, rl, &root) != 0) {
        printf("root parse FAILED\n");
        return 1;
    }
    prev = root;
    /* walk from the top of the presented chain down: the
       last presented cert must chain to the root */
    for (i = n - 1; i >= 0; i--) {
        int cl;
        u8 *cd = load_cert(argv[1 + i], &cl);
        tls_cert cur;
        if (!cd || tls_cert_parse(cd, cl, &cur) != 0) {
            printf("cert %d parse FAILED\n", i);
            return 1;
        }
        if (!tls_bytes_eq(cur.issuer, cur.issuer_len, prev.subject,
                          prev.subject_len)) {
            printf("cert %d issuer != issuer-of-next\n", i);
            return 1;
        }
        if (tls_cert_verify_sig(&cur, &prev) != 0) {
            printf("cert %d signature FAILED\n", i);
            return 1;
        }
        printf("cert %d signature OK\n", i);
        prev = cur;
        free(cd);
    }
    printf("chain OK\n");
    return 0;
}

static int cmd_verify_sig(const char *certpath, const char *msgpath,
                          const char *sigpath, int ec)
{
    int cl, ml, sl;
    u8 *cd = load_cert(certpath, &cl);
    u8 *msg = read_file(msgpath, &ml);
    u8 *sig = read_file(sigpath, &sl);
    tls_cert c;
    u8 digest[64];
    if (!cd || !msg || !sig || tls_cert_parse(cd, cl, &c) != 0) {
        printf("load/parse FAILED\n");
        return 1;
    }
    if (!ec) {
        tls_sha256(msg, ml, digest);
        if (c.key_kind != 1) {
            printf("not an RSA cert\n");
            return 1;
        }
        if (tls_rsa_verify_digest(c.rsa_mod, c.rsa_mod_len,
                                  c.rsa_exp, c.rsa_exp_len, 4,
                                  digest, sig) != 0) {
            printf("rsa verify FAILED\n");
            return 1;
        }
        printf("rsa verify OK\n");
        return 0;
    }
    /* ECDSA: signature file is DER from openssl dgst -sign */
    {
        tls_der d, seq;
        int tag, vlen, rawlen;
        const u8 *val, *raw;
        u8 r[32], s[32];
        int k;
        tls_sha256(msg, ml, digest);
        if (c.key_kind != 2) {
            printf("not an EC cert\n");
            return 1;
        }
        d.p = sig;
        d.len = sl;
        if (tls_der_read(&d, &tag, &val, &vlen, &raw, &rawlen) !=
                0 ||
            tag != 0x30) {
            printf("sig parse FAILED\n");
            return 1;
        }
        seq.p = val;
        seq.len = vlen;
        memset(r, 0, 32);
        memset(s, 0, 32);
        for (k = 0; k < 2; k++) {
            const u8 *iv;
            int ivl, j;
            u8 *dst = k == 0 ? r : s;
            if (tls_der_read(&seq, &tag, &iv, &ivl, &raw,
                             &rawlen) != 0 ||
                tag != 0x02) {
                printf("sig int parse FAILED\n");
                return 1;
            }
            if (ivl > 1 && iv[0] == 0) {
                iv++;
                ivl--;
            }
            if (ivl > 32)
                return 1;
            for (j = 0; j < ivl; j++)
                dst[32 - ivl + j] = iv[j];
        }
        if (tls_p256_ecdsa_verify(c.ec_pub, 4, digest, r, s) != 0) {
            printf("ecdsa verify FAILED\n");
            return 1;
        }
        printf("ecdsa verify OK\n");
        return 0;
    }
}

/* pssverify <cert> <msg> <sig> <halg 4|5|6>: verify an
   openssl-produced RSA-PSS signature (MGF1 with the same
   hash) over the message - the TLS-S3 PSS path check */
static int cmd_pssverify(const char *certpath,
                         const char *msgpath, const char *sigpath,
                         int halg)
{
    int cl, ml, sl;
    u8 *cd = load_cert(certpath, &cl);
    u8 *msg = read_file(msgpath, &ml);
    u8 *sig = read_file(sigpath, &sl);
    tls_cert c;
    u8 digest[64];
    if (!cd || !msg || !sig || tls_cert_parse(cd, cl, &c) != 0) {
        printf("load/parse FAILED\n");
        return 1;
    }
    if (c.key_kind != 1) {
        printf("not an RSA cert\n");
        return 1;
    }
    if (tls_hash(halg, msg, ml, digest) < 0) {
        printf("hash FAILED\n");
        return 1;
    }
    if (tls_rsa_pss_verify_digest(c.rsa_mod, c.rsa_mod_len,
                                  c.rsa_exp, c.rsa_exp_len, halg,
                                  halg, digest, sig) != 0) {
        printf("pss verify FAILED\n");
        return 1;
    }
    printf("pss verify OK\n");
    return 0;
}

/* ---------------- live handshake ---------------- */

#ifdef TLS_DBG_BINDER
void tls_dbg_partial(const u8 *p, int n)
{
    FILE *f = fopen("/tmp/partial.bin", "wb");
    if (f) {
        fwrite(p, 1, (size_t)n, f);
        fclose(f);
    }
}

void tls_dbg_nst(const u8 *p, int n)
{
    static int cnt;
    char path[64];
    FILE *f;
    snprintf(path, sizeof path, "/tmp/nst%d.bin", ++cnt);
    f = fopen(path, "wb");
    if (f) {
        fwrite(p, 1, (size_t)n, f);
        fclose(f);
    }
}
#endif

struct host_io {
    int fd;
};

static int host_write(void *io, const u8 *buf, int len)
{
    struct host_io *h = io;
    while (len > 0) {
        ssize_t w = write(h->fd, buf, len);
        if (w <= 0)
            return -1;
        buf += w;
        len -= (int)w;
    }
    return 0;
}

static int host_read(void *io, u8 *buf, int cap)
{
    struct host_io *h = io;
    fd_set rf;
    struct timeval tv;
    FD_ZERO(&rf);
    FD_SET(h->fd, &rf);
    tv.tv_sec = 0;
    tv.tv_usec = 100000;
    if (select(h->fd + 1, &rf, 0, 0, &tv) <= 0)
        return 0;
    {
        ssize_t r = read(h->fd, buf, cap);
        if (r == 0)
            return -1;
        if (r < 0)
            return 0;
        return (int)r;
    }
}

static void host_rand(void *ctx, u8 *buf, int len)
{
    int fd = open("/dev/urandom", O_RDONLY);
    int got = 0;
    (void)ctx;
    if (fd < 0)
        exit(2);
    while (got < len) {
        ssize_t r = read(fd, buf + got, len - got);
        if (r <= 0)
            exit(2);
        got += (int)r;
    }
    close(fd);
}

static long long host_now(void *ctx)
{
    long long *override = ctx;
    if (override && *override >= 0)
        return *override;
    return (long long)time(0);
}

static const char *err_class(int r)
{
    switch (r) {
    case TLS_E_CERT:
        return "cert";
    case TLS_E_HANDSHAKE:
        return "handshake";
    case TLS_E_TIMEOUT:
        return "timeout";
    case TLS_E_PROTO:
        return "proto";
    case TLS_E_TOOBIG:
        return "toobig";
    default:
        return "io";
    }
}

static int cmd_live(int port, const char *rootpath,
                    const char *name, long long now_override,
                    int force_group)
{
    int rl;
    u8 *root = load_cert(rootpath, &rl);
    struct host_io hio;
    struct sockaddr_in sin;
    tls_config cfg;
    tls_conn *conn;
    static u8 raw[18432], app[16640];
    int r;
    if (!root) {
        fprintf(stderr, "root load failed\n");
        return 2;
    }
    hio.fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons((unsigned short)port);
    sin.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(hio.fd, (struct sockaddr *)&sin, sizeof sin) != 0) {
        fprintf(stderr, "connect failed\n");
        return 2;
    }
    memset(&cfg, 0, sizeof cfg);
    cfg.io = &hio;
    cfg.write_all = host_write;
    cfg.read_some = host_read;
    cfg.rand_bytes = host_rand;
    cfg.now = host_now;
    cfg.time_ctx = &now_override;
    cfg.root_der = root;
    cfg.root_der_len = rl;
    cfg.server_name = name;
    cfg.max_empty = 100; /* 100 x ~100ms polls = ~10 s */
    cfg.force_group = force_group;
    conn = calloc(1, sizeof(tls_conn));
    tls_init_conn(conn, &cfg);
    tls_set_buffers(conn, raw, sizeof raw, app, sizeof app);
    r = tls_handshake(conn);
    if (r != TLS_OK) {
        fprintf(stderr, "ERR %s (%d)\n", err_class(r), r);
        return 10;
    }
    fprintf(stderr, "HANDSHAKE OK suite=0x%04x ver=1.%d\n",
            conn->suite, conn->ver == 13 ? 3 : 2);
    {
        static const char req[] =
            "GET /page.html HTTP/1.0\r\nHost: x\r\n\r\n";
        static u8 body[65536];
        int bl = 0, rd;
        if (tls_write_app(conn, (const u8 *)req,
                          (int)sizeof(req) - 1) != TLS_OK) {
            fprintf(stderr, "ERR write\n");
            return 11;
        }
        while ((rd = tls_read_app(conn, body + bl,
                                  (int)sizeof body - bl)) > 0)
            bl += rd;
        if (rd < 0) {
            fprintf(stderr, "ERR read %s\n", err_class(rd));
            return 12;
        }
        tls_close(conn);
        fwrite(body, 1, bl, stdout);
        fprintf(stderr, "BODY %d bytes\n", bl);
    }
    return 0;
}

/* ---------------- live session resumption (TLS-S6) ----
   resume <port> <root> <name> <plain|tamper|expire>
   Two connections to the same server (start it with
   -naccept 2). Connection 1 runs a full handshake and
   reads the page (which is when a TLS 1.3 server's
   NewSessionTickets arrive); whatever it captured - a
   1.3 ticket + PSK or a 1.2 session id + master - is
   offered on connection 2.
     plain:  connection 2 MUST resume (resumed == 1).
     tamper: the offered ticket / session id is
             corrupted first; the server must decline
             and the full handshake must still succeed
             (resumed == 0, page intact).
     expire: connection 2 runs with now() pushed past
             the ticket's expiry; the client must not
             offer at all (full handshake, resumed == 0).
             TLS 1.3 tickets only - the 1.2 session-id
             TTL is a caller-side cache policy, not a
             tls.h property. */

struct fetch_res {
    int rc;          /* 0 ok, else the cmd_live-style code */
    int suite, ver, resumed, nst_valid, sid12_valid;
    unsigned int lifetime;
    int body_ok;
};

static int resume_fetch(int port, const u8 *root, int rl,
                        const char *name, long long now_ovr,
                        tls_config *offer, tls_conn **keep,
                        struct fetch_res *fr)
{
    struct host_io hio;
    struct sockaddr_in sin;
    tls_config cfg;
    tls_conn *conn;
    static u8 raw[18432], app[16640];
    int r;
    memset(fr, 0, sizeof *fr);
    hio.fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons((unsigned short)port);
    sin.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(hio.fd, (struct sockaddr *)&sin,
                sizeof sin) != 0) {
        fprintf(stderr, "connect failed\n");
        fr->rc = 2;
        return fr->rc;
    }
    memset(&cfg, 0, sizeof cfg);
    cfg.io = &hio;
    cfg.write_all = host_write;
    cfg.read_some = host_read;
    cfg.rand_bytes = host_rand;
    cfg.now = host_now;
    cfg.time_ctx = &now_ovr;
    cfg.root_der = root;
    cfg.root_der_len = rl;
    cfg.server_name = name;
    cfg.max_empty = 100;
    if (offer) {
        cfg.psk = offer->psk;
        cfg.psk_len = offer->psk_len;
        cfg.psk_ticket = offer->psk_ticket;
        cfg.psk_ticket_len = offer->psk_ticket_len;
        cfg.psk_hash = offer->psk_hash;
        cfg.psk_age_add = offer->psk_age_add;
        cfg.psk_obtained = offer->psk_obtained;
        cfg.psk_expiry = offer->psk_expiry;
        cfg.sid12 = offer->sid12;
        cfg.sid12_len = offer->sid12_len;
        cfg.master12 = offer->master12;
    }
    conn = calloc(1, sizeof(tls_conn));
    tls_init_conn(conn, &cfg);
    tls_set_buffers(conn, raw, sizeof raw, app, sizeof app);
    r = tls_handshake(conn);
    if (r != TLS_OK) {
        fprintf(stderr, "ERR %s (%d)\n", err_class(r), r);
        fr->rc = 10;
        return fr->rc;
    }
    fr->suite = conn->suite;
    fr->ver = conn->ver;
    fr->resumed = conn->resumed;
    {
        static const char req[] =
            "GET /page.html HTTP/1.0\r\nHost: x\r\n\r\n";
        static u8 body[65536];
        int bl = 0, rd;
        if (tls_write_app(conn, (const u8 *)req,
                          (int)sizeof(req) - 1) != TLS_OK) {
            fprintf(stderr, "ERR write\n");
            fr->rc = 11;
            return fr->rc;
        }
        while ((rd = tls_read_app(conn, body + bl,
                                  (int)sizeof body - bl)) > 0)
            bl += rd;
        if (rd < 0) {
            fprintf(stderr, "ERR read %s\n", err_class(rd));
            fr->rc = 12;
            return fr->rc;
        }
        tls_close(conn);
        body[bl < (int)sizeof body ? bl : (int)sizeof body - 1] = 0;
        fr->body_ok = strstr((const char *)body,
                             "安全连接已建立") != NULL;
    }
    fr->nst_valid = conn->nst_valid;
    fr->lifetime = conn->nst_lifetime;
    fr->sid12_valid = conn->sid12_valid;
    if (keep)
        *keep = conn;
    else
        free(conn);
    close(hio.fd);
    return 0;
}

static int cmd_resume(int port, const char *rootpath,
                      const char *name, const char *mode)
{
    int rl;
    u8 *root = load_cert(rootpath, &rl);
    tls_conn *c1 = NULL;
    tls_config offer;
    struct fetch_res f1, f2;
    long long now1 = -1, now2 = -1;
    int want_resumed;
    if (!root) {
        fprintf(stderr, "root load failed\n");
        return 2;
    }
    if (resume_fetch(port, root, rl, name, now1, NULL,
                     &c1, &f1) != 0)
        return f1.rc;
    fprintf(stderr,
            "CONN1 suite=0x%04x ver=1.%d nst=%d "
            "lifetime=%u sid12=%d body=%d\n",
            f1.suite, f1.ver == 13 ? 3 : 2, f1.nst_valid,
            f1.lifetime, f1.sid12_valid, f1.body_ok);
    if (getenv("TLS_TEST_DEBUG") && c1 && c1->nst_valid) {
        int k;
#ifdef TLS_DBG_BINDER
        {
            extern u8 tls_dbg_thr[48];
            extern u8 tls_dbg_master[48];
            fprintf(stderr, "DBG thr=");
            for (k = 0; k < 32; k++)
                fprintf(stderr, "%02x", tls_dbg_thr[k]);
            fprintf(stderr, "\nDBG master=");
            for (k = 0; k < 48; k++)
                fprintf(stderr, "%02x", tls_dbg_master[k]);
            fprintf(stderr, "\n");
        }
#endif
        fprintf(stderr, "DBG psk=");
        for (k = 0; k < c1->nst_psk_len; k++)
            fprintf(stderr, "%02x", c1->nst_psk[k]);
        fprintf(stderr, "\nDBG ticket=");
        for (k = 0; k < c1->nst_ticket_len; k++)
            fprintf(stderr, "%02x", c1->nst_ticket[k]);
        fprintf(stderr, "\nDBG resmaster=");
        for (k = 0; k < 48; k++)
            fprintf(stderr, "%02x", c1->res_master[k]);
        fprintf(stderr, "\n");
    }
    if (!f1.body_ok) {
        fprintf(stderr, "RESUME-FAIL conn1 body\n");
        return 20;
    }
    memset(&offer, 0, sizeof offer);
    if (f1.ver == 13) {
        static u8 tix[256];
        int tl;
        if (!f1.nst_valid || !c1) {
            fprintf(stderr,
                    "RESUME-FAIL conn1 captured no ticket\n");
            return 21;
        }
        tl = c1->nst_ticket_len;
        memcpy(tix, c1->nst_ticket, tl);
        if (strcmp(mode, "tamper") == 0)
            tix[tl / 2] ^= 0xFF;
        offer.psk = c1->nst_psk;
        offer.psk_len = c1->nst_psk_len;
        offer.psk_ticket = tix;
        offer.psk_ticket_len = tl;
        offer.psk_hash = c1->nst_hash;
        offer.psk_age_add = c1->nst_age_add;
        offer.psk_obtained = (long long)time(0);
        offer.psk_expiry = offer.psk_obtained +
                           (long long)f1.lifetime;
        if (strcmp(mode, "expire") == 0)
            now2 = offer.psk_expiry + 120;
    } else {
        static u8 sid[32];
        if (!f1.sid12_valid || !c1) {
            fprintf(stderr,
                    "RESUME-FAIL conn1 captured no sid\n");
            return 22;
        }
        memcpy(sid, c1->sid12, c1->sid12_len);
        if (strcmp(mode, "tamper") == 0)
            sid[0] ^= 0xFF;
        offer.sid12 = sid;
        offer.sid12_len = c1->sid12_len;
        offer.master12 = c1->master;
        if (strcmp(mode, "expire") == 0) {
            fprintf(stderr,
                    "RESUME-FAIL expire is a 1.3-ticket "
                    "mode\n");
            return 23;
        }
    }
    {
        int frc = resume_fetch(port, root, rl, name, now2,
                               &offer, NULL, &f2);
        if (frc != 0) {
#ifdef TLS_DBG_BINDER
            if (getenv("TLS_TEST_DEBUG")) {
                extern u8 tls_dbg_th[48], tls_dbg_bk[48],
                          tls_dbg_fk[48], tls_dbg_binder[48],
                          tls_dbg_early[48];
                extern int tls_dbg_hl;
                int k;
                fprintf(stderr, "DBG early=");
                for (k = 0; k < tls_dbg_hl; k++)
                    fprintf(stderr, "%02x",
                            tls_dbg_early[k]);
                fprintf(stderr, "\nDBG th=");
                for (k = 0; k < tls_dbg_hl; k++)
                    fprintf(stderr, "%02x", tls_dbg_th[k]);
                fprintf(stderr, "\nDBG bk=");
                for (k = 0; k < tls_dbg_hl; k++)
                    fprintf(stderr, "%02x", tls_dbg_bk[k]);
                fprintf(stderr, "\nDBG fk=");
                for (k = 0; k < tls_dbg_hl; k++)
                    fprintf(stderr, "%02x", tls_dbg_fk[k]);
                fprintf(stderr, "\nDBG binder=");
                for (k = 0; k < tls_dbg_hl; k++)
                    fprintf(stderr, "%02x",
                            tls_dbg_binder[k]);
                fprintf(stderr, "\n");
            }
#endif
            return f2.rc;
        }
    }
#ifdef TLS_DBG_BINDER
    if (getenv("TLS_TEST_DEBUG")) {
        extern u8 tls_dbg_th[48], tls_dbg_bk[48],
                  tls_dbg_fk[48], tls_dbg_binder[48],
                  tls_dbg_early[48];
        extern int tls_dbg_hl;
        int k;
        fprintf(stderr, "DBG early=");
        for (k = 0; k < tls_dbg_hl; k++)
            fprintf(stderr, "%02x", tls_dbg_early[k]);
        fprintf(stderr, "\nDBG th=");
        for (k = 0; k < tls_dbg_hl; k++)
            fprintf(stderr, "%02x", tls_dbg_th[k]);
        fprintf(stderr, "\nDBG bk=");
        for (k = 0; k < tls_dbg_hl; k++)
            fprintf(stderr, "%02x", tls_dbg_bk[k]);
        fprintf(stderr, "\nDBG fk=");
        for (k = 0; k < tls_dbg_hl; k++)
            fprintf(stderr, "%02x", tls_dbg_fk[k]);
        fprintf(stderr, "\nDBG binder=");
        for (k = 0; k < tls_dbg_hl; k++)
            fprintf(stderr, "%02x", tls_dbg_binder[k]);
        fprintf(stderr, "\n");
    }
#endif
    fprintf(stderr,
            "CONN2 suite=0x%04x ver=1.%d resumed=%d "
            "body=%d\n",
            f2.suite, f2.ver == 13 ? 3 : 2, f2.resumed,
            f2.body_ok);
    want_resumed = strcmp(mode, "plain") == 0;
    if (!f2.body_ok || f2.resumed != want_resumed) {
        fprintf(stderr, "RESUME-FAIL mode=%s\n", mode);
        return 24;
    }
    fprintf(stderr, "RESUME-OK mode=%s ver=1.%d\n", mode,
            f2.ver == 13 ? 3 : 2);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "vectors") == 0) {
        int f = test_vectors();
        printf("vectors: %d failure(s)\n", f);
        return f ? 1 : 0;
    }
    if (argc >= 3 && strcmp(argv[1], "certinfo") == 0)
        return cmd_certinfo(argv[2]);
    if (argc >= 4 && strcmp(argv[1], "verifychain") == 0)
        return cmd_verifychain(argc - 2, argv + 2);
    if (argc >= 5 && strcmp(argv[1], "rsaverify") == 0)
        return cmd_verify_sig(argv[2], argv[3], argv[4], 0);
    if (argc >= 5 && strcmp(argv[1], "ecdsaverify") == 0)
        return cmd_verify_sig(argv[2], argv[3], argv[4], 1);
    if (argc >= 6 && strcmp(argv[1], "pssverify") == 0)
        return cmd_pssverify(argv[2], argv[3], argv[4],
                             atoi(argv[5]));
    if (argc >= 6 && strcmp(argv[1], "live") == 0)
        return cmd_live(atoi(argv[2]), argv[3], argv[4],
                        atoll(argv[5]),
                        argc >= 7 ? (int)strtol(argv[6], 0, 0)
                                  : 0);
    if (argc >= 6 && strcmp(argv[1], "aead") == 0)
        return cmd_aead(argv[2], argv[3], argv[4], argv[5]);
    if (argc >= 2 && strcmp(argv[1], "rec12") == 0)
        return cmd_rec12();
    if (argc >= 2 && strcmp(argv[1], "kb12") == 0)
        return cmd_kb12();
    if (argc >= 6 && strcmp(argv[1], "resume") == 0)
        return cmd_resume(atoi(argv[2]), argv[3], argv[4],
                          argv[5]);
    fprintf(stderr,
            "usage: tls_test vectors|certinfo f|verifychain "
            "root leaf...|rsaverify c m s|ecdsaverify c m s|"
            "pssverify c m s halg|"
            "live port root name now [fgroup]|"
            "aead key nonce aad|- pt|-|"
            "resume port root name plain|tamper|expire\n");
    return 2;
}
