/* js_shim.c — JS-S1: the libc surface QuickJS 2024-01-13
 * needs, provided on the Alex Phone OS bare-metal guest.
 * Productised from the JS-S0 experiment shim
 * (state/js-s0/phone_shim.c) unchanged except the header
 * and gettimeofday, which now reads the UI's real clock
 * (js_host_epoch_ms in ui.c: TIME-S1's calibrated epoch)
 * instead of the experiment's fixed epoch 0.
 *
 * Provides, over a static 24 MiB arena + the PL011 UART:
 *   malloc/calloc/realloc/free/malloc_usable_size (first-fit free list,
 *   address-ordered insert with adjacent coalescing, 16B header)
 *   memcpy/memset/memmove/memcmp/memchr, strlen/strcpy/strcat/strcmp/
 *   strchr/strrchr, printf/sprintf/snprintf/vsnprintf/fprintf/putchar
 *   (all output -> UART), strtod, atoi, abort, gettimeofday (fixed
 *   epoch 0 for the experiment), gmtime_r/localtime_r (UTC civil),
 *   fesetround (no-op), errno.
 * The 128-bit division helpers (__divti3 & friends) come from the
 * toolchain libgcc.a at link time in this experiment.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;

int errno = 0;

/* ---------------- UART (own copy, same as ui.c) ---------------- */
#define PL011_BASE 0x09000000UL
#define DR (*(volatile u32 *)(PL011_BASE + 0x00))
#define FR (*(volatile u32 *)(PL011_BASE + 0x18))
static void sh_putc(char c)
{
    while (FR & (1u << 5))
        ;
    DR = (u32)(u8)c;
}
static void sh_puts(const char *s)
{
    while (*s)
        sh_putc(*s++);
}

/* ---------------- allocator over a static arena ---------------- */
/* CSSRAD-S1: 16 -> 24 MiB. The dynload suite at
   32 pages crashed in QuickJS GC (mark_children,
   null shape) on the 31st page while the same
   pages pass in isolation - cumulative arena
   pressure across navigations (per-page tables
   are freed, but not every wrapper allocation
   returns). BSS still ends well inside the
   512 MiB virt RAM. */
#define ARENA_SIZE (24u << 20)
static u8 js_arena[ARENA_SIZE] __attribute__((aligned(16)));
/* block: [u64 size|used-bit][u64 next-free / magic] payload... */
#define BLK_USED 1ULL
#define BLK_MAGIC 0xA1105ULL
static u64 *free_head; /* header pointer of first free block */

static void arena_init(void)
{
    u64 *h = (u64 *)js_arena;
    h[0] = ARENA_SIZE; /* free */
    h[1] = 0;          /* next free = none */
    free_head = h;
}

static u64 blk_size(u64 *h) { return h[0] & ~BLK_USED; }

void *malloc(size_t n)
{
    if (!free_head && !js_arena[0])
        arena_init();
    if (n == 0)
        n = 1;
    u64 need = ((n + 15) & ~15ULL) + 16;
    u64 **link = &free_head;
    while (*link) {
        u64 *h = (u64 *)*link;
        u64 sz = blk_size(h);
        if (sz >= need) {
            if (sz - need >= 32) {
                u64 *nh = (u64 *)((u8 *)h + need);
                nh[0] = sz - need;
                nh[1] = h[1];
                *link = nh;
            } else {
                need = sz;
                *link = (u64 *)h[1];
            }
            h[0] = need | BLK_USED;
            h[1] = BLK_MAGIC;
            return (void *)(h + 2);
        }
        link = (u64 **)&h[1];
    }
    return 0;
}

void free(void *p)
{
    if (!p)
        return;
    u64 *h = (u64 *)p - 2;
    if (h[1] != BLK_MAGIC) {
        sh_puts("[SHIM] free of corrupt block\r\n");
        return;
    }
    h[0] &= ~BLK_USED;
    /* address-ordered insert + coalesce with successor */
    u64 **link = &free_head;
    while (*link && (u64 *)*link < h)
        link = (u64 **)&((u64 *)*link)[1];
    u64 *next = (u64 *)*link;
    if (next && (u8 *)h + blk_size(h) == (u8 *)next) {
        h[0] += blk_size(next);
        h[1] = next[1];
    } else {
        h[1] = (u64)next;
    }
    *link = h;
    /* coalesce with predecessor */
    link = &free_head;
    u64 *prev = 0;
    while (*link && (u64 *)*link != h) {
        prev = (u64 *)*link;
        link = (u64 **)&prev[1];
    }
    if (prev && (u8 *)prev + blk_size(prev) == (u8 *)h) {
        prev[0] += blk_size(h);
        prev[1] = h[1];
    }
}

size_t malloc_usable_size(void *p)
{
    if (!p)
        return 0;
    return (size_t)(((u64 *)p - 2)[0] & ~BLK_USED) - 16;
}

void *calloc(size_t n, size_t sz)
{
    size_t total = n * sz;
    void *p = malloc(total);
    if (p) {
        u8 *b = (u8 *)p;
        for (size_t i = 0; i < total; i++)
            b[i] = 0;
    }
    return p;
}

void *realloc(void *p, size_t n)
{
    if (!p)
        return malloc(n);
    if (n == 0) {
        free(p);
        return 0;
    }
    size_t old = malloc_usable_size(p);
    if (n <= old)
        return p;
    void *np = malloc(n);
    if (!np)
        return 0;
    u8 *d = (u8 *)np, *s = (u8 *)p;
    for (size_t i = 0; i < old; i++)
        d[i] = s[i];
    free(p);
    return np;
}

/* ---------------- memory / string ---------------- */
void *memcpy(void *d, const void *s, size_t n)
{
    u8 *dd = (u8 *)d;
    const u8 *ss = (const u8 *)s;
    for (size_t i = 0; i < n; i++)
        dd[i] = ss[i];
    return d;
}
void *memmove(void *d, const void *s, size_t n)
{
    u8 *dd = (u8 *)d;
    const u8 *ss = (const u8 *)s;
    if (dd < ss) {
        for (size_t i = 0; i < n; i++)
            dd[i] = ss[i];
    } else {
        for (size_t i = n; i > 0; i--)
            dd[i - 1] = ss[i - 1];
    }
    return d;
}
void *memset(void *d, int v, size_t n)
{
    u8 *dd = (u8 *)d;
    for (size_t i = 0; i < n; i++)
        dd[i] = (u8)v;
    return d;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const u8 *x = (const u8 *)a, *y = (const u8 *)b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    return 0;
}
void *memchr(const void *s, int c, size_t n)
{
    const u8 *p = (const u8 *)s;
    for (size_t i = 0; i < n; i++)
        if (p[i] == (u8)c)
            return (void *)(p + i);
    return 0;
}
size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}
char *strcpy(char *d, const char *s)
{
    size_t i = 0;
    while ((d[i] = s[i]) != 0)
        i++;
    return d;
}
char *strcat(char *d, const char *s)
{
    strcpy(d + strlen(d), s);
    return d;
}
int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(u8)*a - (int)(u8)*b;
}
char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c)
            return (char *)s;
        if (!*s)
            return 0;
    }
}
char *strrchr(const char *s, int c)
{
    const char *last = 0;
    for (;; s++) {
        if (*s == (char)c)
            last = s;
        if (!*s)
            return (char *)last;
    }
}
int atoi(const char *s)
{
    int v = 0, neg = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s == '-') {
        neg = 1;
        s++;
    } else if (*s == '+')
        s++;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

/* ---------------- minimal printf ---------------- */
struct out {
    char *buf;
    size_t cap, n;
    int to_uart;
};
static void outc(struct out *o, char c)
{
    if (o->to_uart)
        sh_putc(c);
    else if (o->n + 1 < o->cap)
        o->buf[o->n] = c;
    o->n++;
}
static void outstr(struct out *o, const char *s)
{
    while (*s)
        outc(o, *s++);
}
static void outudec(struct out *o, unsigned long long v)
{
    char t[24];
    int i = 0;
    if (!v) {
        outc(o, '0');
        return;
    }
    while (v) {
        t[i++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (i)
        outc(o, t[--i]);
}
static void outdec(struct out *o, long long v)
{
    if (v < 0) {
        outc(o, '-');
        outudec(o, (unsigned long long)(-(v + 1)) + 1);
    } else
        outudec(o, (unsigned long long)v);
}
static void outhex(struct out *o, unsigned long long v, int upper, int width)
{
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char t[16];
    int i = 0;
    if (!v)
        t[i++] = '0';
    while (v) {
        t[i++] = dig[v & 15];
        v >>= 4;
    }
    while (i < width)
        t[i++] = '0';
    while (i)
        outc(o, t[--i]);
}
/* ---- fuller formatter: flags (-+ #0), width/precision incl. '*',
 * integer precision, %e/%g. JS-S0 fix: QuickJS formats floats and
 * dates through snprintf ("%+.*e", "%02d"), so the first-cut shim
 * formatter leaked format text into results. ---- */
static void outpad(struct out *o, char c, int n)
{
    while (n-- > 0)
        outc(o, c);
}
static void outuint_body(struct out *o, unsigned long long v, int base,
                         int upper, int prec)
{
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char t[24];
    int i = 0;
    if (!(v == 0 && prec == 0)) {
        if (!v)
            t[i++] = '0';
        while (v) {
            t[i++] = dig[v % (unsigned)base];
            v /= (unsigned)base;
        }
    }
    while (i < prec)
        t[i++] = '0';
    while (i)
        outc(o, t[--i]);
}
static int uint_len(unsigned long long v, int base, int prec)
{
    int n = 0;
    if (v == 0 && prec == 0)
        return 0;
    if (!v)
        n = 1;
    while (v) {
        n++;
        v /= (unsigned)base;
    }
    return n < prec ? prec : n;
}
static void outf_body(struct out *o, double v, int prec)
{
    if (prec < 0)
        prec = 6;
    double scale = 1;
    for (int i = 0; i < prec; i++)
        scale *= 10;
    double r = v * scale + 0.5;
    unsigned long long iv = (unsigned long long)r;
    unsigned long long ip = iv / (unsigned long long)scale;
    unsigned long long fp = iv % (unsigned long long)scale;
    outudec(o, ip);
    if (prec > 0) {
        outc(o, '.');
        char t[24];
        int i = 0;
        if (!fp)
            t[i++] = '0';
        while (fp) {
            t[i++] = (char)('0' + fp % 10);
            fp /= 10;
        }
        while (i < prec)
            t[i++] = '0';
        while (i)
            outc(o, t[--i]);
    }
}
static void oute_body(struct out *o, double v, int prec)
{
    if (prec < 0)
        prec = 6;
    int e = 0;
    if (v != 0) {
        while (v >= 10) {
            v /= 10;
            e++;
        }
        while (v < 1) {
            v *= 10;
            e--;
        }
    }
    outf_body(o, v, prec);
    outc(o, 'e');
    outc(o, e < 0 ? '-' : '+');
    if (e < 0)
        e = -e;
    if (e < 10)
        outc(o, '0');
    outudec(o, (unsigned long long)e);
}
static int vfmt(struct out *o, const char *fmt, va_list ap)
{
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            outc(o, *p);
            continue;
        }
        p++;
        int f_minus = 0, f_plus = 0, f_space = 0, f_zero = 0, f_hash = 0;
        for (;; p++) {
            if (*p == '-')
                f_minus = 1;
            else if (*p == '+')
                f_plus = 1;
            else if (*p == ' ')
                f_space = 1;
            else if (*p == '0')
                f_zero = 1;
            else if (*p == '#')
                f_hash = 1;
            else
                break;
        }
        int width = 0;
        if (*p == '*') {
            width = va_arg(ap, int);
            p++;
            if (width < 0) {
                f_minus = 1;
                width = -width;
            }
        } else
            while (*p >= '0' && *p <= '9') {
                width = width * 10 + (*p - '0');
                p++;
            }
        int prec = -1;
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') {
                prec = va_arg(ap, int);
                p++;
            } else
                while (*p >= '0' && *p <= '9') {
                    prec = prec * 10 + (*p - '0');
                    p++;
                }
        }
        int lng = 0;
        while (*p == 'l' || *p == 'z' || *p == 't' || *p == 'j') {
            if (*p == 'l')
                lng++;
            p++;
        }
        while (*p == 'h')
            p++;
        char conv = *p;
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' ||
            conv == 'X' || conv == 'p') {
            unsigned long long uv;
            long long sv = 0;
            int neg = 0;
            if (conv == 'd' || conv == 'i') {
                sv = lng ? va_arg(ap, long long) : va_arg(ap, int);
                neg = sv < 0;
                uv = neg ? (unsigned long long)(-(sv + 1)) + 1
                         : (unsigned long long)sv;
            } else if (conv == 'p') {
                uv = (unsigned long long)(uintptr_t)va_arg(ap, void *);
                f_hash = 1;
            } else
                uv = lng ? va_arg(ap, unsigned long long)
                         : va_arg(ap, unsigned int);
            int base = (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : 10;
            int blen = uint_len(uv, base, prec < 0 ? -1 : prec);
            if (prec >= 0 && blen < prec)
                blen = prec;
            if (uv == 0 && prec == 0)
                blen = 0;
            const char *sign = "";
            if (conv == 'd' || conv == 'i')
                sign = neg ? "-" : f_plus ? "+" : f_space ? " " : "";
            const char *pfx = "";
            if (f_hash && base == 16 && uv != 0)
                pfx = conv == 'X' ? "0X" : "0x";
            if (conv == 'p')
                pfx = "0x";
            int total = (int)strlen(sign) + (int)strlen(pfx) + blen;
            int zpad = f_zero && !f_minus && prec < 0;
            if (!f_minus && !zpad)
                outpad(o, ' ', width - total);
            outstr(o, sign);
            outstr(o, pfx);
            if (!f_minus && zpad)
                outpad(o, '0', width - total);
            outuint_body(o, uv, base, conv == 'X', prec);
            if (f_minus)
                outpad(o, ' ', width - total);
        } else if (conv == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            int sl = 0;
            while (s[sl] && (prec < 0 || sl < prec))
                sl++;
            if (!f_minus)
                outpad(o, ' ', width - sl);
            for (int i = 0; i < sl; i++)
                outc(o, s[i]);
            if (f_minus)
                outpad(o, ' ', width - sl);
        } else if (conv == 'c') {
            char c = (char)va_arg(ap, int);
            if (!f_minus)
                outpad(o, ' ', width - 1);
            outc(o, c);
            if (f_minus)
                outpad(o, ' ', width - 1);
        } else if (conv == 'f' || conv == 'e' || conv == 'g') {
            double v = va_arg(ap, double);
            if (v != v) {
                outstr(o, "nan");
                continue;
            }
            if (v < 0) {
                outc(o, '-');
                v = -v;
            } else if (f_plus)
                outc(o, '+');
            else if (f_space)
                outc(o, ' ');
            if (v > 1.8e308) {
                outstr(o, "inf");
                continue;
            }
            if (conv == 'f')
                outf_body(o, v, prec);
            else if (conv == 'e')
                oute_body(o, v, prec);
            else {
                /* %g: 6 sig digits default; %e style if exponent
                 * out of range, else %f style; trailing zeros not
                 * stripped (display-only path). */
                int pr = prec < 0 ? 6 : prec;
                if (v != 0 && (v >= 1e21 || v < 1e-4))
                    oute_body(o, v, pr - 1);
                else
                    outf_body(o, v, pr);
            }
        } else if (conv == '%')
            outc(o, '%');
        else if (conv == 0) {
            p--;
        } else {
            outc(o, '%');
            outc(o, conv);
        }
    }
    return (int)o->n;
}
int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap)
{
    struct out o = {buf, cap, 0, 0};
    int r = vfmt(&o, fmt, ap);
    if (cap)
        buf[o.n < cap ? o.n : cap - 1] = 0;
    return r;
}
int snprintf(char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return r;
}
int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, (size_t)-1, fmt, ap);
    va_end(ap);
    return r;
}
int printf(const char *fmt, ...)
{
    struct out o = {0, 0, 0, 1};
    va_list ap;
    va_start(ap, fmt);
    int r = vfmt(&o, fmt, ap);
    va_end(ap);
    return r;
}
int fprintf(void *fp, const char *fmt, ...)
{
    (void)fp;
    struct out o = {0, 0, 0, 1};
    va_list ap;
    va_start(ap, fmt);
    int r = vfmt(&o, fmt, ap);
    va_end(ap);
    return r;
}
int putchar(int c)
{
    sh_putc((char)c);
    return c;
}

/* ---------------- misc libc ---------------- */
void abort(void)
{
    sh_puts("\r\n[SHIM] abort()\r\n");
    for (;;)
        __asm__ volatile("wfe");
}
double strtod(const char *s, char **end)
{
    while (*s == ' ' || *s == '\t' || *s == '\n')
        s++;
    int neg = 0;
    if (*s == '-') {
        neg = 1;
        s++;
    } else if (*s == '+')
        s++;
    double v = 0;
    int any = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s++ - '0');
        any = 1;
    }
    if (*s == '.') {
        s++;
        double scale = 0.1;
        while (*s >= '0' && *s <= '9') {
            v += (*s++ - '0') * scale;
            scale *= 0.1;
            any = 1;
        }
    }
    if (any && (*s == 'e' || *s == 'E')) {
        const char *save = s;
        s++;
        int eneg = 0, e = 0, eany = 0;
        if (*s == '-') {
            eneg = 1;
            s++;
        } else if (*s == '+')
            s++;
        while (*s >= '0' && *s <= '9') {
            e = e * 10 + (*s++ - '0');
            eany = 1;
        }
        if (eany) {
            double m = 1;
            for (int i = 0; i < e; i++)
                m *= 10;
            v = eneg ? v / m : v * m;
        } else
            s = save;
    }
    if (end)
        *end = (char *)s;
    return neg ? -v : v;
}
struct timeval {
    long tv_sec;
    long tv_usec;
};
/* provided by ui.c: milliseconds since the unix epoch
 * (TIME-S1 base + counter), the guest's real wall clock */
extern unsigned long long js_host_epoch_ms(void);
int gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    if (tv) {
        unsigned long long ms = js_host_epoch_ms();
        tv->tv_sec = (long)(ms / 1000);
        tv->tv_usec = (long)(ms % 1000) * 1000;
    }
    return 0;
}
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday,
        tm_isdst;
    long tm_gmtoff;
    const char *tm_zone;
};
static struct tm *civil(const long *tp, struct tm *out)
{
    long t = *tp;
    long days = t / 86400, rem = t % 86400;
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    out->tm_hour = (int)(rem / 3600);
    out->tm_min = (int)(rem % 3600 / 60);
    out->tm_sec = (int)(rem % 60);
    out->tm_wday = (int)((days + 4) % 7); /* 1970-01-01 = Thursday */
    if (out->tm_wday < 0)
        out->tm_wday += 7;
    /* Hinnant civil_from_days */
    long z = days + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = (long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2);
    out->tm_mday = (int)d;
    out->tm_mon = (int)m - 1;
    out->tm_year = (int)(y - 1900);
    /* yday: days since Jan 1 (leap rule on the civil year) */
    static const int mdays[12] = {31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31};
    int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    int yd = 0;
    for (int i = 0; i < out->tm_mon; i++)
        yd += mdays[i] + (i == 1 && leap);
    out->tm_yday = yd + out->tm_mday - 1;
    out->tm_isdst = 0;
    out->tm_gmtoff = 0;
    out->tm_zone = "UTC";
    return out;
}
struct tm *gmtime_r(const long *tp, struct tm *out) { return civil(tp, out); }
struct tm *localtime_r(const long *tp, struct tm *out)
{
    return civil(tp, out);
}
int fesetround(int mode)
{
    (void)mode;
    return 0;
}
/* musl keeps sqrt/lrint in per-arch assembly, so the qjsm subset has
 * neither (the desktop shim supplies the same glue on x86). On
 * aarch64 both are single hardware instructions. */
double sqrt(double x)
{
    double r;
    __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}
long lrint(double x)
{
    double d;
    long r;
    __asm__("frintx %d0, %d1" : "=w"(d) : "w"(x));
    __asm__("fcvtzs %x0, %d1" : "=r"(r) : "w"(d));
    return r;
}
