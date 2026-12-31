/* cred.c - CRED-S1: Credential Management + WebAuthn
 * subset, JS side.  The host store (per-origin password
 * credentials, passkey records, preventSilentAccess
 * flags, native consent dialog, password-vault linkage,
 * kv persistence) lives in ui.c; this file owns the JS
 * surface:
 *
 *  - navigator.credentials.get/store/preventSilentAccess
 *    + PasswordCredential (object form; HTMLFormElement
 *    form is a stated subset limit, TypeError).
 *    mediation "silent" returns a stored password
 *    credential with no UI unless preventSilentAccess
 *    was called for the origin; "optional"/"required"
 *    show the native consent dialog; "conditional" is
 *    the stated subset below.  FederatedCredential is
 *    not implemented (absent, stated).
 *  - navigator.credentials.create/get with publicKey
 *    (WebAuthn subset): attestation "none" only, ES256
 *    (-7) only, real P-256 keypair + ECDSA/SHA-256
 *    signatures (tls.h primitives, same code path as
 *    RTC-S1 DTLS), authenticatorData + clientDataJSON
 *    per spec, attestationObject CBOR with COSE key,
 *    signCount increments.  The authenticator is a
 *    SIMULATED platform authenticator: consent is the
 *    native dialog tap; there is no biometric sensor
 *    and no secure element, private keys live in the
 *    guest kv store (stated, same trust domain as the
 *    TOTP secrets / mail password).  Real hardware
 *    authenticators belong to the real-device line.
 *    UP+UV flags are set on dialog consent (simulated
 *    user verification, stated);
 *    isUserVerifyingPlatformAuthenticatorAvailable()
 *    honestly resolves false (no biometric / secure
 *    element), isConditionalMediationAvailable()
 *    resolves true for the subset below.
 *  - Conditional mediation subset: get({mediation:
 *    "conditional", publicKey}) behaves like optional
 *    (native dialog) when a credential exists and
 *    resolves null when none exists (spec would keep
 *    the promise pending for autofill UI; stated
 *    deviation, no autofill surface).
 *  - Secure context only (https or
 *    localhost/127.0.0.1/[::1]): insecure origins
 *    reject NotAllowedError.  rpId must equal the host
 *    or be a registrable suffix of it (IP hosts must
 *    match exactly), else SecurityError.  One pending
 *    credential operation at a time (second rejects
 *    InvalidStateError, stated).  AbortSignal: an
 *    already-aborted signal rejects AbortError; abort
 *    during the dialog is not modelled (stated).
 *
 * Caps (stated): 16 password credentials, 16 passkeys,
 * challenge 1..128 B, user.id <= 64 B, id/name/password
 * fields truncated at host caps.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#include "tls.h" /* sha256 + P-256 primitives */

extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern void js_host_rtc_rng(unsigned char *buf, int len);
static void cred_noop_burst(void *arg) { (void)arg; }

/* ui.c host bridge */
extern int cred_host_pw_store(const char *origin,
                              const char *id,
                              const char *name,
                              const char *password,
                              const char *icon);
extern int cred_host_pw_get(const char *origin, char *id,
                            int idcap, char *name,
                            int namecap, char *password,
                            int pwcap, char *icon,
                            int iconcap);
extern int cred_host_prevent_silent(const char *origin);
extern int cred_host_silent_blocked(const char *origin);
extern int cred_host_pk_store(const char *rp,
                              const char *credid_hex,
                              const char *priv_hex,
                              const char *pub_hex,
                              const char *uh_hex,
                              const char *username);
extern int cred_host_pk_count(const char *rp);
extern int cred_host_pk_get(const char *rp, int idx,
                            char *credid_hex, int ccap,
                            char *priv_hex, int pcap,
                            char *pub_hex, int ucap,
                            char *uh_hex, int hcap,
                            char *username, int ncap,
                            int *sign_count);
extern int cred_host_pk_exists(const char *rp,
                               const char *credid_hex);
extern int cred_host_pk_bump(const char *rp,
                             const char *credid_hex);
extern int cred_host_prompt(int kind, const char *origin,
                            const char *label);
extern int cred_host_prompt_result(void);

struct cred_state {
    JSContext *ctx;
    char origin[320];   /* scheme://host[:port] */
    char host[256];     /* hostname only */
    char page_url[512];
    int secure;
    JSValue resolve;    /* pending op */
    JSValue reject;
    int pend_kind;      /* 1 pw-get 2 create 3 assert */
    /* saved publicKey params for the pending op */
    char rp_id[256];
    char user_name[128];
    char user_disp[128];
    u8 challenge[128];
    int challenge_len;
    u8 user_id[64];
    int user_id_len;
    char allow_hex[8][80]; /* assertion allowCredentials */
    int nallow;
    int mediation_conditional;
};
static struct cred_state g_cred;

static void cred_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "CRED %s %ld", what, a);
    js_host_marker(buf);
}
static void scopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}
static void origin_of(const char *url, char *out, int cap)
{
    const char *p = strstr(url, "://");
    int i = 0;
    if (!p) {
        scopy(out, url, cap);
        return;
    }
    p += 3;
    while (url + i < p && i < cap - 1) {
        out[i] = url[i];
        i++;
    }
    while (*p && *p != '/' && *p != '?' && *p != '#' &&
           i < cap - 1)
        out[i++] = *p++;
    out[i] = 0;
}
static void host_of(const char *origin, char *out, int cap)
{
    const char *p = strstr(origin, "://");
    int i = 0;
    p = p ? p + 3 : origin;
    if (*p == '[') { /* IPv6 literal: keep brackets off */
        p++;
        while (*p && *p != ']' && i < cap - 1)
            out[i++] = *p++;
    } else {
        while (*p && *p != ':' && i < cap - 1)
            out[i++] = *p++;
    }
    out[i] = 0;
}
static int url_secure(const char *url)
{
    return url &&
           (!strncmp(url, "https://", 8) ||
            strstr(url, "://127.0.0.1") ||
            strstr(url, "://localhost") ||
            strstr(url, "://[::1]"));
}
static JSValue cred_dom_error(JSContext *ctx,
                              const char *name,
                              const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue cred_promise(JSContext *ctx, JSValue val,
                            int reject)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue prom = JS_GetPropertyStr(ctx, glob, "Promise");
    JSValue fn = JS_GetPropertyStr(
        ctx, prom, reject ? "reject" : "resolve");
    JSValue r = JS_Call(ctx, fn, prom, 1, &val);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, prom);
    JS_FreeValue(ctx, glob);
    JS_FreeValue(ctx, val);
    return r;
}
static JSValue cred_reject(JSContext *ctx, const char *name,
                           const char *msg)
{
    return cred_promise(ctx, cred_dom_error(ctx, name, msg),
                        1);
}
static JSValue cred_resolve(JSContext *ctx, JSValue val)
{
    return cred_promise(ctx, val, 0);
}
static void set_str(JSContext *ctx, JSValue o, const char *k,
                    const char *v)
{
    JS_SetPropertyStr(ctx, o, k,
                      JS_NewString(ctx, v ? v : ""));
}
/* read a JS string property into buf; 1 if present string */
static int get_str(JSContext *ctx, JSValueConst o,
                   const char *k, char *buf, int cap)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    const char *s;
    int ok = 0;
    if (JS_IsString(v)) {
        s = JS_ToCString(ctx, v);
        if (s) {
            scopy(buf, s, cap);
            JS_FreeCString(ctx, s);
            ok = 1;
        }
    }
    JS_FreeValue(ctx, v);
    return ok;
}
/* bytes from ArrayBuffer / TypedArray; returns length or -1 */
static int get_bytes(JSContext *ctx, JSValueConst v, u8 *out,
                     int cap)
{
    size_t len = 0, off = 0, tlen = 0;
    uint8_t *p = JS_GetArrayBuffer(ctx, &len, v);
    if (!p) {
        JSValue ab = JS_GetTypedArrayBuffer(ctx, v, &off,
                                            &tlen, NULL);
        if (JS_IsException(ab))
            return -1;
        p = JS_GetArrayBuffer(ctx, &len, ab);
        if (p) {
            if ((int)tlen > cap) {
                JS_FreeValue(ctx, ab);
                return -1;
            }
            memcpy(out, p + off, tlen);
            JS_FreeValue(ctx, ab);
            return (int)tlen;
        }
        JS_FreeValue(ctx, ab);
        return -1;
    }
    if ((int)len > cap)
        return -1;
    memcpy(out, p, len);
    return (int)len;
}
static const char b64u_tab[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    "0123456789-_";
static void b64url(const u8 *in, int len, char *out, int cap)
{
    int i, o = 0;
    for (i = 0; i + 3 <= len; i += 3) {
        u32 v = ((u32)in[i] << 16) | ((u32)in[i + 1] << 8) |
                in[i + 2];
        if (o + 4 >= cap)
            break;
        out[o++] = b64u_tab[(v >> 18) & 63];
        out[o++] = b64u_tab[(v >> 12) & 63];
        out[o++] = b64u_tab[(v >> 6) & 63];
        out[o++] = b64u_tab[v & 63];
    }
    if (len - i == 1 && o + 2 < cap) {
        u32 v = (u32)in[i] << 16;
        out[o++] = b64u_tab[(v >> 18) & 63];
        out[o++] = b64u_tab[(v >> 12) & 63];
    } else if (len - i == 2 && o + 3 < cap) {
        u32 v = ((u32)in[i] << 16) | ((u32)in[i + 1] << 8);
        out[o++] = b64u_tab[(v >> 18) & 63];
        out[o++] = b64u_tab[(v >> 12) & 63];
        out[o++] = b64u_tab[(v >> 6) & 63];
    }
    out[o] = 0;
}
static void to_hex(const u8 *in, int len, char *out)
{
    static const char *h = "0123456789abcdef";
    int i;
    for (i = 0; i < len; i++) {
        out[2 * i] = h[in[i] >> 4];
        out[2 * i + 1] = h[in[i] & 15];
    }
    out[2 * len] = 0;
}
static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
static int from_hex(const char *s, u8 *out, int cap)
{
    int n = 0;
    while (s[2 * n] && s[2 * n + 1] && n < cap) {
        int a = hexval((u8)s[2 * n]);
        int b = hexval((u8)s[2 * n + 1]);
        if (a < 0 || b < 0)
            return -1;
        out[n++] = (u8)((a << 4) | b);
    }
    return n;
}

/* ---------- ECDSA P-256 sign (RTC-S1 code path) ------- */
static int ecdsa_sign_sha256(const u8 priv[32],
                             const u8 hash[32],
                             u8 r_out[32], u8 s_out[32])
{
    tls_u256 n, d, z, k, r, s, t;
    int tries;
    tls_p256_ord(&n);
    tls_u256_from_bytes(&d, priv);
    tls_u256_from_bytes(&z, hash);
    if (tls_u256_cmp(&z, &n) >= 0) {
        tls_u256 t2;
        tls_u256_submod(&t2, &z, &n, &n);
        tls_u256_copy(&z, &t2);
    }
    for (tries = 0; tries < 16; tries++) {
        u8 rnd[32], kpriv[32], kpub[65];
        js_host_rtc_rng(rnd, 32);
        tls_p256_keypair(rnd, kpriv, kpub);
        tls_u256_from_bytes(&k, kpriv);
        tls_u256_from_bytes(&r, kpub + 1);
        if (tls_u256_cmp(&r, &n) >= 0) {
            tls_u256 t2;
            tls_u256_submod(&t2, &r, &n, &n);
            tls_u256_copy(&r, &t2);
        }
        if (tls_u256_iszero(&r))
            continue;
        tls_u256_mulmod(&t, &r, &d, &n);
        tls_u256_addmod(&s, &z, &t, &n);
        tls_u256_invmod(&t, &k, &n);
        tls_u256_mulmod(&s, &s, &t, &n);
        if (tls_u256_iszero(&s))
            continue;
        tls_u256_to_bytes(&r, r_out);
        tls_u256_to_bytes(&s, s_out);
        return 0;
    }
    return -1;
}
static int der_int(u8 *buf, int off, const u8 *be, int len)
{
    int i = 0, o = off;
    while (i < len - 1 && be[i] == 0 && !(be[i + 1] & 0x80))
        i++;
    buf[o++] = 0x02;
    if (be[i] & 0x80) {
        buf[o++] = (u8)(len - i + 1);
        buf[o++] = 0;
    } else {
        buf[o++] = (u8)(len - i);
    }
    memcpy(buf + o, be + i, (size_t)(len - i));
    return o + (len - i);
}
static int ecdsa_der(const u8 r[32], const u8 s[32], u8 *out)
{
    int o = 2;
    o = der_int(out, o, r, 32);
    o = der_int(out, o, s, 32);
    out[0] = 0x30;
    out[1] = (u8)(o - 2);
    return o;
}

/* ---------- CBOR (encode-only subset) ------------------ */
struct cbor {
    u8 buf[1024];
    int len;
};
static void cbor_head(struct cbor *c, int major, u32 v)
{
    if (v < 24) {
        c->buf[c->len++] = (u8)((major << 5) | v);
    } else if (v < 256) {
        c->buf[c->len++] = (u8)((major << 5) | 24);
        c->buf[c->len++] = (u8)v;
    } else {
        c->buf[c->len++] = (u8)((major << 5) | 25);
        c->buf[c->len++] = (u8)(v >> 8);
        c->buf[c->len++] = (u8)v;
    }
}
static void cbor_uint(struct cbor *c, u32 v)
{
    cbor_head(c, 0, v);
}
static void cbor_nint(struct cbor *c, int v) /* v < 0 */
{
    cbor_head(c, 1, (u32)(-1 - v));
}
static void cbor_bytes(struct cbor *c, const u8 *p, int len)
{
    cbor_head(c, 2, (u32)len);
    memcpy(c->buf + c->len, p, (size_t)len);
    c->len += len;
}
static void cbor_text(struct cbor *c, const char *s)
{
    int len = (int)strlen(s);
    cbor_head(c, 3, (u32)len);
    memcpy(c->buf + c->len, s, (size_t)len);
    c->len += len;
}
static void cbor_map(struct cbor *c, int n)
{
    cbor_head(c, 5, (u32)n);
}

/* ---------- PasswordCredential ------------------------- */
static JSClassID cred_pw_class_id;
struct cred_pw {
    char id[128];
    char name[128];
    char password[256];
    char icon[256];
};
static void cred_pw_finalizer(JSRuntime *rt, JSValue val)
{
    struct cred_pw *p = JS_GetOpaque(val, cred_pw_class_id);
    (void)rt;
    if (p)
        free(p);
}
static JSValue cred_pw_get(JSContext *ctx, JSValueConst t,
                           int magic)
{
    struct cred_pw *p = JS_GetOpaque(t, cred_pw_class_id);
    if (!p)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: return JS_NewString(ctx, p->id);
    case 1: return JS_NewString(ctx, p->name);
    case 2: return JS_NewString(ctx, p->password);
    case 3: return JS_NewString(ctx, p->icon);
    default: return JS_NewString(ctx, "password");
    }
}
static const JSCFunctionListEntry cred_pw_proto[] = {
    JS_CGETSET_MAGIC_DEF("id", cred_pw_get, NULL, 0),
    JS_CGETSET_MAGIC_DEF("name", cred_pw_get, NULL, 1),
    JS_CGETSET_MAGIC_DEF("password", cred_pw_get, NULL, 2),
    JS_CGETSET_MAGIC_DEF("iconURL", cred_pw_get, NULL, 3),
    JS_CGETSET_MAGIC_DEF("type", cred_pw_get, NULL, 4),
};
static JSValue cred_pw_make(JSContext *ctx, const char *id,
                            const char *name,
                            const char *password,
                            const char *icon)
{
    struct cred_pw *p = calloc(1, sizeof *p);
    JSValue o;
    if (!p)
        return JS_NULL;
    scopy(p->id, id, sizeof p->id);
    scopy(p->name, name, sizeof p->name);
    scopy(p->password, password, sizeof p->password);
    scopy(p->icon, icon, sizeof p->icon);
    o = JS_NewObjectClass(ctx, cred_pw_class_id);
    JS_SetOpaque(o, p);
    return o;
}
static JSValue cred_pw_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    char id[128] = "", name[128] = "", pw[256] = "";
    char icon[256] = "";
    (void)new_target;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx,
                                 "PasswordCredential "
                                 "needs an init object");
    if (!get_str(ctx, argv[0], "id", id, sizeof id) ||
        !id[0] ||
        !get_str(ctx, argv[0], "password", pw, sizeof pw))
        return JS_ThrowTypeError(
            ctx, "PasswordCredential id/password required "
                 "(form element form not supported)");
    get_str(ctx, argv[0], "name", name, sizeof name);
    get_str(ctx, argv[0], "iconURL", icon, sizeof icon);
    return cred_pw_make(ctx, id, name, pw, icon);
}

/* ---------- PublicKeyCredential ------------------------ */
static JSClassID cred_pk_class_id;
struct cred_pk {
    u8 raw_id[64];
    int raw_id_len;
    u8 client_data[1024];
    int client_data_len;
    u8 auth_data[512];
    int auth_data_len;
    u8 attest[1024]; /* attestationObject (create) */
    int attest_len;
    u8 sig[80]; /* assertion signature */
    int sig_len;
    u8 user_handle[64];
    int user_handle_len;
    u8 pub[65]; /* 0x04 || X || Y */
    int is_create;
};
static void cred_pk_finalizer(JSRuntime *rt, JSValue val)
{
    struct cred_pk *p = JS_GetOpaque(val, cred_pk_class_id);
    (void)rt;
    if (p)
        free(p);
}
static JSValue cred_pk_get(JSContext *ctx, JSValueConst t,
                           int magic)
{
    struct cred_pk *p = JS_GetOpaque(t, cred_pk_class_id);
    char b64[128];
    if (!p)
        return JS_UNDEFINED;
    switch (magic) {
    case 0:
        b64url(p->raw_id, p->raw_id_len, b64, sizeof b64);
        return JS_NewString(ctx, b64);
    case 1:
        return JS_NewArrayBufferCopy(ctx, p->raw_id,
                                     (size_t)p->raw_id_len);
    case 2:
        return JS_NewString(ctx, "public-key");
    case 3:
        return JS_NewString(ctx, "platform");
    default:
        return JS_UNDEFINED;
    }
}
static JSValue cred_pk_response(JSContext *ctx,
                                JSValueConst t)
{
    struct cred_pk *p = JS_GetOpaque(t, cred_pk_class_id);
    JSValue r;
    if (!p)
        return JS_UNDEFINED;
    r = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, r, "clientDataJSON",
        JS_NewArrayBufferCopy(ctx, p->client_data,
                              (size_t)p->client_data_len));
    if (p->is_create) {
        JS_SetPropertyStr(
            ctx, r, "attestationObject",
            JS_NewArrayBufferCopy(ctx, p->attest,
                                  (size_t)p->attest_len));
    } else {
        JS_SetPropertyStr(
            ctx, r, "authenticatorData",
            JS_NewArrayBufferCopy(ctx, p->auth_data,
                                  (size_t)p->auth_data_len));
        JS_SetPropertyStr(
            ctx, r, "signature",
            JS_NewArrayBufferCopy(ctx, p->sig,
                                  (size_t)p->sig_len));
        if (p->user_handle_len > 0)
            JS_SetPropertyStr(
                ctx, r, "userHandle",
                JS_NewArrayBufferCopy(
                    ctx, p->user_handle,
                    (size_t)p->user_handle_len));
        else
            JS_SetPropertyStr(ctx, r, "userHandle",
                              JS_NULL);
    }
    return r;
}
/* response methods need the credential: stash it on the
   response object as a hidden property */
static struct cred_pk *cred_pk_of_response(JSContext *ctx,
                                           JSValueConst t)
{
    JSValue c = JS_GetPropertyStr(ctx, t, "__cred");
    struct cred_pk *p = NULL;
    if (JS_IsObject(c))
        p = JS_GetOpaque(c, cred_pk_class_id);
    JS_FreeValue(ctx, c);
    return p;
}
static JSValue cred_resp_auth_data(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct cred_pk *p = cred_pk_of_response(ctx, t);
    (void)argc;
    (void)argv;
    if (!p)
        return JS_UNDEFINED;
    return JS_NewArrayBufferCopy(ctx, p->auth_data,
                                 (size_t)p->auth_data_len);
}
static JSValue cred_resp_pubkey(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct cred_pk *p = cred_pk_of_response(ctx, t);
    static const u8 spki_prefix[] = {
        0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86,
        0x48, 0xce, 0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a,
        0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03,
        0x42, 0x00
    };
    u8 spki[91];
    (void)argc;
    (void)argv;
    if (!p || !p->is_create)
        return JS_NULL;
    memcpy(spki, spki_prefix, sizeof spki_prefix);
    memcpy(spki + sizeof spki_prefix, p->pub, 65);
    return JS_NewArrayBufferCopy(ctx, spki, sizeof spki);
}
static JSValue cred_resp_alg(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    return JS_NewInt32(ctx, -7);
}
static JSValue cred_resp_transports(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    JSValue a = JS_NewArray(ctx);
    (void)t;
    (void)argc;
    (void)argv;
    JS_SetPropertyUint32(ctx, a, 0,
                         JS_NewString(ctx, "internal"));
    return a;
}
static const JSCFunctionListEntry cred_pk_proto[] = {
    JS_CGETSET_MAGIC_DEF("id", cred_pk_get, NULL, 0),
    JS_CGETSET_MAGIC_DEF("rawId", cred_pk_get, NULL, 1),
    JS_CGETSET_MAGIC_DEF("type", cred_pk_get, NULL, 2),
    JS_CGETSET_MAGIC_DEF("authenticatorAttachment",
                         cred_pk_get, NULL, 3),
};
static JSValue cred_pk_make(JSContext *ctx, struct cred_pk *p)
{
    JSValue o = JS_NewObjectClass(ctx, cred_pk_class_id);
    JSValue resp;
    JS_SetOpaque(o, p);
    resp = cred_pk_response(ctx, o);
    JS_SetPropertyStr(ctx, resp, "__cred",
                      JS_DupValue(ctx, o));
    JS_SetPropertyStr(
        ctx, resp, "getAuthenticatorData",
        JS_NewCFunction(ctx, cred_resp_auth_data,
                        "getAuthenticatorData", 0));
    JS_SetPropertyStr(
        ctx, resp, "getPublicKey",
        JS_NewCFunction(ctx, cred_resp_pubkey,
                        "getPublicKey", 0));
    JS_SetPropertyStr(
        ctx, resp, "getPublicKeyAlgorithm",
        JS_NewCFunction(ctx, cred_resp_alg,
                        "getPublicKeyAlgorithm", 0));
    JS_SetPropertyStr(
        ctx, resp, "getTransports",
        JS_NewCFunction(ctx, cred_resp_transports,
                        "getTransports", 0));
    JS_SetPropertyStr(ctx, o, "response", resp);
    return o;
}
static JSValue cred_pk_uvpaa(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    /* honest: simulated platform authenticator, no
       biometric / secure element */
    return cred_resolve(ctx, JS_FALSE);
}
static JSValue cred_pk_conditional(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    return cred_resolve(ctx, JS_TRUE);
}

/* ---------- shared helpers ----------------------------- */
static int cred_check_secure(JSContext *ctx, JSValue *err)
{
    if (!g_cred.secure) {
        *err = cred_reject(ctx, "NotAllowedError",
                           "credentials need a secure "
                           "context");
        return 0;
    }
    return 1;
}
static int cred_signal_aborted(JSContext *ctx,
                               JSValueConst opts)
{
    JSValue sig = JS_GetPropertyStr(ctx, opts, "signal");
    int aborted = 0;
    if (JS_IsObject(sig)) {
        JSValue a = JS_GetPropertyStr(ctx, sig, "aborted");
        aborted = JS_ToBool(ctx, a);
        JS_FreeValue(ctx, a);
    }
    JS_FreeValue(ctx, sig);
    return aborted;
}
static int rp_id_valid(const char *rp, const char *host)
{
    size_t rl = strlen(rp), hl = strlen(host);
    int i, is_ip = 1;
    if (!rl || rl > hl)
        return 0;
    for (i = 0; host[i]; i++)
        if (!((host[i] >= '0' && host[i] <= '9') ||
              host[i] == '.'))
            is_ip = 0;
    if (is_ip || strchr(host, ':'))
        return !strcmp(rp, host);
    if (!strcmp(rp, host))
        return 1;
    return hl > rl && host[hl - rl - 1] == '.' &&
           !strcmp(host + hl - rl, rp);
}
static void client_data_json(const char *type,
                             const u8 *challenge, int clen,
                             char *out, int cap)
{
    char b64[192];
    b64url(challenge, clen, b64, sizeof b64);
    snprintf(out, (size_t)cap,
             "{\"type\":\"%s\",\"challenge\":\"%s\","
             "\"origin\":\"%s\",\"crossOrigin\":false}",
             type, b64, g_cred.origin);
}
static void auth_data_base(const char *rp, int flags,
                           u32 sign_count, u8 out[37])
{
    tls_sha256((const u8 *)rp, (int)strlen(rp), out);
    out[32] = (u8)flags;
    out[33] = (u8)(sign_count >> 24);
    out[34] = (u8)(sign_count >> 16);
    out[35] = (u8)(sign_count >> 8);
    out[36] = (u8)sign_count;
}
/* start a pending op + native dialog; returns promise */
static JSValue cred_pend(JSContext *ctx, int kind,
                         const char *label)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue prom = JS_GetPropertyStr(ctx, glob, "Promise");
    JSValue pair[2];
    JSValue p;
    /* new Promise((res, rej) => ...) via executor capture:
       use Promise.withResolvers if present, else manual */
    JSValue wr = JS_GetPropertyStr(ctx, prom,
                                   "withResolvers");
    if (JS_IsFunction(ctx, wr)) {
        JSValue o = JS_Call(ctx, wr, prom, 0, NULL);
        g_cred.resolve =
            JS_GetPropertyStr(ctx, o, "resolve");
        g_cred.reject = JS_GetPropertyStr(ctx, o, "reject");
        p = JS_GetPropertyStr(ctx, o, "promise");
        JS_FreeValue(ctx, o);
    } else {
        /* fallback: executor stash through a global slot */
        JSValue exec = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, glob, "__credExec", exec);
        {
            const char *src =
                "new Promise(function(r,j){"
                "__credExec.r=r;__credExec.j=j;})";
            p = JS_Eval(ctx, src, strlen(src), "<cred>",
                        JS_EVAL_TYPE_GLOBAL);
        }
        g_cred.resolve = JS_GetPropertyStr(ctx, exec, "r");
        g_cred.reject = JS_GetPropertyStr(ctx, exec, "j");
        JS_SetPropertyStr(ctx, glob, "__credExec",
                          JS_UNDEFINED);
        JS_FreeValue(ctx, exec);
    }
    JS_FreeValue(ctx, wr);
    JS_FreeValue(ctx, prom);
    JS_FreeValue(ctx, glob);
    (void)pair;
    g_cred.pend_kind = kind;
    cred_host_prompt(kind, g_cred.origin, label);
    cred_marker("pend", kind);
    return p;
}
static void cred_settle(JSContext *ctx, JSValue *slot,
                        JSValue arg)
{
    JSValue r;
    if (JS_IsUndefined(*slot)) {
        JS_FreeValue(ctx, arg);
        return;
    }
    r = JS_Call(ctx, *slot, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, arg);
    JS_FreeValue(ctx, *slot);
    *slot = JS_UNDEFINED;
}
static void cred_clear_pend(JSContext *ctx)
{
    if (!JS_IsUndefined(g_cred.resolve)) {
        JS_FreeValue(ctx, g_cred.resolve);
        g_cred.resolve = JS_UNDEFINED;
    }
    if (!JS_IsUndefined(g_cred.reject)) {
        JS_FreeValue(ctx, g_cred.reject);
        g_cred.reject = JS_UNDEFINED;
    }
    g_cred.pend_kind = 0;
}

/* ---------- password credential flows ------------------ */
static JSValue cred_pw_result(JSContext *ctx)
{
    char id[128], name[128], pw[256], icon[256];
    if (!cred_host_pw_get(g_cred.origin, id, sizeof id,
                          name, sizeof name, pw, sizeof pw,
                          icon, sizeof icon))
        return JS_NULL;
    return cred_pw_make(ctx, id, name, pw, icon);
}
static JSValue cred_store(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct cred_pw *p;
    JSValue err;
    (void)t;
    if (!cred_check_secure(ctx, &err))
        return err;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return cred_reject(ctx, "TypeError",
                           "store needs a credential");
    p = JS_GetOpaque(argv[0], cred_pw_class_id);
    if (!p)
        return cred_reject(ctx, "NotSupportedError",
                           "only PasswordCredential "
                           "store is supported");
    if (cred_host_pw_store(g_cred.origin, p->id, p->name,
                           p->password, p->icon) != 0)
        return cred_reject(ctx, "QuotaExceededError",
                           "credential store full");
    cred_marker("pw-store", 1);
    return cred_resolve(ctx, JS_UNDEFINED);
}
static JSValue cred_prevent_silent(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    JSValue err;
    (void)t;
    (void)argc;
    (void)argv;
    if (!cred_check_secure(ctx, &err))
        return err;
    cred_host_prevent_silent(g_cred.origin);
    cred_marker("prevent-silent", 1);
    return cred_resolve(ctx, JS_UNDEFINED);
}

/* ---------- WebAuthn create ---------------------------- */
static JSValue cred_do_create(JSContext *ctx)
{
    struct cred_pk *p = calloc(1, sizeof *p);
    u8 rnd[32], priv[32], pub[65], cred_id[32];
    char cred_hex[65], priv_hex[65], pub_hex[131];
    char uh_hex[129];
    char cdj[1024];
    struct cbor att, cose;
    int o;
    if (!p)
        return cred_dom_error(ctx, "UnknownError", "oom");
    js_host_rtc_rng(rnd, 32);
    tls_p256_keypair(rnd, priv, pub);
    js_host_rtc_rng(cred_id, 32);
    to_hex(cred_id, 32, cred_hex);
    to_hex(priv, 32, priv_hex);
    to_hex(pub, 65, pub_hex);
    to_hex(g_cred.user_id, g_cred.user_id_len, uh_hex);
    if (cred_host_pk_store(g_cred.rp_id, cred_hex, priv_hex,
                           pub_hex, uh_hex,
                           g_cred.user_name) != 0) {
        free(p);
        return cred_dom_error(ctx, "QuotaExceededError",
                              "passkey store full");
    }
    memset(priv, 0, sizeof priv);
    p->is_create = 1;
    memcpy(p->raw_id, cred_id, 32);
    p->raw_id_len = 32;
    memcpy(p->pub, pub, 65);
    memcpy(p->user_handle, g_cred.user_id,
           (size_t)g_cred.user_id_len);
    p->user_handle_len = g_cred.user_id_len;
    client_data_json("webauthn.create", g_cred.challenge,
                     g_cred.challenge_len, cdj, sizeof cdj);
    p->client_data_len = (int)strlen(cdj);
    memcpy(p->client_data, cdj, (size_t)p->client_data_len);
    /* authenticatorData: rpIdHash|flags(UP|UV|AT)|count|
       AAGUID(16 zero)|credIdLen|credId|COSE key */
    auth_data_base(g_cred.rp_id, 0x01 | 0x04 | 0x40, 0,
                   p->auth_data);
    o = 37;
    memset(p->auth_data + o, 0, 16);
    o += 16;
    p->auth_data[o++] = 0;
    p->auth_data[o++] = 32;
    memcpy(p->auth_data + o, cred_id, 32);
    o += 32;
    memset(&cose, 0, sizeof cose);
    cbor_map(&cose, 5);
    cbor_uint(&cose, 1);
    cbor_uint(&cose, 2); /* kty EC2 */
    cbor_uint(&cose, 3);
    cbor_nint(&cose, -7); /* alg ES256 */
    cbor_nint(&cose, -1);
    cbor_uint(&cose, 1); /* crv P-256 */
    cbor_nint(&cose, -2);
    cbor_bytes(&cose, pub + 1, 32); /* x */
    cbor_nint(&cose, -3);
    cbor_bytes(&cose, pub + 33, 32); /* y */
    memcpy(p->auth_data + o, cose.buf, (size_t)cose.len);
    o += cose.len;
    p->auth_data_len = o;
    memset(&att, 0, sizeof att);
    cbor_map(&att, 3);
    cbor_text(&att, "fmt");
    cbor_text(&att, "none");
    cbor_text(&att, "attStmt");
    cbor_map(&att, 0);
    cbor_text(&att, "authData");
    cbor_bytes(&att, p->auth_data, p->auth_data_len);
    memcpy(p->attest, att.buf, (size_t)att.len);
    p->attest_len = att.len;
    cred_marker("pk-create", p->attest_len);
    return cred_pk_make(ctx, p);
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue cred_create(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    JSValue err, pk, rp, user, params, excl;
    char rp_id[256] = "", att[32] = "";
    int i, n, has_es256 = 0;
    (void)t;
    if (!cred_check_secure(ctx, &err))
        return err;
    if (g_cred.pend_kind)
        return cred_reject(ctx, "InvalidStateError",
                           "another credential operation "
                           "is pending");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return cred_reject(ctx, "TypeError",
                           "create needs options");
    if (cred_signal_aborted(ctx, argv[0]))
        return cred_reject(ctx, "AbortError", "aborted");
    pk = JS_GetPropertyStr(ctx, argv[0], "publicKey");
    if (!JS_IsObject(pk)) {
        JS_FreeValue(ctx, pk);
        return cred_reject(ctx, "NotSupportedError",
                           "only publicKey create");
    }
    if (!pp_allows("publickey-credentials-create")) {
        JS_FreeValue(ctx, pk);
        return cred_reject(
            ctx, "NotAllowedError",
            "publickey-credentials-create blocked by "
            "Permissions Policy");
    }
    /* challenge */
    {
        JSValue ch = JS_GetPropertyStr(ctx, pk, "challenge");
        g_cred.challenge_len =
            get_bytes(ctx, ch, g_cred.challenge,
                      sizeof g_cred.challenge);
        JS_FreeValue(ctx, ch);
        if (g_cred.challenge_len <= 0) {
            JS_FreeValue(ctx, pk);
            return cred_reject(ctx, "TypeError",
                               "challenge required");
        }
    }
    rp = JS_GetPropertyStr(ctx, pk, "rp");
    if (JS_IsObject(rp))
        get_str(ctx, rp, "id", rp_id, sizeof rp_id);
    JS_FreeValue(ctx, rp);
    if (!rp_id[0])
        scopy(rp_id, g_cred.host, sizeof rp_id);
    if (!rp_id_valid(rp_id, g_cred.host)) {
        JS_FreeValue(ctx, pk);
        return cred_reject(ctx, "SecurityError",
                           "rpId is not a suffix of "
                           "the origin host");
    }
    scopy(g_cred.rp_id, rp_id, sizeof g_cred.rp_id);
    user = JS_GetPropertyStr(ctx, pk, "user");
    g_cred.user_name[0] = 0;
    g_cred.user_disp[0] = 0;
    g_cred.user_id_len = 0;
    if (JS_IsObject(user)) {
        JSValue uid = JS_GetPropertyStr(ctx, user, "id");
        g_cred.user_id_len =
            get_bytes(ctx, uid, g_cred.user_id,
                      sizeof g_cred.user_id);
        JS_FreeValue(ctx, uid);
        get_str(ctx, user, "name", g_cred.user_name,
                sizeof g_cred.user_name);
        get_str(ctx, user, "displayName", g_cred.user_disp,
                sizeof g_cred.user_disp);
    }
    JS_FreeValue(ctx, user);
    if (g_cred.user_id_len <= 0) {
        JS_FreeValue(ctx, pk);
        return cred_reject(ctx, "TypeError",
                           "user.id required");
    }
    params = JS_GetPropertyStr(ctx, pk, "pubKeyCredParams");
    n = 0;
    if (JS_IsObject(params)) {
        JSValue ln = JS_GetPropertyStr(ctx, params,
                                       "length");
        JS_ToInt32(ctx, &n, ln);
        JS_FreeValue(ctx, ln);
    }
    for (i = 0; i < n && i < 16; i++) {
        JSValue e = JS_GetPropertyUint32(ctx, params,
                                         (uint32_t)i);
        if (JS_IsObject(e)) {
            JSValue a = JS_GetPropertyStr(ctx, e, "alg");
            int alg = 0;
            JS_ToInt32(ctx, &alg, a);
            JS_FreeValue(ctx, a);
            if (alg == -7)
                has_es256 = 1;
        }
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, params);
    if (!has_es256) {
        JS_FreeValue(ctx, pk);
        return cred_reject(ctx, "NotSupportedError",
                           "only ES256 (-7) supported");
    }
    get_str(ctx, pk, "attestation", att, sizeof att);
    if (att[0] && strcmp(att, "none") &&
        strcmp(att, "direct") && strcmp(att, "indirect") &&
        strcmp(att, "enterprise")) {
        JS_FreeValue(ctx, pk);
        return cred_reject(ctx, "NotSupportedError",
                           "attestation format");
    }
    /* attestation direct/indirect/enterprise degrade to
       none (stated: simulated authenticator has no
       attestation certificate) */
    excl = JS_GetPropertyStr(ctx, pk, "excludeCredentials");
    n = 0;
    if (JS_IsObject(excl)) {
        JSValue ln = JS_GetPropertyStr(ctx, excl, "length");
        JS_ToInt32(ctx, &n, ln);
        JS_FreeValue(ctx, ln);
    }
    for (i = 0; i < n && i < 16; i++) {
        JSValue e = JS_GetPropertyUint32(ctx, excl,
                                         (uint32_t)i);
        if (JS_IsObject(e)) {
            JSValue idv = JS_GetPropertyStr(ctx, e, "id");
            u8 idb[64];
            int idl = get_bytes(ctx, idv, idb, sizeof idb);
            JS_FreeValue(ctx, idv);
            if (idl > 0) {
                char hex[129];
                to_hex(idb, idl, hex);
                if (cred_host_pk_exists(g_cred.rp_id, hex)) {
                    JS_FreeValue(ctx, e);
                    JS_FreeValue(ctx, excl);
                    JS_FreeValue(ctx, pk);
                    return cred_reject(
                        ctx, "InvalidStateError",
                        "credential already registered");
                }
            }
        }
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, excl);
    JS_FreeValue(ctx, pk);
    return cred_pend(ctx, 2,
                     g_cred.user_name[0] ? g_cred.user_name
                                          : g_cred.rp_id);
}

/* ---------- WebAuthn get (assertion) ------------------- */
static JSValue cred_do_assert(JSContext *ctx)
{
    int i, count = cred_host_pk_count(g_cred.rp_id);
    char cred_hex[80], priv_hex[80], pub_hex[160];
    char uh_hex[160], uname[128];
    int sign_count = 0, found = -1;
    u8 priv[32], pub[65], cred_id[64], uh[64];
    int cred_len = 0, uh_len = 0;
    struct cred_pk *p;
    char cdj[1024];
    u8 cd_hash[32], msg[37 + 32], digest[32], r[32], s[32];
    for (i = 0; i < count; i++) {
        int j, match = g_cred.nallow == 0;
        if (!cred_host_pk_get(g_cred.rp_id, i, cred_hex,
                              sizeof cred_hex, priv_hex,
                              sizeof priv_hex, pub_hex,
                              sizeof pub_hex, uh_hex,
                              sizeof uh_hex, uname,
                              sizeof uname, &sign_count))
            continue;
        for (j = 0; j < g_cred.nallow; j++)
            if (!strcmp(g_cred.allow_hex[j], cred_hex))
                match = 1;
        if (match) {
            found = i;
            break;
        }
    }
    if (found < 0)
        return cred_dom_error(ctx, "NotAllowedError",
                              "no credential for rpId");
    cred_len = from_hex(cred_hex, cred_id, sizeof cred_id);
    uh_len = from_hex(uh_hex, uh, sizeof uh);
    if (from_hex(priv_hex, priv, 32) != 32 ||
        from_hex(pub_hex, pub, 65) != 65)
        return cred_dom_error(ctx, "UnknownError",
                              "stored key corrupt");
    p = calloc(1, sizeof *p);
    if (!p)
        return cred_dom_error(ctx, "UnknownError", "oom");
    p->is_create = 0;
    memcpy(p->raw_id, cred_id, (size_t)cred_len);
    p->raw_id_len = cred_len;
    memcpy(p->pub, pub, 65);
    if (uh_len > 0) {
        memcpy(p->user_handle, uh, (size_t)uh_len);
        p->user_handle_len = uh_len;
    }
    client_data_json("webauthn.get", g_cred.challenge,
                     g_cred.challenge_len, cdj, sizeof cdj);
    p->client_data_len = (int)strlen(cdj);
    memcpy(p->client_data, cdj, (size_t)p->client_data_len);
    sign_count = cred_host_pk_bump(g_cred.rp_id, cred_hex);
    auth_data_base(g_cred.rp_id, 0x01 | 0x04,
                   (u32)sign_count, p->auth_data);
    p->auth_data_len = 37;
    tls_sha256(p->client_data, p->client_data_len, cd_hash);
    memcpy(msg, p->auth_data, 37);
    memcpy(msg + 37, cd_hash, 32);
    tls_sha256(msg, 37 + 32, digest);
    if (ecdsa_sign_sha256(priv, digest, r, s) != 0) {
        free(p);
        memset(priv, 0, sizeof priv);
        return cred_dom_error(ctx, "UnknownError",
                              "sign failed");
    }
    memset(priv, 0, sizeof priv);
    p->sig_len = ecdsa_der(r, s, p->sig);
    cred_marker("pk-assert", sign_count);
    return cred_pk_make(ctx, p);
}
static JSValue cred_get(JSContext *ctx, JSValueConst t,
                        int argc, JSValueConst *argv)
{
    JSValue err, pk, pw;
    char mediation[32] = "optional";
    (void)t;
    if (!cred_check_secure(ctx, &err))
        return err;
    if (g_cred.pend_kind)
        return cred_reject(ctx, "InvalidStateError",
                           "another credential operation "
                           "is pending");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return cred_reject(ctx, "TypeError",
                           "get needs options");
    if (cred_signal_aborted(ctx, argv[0]))
        return cred_reject(ctx, "AbortError", "aborted");
    get_str(ctx, argv[0], "mediation", mediation,
            sizeof mediation);
    pk = JS_GetPropertyStr(ctx, argv[0], "publicKey");
    if (JS_IsObject(pk) &&
        !pp_allows("publickey-credentials-get")) {
        JS_FreeValue(ctx, pk);
        return cred_reject(
            ctx, "NotAllowedError",
            "publickey-credentials-get blocked by "
            "Permissions Policy");
    }
    if (JS_IsObject(pk)) {
        char rp_id[256] = "";
        JSValue ch = JS_GetPropertyStr(ctx, pk, "challenge");
        JSValue allow;
        int i, n = 0;
        g_cred.challenge_len =
            get_bytes(ctx, ch, g_cred.challenge,
                      sizeof g_cred.challenge);
        JS_FreeValue(ctx, ch);
        if (g_cred.challenge_len <= 0) {
            JS_FreeValue(ctx, pk);
            return cred_reject(ctx, "TypeError",
                               "challenge required");
        }
        get_str(ctx, pk, "rpId", rp_id, sizeof rp_id);
        if (!rp_id[0])
            scopy(rp_id, g_cred.host, sizeof rp_id);
        if (!rp_id_valid(rp_id, g_cred.host)) {
            JS_FreeValue(ctx, pk);
            return cred_reject(ctx, "SecurityError",
                               "rpId is not a suffix of "
                               "the origin host");
        }
        scopy(g_cred.rp_id, rp_id, sizeof g_cred.rp_id);
        g_cred.nallow = 0;
        allow = JS_GetPropertyStr(ctx, pk,
                                  "allowCredentials");
        if (JS_IsObject(allow)) {
            JSValue ln = JS_GetPropertyStr(ctx, allow,
                                           "length");
            JS_ToInt32(ctx, &n, ln);
            JS_FreeValue(ctx, ln);
        }
        for (i = 0; i < n && i < 8; i++) {
            JSValue e = JS_GetPropertyUint32(ctx, allow,
                                             (uint32_t)i);
            if (JS_IsObject(e)) {
                JSValue idv = JS_GetPropertyStr(ctx, e,
                                                "id");
                u8 idb[64];
                int idl = get_bytes(ctx, idv, idb,
                                    sizeof idb);
                JS_FreeValue(ctx, idv);
                if (idl > 0 && idl <= 39)
                    to_hex(idb, idl,
                           g_cred.allow_hex[g_cred.nallow++]);
            }
            JS_FreeValue(ctx, e);
        }
        JS_FreeValue(ctx, allow);
        JS_FreeValue(ctx, pk);
        g_cred.mediation_conditional =
            !strcmp(mediation, "conditional");
        if (cred_host_pk_count(g_cred.rp_id) == 0) {
            if (g_cred.mediation_conditional)
                return cred_resolve(ctx, JS_NULL);
            return cred_reject(ctx, "NotAllowedError",
                               "no credential for rpId");
        }
        if (!strcmp(mediation, "silent"))
            return cred_resolve(ctx, cred_do_assert(ctx));
        return cred_pend(ctx, 3, g_cred.rp_id);
    }
    JS_FreeValue(ctx, pk);
    pw = JS_GetPropertyStr(ctx, argv[0], "password");
    if (JS_ToBool(ctx, pw)) {
        JS_FreeValue(ctx, pw);
        if (!strcmp(mediation, "silent")) {
            if (cred_host_silent_blocked(g_cred.origin)) {
                cred_marker("pw-silent-blocked", 1);
                return cred_resolve(ctx, JS_NULL);
            }
            cred_marker("pw-silent", 1);
            return cred_resolve(ctx, cred_pw_result(ctx));
        }
        /* optional / required / conditional: consent
           dialog when a credential exists */
        {
            char id[128], name[128], pwb[256], icon[256];
            if (!cred_host_pw_get(g_cred.origin, id,
                                  sizeof id, name,
                                  sizeof name, pwb,
                                  sizeof pwb, icon,
                                  sizeof icon))
                return cred_resolve(ctx, JS_NULL);
            return cred_pend(ctx, 1, id);
        }
    }
    JS_FreeValue(ctx, pw);
    return cred_reject(ctx, "NotSupportedError",
                       "only password / publicKey get");
}

/* ---------- tick / lifecycle --------------------------- */
void cred_tick(void)
{
    int r, kind;
    JSContext *ctx = g_cred.ctx;
    if (!ctx || !g_cred.pend_kind)
        return;
    r = cred_host_prompt_result();
    if (r < 0)
        return;
    kind = g_cred.pend_kind;
    cred_marker("prompt-settled", r);
    if (r != 1) {
        cred_settle(ctx, &g_cred.reject,
                    cred_dom_error(ctx, "NotAllowedError",
                                   "user cancelled"));
        cred_clear_pend(ctx);
        js_burst_call(cred_noop_burst, 0);
        return;
    }
    if (kind == 1)
        cred_settle(ctx, &g_cred.resolve,
                    cred_pw_result(ctx));
    else if (kind == 2)
        cred_settle(ctx, &g_cred.resolve,
                    cred_do_create(ctx));
    else
        cred_settle(ctx, &g_cred.resolve,
                    cred_do_assert(ctx));
    cred_clear_pend(ctx);
    js_burst_call(cred_noop_burst, 0);
}
void cred_end_page(void)
{
    if (g_cred.ctx)
        cred_clear_pend(g_cred.ctx);
    memset(&g_cred, 0, sizeof g_cred);
    g_cred.resolve = JS_UNDEFINED;
    g_cred.reject = JS_UNDEFINED;
}
void *cred_live_table(int *size)
{
    *size = (int)sizeof g_cred;
    return &g_cred;
}
static JSValue cred_pk_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    (void)new_target;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static void cred_ensure_classes(JSContext *ctx, JSRuntime *rt)
{
    JSValue proto;
    JSClassDef def;
    if (!cred_pw_class_id)
        JS_NewClassID(&cred_pw_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PasswordCredential";
    def.finalizer = cred_pw_finalizer;
    JS_NewClass(rt, cred_pw_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, cred_pw_proto,
        (int)(sizeof cred_pw_proto /
              sizeof cred_pw_proto[0]));
    JS_SetClassProto(ctx, cred_pw_class_id, proto);
    if (!cred_pk_class_id)
        JS_NewClassID(&cred_pk_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PublicKeyCredential";
    def.finalizer = cred_pk_finalizer;
    JS_NewClass(rt, cred_pk_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, cred_pk_proto,
        (int)(sizeof cred_pk_proto /
              sizeof cred_pk_proto[0]));
    JS_SetClassProto(ctx, cred_pk_class_id, proto);
}
void cred_install(JSContext *ctx, JSRuntime *rt, JSValue glob,
                  JSValue nav, const char *url)
{
    JSValue cred, ctor;
    memset(&g_cred, 0, sizeof g_cred);
    g_cred.ctx = ctx;
    g_cred.resolve = JS_UNDEFINED;
    g_cred.reject = JS_UNDEFINED;
    scopy(g_cred.page_url, url ? url : "",
          sizeof g_cred.page_url);
    origin_of(g_cred.page_url, g_cred.origin,
              sizeof g_cred.origin);
    host_of(g_cred.origin, g_cred.host, sizeof g_cred.host);
    g_cred.secure = url_secure(url);
    cred_ensure_classes(ctx, rt);
    ctor = JS_NewCFunction2(ctx, cred_pw_ctor,
                            "PasswordCredential", 1,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx,
                                       cred_pw_class_id));
    JS_SetPropertyStr(ctx, glob, "PasswordCredential", ctor);
    ctor = JS_NewCFunction2(ctx, cred_pk_ctor,
                            "PublicKeyCredential", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx,
                                       cred_pk_class_id));
    JS_SetPropertyStr(
        ctx, ctor,
        "isUserVerifyingPlatformAuthenticatorAvailable",
        JS_NewCFunction(ctx, cred_pk_uvpaa,
                        "isUserVerifyingPlatform"
                        "AuthenticatorAvailable",
                        0));
    JS_SetPropertyStr(
        ctx, ctor, "isConditionalMediationAvailable",
        JS_NewCFunction(ctx, cred_pk_conditional,
                        "isConditionalMediationAvailable",
                        0));
    JS_SetPropertyStr(ctx, glob, "PublicKeyCredential", ctor);
    cred = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, cred, "get",
                      JS_NewCFunction(ctx, cred_get, "get",
                                      1));
    JS_SetPropertyStr(ctx, cred, "create",
                      JS_NewCFunction(ctx, cred_create,
                                      "create", 1));
    JS_SetPropertyStr(ctx, cred, "store",
                      JS_NewCFunction(ctx, cred_store,
                                      "store", 1));
    JS_SetPropertyStr(
        ctx, cred, "preventSilentAccess",
        JS_NewCFunction(ctx, cred_prevent_silent,
                        "preventSilentAccess", 0));
    JS_SetPropertyStr(ctx, nav, "credentials", cred);
    cred_marker("install", g_cred.secure);
}
