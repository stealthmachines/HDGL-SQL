/*
 * hdgl_sql.c  —  HDGL-SQL v0.5: SQLite-style front end on the strand store
 *
 * Plain C, no third-party code. Tokenizer -> recursive-descent parser ->
 * small planner (index probes, hash joins) -> row loop over the store's
 * in-memory phi index. See include/hdgl_sql.h for the dialect.
 */
#define _POSIX_C_SOURCE 200809L

#include "hdgl_sql.h"
#include "zchg_lattice.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ============================================================================
 * Arena (per statement / per row scratch memory)
 * ============================================================================ */

typedef struct ablk { struct ablk *next; size_t used, cap; char data[]; } ablk;
typedef struct { ablk *head; } arena;

static void *ar_alloc(arena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!a->head || a->head->used + n > a->head->cap) {
        size_t cap = n > 65536 ? n : 65536;
        ablk *b = (ablk *)malloc(sizeof(ablk) + cap);
        if (!b) { fprintf(stderr, "[HDGL-sql] out of memory\n"); abort(); }
        b->next = a->head; b->used = 0; b->cap = cap; a->head = b;
    }
    void *p = a->head->data + a->head->used;
    a->head->used += n;
    return p;
}
static void ar_reset(arena *a) {
    while (a->head && a->head->next) { ablk *n = a->head->next; free(a->head); a->head = n; }
    if (a->head) a->head->used = 0;
}
static void ar_free(arena *a) {
    while (a->head) { ablk *n = a->head->next; free(a->head); a->head = n; }
}
static char *ar_strndup(arena *a, const char *s, size_t n) {
    char *p = (char *)ar_alloc(a, n + 1);
    memcpy(p, s, n); p[n] = '\0';
    return p;
}
static void *ar_zalloc(arena *a, size_t n) { void *p = ar_alloc(a, n); memset(p, 0, n); return p; }

/* growable string */
typedef struct { char *s; size_t n, cap; } sbuf;
static void sb_grow(sbuf *b, size_t n);
static inline void sb_putn(sbuf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) sb_grow(b, n);
    memcpy(b->s + b->n, s, n); b->n += n; b->s[b->n] = '\0';
}
static void sb_grow(sbuf *b, size_t n) {
    {
        size_t c = b->cap ? b->cap * 2 : 128;
        while (c < b->n + n + 1) c *= 2;
        char *p = (char *)realloc(b->s, c);
        if (!p) { fprintf(stderr, "[HDGL-sql] out of memory\n"); abort(); }
        b->s = p; b->cap = c;
    }
}
static void sb_puts(sbuf *b, const char *s) { sb_putn(b, s, strlen(s)); }
static void sb_printf(sbuf *b, const char *fmt, ...) {
    char tmp[512]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap); va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { sb_putn(b, tmp, (size_t)n); return; }
    char *big = (char *)malloc((size_t)n + 1);
    if (!big) return;
    va_start(ap, fmt); vsnprintf(big, (size_t)n + 1, fmt, ap); va_end(ap);
    sb_putn(b, big, (size_t)n); free(big);
}

static char *xstrdup(const char *s) { size_t n = strlen(s); char *p = (char *)malloc(n + 1); if (p) memcpy(p, s, n + 1); return p; }

/* ============================================================================
 * Values
 * ============================================================================ */

enum { T_NULL, T_INT, T_REAL, T_TEXT, T_BIG };
typedef struct val_ { int t; union { long long i; double r; size_t n; }; const char *s; } val;

static val v_null(void) { val v; memset(&v, 0, sizeof v); return v; }
static val v_int(long long i) { val v = v_null(); v.t = T_INT; v.i = i; return v; }
static val v_real(double r) { val v = v_null(); v.t = T_REAL; v.r = r; return v; }
static val v_text(const char *s, size_t n) { val v = v_null(); v.t = T_TEXT; v.s = s; v.n = n; return v; }


/* ============================================================================
 * Exact integers past 64 bits
 *
 * An integer stays a plain 64-bit T_INT while it fits. When a carry leaves
 * the 64 bits, the value widens to T_BIG: two's complement 64-bit limbs,
 * least significant first, the fewest limbs that hold it (s = the limb
 * bytes, n = 8 x limbs; they are read with memcpy, so they can sit at any
 * byte). The exact range is |v| < 2^4095 (64 limbs); past that an operation
 * is an error ("integer overflow"), never a silent wrap.
 *
 * Nothing converts on the way: adds and subtracts are add-with-carry chains,
 * multiply is shift-and-add, divide is shift-and-subtract. A value turns into
 * decimal only when it is shown or written to a row (double dabble: shifts
 * and adds), and into a float only when a REAL is asked for (AVG, TOTAL, a
 * REAL operand or column).
 * ============================================================================ */

#define BW   66                 /* working limbs: room for one carry past 4096 bits */
#define BLIM 64                 /* stored limbs at most */
#define BDIG 1240               /* decimal text of any stored value fits */

/* A working number is BW limbs, sign-extended all the way up; the loops run
 * only over the limbs in use (n) and fill the rest with the sign. */
static uint64_t sgn_of(uint64_t top) { return (top >> 63) ? ~0ULL : 0; }
static int bw_neg_p(const uint64_t *x) { return (int)(x[BW - 1] >> 63); }
static void bw_fill(uint64_t *x, int n) { uint64_t f = sgn_of(x[n - 1]); for (int i = n; i < BW; i++) x[i] = f; }
static void bw_i64(uint64_t *x, long long v) { x[0] = (uint64_t)v; bw_fill(x, 1); }
/* T_INT or T_BIG into a working number -> the limbs in use */
static int bw_load(uint64_t *x, val v) {
    if (v.t != T_BIG) { bw_i64(x, v.i); return 1; }
    int nl = (int)(v.n / 8);
    memcpy(x, v.s, v.n);
    bw_fill(x, nl);
    return nl;
}
/* r = a + b + cin over the first n limbs, -> carry out */
static unsigned bw_adc(uint64_t *r, const uint64_t *a, const uint64_t *b, int n, unsigned c) {
    for (int i = 0; i < n; i++) {
        uint64_t s = a[i] + c;
        unsigned c1 = s < c;
        s += b[i];
        c = c1 | (s < b[i]);
        r[i] = s;
    }
    return c;
}
static int bw_room(int na, int nb) { int n = (na > nb ? na : nb) + 1; return n > BW ? BW : n; }
static int bw_add(uint64_t *r, const uint64_t *a, const uint64_t *b, int n) { bw_adc(r, a, b, n, 0); bw_fill(r, n); return n; }
static int bw_sub(uint64_t *r, const uint64_t *a, const uint64_t *b, int n) {
    uint64_t nb[BW];
    for (int i = 0; i < n; i++) nb[i] = ~b[i];
    bw_adc(r, a, nb, n, 1); bw_fill(r, n);
    return n;
}
static void bw_negate_n(uint64_t *x, int n) {   /* over n limbs; the caller fills */
    unsigned c = 1;
    for (int i = 0; i < n; i++) { uint64_t s = ~x[i] + c; c = c && s == 0; x[i] = s; }
}
static void bw_negate(uint64_t *x) { bw_negate_n(x, BW); }
static int bw_cmp(const uint64_t *a, const uint64_t *b, int n) {
    int na = bw_neg_p(a), nb = bw_neg_p(b);
    if (na != nb) return na ? -1 : 1;
    for (int i = n - 1; i >= 0; i--) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
/* bit length of a magnitude in its first n limbs */
static int bw_bits(const uint64_t *x, int n) {
    for (int i = n - 1; i >= 0; i--) if (x[i]) return i * 64 + 64 - __builtin_clzll(x[i]);
    return 0;
}
/* limbs that hold x (sign included), looking down from limb n; 1 = it fits in 64 bits */
static int bw_len(const uint64_t *x, int n) {
    uint64_t f = sgn_of(x[BW - 1]);
    while (n > 1 && x[n - 1] == f && (x[n - 2] >> 63) == (f & 1)) n--;
    return n;
}
/* the stored range: |x| < 2^4095 */
static int bw_in_range(const uint64_t *x, int n) {
    int nl = bw_len(x, n);
    if (nl < BLIM) return 1;
    if (nl > BLIM) return 0;
    if (x[BLIM - 1] != 0x8000000000000000ULL) return 1;
    for (int i = 0; i < BLIM - 1; i++) if (x[i]) return 1;
    return 0;                                   /* exactly -2^4095 */
}
/* a working number as a value: T_INT when it fits, else T_BIG in the arena;
 * *ovf set (and NULL returned) past the range */
static val bw_val(arena *a, const uint64_t *x, int n, int *ovf) {
    int nl = bw_len(x, n);
    if (nl == 1) return v_int((long long)x[0]);
    if (!bw_in_range(x, nl)) { *ovf = 1; return v_null(); }
    char *p = (char *)ar_alloc(a, (size_t)nl * 8 + 1);
    memcpy(p, x, (size_t)nl * 8); p[nl * 8] = '\0';
    val v = v_null(); v.t = T_BIG; v.s = p; v.n = (size_t)nl * 8;
    return v;
}
/* |x| from its first n limbs (n limbs hold the magnitude), zero above */
static void bw_abs(uint64_t *m, const uint64_t *x, int n) {
    memcpy(m, x, sizeof(uint64_t) * (size_t)n);
    if (bw_neg_p(x)) bw_negate_n(m, n);
    memset(m + n, 0, sizeof(uint64_t) * (size_t)(BW - n));
}

/* r = a * b by shift-and-add on the magnitudes (no multiply instruction);
 * -1 when the product is past the range. -> the limbs in use */
static int bw_mul(uint64_t *r, const uint64_t *a, int na, const uint64_t *b, int nb) {
    uint64_t A[BW], B[BW];
    bw_abs(A, a, na); bw_abs(B, b, nb);
    int la = bw_bits(A, na), lb = bw_bits(B, nb);
    memset(r, 0, sizeof(uint64_t) * BW);
    if (!la || !lb) return 1;
    if (la + lb > 4097) return -1;              /* product >= 2^(la+lb-2) >= 2^4095 */
    const uint64_t *L = A, *S = B;              /* add the longer one, walk the bits of the shorter */
    if (lb > la) { L = B; S = A; int t = la; la = lb; lb = t; }
    int n = (la + lb + 63) / 64 + 1;            /* the product's limbs, one spare */
    if (n > BW) n = BW;
    for (int i = lb - 1; i >= 0; i--) {         /* from the top bit: double, then add */
        bw_adc(r, r, r, n, 0);
        if ((S[i / 64] >> (i % 64)) & 1) bw_adc(r, r, L, n, 0);
    }
    if (bw_neg_p(a) != bw_neg_p(b)) { bw_negate_n(r, n); bw_fill(r, n); }
    return n;
}
/* q = a / b, m = a % b (b != 0): truncated toward zero, the remainder takes
 * the dividend's sign (as C and SQLite do); shift-and-subtract */
static void bw_divmod(uint64_t *q, uint64_t *m, const uint64_t *a, int na, const uint64_t *b, int nb) {
    uint64_t A[BW], B[BW], R[BW], nbv[BW];
    bw_abs(A, a, na); bw_abs(B, b, nb);
    memset(q, 0, sizeof(uint64_t) * BW); memset(R, 0, sizeof R);
    int la = bw_bits(A, na), lb = bw_bits(B, nb);
    int n = (lb + 63) / 64 + 1;                 /* the remainder stays below 2B */
    if (n > BW) n = BW;
    for (int i = 0; i < n; i++) nbv[i] = ~B[i];
    for (int i = la - 1; i >= 0; i--) {
        bw_adc(R, R, R, n, (unsigned)((A[i / 64] >> (i % 64)) & 1));
        uint64_t t[BW];
        if (bw_adc(t, R, nbv, n, 1)) {          /* no borrow: R >= B */
            memcpy(R, t, sizeof(uint64_t) * (size_t)n);
            q[i / 64] |= 1ULL << (i % 64);
        }
    }
    for (int i = n; i < BW; i++) R[i] = 0;
    memcpy(m, R, sizeof R);
    if (bw_neg_p(a) != bw_neg_p(b)) bw_negate(q);
    if (bw_neg_p(a)) bw_negate(m);
}
/* decimal digits (an optional sign first, then digits only) into a working
 * number: x*10 + d as (x<<3) + (x<<1) + d. -1 past the range. */
static int bw_from_dec(uint64_t *x, const char *s, size_t n) {
    int neg = 0;
    if (n && (*s == '-' || *s == '+')) { neg = *s == '-'; s++; n--; }
    while (n && *s == '0') { s++; n--; }
    memset(x, 0, sizeof(uint64_t) * BW);
    if (n > 1233) return -1;
    int used = 1;
    for (size_t k = 0; k < n; k++) {
        uint64_t t2[BW], t8[BW];
        int u = used + 1; if (u > BW) u = BW;
        bw_adc(t2, x, x, u, 0);                 /* 2x */
        bw_adc(t8, t2, t2, u, 0);               /* 4x */
        bw_adc(t8, t8, t8, u, 0);               /* 8x */
        unsigned c = bw_adc(x, t8, t2, u, 0);
        (void)c;
        uint64_t d = (uint64_t)(s[k] - '0');    /* + d, the carry rippling up */
        for (int i = 0; i < u && d; i++) { x[i] += d; d = x[i] < d; }
        if (x[used] && used < BW - 1) used++;
    }
    if (neg) bw_negate(x);
    return bw_in_range(x, BW) ? 0 : -1;
}
/* a working number as decimal text (double dabble: shift the binary in from
 * the top, add 3 to every BCD digit >= 5 before each shift). out >= BDIG. */
static size_t bw_to_dec(const uint64_t *x, int n, char *out) {
    uint64_t M[BW];
    bw_abs(M, x, n);
    int nb = bw_bits(M, n);
    size_t k = 0;
    if (bw_neg_p(x)) out[k++] = '-';
    if (!nb) { out[k++] = '0'; out[k] = '\0'; return k; }
    uint64_t bcd[80];                           /* 16 digits a word, 1280 digits */
    int used = 1;
    memset(bcd, 0, sizeof bcd);
    for (int i = nb - 1; i >= 0; i--) {
        uint64_t cin = (M[i / 64] >> (i % 64)) & 1;
        for (int w = 0; w < used; w++) {
            uint64_t v = bcd[w];
            uint64_t ge5 = (v + 0x3333333333333333ULL) & 0x8888888888888888ULL;  /* nibble + 3 >= 8 */
            v += (ge5 >> 2) | (ge5 >> 3);                                       /* + 3 there */
            uint64_t co = v >> 63;
            bcd[w] = (v << 1) | cin;
            cin = co;
        }
        if (cin) bcd[used++] = cin;
    }
    int w = used - 1, nib = 15;
    while (nib > 0 && !((bcd[w] >> (nib * 4)) & 15)) nib--;
    for (; w >= 0; w--, nib = 15)
        for (; nib >= 0; nib--) out[k++] = (char)('0' + ((bcd[w] >> (nib * 4)) & 15));
    out[k] = '\0';
    return k;
}
/* to the nearest double (ties to even), only when a REAL is asked for */
static double bw_to_double(const uint64_t *x, int n) {
    uint64_t M[BW];
    bw_abs(M, x, n);
    int nb = bw_bits(M, n);
    double d;
    if (nb <= 64) d = (double)M[0];
    else {
        int sh = nb - 64;                       /* the top 64 bits, the rest folded into a sticky bit */
        uint64_t u = M[sh / 64] >> (sh % 64);
        if (sh % 64) u |= M[sh / 64 + 1] << (64 - sh % 64);
        int sticky = (M[sh / 64] & ((1ULL << (sh % 64)) - 1)) != 0;
        for (int i = 0; i < sh / 64 && !sticky; i++) if (M[i]) sticky = 1;
        d = ldexp((double)(u | (uint64_t)sticky), sh);
    }
    return bw_neg_p(x) ? -d : d;
}
/* a finite double's integer part (toward zero) into a working number; -1 past the range */
static int bw_from_double(uint64_t *x, double d) {
    if (!isfinite(d)) return -1;
    d = trunc(d);
    if (fabs(d) < 9223372036854775808.0) { bw_i64(x, (long long)d); return 0; }
    int e; double m = frexp(fabs(d), &e);      /* |d| = m * 2^e, e > 63 */
    if (e > 4095) return -1;
    uint64_t u = (uint64_t)ldexp(m, 64);        /* exact: 53 bits */
    memset(x, 0, sizeof(uint64_t) * BW);
    int sh = e - 64;
    x[sh / 64] = u << (sh % 64);
    if (sh % 64) x[sh / 64 + 1] = u >> (64 - sh % 64);
    if (d < 0) bw_negate(x);
    return bw_in_range(x, BW) ? 0 : -1;
}
static double big_num(val v) { uint64_t x[BW]; int n = bw_load(x, v); return bw_to_double(x, n); }
static int v_isint(val v) { return v.t == T_INT || v.t == T_BIG; }

/* Does the whole text read as a number? 1 = a 64-bit integer, 2 = real,
 * 3 = an integer past 64 bits inside the exact range (*od = its nearest
 * double; text_big gives the limbs), 0 = no */
static int text_num(const char *s, size_t n, long long *oi, double *od) {
    while (n && isspace((unsigned char)*s)) { s++; n--; }
    while (n && isspace((unsigned char)s[n - 1])) n--;
    if (n == 0) return 0;
    size_t k = (*s == '-' || *s == '+') ? 1 : 0;
    if (k < n) {
        size_t j = k;
        while (j < n && (unsigned)(s[j] - '0') < 10) j++;
        if (j == n) {                                   /* digits only: an integer */
            int neg = *s == '-';
            while (k < n - 1 && s[k] == '0') k++;
            if (n - k <= 19) {
                unsigned long long u = 0;
                for (size_t q = k; q < n; q++) u = (u << 3) + (u << 1) + (unsigned)(s[q] - '0');
                if (u <= (neg ? 9223372036854775808ULL : 9223372036854775807ULL)) {
                    long long i = neg ? (long long)(0ULL - u) : (long long)u;
                    *oi = i; *od = (double)i; return 1;
                }
            }
            uint64_t x[BW];
            if (bw_from_dec(x, s, n)) return 0;         /* past 4096 bits: not a number held here */
            *oi = 0; *od = bw_to_double(x, BW); return 3;
        }
    }
    char buf[64];
    if (n >= sizeof buf) return 0;
    memcpy(buf, s, n); buf[n] = '\0';
    char *e;
    double d = strtod(buf, &e);
    if (*e == '\0' && e != buf && isfinite(d)) { *od = d; *oi = (long long)d; return 2; }
    return 0;
}
/* the limbs of a text text_num called 3 */
static void text_big(const char *s, size_t n, uint64_t *x) {
    while (n && isspace((unsigned char)*s)) { s++; n--; }
    while (n && isspace((unsigned char)s[n - 1])) n--;
    bw_from_dec(x, s, n);
}
static val text_bigval(arena *a, const char *s, size_t n) { uint64_t x[BW]; int o = 0; text_big(s, n, x); return bw_val(a, x, BW, &o); }
/* a T_BIG that reads a caller's buffer (BLIM*8 bytes): for keys and compares */
static val big_view(const uint64_t *x, char *buf) {
    int nl = bw_len(x, BW);
    if (nl == 1) return v_int((long long)x[0]);
    memcpy(buf, x, (size_t)nl * 8);
    val v = v_null(); v.t = T_BIG; v.s = buf; v.n = (size_t)nl * 8;
    return v;
}
static int big_neg_p(val v) { return ((const signed char *)v.s)[v.n - 1] < 0; }
static val v_negate(arena *a, val v) {
    if (v.t == T_INT && v.i != (-9223372036854775807LL - 1)) return v_int(-v.i);
    uint64_t x[BW]; int o = 0;
    int n = bw_load(x, v) + 1;                          /* -x can need one limb more */
    if (n > BW) n = BW;
    bw_negate_n(x, n); bw_fill(x, n);
    return bw_val(a, x, n, &o);                         /* the range is symmetric: never past it */
}
/* exact order of an integer past 64 bits and a double */
static int big_real_cmp(val b, double r) {
    if (isnan(r)) return 0;
    double x = big_num(b);
    if (x != r) return x < r ? -1 : 1;
    uint64_t A[BW], R[BW];
    bw_load(A, b);
    if (bw_from_double(R, r)) return r > 0 ? -1 : 1;    /* r is past the range */
    return bw_cmp(A, R, BW);
}

static double v_num(val v) {
    long long i; double d;
    switch (v.t) {
    case T_INT: return (double)v.i;
    case T_REAL: return v.r;
    case T_BIG: return big_num(v);
    case T_TEXT: if (text_num(v.s, v.n, &i, &d)) return d; return 0.0;
    default: return 0.0;
    }
}
static int v_isnum(val v) { return v.t == T_INT || v.t == T_REAL || v.t == T_BIG; }
static int v_truthy(val v) {
    if (v.t == T_NULL) return 0;
    if (v.t == T_INT) return v.i != 0;
    if (v.t == T_BIG) return 1;                 /* never zero: zero is a T_INT */
    return v_num(v) != 0.0;
}

/* integer to decimal without printf (hot in key building) */
static const char DIG2[201] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";
static size_t fmt_int(char *out, long long v) {
    unsigned long long u = v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v;
    size_t k = 0;
    if (v < 0) out[k++] = '-';
    /* digit count, then fill from the right two digits at a time */
    size_t nd = 1;
    for (unsigned long long t = u; t >= 10; t /= 10) nd++;
    char *e = out + k + nd;
    *e = '\0';
    while (u >= 100) { unsigned r = (unsigned)(u % 100); u /= 100; *--e = DIG2[2 * r + 1]; *--e = DIG2[2 * r]; }
    if (u >= 10) { *--e = DIG2[2 * u + 1]; *--e = DIG2[2 * u]; } else *--e = (char)('0' + u);
    return k + nd;
}

/* The exact text snprintf("%.17g") gives, without printf, for the doubles
 * whose binary value is a short decimal (a * 2^k an integer, k <= 10, at most
 * 17 significant digits, 1e-4 <= |d| < 1e17): there the 17-digit rounding is
 * exact, so the output is the value's own decimal digits. Other values use
 * snprintf. Checked against snprintf on 20M random doubles. */
static size_t fmt_g17(char *out, size_t cap, double d) {
    double a = fabs(d);
    if (a >= 1e-4 && a < 1e17) {
        for (int k = 0; k <= 10; k++) {
            double t = ldexp(a, k);
            if (t >= 9.0e15) break;
            unsigned long long ti = (unsigned long long)t;
            if ((double)ti != t) continue;
            unsigned __int128 N = (unsigned __int128)ti;
            for (int j = 0; j < k; j++) N *= 5;          /* value = N / 10^k */
            char dg[48]; int L = 0;
            do { dg[L++] = (char)('0' + (int)(N % 10)); N /= 10; } while (N);
            /* dg is little end first; strip trailing fraction zeros */
            int kk = k, lo = 0;
            while (kk > 0 && dg[lo] == '0') { lo++; kk--; }
            /* significant digits: from the leading digit down to dg[lo] (or the units digit) */
            int lead = L - 1;
            int last_sig = lo; while (last_sig < L - 1 && dg[last_sig] == '0') last_sig++;
            if (lead - last_sig + 1 > 17) break;
            size_t n = 0;
            if (signbit(d)) out[n++] = '-';
            if (L - k > 0) { for (int i = L - 1; i >= k; i--) out[n++] = dg[i]; }
            else out[n++] = '0';
            if (kk > 0) {
                out[n++] = '.';
                for (int i = k - 1; i >= lo; i--) out[n++] = i < L ? dg[i] : '0';
            }
            out[n] = '\0';
            if (n < cap) return n;
            break;
        }
    }
    snprintf(out, cap, "%.17g", d);
    return strlen(out);
}

static void fmt_real(char *out, size_t cap, double r) {
    if (isnan(r)) { snprintf(out, cap, "NaN"); return; }
    if (isinf(r)) { snprintf(out, cap, r > 0 ? "Inf" : "-Inf"); return; }
    snprintf(out, cap, "%.15g", r);
    if (!strpbrk(out, ".eE")) { size_t l = strlen(out); if (l + 2 < cap) { out[l] = '.'; out[l + 1] = '0'; out[l + 2] = '\0'; } }
}

/* text form in arena; NULL stays NULL */
static const char *v_str(arena *a, val v, size_t *len) {
    char tmp[64];
    switch (v.t) {
    case T_NULL: if (len) *len = 0; return NULL;
    case T_INT: { size_t l = fmt_int(tmp, v.i); if (len) *len = l; return ar_strndup(a, tmp, l); }
    case T_BIG: { char dg[BDIG]; uint64_t x[BW]; int n = bw_load(x, v); size_t l = bw_to_dec(x, n, dg); if (len) *len = l; return ar_strndup(a, dg, l); }
    case T_REAL: fmt_real(tmp, sizeof tmp, v.r); break;
    default:
        if (len) *len = v.n;
        if (!v.s) return "";
        if (v.s[v.n] != '\0') return ar_strndup(a, v.s, v.n);   /* a slice (SUBSTR): terminate it */
        return v.s;
    }
    size_t l = strlen(tmp);
    if (len) *len = l;
    return ar_strndup(a, tmp, l);
}

/* order: NULL < numbers < text ; strict (ORDER BY, MIN/MAX) */
static int v_cmp(val a, val b) {
    int ca = a.t == T_NULL ? 0 : v_isnum(a) ? 1 : 2;
    int cb = b.t == T_NULL ? 0 : v_isnum(b) ? 1 : 2;
    if (ca != cb) return ca < cb ? -1 : 1;
    if (ca == 0) return 0;
    if (ca == 1) {
        if (a.t == T_INT && b.t == T_INT) return a.i < b.i ? -1 : a.i > b.i;
        if (v_isint(a) && v_isint(b)) { uint64_t x[BW], y[BW]; int n1 = bw_load(x, a), n2 = bw_load(y, b); return bw_cmp(x, y, n1 > n2 ? n1 : n2); }
        if (a.t == T_BIG) return big_real_cmp(a, b.r);
        if (b.t == T_BIG) return -big_real_cmp(b, a.r);
        double x = v_num(a), y = v_num(b);
        return x < y ? -1 : x > y;
    }
    size_t m = a.n < b.n ? a.n : b.n;
    int c = memcmp(a.s, b.s, m);
    if (c) return c < 0 ? -1 : 1;
    return a.n < b.n ? -1 : a.n > b.n;
}
/* comparison operators: a number meets numeric-looking text as a number */
static int v_cmp_aff(val a, val b) {
    long long i; double d;
    uint64_t x[BW]; char lb[BLIM * 8];
    val *t = NULL;
    if (v_isnum(a) && b.t == T_TEXT) t = &b;
    else if (v_isnum(b) && a.t == T_TEXT) t = &a;
    if (t) {
        int k = text_num(t->s, t->n, &i, &d);
        if (k == 1) *t = v_int(i);
        else if (k == 2) *t = v_real(d);
        else if (k == 3) { text_big(t->s, t->n, x); *t = big_view(x, lb); }
    }
    return v_cmp(a, b);
}

/* malloc'd copy (for values that must outlive the row arena) */
static val v_keep(val v) {
    if (v.t == T_TEXT || v.t == T_BIG) {
        char *p = (char *)malloc(v.n + 1);
        if (!p) abort();
        memcpy(p, v.s, v.n); p[v.n] = '\0';
        v.s = p;
    }
    return v;
}
static void v_drop(val *v) { if (v->t == T_TEXT || v->t == T_BIG) free((void *)v->s); *v = v_null(); }

/* canonical key for hashing (join: numeric-looking text joins numbers) */
static void v_canon(sbuf *b, val v, int affinity) {
    long long i; double d;
    uint64_t x[BW]; char lb[BLIM * 8];
    if (v.t == T_TEXT && affinity) {
        int k = text_num(v.s, v.n, &i, &d);
        if (k == 1) v = v_int(i); else if (k == 2) v = v_real(d);
        else if (k == 3) { text_big(v.s, v.n, x); v = big_view(x, lb); }
    }
    if (v.t == T_REAL && v.r == floor(v.r) && isfinite(v.r)) {      /* a whole REAL keys as the integer it equals */
        if (fabs(v.r) < 9223372036854775808.0) v = v_int((long long)v.r);
        else if (!bw_from_double(x, v.r)) v = big_view(x, lb);
    }
    switch (v.t) {
    case T_NULL: sb_putn(b, "N", 2); break;
    case T_INT: { char t[9]; t[0] = 'i'; memcpy(t + 1, &v.i, 8); sb_putn(b, t, 9); break; }   /* equality-only key: raw bytes */
    case T_BIG: sb_putn(b, "b", 1); sb_putn(b, v.s, v.n); break;     /* fewest limbs: one form per value */
    case T_REAL: { char t[9]; t[0] = 'r'; memcpy(t + 1, &v.r, 8); sb_putn(b, t, 9); break; }
    default: sb_putn(b, "t", 1); sb_putn(b, v.s, v.n); sb_putn(b, "", 1); break;
    }
}

/* ============================================================================
 * JSON (flat objects; nested values are kept as their raw text)
 * ============================================================================ */

typedef struct { const char *k; val v; } jfield;
typedef struct { jfield *f; int n; } jobj;

static void json_ws(const char **p, const char *e) { while (*p < e && isspace((unsigned char)**p)) (*p)++; }

static void utf8_put(char **o, unsigned cp) {
    char *q = *o;
    if (cp < 0x80) *q++ = (char)cp;
    else if (cp < 0x800) { *q++ = (char)(0xC0 | (cp >> 6)); *q++ = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { *q++ = (char)(0xE0 | (cp >> 12)); *q++ = (char)(0x80 | ((cp >> 6) & 0x3F)); *q++ = (char)(0x80 | (cp & 0x3F)); }
    else { *q++ = (char)(0xF0 | (cp >> 18)); *q++ = (char)(0x80 | ((cp >> 12) & 0x3F)); *q++ = (char)(0x80 | ((cp >> 6) & 0x3F)); *q++ = (char)(0x80 | (cp & 0x3F)); }
    *o = q;
}
static int hex4(const char *p, const char *e, unsigned *out) {
    if (e - p < 4) return -1;
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
        char c = p[k]; v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return -1;
    }
    *out = v; return 0;
}
static int json_str(arena *a, const char **pp, const char *e, const char **out, size_t *olen) {
    const char *p = *pp;
    if (p >= e || *p != '"') return -1;
    p++;
    char *buf = (char *)ar_alloc(a, (size_t)(e - p) + 1), *o = buf;
    while (p < e && *p != '"') {
        if (*p == '\\' && p + 1 < e) {
            p++;
            switch (*p) {
            case 'n': *o++ = '\n'; break; case 't': *o++ = '\t'; break;
            case 'r': *o++ = '\r'; break; case 'b': *o++ = '\b'; break;
            case 'f': *o++ = '\f'; break;
            case 'u': {
                unsigned cp;
                if (hex4(p + 1, e, &cp)) return -1;
                p += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && p + 6 < e && p[1] == '\\' && p[2] == 'u') {
                    unsigned lo;
                    if (!hex4(p + 3, e, &lo) && lo >= 0xDC00 && lo < 0xE000) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); p += 6;
                    }
                }
                utf8_put(&o, cp);
                break;
            }
            default: *o++ = *p; break;
            }
            p++;
        } else *o++ = *p++;
    }
    if (p >= e) return -1;
    *o = '\0';
    *out = buf; *olen = (size_t)(o - buf);
    *pp = p + 1;
    return 0;
}
static int json_skip_nested(const char **pp, const char *e) {
    int depth = 0; const char *p = *pp;
    while (p < e) {
        char c = *p;
        if (c == '"') { p++; while (p < e && *p != '"') { if (*p == '\\') p++; p++; } if (p >= e) return -1; }
        else if (c == '{' || c == '[') depth++;
        else if (c == '}' || c == ']') { depth--; if (depth == 0) { *pp = p + 1; return 0; } }
        p++;
    }
    return -1;
}
static int json_parse(arena *a, const char *s, size_t n, jobj *out) {
    out->f = NULL; out->n = 0;
    if (!s) return -1;
    const char *p = s, *e = s + n;
    json_ws(&p, e);
    if (p >= e || *p != '{') return -1;
    p++;
    int cap = 8;
    out->f = (jfield *)ar_alloc(a, sizeof(jfield) * (size_t)cap);
    json_ws(&p, e);
    if (p < e && *p == '}') return 0;
    for (;;) {
        json_ws(&p, e);
        const char *k; size_t kl;
        if (json_str(a, &p, e, &k, &kl)) return -1;
        json_ws(&p, e);
        if (p >= e || *p != ':') return -1;
        p++; json_ws(&p, e);
        if (p >= e) return -1;
        val v = v_null();
        if (*p == '"') {
            const char *sv; size_t sl;
            if (json_str(a, &p, e, &sv, &sl)) return -1;
            v = v_text(sv, sl);
        } else if (*p == '{' || *p == '[') {
            const char *st = p;
            if (json_skip_nested(&p, e)) return -1;
            v = v_text(st, (size_t)(p - st));
        } else if (e - p >= 4 && !memcmp(p, "null", 4)) { p += 4; }
        else if (e - p >= 4 && !memcmp(p, "true", 4)) { p += 4; v = v_int(1); }
        else if (e - p >= 5 && !memcmp(p, "false", 5)) { p += 5; v = v_int(0); }
        else {
            const char *st = p;
            while (p < e && (isdigit((unsigned char)*p) || *p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E')) p++;
            long long i; double d;
            int k = text_num(st, (size_t)(p - st), &i, &d);
            if (k == 1) v = v_int(i); else if (k == 2) v = v_real(d);
            else if (k == 3) v = text_bigval(a, st, (size_t)(p - st));
            else return -1;
        }
        if (out->n == cap) {
            jfield *nf = (jfield *)ar_alloc(a, sizeof(jfield) * (size_t)cap * 2);
            memcpy(nf, out->f, sizeof(jfield) * (size_t)cap);
            out->f = nf; cap *= 2;
        }
        out->f[out->n].k = k; out->f[out->n].v = v; out->n++;
        json_ws(&p, e);
        if (p < e && *p == ',') { p++; continue; }
        if (p < e && *p == '}') return 0;
        return -1;
    }
}
static jfield *jobj_find(jobj *o, const char *k) {
    for (int i = 0; i < o->n; i++) if (strcasecmp(o->f[i].k, k) == 0) return &o->f[i];
    return NULL;
}
static void json_put_str(sbuf *b, const char *s, size_t n) {
    sb_putn(b, "\"", 1);
    size_t run = 0;                       /* copy plain stretches in one go */
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x20 && c != '"' && c != '\\') { run++; continue; }
        if (run) { sb_putn(b, s + i - run, run); run = 0; }
        if (c == '"') sb_putn(b, "\\\"", 2);
        else if (c == '\\') sb_putn(b, "\\\\", 2);
        else if (c == '\n') sb_putn(b, "\\n", 2);
        else if (c == '\r') sb_putn(b, "\\r", 2);
        else if (c == '\t') sb_putn(b, "\\t", 2);
        else sb_printf(b, "\\u%04x", c);
    }
    if (run) sb_putn(b, s + n - run, run);
    sb_putn(b, "\"", 1);
}
static void json_put_val(sbuf *b, val v) {
    switch (v.t) {
    case T_NULL: sb_puts(b, "null"); break;
    case T_INT: { char t[24]; sb_putn(b, t, fmt_int(t, v.i)); break; }
    case T_BIG: { char dg[BDIG]; uint64_t x[BW]; int n = bw_load(x, v); sb_putn(b, dg, bw_to_dec(x, n, dg)); break; }   /* exact digits */
    case T_REAL:
        if (isfinite(v.r)) {
            char tmp[48]; size_t tl = fmt_g17(tmp, sizeof tmp, v.r);
            if (!memchr(tmp, '.', tl) && !memchr(tmp, 'e', tl) && !memchr(tmp, 'E', tl)) { tmp[tl++] = '.'; tmp[tl++] = '0'; }
            sb_putn(b, tmp, tl);     /* keep REAL as REAL on read-back */
        } else sb_puts(b, "null");
        break;
    default: json_put_str(b, v.s, v.n); break;
    }
}

/* ============================================================================
 * Tokens
 * ============================================================================ */

enum { K_EOF, K_ID, K_QID, K_NUM, K_STR, K_OP, K_PARAM };
typedef struct { int k; const char *s; size_t n; } tok;

static int tokenize(const char *sql, size_t len, tok **out, int *nout, char **err) {
    int cap = 64, n = 0;
    tok *t = (tok *)malloc(sizeof(tok) * (size_t)cap);
    if (!t) return -1;
    const char *p = sql, *e = sql + len;
    while (p < e) {
        if (isspace((unsigned char)*p)) { p++; continue; }
        if (p + 1 < e && p[0] == '-' && p[1] == '-') { while (p < e && *p != '\n') p++; continue; }
        if (p + 1 < e && p[0] == '/' && p[1] == '*') { p += 2; while (p + 1 < e && !(p[0] == '*' && p[1] == '/')) p++; p += 2; continue; }
        if (n + 2 >= cap) { cap *= 2; tok *nt = (tok *)realloc(t, sizeof(tok) * (size_t)cap); if (!nt) { free(t); return -1; } t = nt; }
        tok k; k.s = p;
        if (isalpha((unsigned char)*p) || *p == '_') {
            while (p < e && (isalnum((unsigned char)*p) || *p == '_' || *p == '$')) p++;
            k.k = K_ID;
        } else if (isdigit((unsigned char)*p) || (*p == '.' && p + 1 < e && isdigit((unsigned char)p[1]))) {
            while (p < e && (isdigit((unsigned char)*p) || *p == '.')) p++;
            if (p < e && (*p == 'e' || *p == 'E')) { p++; if (p < e && (*p == '+' || *p == '-')) p++; while (p < e && isdigit((unsigned char)*p)) p++; }
            k.k = K_NUM;
        } else if (*p == '\'') {
            p++;
            while (p < e) { if (*p == '\'') { if (p + 1 < e && p[1] == '\'') { p += 2; continue; } break; } p++; }
            if (p >= e) { *err = xstrdup("unrecognized token: unterminated string"); free(t); return -1; }
            p++; k.k = K_STR;
        } else if (*p == '"' || *p == '`' || *p == '[') {
            char close = *p == '[' ? ']' : *p;
            p++;
            while (p < e && *p != close) p++;
            if (p >= e) { *err = xstrdup("unrecognized token: unterminated identifier"); free(t); return -1; }
            p++; k.k = K_QID;
        } else {
            static const char *two[] = { "<=", ">=", "<>", "!=", "==", "||", NULL };
            k.k = K_OP;
            int m = 0;
            for (int i = 0; two[i]; i++) if (p + 1 < e && p[0] == two[i][0] && p[1] == two[i][1]) { m = 2; break; }
            if (!m) {
                if (*p == '?') {                            /* ?  or ?NNN parameter */
                    p++;
                    while (p < e && isdigit((unsigned char)*p)) p++;
                    k.k = K_PARAM; k.n = (size_t)(p - k.s); t[n++] = k;
                    continue;
                }
                if (!strchr("(),;.*+-/%=<>", *p)) {
                    char msg[64]; snprintf(msg, sizeof msg, "unrecognized token: \"%c\"", *p);
                    *err = xstrdup(msg); free(t); return -1;
                }
                m = 1;
            }
            p += m;
        }
        k.n = (size_t)(p - k.s);
        t[n++] = k;
    }
    t[n].k = K_EOF; t[n].s = e; t[n].n = 0;
    *out = t; *nout = n;
    return 0;
}

/* ============================================================================
 * AST
 * ============================================================================ */

enum { X_PARAM, X_LIT, X_COL, X_NEG, X_NOT, X_BIN, X_AND, X_OR, X_ISNULL, X_LIKE, X_IN, X_BETWEEN, X_FUNC, X_AGG, X_CASE, X_CAST };
enum { B_EQ, B_NE, B_LT, B_LE, B_GT, B_GE, B_ADD, B_SUB, B_MUL, B_DIV, B_MOD, B_CAT };
enum { A_COUNT, A_SUM, A_AVG, A_MIN, A_MAX, A_TOTAL };
enum { SP_NONE, SP_ROWID, SP_KEY, SP_PHI, SP_PARENT, SP_STRAND, SP_AUTH, SP_TS, SP_TYPE, SP_DELETED, SP_PAYLOAD };

typedef struct expr expr;
struct expr {
    int op, fn, neg;
    val lit;
    char *tbl, *col;       /* X_COL / X_FUNC name */
    int src, spec;         /* resolved column */
    int cix;               /* schema column index + 1 (0 = look up by name) */
    int aggi;              /* X_AGG slot */
    expr *a, *b, *c;
    expr **args; int nargs;
};

struct stmt_;
typedef struct { char *name, *alias; int history, left; expr *on; struct stmt_ *sub; } srcdef;   /* sub: ( SELECT ... ) in FROM */
typedef struct { expr *e; char *alias, *text; int star; char *star_tbl; } rcol;
typedef struct { expr *e; int desc, outcol; } ordt;

typedef struct coldef { char *name, *type; int aff; int pk, notnull, has_def; val def; char *reft; char *jname; size_t jnl; } coldef;

enum { S_SELECT, S_INSERT, S_UPDATE, S_DELETE, S_CREATE, S_DROP, S_BEGIN, S_COMMIT, S_ROLLBACK, S_SAVEPOINT, S_RELEASE };

typedef struct stmt_ {
    int kind;
    /* select / update / delete */
    int distinct;
    struct stmt_ *next; int cop;     /* compound: this SELECT <cop> next (1 UNION, 2 UNION ALL, 3 INTERSECT, 4 EXCEPT) */
    rcol *cols; int ncols;
    srcdef *src; int nsrc;
    expr *where;
    expr **group; int ngroup;
    expr *having;
    ordt *order; int norder;
    expr *limit, *offset;
    /* insert / update / create / drop */
    char *table;
    int conflict;          /* 0 abort, 1 replace, 2 ignore */
    char **icols; int nicols;
    expr ***rows; int nrows;
    char **setc; expr **setv; int nset;
    coldef *defs; int ndefs; int ifne;
    const char *sql_start, *sql_end;
} stmt;

typedef struct { tok *t; int i, n; arena *a; char *err; const char *sql; int nparam; } parser;

static tok *P(parser *p) { return &p->t[p->i]; }
static inline int is_kw(tok *t, const char *kw) {
    if (t->k != K_ID || (t->s[0] | 0x20) != (kw[0] | 0x20)) return 0;      /* first letter decides most */
    return strlen(kw) == t->n && strncasecmp(t->s, kw, t->n) == 0;
}
static inline int is_op(tok *t, const char *op) {
    if (t->k != K_OP || t->s[0] != op[0]) return 0;
    return op[1] == '\0' ? t->n == 1 : (t->n == 2 && t->s[1] == op[1]);
}
static int accept_kw(parser *p, const char *kw) { if (is_kw(P(p), kw)) { p->i++; return 1; } return 0; }
static int accept_op(parser *p, const char *op) { if (is_op(P(p), op)) { p->i++; return 1; } return 0; }
static void perr(parser *p, const char *what) {
    if (p->err) return;
    char msg[256];
    tok *t = P(p);
    if (what) snprintf(msg, sizeof msg, "%s", what);
    else if (t->k == K_EOF) snprintf(msg, sizeof msg, "incomplete input");
    else snprintf(msg, sizeof msg, "near \"%.*s\": syntax error", (int)(t->n > 40 ? 40 : t->n), t->s);
    p->err = xstrdup(msg);
}
static int expect_kw(parser *p, const char *kw) { if (accept_kw(p, kw)) return 1; perr(p, NULL); return 0; }
static int expect_op(parser *p, const char *op) { if (accept_op(p, op)) return 1; perr(p, NULL); return 0; }

static const char *RESERVED[] = { "FROM", "WHERE", "GROUP", "ORDER", "LIMIT", "OFFSET", "HAVING", "JOIN", "LEFT",
    "INNER", "CROSS", "ON", "AS", "AND", "OR", "NOT", "IS", "IN", "LIKE", "BETWEEN", "ASC", "DESC", "HISTORY",
    "UNION", "INTERSECT", "EXCEPT", "CASE", "WHEN", "THEN", "ELSE", "END", "SET", "VALUES", "SELECT", "BY", "NULL", "DISTINCT", "OUTER", NULL };
static int is_reserved(tok *t) {
    if (t->k != K_ID) return 0;
    for (int i = 0; RESERVED[i]; i++) if (is_kw(t, RESERVED[i])) return 1;
    return 0;
}
/* identifier (bare or quoted) -> arena string */
static char *ident(parser *p) {
    tok *t = P(p);
    if (t->k == K_ID && !is_reserved(t)) { p->i++; return ar_strndup(p->a, t->s, t->n); }
    if (t->k == K_QID) { p->i++; return ar_strndup(p->a, t->s + 1, t->n - 2); }
    perr(p, NULL);
    return NULL;
}

static expr *mk(parser *p, int op) { expr *e = (expr *)ar_zalloc(p->a, sizeof(expr)); e->op = op; e->src = -1; e->aggi = -1; return e; }

static expr *p_expr(parser *p);
static int aff_code(const char *type);

static expr *p_primary(parser *p) {
    tok *t = P(p);
    if (p->err) return NULL;
    if (t->k == K_NUM) {
        p->i++;
        expr *e = mk(p, X_LIT);
        long long i; double d;
        int k = text_num(t->s, t->n, &i, &d);
        if (k == 1) e->lit = v_int(i); else if (k == 2) e->lit = v_real(d);
        else if (k == 3) e->lit = text_bigval(p->a, t->s, t->n);
        else {
            size_t q = 0; while (q < t->n && isdigit((unsigned char)t->s[q])) q++;
            perr(p, q == t->n ? "integer literal past 4096 bits" : NULL); return NULL;
        }
        return e;
    }
    if (t->k == K_STR) {
        p->i++;
        expr *e = mk(p, X_LIT);
        char *s = (char *)ar_alloc(p->a, t->n), *o = s;
        for (size_t k = 1; k + 1 < t->n; k++) { *o++ = t->s[k]; if (t->s[k] == '\'') k++; }
        *o = '\0';
        e->lit = v_text(s, (size_t)(o - s));
        return e;
    }
    if (t->k == K_PARAM) {
        p->i++;
        expr *e = mk(p, X_PARAM);
        if (t->n > 1) e->fn = atoi(t->s + 1) - 1; else e->fn = p->nparam;
        if (e->fn < 0 || e->fn > 998) { perr(p, "parameter index out of range (1..999)"); return NULL; }
        if (e->fn + 1 > p->nparam) p->nparam = e->fn + 1;
        return e;
    }
    if (is_kw(t, "NULL")) { p->i++; return mk(p, X_LIT); }
    if (is_kw(t, "TRUE")) { p->i++; expr *e = mk(p, X_LIT); e->lit = v_int(1); return e; }
    if (is_kw(t, "FALSE")) { p->i++; expr *e = mk(p, X_LIT); e->lit = v_int(0); return e; }
    if (accept_op(p, "(")) {
        expr *e = p_expr(p);
        expect_op(p, ")");
        return e;
    }
    if (is_kw(t, "CASE")) {          /* CASE [base] WHEN w THEN r ... [ELSE x] END */
        p->i++;
        expr *e = mk(p, X_CASE);
        if (!is_kw(P(p), "WHEN")) e->a = p_expr(p);
        int cap = 0;
        while (!p->err && accept_kw(p, "WHEN")) {
            if (e->nargs + 2 > cap) { cap = cap ? cap * 2 : 8; expr **nn = (expr **)ar_alloc(p->a, sizeof(expr *) * (size_t)cap); if (e->nargs) memcpy(nn, e->args, sizeof(expr *) * (size_t)e->nargs); e->args = nn; }
            e->args[e->nargs++] = p_expr(p);
            if (!expect_kw(p, "THEN")) return NULL;
            e->args[e->nargs++] = p_expr(p);
        }
        if (p->err) return NULL;
        if (!e->nargs) { perr(p, NULL); return NULL; }
        if (accept_kw(p, "ELSE")) e->c = p_expr(p);
        if (!expect_kw(p, "END")) return NULL;
        return e;
    }
    if (is_kw(t, "CAST") && is_op(&p->t[p->i + 1], "(")) {     /* CAST(x AS type) */
        p->i += 2;
        expr *e = mk(p, X_CAST);
        e->a = p_expr(p);
        if (p->err || !expect_kw(p, "AS")) return NULL;
        char ty[128]; size_t tl = 0; int depth = 0;
        while (!p->err && P(p)->k != K_EOF && (depth || !is_op(P(p), ")"))) {
            tok *q = P(p);
            if (is_op(q, "(")) depth++; else if (is_op(q, ")")) depth--;
            else if (q->k == K_ID && !depth && tl + q->n + 2 < sizeof ty) { if (tl) ty[tl++] = ' '; memcpy(ty + tl, q->s, q->n); tl += q->n; }
            p->i++;
        }
        ty[tl] = '\0';
        if (!tl) { perr(p, NULL); return NULL; }
        if (!expect_op(p, ")")) return NULL;
        e->fn = aff_code(ty);
        return e;
    }
    if (is_kw(t, "LIKE") && is_op(&p->t[p->i + 1], "(")) {      /* like(pattern, text [, escape]) */
        p->i += 2;
        expr *e = mk(p, X_FUNC); e->col = ar_strndup(p->a, "like", 4);
        int cap = 0;
        do {
            if (e->nargs == cap) { cap = cap ? cap * 2 : 4; expr **nn = (expr **)ar_alloc(p->a, sizeof(expr *) * (size_t)cap); if (e->nargs) memcpy(nn, e->args, sizeof(expr *) * (size_t)e->nargs); e->args = nn; }
            e->args[e->nargs++] = p_expr(p);
        } while (!p->err && accept_op(p, ","));
        if (p->err || !expect_op(p, ")")) return NULL;
        return e;
    }
    if ((t->k == K_ID || t->k == K_QID) && !(t->k == K_ID && is_reserved(t))) {
        /* function call? */
        if (t->k == K_ID && is_op(&p->t[p->i + 1], "(")) {
            char *name = ar_strndup(p->a, t->s, t->n);
            p->i += 2;
            static const char *aggs[] = { "COUNT", "SUM", "AVG", "MIN", "MAX", "TOTAL", NULL };
            int agg = -1;
            for (int k = 0; aggs[k]; k++) if (!strcasecmp(name, aggs[k])) agg = k;
            expr **args = NULL; int na = 0, cap = 0;
            int star = 0;
            if (accept_op(p, "*")) star = 1;
            else if (!is_op(P(p), ")")) {
                do {
                    if (na == cap) { cap = cap ? cap * 2 : 4; expr **nn = (expr **)ar_alloc(p->a, sizeof(expr *) * (size_t)cap); if (na) memcpy(nn, args, sizeof(expr *) * (size_t)na); args = nn; }
                    args[na++] = p_expr(p);
                    if (p->err) return NULL;
                } while (accept_op(p, ","));
            }
            if (!expect_op(p, ")")) return NULL;
            /* MIN/MAX with two or more args are scalar in SQLite; keep aggregate only for 0/1 */
            if (agg >= 0 && (star || na == 1) && !(agg != A_COUNT && star)) {
                expr *e = mk(p, X_AGG); e->fn = agg; e->a = star ? NULL : args[0];
                return e;
            }
            if (star) { perr(p, "wrong use of *"); return NULL; }
            expr *e = mk(p, X_FUNC); e->col = name; e->args = args; e->nargs = na;
            return e;
        }
        char *a = ident(p);
        expr *e = mk(p, X_COL);
        if (accept_op(p, ".")) { e->tbl = a; e->col = ident(p); }
        else e->col = a;
        return e;
    }
    perr(p, NULL);
    return NULL;
}
static expr *p_unary(parser *p) {
    if (accept_op(p, "-")) { expr *e = mk(p, X_NEG); e->a = p_unary(p); return e; }
    if (accept_op(p, "+")) return p_unary(p);
    return p_primary(p);
}
static expr *bin(parser *p, int fn, expr *a, expr *b) { expr *e = mk(p, X_BIN); e->fn = fn; e->a = a; e->b = b; return e; }
static expr *p_concat(parser *p) {
    expr *e = p_unary(p);
    while (!p->err && accept_op(p, "||")) e = bin(p, B_CAT, e, p_unary(p));
    return e;
}
static expr *p_mul(parser *p) {
    expr *e = p_concat(p);
    for (;;) {
        if (accept_op(p, "*")) e = bin(p, B_MUL, e, p_concat(p));
        else if (accept_op(p, "/")) e = bin(p, B_DIV, e, p_concat(p));
        else if (accept_op(p, "%")) e = bin(p, B_MOD, e, p_concat(p));
        else return e;
    }
}
static expr *p_add(parser *p) {
    expr *e = p_mul(p);
    for (;;) {
        if (accept_op(p, "+")) e = bin(p, B_ADD, e, p_mul(p));
        else if (accept_op(p, "-")) e = bin(p, B_SUB, e, p_mul(p));
        else return e;
    }
}
static expr *p_rel(parser *p) {
    expr *e = p_add(p);
    for (;;) {
        if (accept_op(p, "<=")) e = bin(p, B_LE, e, p_add(p));
        else if (accept_op(p, ">=")) e = bin(p, B_GE, e, p_add(p));
        else if (accept_op(p, "<")) e = bin(p, B_LT, e, p_add(p));
        else if (accept_op(p, ">")) e = bin(p, B_GT, e, p_add(p));
        else return e;
    }
}
static expr *p_eq(parser *p) {
    expr *e = p_rel(p);
    for (;;) {
        if (p->err) return e;
        if (accept_op(p, "=") || accept_op(p, "==")) { e = bin(p, B_EQ, e, p_rel(p)); continue; }
        if (accept_op(p, "!=") || accept_op(p, "<>")) { e = bin(p, B_NE, e, p_rel(p)); continue; }
        if (accept_kw(p, "IS")) {
            int neg = accept_kw(p, "NOT");
            if (accept_kw(p, "NULL")) { expr *n = mk(p, X_ISNULL); n->a = e; n->neg = neg; e = n; continue; }
            /* IS / IS NOT <expr>: null-safe equality */
            expr *rhs = p_rel(p);
            expr *f = mk(p, X_FUNC); f->col = ar_strndup(p->a, "__is", 4);
            f->args = (expr **)ar_alloc(p->a, sizeof(expr *) * 2); f->args[0] = e; f->args[1] = rhs; f->nargs = 2;
            if (neg) { expr *n = mk(p, X_NOT); n->a = f; e = n; } else e = f;
            continue;
        }
        int save = p->i;
        int neg = accept_kw(p, "NOT");
        if (accept_kw(p, "LIKE")) { expr *n = mk(p, X_LIKE); n->a = e; n->b = p_rel(p); n->neg = neg; if (accept_kw(p, "ESCAPE")) n->c = p_rel(p); e = n; continue; }
        if (accept_kw(p, "BETWEEN")) {
            expr *n = mk(p, X_BETWEEN); n->a = e; n->b = p_rel(p);
            expect_kw(p, "AND");
            n->c = p_rel(p); n->neg = neg; e = n; continue;
        }
        if (accept_kw(p, "IN")) {
            expr *n = mk(p, X_IN); n->a = e; n->neg = neg;
            expect_op(p, "(");
            int cap = 0;
            if (!is_op(P(p), ")")) {
                do {
                    if (n->nargs == cap) { cap = cap ? cap * 2 : 4; expr **nn = (expr **)ar_alloc(p->a, sizeof(expr *) * (size_t)cap); if (n->nargs) memcpy(nn, n->args, sizeof(expr *) * (size_t)n->nargs); n->args = nn; }
                    n->args[n->nargs++] = p_expr(p);
                } while (!p->err && accept_op(p, ","));
            }
            expect_op(p, ")");
            e = n; continue;
        }
        p->i = save;
        return e;
    }
}
static expr *p_not(parser *p) {
    if (accept_kw(p, "NOT")) { expr *e = mk(p, X_NOT); e->a = p_not(p); return e; }
    return p_eq(p);
}
static expr *p_and(parser *p) {
    expr *e = p_not(p);
    while (!p->err && accept_kw(p, "AND")) { expr *n = mk(p, X_AND); n->a = e; n->b = p_not(p); e = n; }
    return e;
}
static expr *p_expr(parser *p) {
    /* a lone literal followed by , or ) (VALUES lists): skip the precedence ladder */
    tok *t = P(p), *nx = &p->t[p->i + 1];
    if ((t->k == K_NUM || t->k == K_STR || t->k == K_PARAM) && nx->k == K_OP && nx->n == 1 && (nx->s[0] == ',' || nx->s[0] == ')'))
        return p_primary(p);
    expr *e = p_and(p);
    while (!p->err && accept_kw(p, "OR")) { expr *n = mk(p, X_OR); n->a = e; n->b = p_and(p); e = n; }
    return e;
}

/* generic growable arrays inside the arena */
#define GROW(p, arr, n, cap, T) do { if ((n) == (cap)) { int _c = (cap) ? (cap) * 2 : 4; T *_nn = (T *)ar_alloc((p)->a, sizeof(T) * (size_t)_c); if (n) memcpy(_nn, (arr), sizeof(T) * (size_t)(n)); (arr) = _nn; (cap) = _c; } } while (0)

static void p_select(parser *p, stmt *s);
static void p_select_core(parser *p, stmt *s) {
    s->kind = S_SELECT;
    if (accept_kw(p, "DISTINCT")) s->distinct = 1; else accept_kw(p, "ALL");
    int cap = 0;
    do {
        GROW(p, s->cols, s->ncols, cap, rcol);
        rcol *c = &s->cols[s->ncols++];
        memset(c, 0, sizeof *c);
        if (accept_op(p, "*")) { c->star = 1; continue; }
        if ((P(p)->k == K_ID || P(p)->k == K_QID) && is_op(&p->t[p->i + 1], ".") && is_op(&p->t[p->i + 2], "*")) {
            c->star = 1; c->star_tbl = ident(p); p->i += 2; continue;
        }
        const char *st = P(p)->s;
        c->e = p_expr(p);
        if (p->err) return;
        const char *en = p->t[p->i - 1].s + p->t[p->i - 1].n;
        c->text = ar_strndup(p->a, st, (size_t)(en - st));
        if (accept_kw(p, "AS")) c->alias = ident(p);
        else if (P(p)->k == K_QID || (P(p)->k == K_ID && !is_reserved(P(p)))) c->alias = ident(p);
    } while (!p->err && accept_op(p, ","));
    if (p->err) return;
    if (accept_kw(p, "FROM")) {
        int scap = 0;
        int first = 1;
        for (;;) {
            int left = 0;
            if (!first) {
                if (accept_op(p, ",")) { }
                else if (accept_kw(p, "LEFT")) { accept_kw(p, "OUTER"); expect_kw(p, "JOIN"); left = 1; }
                else if (accept_kw(p, "INNER") || accept_kw(p, "CROSS")) { expect_kw(p, "JOIN"); }
                else if (accept_kw(p, "JOIN")) { }
                else break;
            }
            if (p->err) return;
            GROW(p, s->src, s->nsrc, scap, srcdef);
            srcdef *d = &s->src[s->nsrc++];
            memset(d, 0, sizeof *d);
            if (accept_op(p, "(")) {                       /* ( SELECT ... ) : a derived table */
                if (!expect_kw(p, "SELECT")) return;
                d->sub = (stmt *)ar_zalloc(p->a, sizeof(stmt));
                p_select(p, d->sub);
                if (p->err || !expect_op(p, ")")) return;
                d->name = ar_strndup(p->a, "(subquery)", 10);
            } else d->name = ident(p);
            d->left = left;
            if (p->err) return;
            if (accept_kw(p, "AS")) d->alias = ident(p);
            else if (P(p)->k == K_QID || (P(p)->k == K_ID && !is_reserved(P(p)))) d->alias = ident(p);
            if (accept_kw(p, "HISTORY")) d->history = 1;
            if (!first && accept_kw(p, "ON")) d->on = p_expr(p);
            first = 0;
            if (p->err) return;
        }
    }
    if (accept_kw(p, "WHERE")) s->where = p_expr(p);
    if (accept_kw(p, "GROUP")) {
        expect_kw(p, "BY");
        int gcap = 0;
        do { GROW(p, s->group, s->ngroup, gcap, expr *); s->group[s->ngroup++] = p_expr(p); } while (!p->err && accept_op(p, ","));
        if (accept_kw(p, "HAVING")) s->having = p_expr(p);
    }
}
static void p_select(parser *p, stmt *s) {
    p_select_core(p, s);
    for (stmt *t = s; !p->err; ) {
        int op;
        if (accept_kw(p, "UNION")) op = accept_kw(p, "ALL") ? 2 : 1;
        else if (accept_kw(p, "INTERSECT")) op = 3;
        else if (accept_kw(p, "EXCEPT")) op = 4;
        else break;
        if (!expect_kw(p, "SELECT")) return;
        stmt *n = (stmt *)ar_zalloc(p->a, sizeof(stmt));
        p_select_core(p, n);
        t->next = n; t->cop = op; t = n;
    }
    if (p->err) return;
    if (accept_kw(p, "ORDER")) {
        expect_kw(p, "BY");
        int ocap = 0;
        do {
            GROW(p, s->order, s->norder, ocap, ordt);
            ordt *o = &s->order[s->norder++];
            o->e = p_expr(p); o->outcol = -1; o->desc = 0;
            if (accept_kw(p, "DESC")) o->desc = 1; else accept_kw(p, "ASC");
        } while (!p->err && accept_op(p, ","));
    }
    if (accept_kw(p, "LIMIT")) {
        s->limit = p_expr(p);
        if (accept_kw(p, "OFFSET")) s->offset = p_expr(p);
        else if (accept_op(p, ",")) { s->offset = s->limit; s->limit = p_expr(p); }
    }
}

static int is_constraint_kw(tok *t) {
    return is_kw(t, "PRIMARY") || is_kw(t, "REFERENCES") || is_kw(t, "NOT") || is_kw(t, "DEFAULT") ||
           is_kw(t, "UNIQUE") || is_kw(t, "CHECK") || is_kw(t, "NULL") || is_kw(t, "COLLATE") ||
           is_kw(t, "CONSTRAINT") || is_kw(t, "GENERATED");
}

static void p_create(parser *p, stmt *s) {
    s->kind = S_CREATE;
    if (!expect_kw(p, "TABLE")) return;
    if (accept_kw(p, "IF")) { expect_kw(p, "NOT"); expect_kw(p, "EXISTS"); s->ifne = 1; }
    s->table = ident(p);
    if (!expect_op(p, "(")) return;
    int cap = 0;
    do {
        if (p->err) return;
        /* table constraints */
        if (accept_kw(p, "PRIMARY")) {
            expect_kw(p, "KEY"); expect_op(p, "(");
            char *c = ident(p);
            if (accept_op(p, ",")) { perr(p, "composite PRIMARY KEY is not supported in v0.5"); return; }
            expect_op(p, ")");
            for (int i = 0; i < s->ndefs; i++) if (c && !strcasecmp(s->defs[i].name, c)) s->defs[i].pk = 1;
            continue;
        }
        if (accept_kw(p, "FOREIGN")) {
            expect_kw(p, "KEY"); expect_op(p, "(");
            char *c = ident(p); expect_op(p, ")");
            expect_kw(p, "REFERENCES");
            char *rt = ident(p);
            if (accept_op(p, "(")) { ident(p); expect_op(p, ")"); }
            for (int i = 0; i < s->ndefs; i++) if (c && !strcasecmp(s->defs[i].name, c)) s->defs[i].reft = rt;
            continue;
        }
        if (is_kw(P(p), "UNIQUE") || is_kw(P(p), "CHECK") || is_kw(P(p), "CONSTRAINT")) { perr(p, "UNIQUE / CHECK / CONSTRAINT are not supported in v0.5"); return; }
        GROW(p, s->defs, s->ndefs, cap, coldef);
        coldef *d = &s->defs[s->ndefs++];
        memset(d, 0, sizeof *d);
        d->name = ident(p);
        if (p->err) return;
        /* type words */
        sbuf ty = {0};
        while (P(p)->k == K_ID && !is_constraint_kw(P(p))) {
            if (ty.n) sb_putn(&ty, " ", 1);
            sb_putn(&ty, P(p)->s, P(p)->n); p->i++;
            if (accept_op(p, "(")) { sb_putn(&ty, "(", 1); while (!is_op(P(p), ")") && P(p)->k != K_EOF) { sb_putn(&ty, P(p)->s, P(p)->n); p->i++; } expect_op(p, ")"); sb_putn(&ty, ")", 1); }
        }
        d->type = ar_strndup(p->a, ty.s ? ty.s : "", ty.n);
        free(ty.s);
        for (;;) {
            if (accept_kw(p, "PRIMARY")) { expect_kw(p, "KEY"); if (!accept_kw(p, "ASC")) accept_kw(p, "DESC"); accept_kw(p, "AUTOINCREMENT"); d->pk = 1; }
            else if (accept_kw(p, "NOT")) { expect_kw(p, "NULL"); d->notnull = 1; }
            else if (accept_kw(p, "NULL")) { }
            else if (accept_kw(p, "DEFAULT")) {
                expr *e = p_unary(p);
                if (e && e->op == X_LIT) { d->has_def = 1; d->def = e->lit; }
                else if (e && e->op == X_NEG && e->a && e->a->op == X_LIT) { d->has_def = 1; d->def = e->a->lit; if (v_isint(d->def)) d->def = v_negate(p->a, d->def); else if (d->def.t == T_REAL) d->def.r = -d->def.r; }
                else { perr(p, "DEFAULT must be a literal in v0.5"); return; }
            }
            else if (accept_kw(p, "REFERENCES")) { d->reft = ident(p); if (accept_op(p, "(")) { ident(p); expect_op(p, ")"); } }
            else if (is_kw(P(p), "UNIQUE") || is_kw(P(p), "CHECK") || is_kw(P(p), "COLLATE") || is_kw(P(p), "GENERATED") || is_kw(P(p), "CONSTRAINT")) {
                perr(p, "UNIQUE / CHECK / COLLATE / GENERATED are not supported in v0.5"); return;
            }
            else break;
            if (p->err) return;
        }
    } while (!p->err && accept_op(p, ","));
    expect_op(p, ")");
}

static void p_insert(parser *p, stmt *s) {
    s->kind = S_INSERT;
    if (accept_kw(p, "OR")) {
        if (accept_kw(p, "REPLACE")) s->conflict = 1;
        else if (accept_kw(p, "IGNORE")) s->conflict = 2;
        else if (accept_kw(p, "ABORT") || accept_kw(p, "FAIL")) s->conflict = 0;
        else { perr(p, NULL); return; }
    }
    if (!expect_kw(p, "INTO")) return;
    s->table = ident(p);
    int cap = 0;
    if (accept_op(p, "(")) {
        do { GROW(p, s->icols, s->nicols, cap, char *); s->icols[s->nicols++] = ident(p); } while (!p->err && accept_op(p, ","));
        expect_op(p, ")");
    }
    if (!expect_kw(p, "VALUES")) return;
    int rcap = 0;
    do {
        if (!expect_op(p, "(")) return;
        GROW(p, s->rows, s->nrows, rcap, expr **);
        expr **row = NULL; int n = 0, c = 0;
        do { GROW(p, row, n, c, expr *); row[n++] = p_expr(p); } while (!p->err && accept_op(p, ","));
        expect_op(p, ")");
        GROW(p, row, n, c, expr *);
        row[n] = NULL;
        s->rows[s->nrows++] = row;
    } while (!p->err && accept_op(p, ","));
}

static void p_update(parser *p, stmt *s) {
    s->kind = S_UPDATE;
    s->table = ident(p);
    if (!expect_kw(p, "SET")) return;
    int cap = 0, cap2 = 0;
    do {
        GROW(p, s->setc, s->nset, cap, char *);
        s->setc[s->nset] = ident(p);
        expect_op(p, "=");
        int n = s->nset;
        GROW(p, s->setv, n, cap2, expr *);
        s->setv[s->nset] = p_expr(p);
        s->nset++;
    } while (!p->err && accept_op(p, ","));
    if (accept_kw(p, "WHERE")) s->where = p_expr(p);
}

static void p_stmt(parser *p, stmt *s) {
    memset(s, 0, sizeof *s);
    s->sql_start = P(p)->s;
    if (accept_kw(p, "SELECT")) p_select(p, s);
    else if (accept_kw(p, "INSERT")) p_insert(p, s);
    else if (accept_kw(p, "REPLACE")) { /* REPLACE INTO */ tok *t = P(p); (void)t; s->kind = S_INSERT; p_insert(p, s); s->conflict = 1; }
    else if (accept_kw(p, "UPDATE")) p_update(p, s);
    else if (accept_kw(p, "DELETE")) { s->kind = S_DELETE; expect_kw(p, "FROM"); s->table = ident(p); if (accept_kw(p, "WHERE")) s->where = p_expr(p); }
    else if (accept_kw(p, "CREATE")) p_create(p, s);
    else if (accept_kw(p, "DROP")) { s->kind = S_DROP; expect_kw(p, "TABLE"); if (accept_kw(p, "IF")) { expect_kw(p, "EXISTS"); s->ifne = 1; } s->table = ident(p); }
    else if (accept_kw(p, "BEGIN")) {
        s->kind = S_BEGIN;
        if (!accept_kw(p, "DEFERRED") && !accept_kw(p, "IMMEDIATE")) accept_kw(p, "EXCLUSIVE");   /* one writer per store: all three are the same */
        accept_kw(p, "TRANSACTION");
    }
    else if (accept_kw(p, "COMMIT") || accept_kw(p, "END")) { s->kind = S_COMMIT; accept_kw(p, "TRANSACTION"); }
    else if (accept_kw(p, "ROLLBACK")) {
        s->kind = S_ROLLBACK; accept_kw(p, "TRANSACTION");
        if (accept_kw(p, "TO")) { accept_kw(p, "SAVEPOINT"); s->table = ident(p); if (!s->table) { perr(p, "savepoint name expected"); return; } }
    }
    else if (accept_kw(p, "SAVEPOINT")) { s->kind = S_SAVEPOINT; s->table = ident(p); if (!s->table) { perr(p, "savepoint name expected"); return; } }
    else if (accept_kw(p, "RELEASE")) { s->kind = S_RELEASE; accept_kw(p, "SAVEPOINT"); s->table = ident(p); if (!s->table) { perr(p, "savepoint name expected"); return; } }
    else perr(p, NULL);
    if (!p->err && P(p)->k != K_EOF && !is_op(P(p), ";")) perr(p, NULL);
    s->sql_end = P(p)->s;
}

/* ============================================================================
 * Database + schema
 * ============================================================================ */

#define SCHEMA_TYPE "__schema"

static int aff_code(const char *type);

typedef struct schema {
    char name[ZCHG_STORE_TYPE_MAX + 1];
    char *sql;
    arena ar;                 /* holds the parsed column defs */
    coldef *defs; int ndefs;
    int key;                  /* column index of PRIMARY KEY, -1 = rowid */
    int ref;                  /* column index of REFERENCES, -1 = none */
    long long next_rowid; int rowid_known;
    struct colsnap *snap;     /* decoded column arrays of the table (see snap_get) */
    int snap_tried;           /* v0.6: looked for its snapshot in snap.hdgl */
    struct schema *next;
} schema;

struct hdgl_db {
    zchg_store_t *store;
    zchg_store_t own;
    int owns;
    char *secret;
    schema *schemas;
    int changes;
    val *params; int nparams;     /* bindings of the prepared statement now running */
    unsigned gen;                 /* bumps on CREATE/DROP: cached plans rebuild */
    int intx;                     /* inside BEGIN ... COMMIT (one batch, one sign) */
    long long last_rowid;         /* the integer key of the last row inserted */
    int xcode;                    /* sqlite3 extended code of the last constraint error (0 none) */
    long long total_changes;
    char *errmsg;                 /* the last error of hdgl_step (NULL: none) */
    struct undo *undo; size_t nundo, cundo;   /* inside BEGIN: each key's state before it */
    struct svp { char *name; size_t mark; int began; } *svp; int nsvp, csvp;   /* SAVEPOINT stack; marks index undo */
    size_t spmark;                            /* undo entries from here on belong to the newest savepoint */
    int strict_tables;                        /* reading a name with no table and no rows is an error (sqlite3 API) */
    size_t *uset; size_t ucap;                /*   (index into undo, +1; 0 empty) */
    int (*vcb)(void *user, int ncol, const struct val_ *v, char **names);   /* typed rows (hdgl_step) */
    const struct ctx *hctx;       /* the SELECT whose columns are being announced (column origins) */
    struct ufunc { char *name; int nargs; void *user; hdgl_func fn; struct ufunc *next; } *ufuncs;   /* hdgl_create_function */
};

static void tx_forget(hdgl_db *db);
static schema *find_schema(hdgl_db *db, const char *name) {
    for (schema *s = db->schemas; s; s = s->next) if (!strcasecmp(s->name, name)) return s;
    return NULL;
}
static int col_index(schema *sc, const char *c) {
    for (int i = 0; i < sc->ndefs; i++) if (!strcasecmp(sc->defs[i].name, c)) return i;
    return -1;
}
static void snap_free(struct colsnap *n);
static void snap_save(struct hdgl_db *db, schema *sc);
static void free_schema(schema *s) { snap_free(s->snap); ar_free(&s->ar); free(s->sql); free(s); }

/* parse a CREATE TABLE text into a schema (owns its own arena) */
static schema *schema_from_sql(const char *sql, char **err) {
    schema *sc = (schema *)calloc(1, sizeof(schema));
    if (!sc) return NULL;
    tok *t; int n;
    if (tokenize(sql, strlen(sql), &t, &n, err)) { free(sc); return NULL; }
    parser p = { t, 0, n, &sc->ar, NULL, sql, 0 };
    if (!accept_kw(&p, "CREATE")) perr(&p, NULL);
    stmt s;
    memset(&s, 0, sizeof s);
    if (!p.err) p_create(&p, &s);
    free(t);
    if (p.err) { if (err) *err = p.err; else free(p.err); free_schema(sc); return NULL; }
    if (strlen(s.table) > ZCHG_STORE_TYPE_MAX) { if (err) *err = xstrdup("table name longer than 31 characters"); free_schema(sc); return NULL; }
    if (!strcmp(s.table, SCHEMA_TYPE) || strchr(s.table, '/')) { if (err) *err = xstrdup("reserved table name"); free_schema(sc); return NULL; }
    snprintf(sc->name, sizeof sc->name, "%s", s.table);
    sc->sql = xstrdup(sql);
    sc->defs = s.defs; sc->ndefs = s.ndefs;
    sc->key = -1; sc->ref = -1;
    for (int i = 0; i < s.ndefs; i++) {
        s.defs[i].aff = aff_code(s.defs[i].type);
        {   /* the column's name as it is written in every row: "name": */
            sbuf jn = {0};
            json_put_str(&jn, s.defs[i].name, strlen(s.defs[i].name));
            sb_putn(&jn, ":", 1);
            s.defs[i].jname = ar_strndup(&sc->ar, jn.s, jn.n); s.defs[i].jnl = jn.n;
            free(jn.s);
        }
        for (int j = 0; j < i; j++) if (!strcasecmp(s.defs[i].name, s.defs[j].name)) {
            if (err) { char m[128]; snprintf(m, sizeof m, "duplicate column name: %s", s.defs[i].name); *err = xstrdup(m); }
            free_schema(sc); return NULL;
        }
        if (s.defs[i].pk) {
            if (sc->key >= 0) { if (err) *err = xstrdup("table has more than one primary key"); free_schema(sc); return NULL; }
            sc->key = i;
        }
        if (s.defs[i].reft) {
            if (sc->ref >= 0) { if (err) *err = xstrdup("v0.5 allows one REFERENCES column per table (it becomes the row's lattice parent)"); free_schema(sc); return NULL; }
            sc->ref = i;
        }
    }
    return sc;
}

static void load_one_schema(zchg_store_record_t *r, void *user) {
    hdgl_db *db = (hdgl_db *)user;
    arena a = {0};
    jobj o;
    if (json_parse(&a, r->payload, r->payload_len, &o) == 0) {
        jfield *f = jobj_find(&o, "sql");
        if (f && f->v.t == T_TEXT) {
            schema *sc = schema_from_sql(f->v.s, NULL);
            if (sc) { sc->next = db->schemas; db->schemas = sc; }
        }
    }
    ar_free(&a);
}

static int db_init(hdgl_db *db) {
    zchg_store_scan_type(db->store, SCHEMA_TYPE, load_one_schema, db);
    return HDGL_OK;
}
static void db_reload_schemas(hdgl_db *db) {
    while (db->schemas) { schema *n = db->schemas->next; free_schema(db->schemas); db->schemas = n; }
    db_init(db);
    db->gen++;
}

int hdgl_open_ex(const char *dir, const char *secret, uint32_t strand_count, hdgl_db **out) {
    if (!out) return HDGL_ERROR;
    *out = NULL;
    hdgl_db *db = (hdgl_db *)calloc(1, sizeof(hdgl_db));
    if (!db) return HDGL_ERROR;
    if (secret && *secret) db->secret = xstrdup(secret);
    if (zchg_store_open_ex(&db->own, dir, db->secret, db->secret ? strlen(db->secret) : 0,
                           strand_count, 0, 0, 1) != 0) {
        free(db->secret); free(db); return HDGL_ERROR;
    }
    db->store = &db->own; db->owns = 1;
    db_init(db);
    *out = db;
    return HDGL_OK;
}
int hdgl_open(const char *dir, const char *secret, hdgl_db **out) { return hdgl_open_ex(dir, secret, 0, out); }

int hdgl_wrap(zchg_store_t *store, hdgl_db **out) {
    if (!store || !out) return HDGL_ERROR;
    hdgl_db *db = (hdgl_db *)calloc(1, sizeof(hdgl_db));
    if (!db) return HDGL_ERROR;
    db->store = store;
    db_init(db);
    *out = db;
    return HDGL_OK;
}

void hdgl_close(hdgl_db *db) {
    if (!db) return;
    if (db->store && zchg_store_seal_state(db->store) >= 0)
        for (schema *sc = db->schemas; sc; sc = sc->next) snap_save(db, sc);   /* v0.6: into snap.hdgl */
    while (db->schemas) { schema *n = db->schemas->next; free_schema(db->schemas); db->schemas = n; }
    if (db->intx) { zchg_store_batch_end(db->store); db->intx = 0; }   /* an open BEGIN is committed */
    tx_forget(db);
    free(db->errmsg);
    while (db->ufuncs) { struct ufunc *n = db->ufuncs->next; free(db->ufuncs->name); free(db->ufuncs); db->ufuncs = n; }
    if (db->owns) { zchg_store_flush(db->store); zchg_store_close(db->store); }
    free(db->secret);
    free(db);
}
void hdgl_free(void *p) { free(p); }
int hdgl_changes(hdgl_db *db) { return db ? db->changes : 0; }

int hdgl_create_function(hdgl_db *db, const char *name, int nargs, void *user, hdgl_func fn) {
    if (!db || !name || !*name) return HDGL_ERROR;
    for (struct ufunc **pp = &db->ufuncs; *pp; pp = &(*pp)->next)
        if (!strcasecmp((*pp)->name, name) && (*pp)->nargs == nargs) {
            if (!fn) { struct ufunc *d = *pp; *pp = d->next; free(d->name); free(d); }
            else { (*pp)->fn = fn; (*pp)->user = user; }
            db->gen++;
            return HDGL_OK;
        }
    if (!fn) return HDGL_OK;
    struct ufunc *u = (struct ufunc *)calloc(1, sizeof *u);
    if (!u) return HDGL_ERROR;
    u->name = xstrdup(name); u->nargs = nargs; u->user = user; u->fn = fn;
    u->next = db->ufuncs; db->ufuncs = u;
    db->gen++;                                   /* cached plans see it */
    return HDGL_OK;
}
const char *hdgl_table_name(hdgl_db *db, int i) {
    if (!db) return NULL;
    int k = 0;
    for (schema *s = db->schemas; s; s = s->next) if (k++ == i) return s->name;
    return NULL;
}
int hdgl_table_column(hdgl_db *db, const char *table, int i, const char **name, const char **type,
                      int *notnull, int *pk, char *dflt, size_t dlen, int *has_dflt, const char **ref) {
    schema *sc = db && table ? find_schema(db, table) : NULL;
    if (!sc) return -1;
    if (i < 0 || i >= sc->ndefs) return 0;
    coldef *d = &sc->defs[i];
    if (name) *name = d->name;
    if (type) *type = d->type ? d->type : "";
    if (notnull) *notnull = d->notnull;
    if (pk) *pk = d->pk ? 1 : 0;
    if (ref) *ref = d->reft;
    if (has_dflt) *has_dflt = d->has_def;
    if (dflt && dlen) {
        dflt[0] = 0;
        if (d->has_def) {
            if (d->def.t == T_INT) snprintf(dflt, dlen, "%lld", d->def.i);
            else if (d->def.t == T_REAL) snprintf(dflt, dlen, "%.17g", d->def.r);
            else if (d->def.t == T_TEXT) {
                size_t o = 0; dflt[o++] = '\'';
                for (size_t k = 0; k < d->def.n && o + 3 < dlen; k++) { if (d->def.s[k] == '\'') dflt[o++] = '\''; dflt[o++] = d->def.s[k]; }
                dflt[o++] = '\''; dflt[o] = 0;
            } else if (d->def.t == T_BIG) { arena t = {0}; size_t l = 0; const char *x = v_str(&t, d->def, &l); snprintf(dflt, dlen, "%.*s", (int)l, x); ar_free(&t); }
            else snprintf(dflt, dlen, "NULL");
        }
    }
    return 1;
}
void hdgl_set_last_rowid(hdgl_db *db, long long v) { if (db) db->last_rowid = v; }
void hdgl_set_strict_tables(hdgl_db *db, int on) { if (db) db->strict_tables = on; }
zchg_store_t *hdgl_store(hdgl_db *db) { return db ? db->store : NULL; }

/* ============================================================================
 * Execution context
 * ============================================================================ */

enum { M_SCAN, M_PK, M_KEY, M_PHI, M_HASH };

typedef struct hent { char *k; size_t kl; zchg_store_record_t **r; int n, cap; struct hent *next; } hent;
typedef struct { hent **b; size_t nb, cnt; } htab;

/* hash for the in-memory tables (groups, joins, column snapshots): our own
 * ladder, 8 bytes a step: xor the word in, scale (a, b) -> (a + b, a), turn;
 * then two add-rotate-xor folds. Nothing outside the repo's own mix. */
static uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static uint64_t khash(const char *s, size_t n) {
    uint64_t a = (uint64_t)n, b = 0x0123456789ABCDEFULL, w, t;
    for (;;) {
        size_t k = n < 8 ? n : 8;
        w = 0; memcpy(&w, s, k);
        a ^= w; t = a + b; b = a; a = rotl64(t, 23);
        if (n <= 8) break;
        s += 8; n -= 8;
    }
    for (int r = 0; r < 2; r++) { b ^= rotl64(a, 21); a += rotl64(b, 13); b ^= rotl64(a, 34); a += b; }
    return a ^ b;
}
static hent *ht_get(htab *h, const char *k, size_t kl, int create) {
    if (!h->b) { if (!create) return NULL; h->nb = 1024; h->b = (hent **)calloc(h->nb, sizeof(hent *)); if (!h->b) abort(); }
    uint64_t x = khash(k, kl);
    for (hent *e = h->b[x % h->nb]; e; e = e->next) if (e->kl == kl && !memcmp(e->k, k, kl)) return e;
    if (!create) return NULL;
    if (h->cnt > h->nb * 2) {
        size_t nb = h->nb * 4;
        hent **b = (hent **)calloc(nb, sizeof(hent *));
        if (!b) abort();
        for (size_t i = 0; i < h->nb; i++) for (hent *e = h->b[i], *nx; e; e = nx) { nx = e->next; uint64_t y = khash(e->k, e->kl); e->next = b[y % nb]; b[y % nb] = e; }
        free(h->b); h->b = b; h->nb = nb;
    }
    hent *e = (hent *)calloc(1, sizeof(hent));
    if (!e) abort();
    e->k = (char *)malloc(kl ? kl : 1); if (!e->k) abort();
    memcpy(e->k, k, kl); e->kl = kl;
    e->next = h->b[x % h->nb]; h->b[x % h->nb] = e; h->cnt++;
    return e;
}
static void ht_free(htab *h) {
    if (!h->b) return;
    for (size_t i = 0; i < h->nb; i++) for (hent *e = h->b[i], *nx; e; e = nx) { nx = e->next; free(e->k); free(e->r); free(e); }
    free(h->b); h->b = NULL; h->nb = h->cnt = 0;
}
static void hent_push(hent *e, zchg_store_record_t *r) {
    if (e->n == e->cap) { e->cap = e->cap ? e->cap * 2 : 2; e->r = (zchg_store_record_t **)realloc(e->r, sizeof(*e->r) * (size_t)e->cap); if (!e->r) abort(); }
    e->r[e->n++] = r;
}

/* Column snapshot of one table: every live row's decoded columns laid out
 * column by column (cols[c * cap + row]), the row's record (recs[row]), and
 * an integer-key map (key "table/<int>" -> row). Built from the rows' decoded
 * caches when a scan or join needs it and kept on the schema. When the
 * store's version counter for the table has moved, the rows the store logged
 * as changed are reread in place (new rows appended, deleted rows marked);
 * a full rebuild happens only when that log is gone, a row left the table,
 * or the room for new rows ran out. Text is copied into the snapshot. */
typedef struct colsnap {
    uint64_t ver; unsigned gen; int ncol;
    size_t n, cap;                              /* rows in use; column stride (cols[c * cap + row]) */
    zchg_store_record_t **recs;
    uint8_t *dead;                              /* row deleted since the build */
    uintptr_t *pk; uint32_t *pv; size_t pcap;   /* record -> row + 1 */
    val *cols;
    uint64_t *th;                               /* text cells: hash of the text (same layout as cols) */
    arena txt;                                  /* the snapshot's text, one copy per distinct value per column */
    long long *mk; uint32_t *mv; size_t mcap;   /* open addressing: key -> row + 1 (0 empty) */
    uint64_t kept; int haskept;                 /* v0.6: the version snap.hdgl already holds */
} colsnap;

typedef struct {
    char tname[ZCHG_STORE_TYPE_MAX + 1];
    const char *alias;
    schema *sc;
    int history, left;
    expr *on;
    int mode; expr *probe; expr *inner; htab ht;
    zchg_store_record_t *rec, *prec;
    jobj obj; int aligned;
    uint64_t prefix_phi;     /* hash state after "table/": key probes hash only the pk */
    int on_skip;
    struct colsnap *snap; long srow;   /* column snapshot in use, row index in it (-1 = none) */
    zchg_store_record_t **hist; size_t nhist, hcap;
    char **cols; int ncols;   /* columns for '*' */
    int master;               /* sqlite_master / sqlite_schema: the schema rows, in SQLite's columns */
    int derived;              /* ( SELECT ... ) in FROM: its rows are in hist, its columns in dnames */
    char **dnames; int nd;
} source;

typedef struct { long long cnt; __int128 isum; double sum, err; int allint, has; val best; uint64_t *wsum; } aggst;
/* SUM of integers: a 128-bit running sum (the carry goes to the next limb
 * and stays there), and values past 64 bits into a wide sum beside it */
/* lazy carry: the limbs in use are added as they stand (read unsigned), the
 * carry runs up only as far as it goes; a negative value is its limbs less
 * 2^(64 n), so only a count per n is kept and taken off once, at the end */
static void agg_wide(aggst *a, const uint64_t *x, int n) {
    if (!a->wsum) { a->wsum = (uint64_t *)calloc(2 * BW + 1, sizeof(uint64_t)); if (!a->wsum) abort(); }
    uint64_t *acc = a->wsum;
    unsigned c = bw_adc(acc, acc, x, n, 0);
    for (int i = n; c && i < BW; i++) { acc[i]++; c = acc[i] == 0; }
    if (x[n - 1] >> 63) a->wsum[BW + n]++;
}
static void agg_wide_total(const aggst *a, uint64_t *x) {
    memcpy(x, a->wsum, sizeof(uint64_t) * BW);
    for (int k = 1; k <= BLIM; k++) {
        uint64_t b = a->wsum[BW + k];
        for (int i = k; i < BW && b; i++) { uint64_t o = x[i]; x[i] = o - b; b = o < b; }
    }
}

/* compensated sum (Kahan-Babuska-Neumaier), the same rounding SQLite's sum/avg use */
static void kbn_add(aggst *a, double x) {
    double t = a->sum + x;
    if (fabs(a->sum) >= fabs(x)) a->err += (a->sum - t) + x;
    else a->err += (x - t) + a->sum;
    a->sum = t;
}

typedef struct group {
    char *k; size_t kl;
    zchg_store_record_t **recs;
    aggst *st;
    struct group *next, *hnext;
} group;

typedef struct { val *out; val *keys; } orow;

typedef struct ctx {
    hdgl_db *db;
    stmt *s;
    arena *ar;             /* per-row scratch */
    source *src; int nsrc;
    char *err;
    /* output */
    expr **oexpr; char **oname; int nout;
    hdgl_callback cb; void *user; int aborted;
    int (*vcb)(void *user, int ncol, const val *v, char **names);   /* typed rows instead of cb */
    long long limit, offset, emitted;
    /* grouping */
    expr **aggs; int naggs, aggcap;
    int grouped, presort;
    /* scan fast lane: WHERE conjuncts "column OP constant" on the first table,
       checked straight against the row's decoded columns before any row work */
    struct cfilt { expr *col; int fn; expr *k; val kv; uint64_t kh; } *flt; int nflt;
    expr *resid; int use_resid;
    sbuf kb;               /* reusable key buffer (group / hash probe) */
    group *g;              /* group being finalized */
    group **gb; size_t gnb; group *ghead, *gtail; size_t gcount;
    /* distinct */
    htab dist;
    /* order */
    orow *rows; size_t nrows, rcap;
    /* update / delete */
    int mode;
    char **pk_old; char **pk_new; char **pj; char **pref; size_t npend, pcap;
} ctx;

static void cerr(ctx *c, const char *fmt, ...) {
    if (c->err) return;
    char buf[512]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    c->err = xstrdup(buf);
}

static int spec_of(const char *c) {
    static const struct { const char *n; int s; } t[] = {
        { "rowid", SP_ROWID }, { "_key", SP_KEY }, { "_phi", SP_PHI }, { "_parent", SP_PARENT },
        { "_strand", SP_STRAND }, { "_authority", SP_AUTH }, { "_ts", SP_TS }, { "_type", SP_TYPE },
        { "_deleted", SP_DELETED }, { "_payload", SP_PAYLOAD }, { NULL, 0 } };
    for (int i = 0; t[i].n; i++) if (!strcasecmp(c, t[i].n)) return t[i].s;
    return SP_NONE;
}

static void row_reset(ctx *c) {
    ar_reset(c->ar);
    for (int i = 0; i < c->nsrc; i++) c->src[i].prec = NULL;
}

/* Decoded-column cache: the first time a live row is read, its JSON is
 * parsed once and packed into one malloc block hung on the record
 * (rec->_cols). The store frees it when the row's payload changes. History
 * copies are temporary and are parsed into the row arena instead. */
typedef struct colcache { int n; int aligned; const void *sc; unsigned gen; jfield f[]; } colcache;

/* With a schema, slot i holds schema column i (NULL when absent) and any
 * other fields follow, so a resolved column is one array index. */
static jobj align_cols(arena *a, jobj *o, schema *sc) {
    jobj r; r.n = 0;
    r.f = (jfield *)ar_alloc(a, sizeof(jfield) * (size_t)(sc->ndefs + o->n + 1));
    for (int i = 0; i < sc->ndefs; i++) {
        jfield *f = jobj_find(o, sc->defs[i].name);
        r.f[r.n].k = sc->defs[i].name; r.f[r.n].v = f ? f->v : v_null(); r.n++;
    }
    for (int i = 0; i < o->n; i++) if (col_index(sc, o->f[i].k) < 0) r.f[r.n++] = o->f[i];
    return r;
}

static colcache *pack_cols(jobj *o) {
    size_t sz = sizeof(colcache) + sizeof(jfield) * (size_t)o->n;
    for (int i = 0; i < o->n; i++) { sz += strlen(o->f[i].k) + 1; if (o->f[i].v.t == T_TEXT || o->f[i].v.t == T_BIG) sz += o->f[i].v.n + 1; }
    colcache *cc = (colcache *)malloc(sz);
    if (!cc) return NULL;
    cc->n = o->n; cc->aligned = 0; cc->sc = NULL; cc->gen = 0;
    char *p = (char *)&cc->f[o->n];
    for (int i = 0; i < o->n; i++) {
        size_t kl = strlen(o->f[i].k) + 1;
        memcpy(p, o->f[i].k, kl); cc->f[i].k = p; p += kl;
        cc->f[i].v = o->f[i].v;
        if (o->f[i].v.t == T_TEXT || o->f[i].v.t == T_BIG) {
            memcpy(p, o->f[i].v.s, o->f[i].v.n); p[o->f[i].v.n] = '\0';
            cc->f[i].v.s = p; p += o->f[i].v.n + 1;
        }
    }
    return cc;
}

static int cache_ok(ctx *c, source *s, colcache *cc) {
    return s->sc ? (cc->aligned && cc->sc == (const void *)s->sc && cc->gen == c->db->gen) : !cc->aligned;
}

static jobj *src_obj(ctx *c, source *s) {
    if (s->prec != s->rec) {
        zchg_store_record_t *r = s->rec;
        s->aligned = 0;
        if (!s->history && r->_cols && cache_ok(c, s, (colcache *)r->_cols)) {
            colcache *cc = (colcache *)r->_cols;
            s->obj.f = cc->f; s->obj.n = cc->n; s->aligned = cc->aligned;
        } else {
            if (!s->history) zchg_store_touch(c->db->store, r);          /* v0.6: body back from S- */
            if (json_parse(c->ar, r->payload, r->payload_len, &s->obj) != 0) { s->obj.n = 0; s->obj.f = NULL; }
            if (s->sc) { s->obj = align_cols(c->ar, &s->obj, s->sc); s->aligned = 1; }
            if (!s->history) {
                colcache *cc = pack_cols(&s->obj);
                if (cc) {
                    if (s->sc) { cc->aligned = 1; cc->sc = s->sc; cc->gen = c->db->gen; }
                    free(r->_cols);
                    r->_cols = cc; s->obj.f = cc->f; s->obj.n = cc->n;
                }
            }
        }
        s->prec = s->rec;
    }
    return &s->obj;
}

static char *pk_text(val v);
static val affinity_c(arena *a, int code, val v);

static val col_value(ctx *c, source *s, expr *e) {
    zchg_store_record_t *r = s->rec;
    if (!r) return v_null();
    char tmp[32];
    switch (e->spec) {
    case SP_ROWID: {
        if (!r->key) return v_null();
        const char *sl = strchr(r->key, '/');
        const char *k = sl ? sl + 1 : r->key;
        long long i; double d;
        if (text_num(k, strlen(k), &i, &d) == 1) return v_int(i);
        return v_text(k, strlen(k));
    }
    case SP_KEY: return r->key ? v_text(r->key, strlen(r->key)) : v_null();
    case SP_PHI: snprintf(tmp, sizeof tmp, "%016llx", (unsigned long long)r->phi_addr); return v_text(ar_strndup(c->ar, tmp, 16), 16);
    case SP_PARENT: return r->lattice_ref[0] ? v_text(r->lattice_ref, strlen(r->lattice_ref)) : v_null();
    case SP_STRAND: return v_int(r->strand_id);
    case SP_AUTH: return v_real(r->authority_w);
    case SP_TS: return v_int((long long)r->last_ts);
    case SP_TYPE: return v_text(r->record_type, strlen(r->record_type));
    case SP_DELETED: return v_int(r->deleted);
    case SP_PAYLOAD:
        if (!s->history) zchg_store_touch(c->db->store, r);
        return v_text(r->payload ? r->payload : "", r->payload_len);
    default: break;
    }
    jobj *o = src_obj(c, s);
    if (e->cix && s->aligned) return o->f[e->cix - 1].v;      /* schema column: one index */
    /* rows of one table usually keep the same field order: try the last hit first */
    if (e->aggi >= 0 && e->aggi < o->n && strcasecmp(o->f[e->aggi].k, e->col) == 0) return o->f[e->aggi].v;
    for (int i = 0; i < o->n; i++) if (strcasecmp(o->f[i].k, e->col) == 0) { e->aggi = i; return o->f[i].v; }
    return v_null();
}

static val eval(ctx *c, expr *e);

/* LIKE with an ESCAPE character: esc followed by any character matches that character itself */
static int like_match_esc(const char *p, size_t pn, const char *s, size_t sn, unsigned char esc) {
    size_t pi = 0, si = 0, star = (size_t)-1, ss = 0;
    while (si < sn) {
        if (pi < pn && (unsigned char)p[pi] == esc && pi + 1 < pn) {
            if (tolower((unsigned char)p[pi + 1]) == tolower((unsigned char)s[si])) { pi += 2; si++; continue; }
        } else if (pi < pn && p[pi] == '%') { star = ++pi; ss = si; continue; }
        else if (pi < pn && (p[pi] == '_' || tolower((unsigned char)p[pi]) == tolower((unsigned char)s[si]))) { pi++; si++; continue; }
        if (star == (size_t)-1) return 0;
        pi = star; si = ++ss;
    }
    while (pi < pn && p[pi] == '%' && (unsigned char)p[pi] != esc) pi++;
    return pi == pn;
}
static int like_match(const char *p, size_t pn, const char *s, size_t sn) {
    size_t pi = 0, si = 0, star = (size_t)-1, ss = 0;
    while (si < sn) {
        if (pi < pn && (p[pi] == '_' || tolower((unsigned char)p[pi]) == tolower((unsigned char)s[si]))) { pi++; si++; }
        else if (pi < pn && p[pi] == '%') { star = pi++; ss = si; }
        else if (star != (size_t)-1) { pi = star + 1; si = ++ss; }
        else return 0;
    }
    while (pi < pn && p[pi] == '%') pi++;
    return pi == pn;
}

/* an operand: 1 = 64-bit integer (*i), 2 = real (*d), 3 = integer past 64 bits (*d its nearest double) */
static int arith_kind(val v, long long *i, double *d) {
    switch (v.t) {
    case T_INT: *i = v.i; return 1;
    case T_REAL: *d = v.r; return 2;
    case T_BIG: return 3;                          /* its double only if a REAL meets it */
    default: { int k = text_num(v.s, v.n, i, d); if (k == 0) { *i = 0; return 1; } return k; }
    }
}
static int arith_wide(val v, int k, long long i, uint64_t *x) {
    if (k == 1) { bw_i64(x, i); return 1; }
    if (v.t == T_BIG) return bw_load(x, v);
    text_big(v.s, v.n, x);
    return bw_len(x, BW);
}

static val arith(ctx *c, int fn, val a, val b) {
    if (a.t == T_NULL || b.t == T_NULL) return v_null();
    if (fn == B_CAT) {
        size_t la, lb;
        const char *sa = v_str(c->ar, a, &la), *sb = v_str(c->ar, b, &lb);
        char *o = (char *)ar_alloc(c->ar, la + lb + 1);
        memcpy(o, sa, la); memcpy(o + la, sb, lb); o[la + lb] = '\0';
        return v_text(o, la + lb);
    }
    /* 64 bits while it fits: the overflow flag says when it does not */
    if (a.t == T_INT && b.t == T_INT) {
        long long r;
        switch (fn) {
        case B_ADD: if (!__builtin_add_overflow(a.i, b.i, &r)) return v_int(r); break;
        case B_SUB: if (!__builtin_sub_overflow(a.i, b.i, &r)) return v_int(r); break;
        case B_MUL: if (!__builtin_mul_overflow(a.i, b.i, &r)) return v_int(r); break;
        case B_DIV: if (b.i == 0) return v_null(); if (!(a.i == (-9223372036854775807LL - 1) && b.i == -1)) return v_int(a.i / b.i); break;
        case B_MOD: if (b.i == 0) return v_null(); if (b.i == -1) return v_int(0); return v_int(a.i % b.i);
        }
    }
    long long ia = 0, ib = 0; double da = 0, db = 0;
    int ka = arith_kind(a, &ia, &da), kb = arith_kind(b, &ib, &db);
    if (ka != 2 && kb != 2) {                       /* integers: exact, widened past 64 bits */
        uint64_t x[BW], y[BW], r[BW], m[BW];
        int ovf = 0, n;
        int na = arith_wide(a, ka, ia, x), nb = arith_wide(b, kb, ib, y);
        switch (fn) {
        case B_ADD: n = bw_add(r, x, y, bw_room(na, nb)); break;
        case B_SUB: n = bw_sub(r, x, y, bw_room(na, nb)); break;
        case B_MUL: n = bw_mul(r, x, na, y, nb); ovf = n < 0; break;
        default:
            if (nb == 1 && y[0] == 0) return v_null();
            bw_divmod(r, m, x, na, y, nb); n = BW;
            if (fn == B_MOD) memcpy(r, m, sizeof r);
            break;
        }
        val v = ovf ? v_null() : bw_val(c->ar, r, n, &ovf);
        if (ovf) { cerr(c, "integer overflow"); return v_null(); }
        return v;
    }
    if (a.t == T_BIG) da = big_num(a);
    if (b.t == T_BIG) db = big_num(b);
    double x = ka == 1 ? (double)ia : da, y = kb == 1 ? (double)ib : db;
    switch (fn) {
    case B_ADD: return v_real(x + y);
    case B_SUB: return v_real(x - y);
    case B_MUL: return v_real(x * y);
    case B_DIV: if (y == 0.0) return v_null(); return v_real(x / y);
    case B_MOD: {                                   /* both cut to integers, as SQLite does; exact */
        uint64_t X[BW], Y[BW], q[BW], m[BW];
        int nx = BW, ny = BW;
        if (ka == 2) { if (bw_from_double(X, x)) return v_null(); } else nx = arith_wide(a, ka, ia, X);
        if (kb == 2) { if (bw_from_double(Y, y)) return v_null(); } else ny = arith_wide(b, kb, ib, Y);
        if (bw_len(Y, BW) == 1 && Y[0] == 0) return v_null();
        bw_divmod(q, m, X, nx, Y, ny);
        return v_real(bw_to_double(m, BW));
    }
    }
    return v_null();
}

static val agg_result(ctx *c, expr *e) {
    if (!c->g) { cerr(c, "misuse of aggregate function"); return v_null(); }
    aggst *a = &c->g->st[e->aggi];
    switch (e->fn) {
    case A_COUNT: return v_int(a->cnt);
    case A_SUM: {
        if (!a->has) return v_null();
        if (!a->allint) {                   /* REALs too: the integers past 64 bits join the float sum now */
            double extra = 0.0;
            if (a->wsum) { uint64_t w[BW]; agg_wide_total(a, w); extra = bw_to_double(w, BW); }
            return v_real(a->sum + a->err + extra);
        }
        if (!a->wsum && a->isum == (__int128)(long long)a->isum) return v_int((long long)a->isum);
        uint64_t x[BW], y[BW]; int o = 0;
        if (a->wsum) agg_wide_total(a, x); else memset(x, 0, sizeof x);
        y[0] = (uint64_t)a->isum; y[1] = (uint64_t)((unsigned __int128)a->isum >> 64);
        bw_fill(y, 2);
        bw_add(x, x, y, BW);
        val v = bw_val(c->ar, x, BW, &o);
        if (o) { cerr(c, "integer overflow"); return v_null(); }
        return v;
    }
    case A_TOTAL: return v_real(a->sum + a->err);
    case A_AVG: if (!a->has) return v_null(); return v_real((a->sum + a->err) / (double)a->cnt);
    case A_MIN: case A_MAX: return a->has ? a->best : v_null();
    }
    return v_null();
}

/* a function of the caller's own (hdgl_create_function) */
static int call_ufunc(ctx *c, expr *e, val *res) {
    struct ufunc *u = NULL, *any = NULL;
    for (struct ufunc *x = c->db->ufuncs; x; x = x->next)
        if (!strcasecmp(x->name, e->col)) { if (x->nargs == e->nargs) { u = x; break; } if (x->nargs < 0) any = x; }
    if (!u) u = any;
    if (!u) return 0;
    hdgl_value sa[8], *av = e->nargs <= 8 ? sa : (hdgl_value *)ar_alloc(c->ar, sizeof(hdgl_value) * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) {
        val v = eval(c, e->args[i]);
        hdgl_value *h = &av[i]; memset(h, 0, sizeof *h);
        switch (v.t) {
        case T_INT: h->type = HDGL_INTEGER; h->i = v.i; h->r = (double)v.i; break;
        case T_REAL: h->type = HDGL_FLOAT; h->r = v.r; h->i = (long long)v.r; break;
        case T_TEXT: case T_BIG: { size_t l; const char *s = v_str(c->ar, v, &l); h->type = HDGL_TEXT; h->s = ar_strndup(c->ar, s, l); h->n = (int)l; break; }
        default: h->type = HDGL_NULL; break;
        }
    }
    if (c->err) { *res = v_null(); return 1; }
    hdgl_value out; memset(&out, 0, sizeof out); out.type = HDGL_NULL;
    char *err = NULL;
    if (u->fn(u->user, e->nargs, av, &out, &err) != HDGL_OK) {
        cerr(c, "%s", err ? err : "user function failed");
        free(err); *res = v_null(); return 1;
    }
    free(err);
    switch (out.type) {
    case HDGL_INTEGER: *res = v_int(out.i); break;
    case HDGL_FLOAT: *res = v_real(out.r); break;
    case HDGL_TEXT: { size_t l = out.s ? (out.n >= 0 ? (size_t)out.n : strlen(out.s)) : 0; *res = v_text(ar_strndup(c->ar, out.s ? out.s : "", l), l); break; }
    default: *res = v_null(); break;
    }
    return 1;
}

/* the longest leading part of a text that reads as a number ("12abc" -> 12, " 1.5e2x" -> 150.0, "abc" -> 0) */
static val num_prefix(ctx *c, const char *s, size_t n, int want_real) {
    size_t i = 0;
    while (i < n && isspace((unsigned char)s[i])) i++;
    size_t st = i;
    if (i < n && (s[i] == '+' || s[i] == '-')) i++;
    size_t d0 = i;
    while (i < n && isdigit((unsigned char)s[i])) i++;
    int digits = i > d0, real = 0;
    if (i < n && s[i] == '.') { size_t j = i + 1; while (j < n && isdigit((unsigned char)s[j])) j++; if (digits || j > i + 1) { real = 1; digits = 1; i = j; } }
    if (digits && i < n && (s[i] == 'e' || s[i] == 'E')) {
        size_t j = i + 1; if (j < n && (s[j] == '+' || s[j] == '-')) j++;
        size_t k = j; while (k < n && isdigit((unsigned char)s[k])) k++;
        if (k > j) { real = 1; i = k; }
    }
    if (!digits) return want_real ? v_real(0.0) : v_int(0);
    long long iv; double dv;
    int k = text_num(s + st, i - st, &iv, &dv);
    if (want_real) return v_real(k == 1 ? (double)iv : dv);
    if (k == 3) return text_bigval(c->ar, s + st, i - st);
    if (k == 1 && !real) return v_int(iv);
    return v_real(k == 1 ? (double)iv : dv);
}
/* CAST(x AS type): the type's affinity, applied the way CAST does */
static val cast_to(ctx *c, val v, int aff) {
    if (v.t == T_NULL) return v;
    switch (aff) {
    case 1: {                                       /* INTEGER */
        if (v.t == T_INT || v.t == T_BIG) return v;
        if (v.t == T_TEXT) {                        /* the leading integer only: "1e3" -> 1, "1.9" -> 1 */
            size_t i = 0, n = v.n; const char *t = v.s;
            while (i < n && isspace((unsigned char)t[i])) i++;
            size_t st = i;
            if (i < n && (t[i] == '+' || t[i] == '-')) i++;
            size_t d0 = i;
            while (i < n && isdigit((unsigned char)t[i])) i++;
            if (i == d0) return v_int(0);
            long long iv; double dv;
            int k = text_num(t + st, i - st, &iv, &dv);
            return k == 1 ? v_int(iv) : text_bigval(c->ar, t + st, i - st);
        }
        val r = v;
        if (r.t != T_REAL) return r;
        if (r.r != r.r) return v_int(0);
        if (r.r >= 9.2233720368547758e18) return v_int(9223372036854775807LL);
        if (r.r <= -9.2233720368547758e18) return v_int(-9223372036854775807LL - 1);
        return v_int((long long)r.r);
    }
    case 4:                                         /* REAL */
        if (v.t == T_REAL) return v;
        if (v.t == T_INT) return v_real((double)v.i);
        if (v.t == T_BIG) return v_real(big_num(v));
        return num_prefix(c, v.s, v.n, 1);
    case 2: case 3: case 0: {                       /* TEXT (BLOB / none: the text form) */
        if (v.t == T_TEXT) return v;
        size_t l; const char *t = v_str(c->ar, v, &l); return v_text(t, l);
    }
    default: {                                      /* NUMERIC */
        if (v.t != T_TEXT) return v;
        val r = num_prefix(c, v.s, v.n, 0);
        if (r.t == T_REAL && r.r == floor(r.r) && fabs(r.r) < 9.2e18) {
            /* "1.0" stays REAL only when it had a fraction or exponent: SQLite makes 3.0 -> 3 */
            return v_int((long long)r.r);
        }
        return r;
    }
    }
}
static val call_func(ctx *c, expr *e) {
    const char *f = e->col;
    int n = e->nargs;
    if (c->db->ufuncs && f[0] != '_') { val r; if (call_ufunc(c, e, &r)) return r; }
    val a = n > 0 ? eval(c, e->args[0]) : v_null();
    if (!strcmp(f, "__is")) { val b = eval(c, e->args[1]); if (a.t == T_NULL || b.t == T_NULL) return v_int(a.t == b.t); return v_int(v_cmp_aff(a, b) == 0); }
    if (!strcasecmp(f, "COALESCE") || !strcasecmp(f, "IFNULL")) {
        for (int i = 0; i < n; i++) { val v = i ? eval(c, e->args[i]) : a; if (v.t != T_NULL) return v; }
        return v_null();
    }
    if (!strcasecmp(f, "MIN") || !strcasecmp(f, "MAX")) {   /* scalar, 2+ args */
        int mx = !strcasecmp(f, "MAX");
        val best = a;
        for (int i = 1; i < n; i++) { val v = eval(c, e->args[i]); if (v.t == T_NULL) return v_null(); if (best.t == T_NULL) return v_null(); int k = v_cmp(v, best); if (mx ? k > 0 : k < 0) best = v; }
        return best;
    }
    /* no arguments: the connection's counters, a random integer */
    if (!strcasecmp(f, "LAST_INSERT_ROWID") || !strcasecmp(f, "CHANGES") || !strcasecmp(f, "TOTAL_CHANGES") || !strcasecmp(f, "RANDOM")) {
        if (n != 0) { cerr(c, "wrong number of arguments to function %s()", f); return v_null(); }
        if (f[0] == 'L' || f[0] == 'l') return v_int(c->db->last_rowid);
        if (f[0] == 'C' || f[0] == 'c') return v_int(c->db->changes);
        if (f[0] == 'T' || f[0] == 't') return v_int(c->db->total_changes);
        static uint64_t ra = 0x243F6A8885A308D3ULL, rb = 0x13198A2E03707344ULL;   /* the ladder: SCALE_PHI, then the fold */
        if (ra == 0x243F6A8885A308D3ULL) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); ra ^= (uint64_t)t.tv_nsec; rb ^= (uint64_t)t.tv_sec; }
        uint64_t x = ra + rb; rb = ra; ra = x;
        rb ^= (ra << 21 | ra >> 43); ra += (rb << 13 | rb >> 51); rb ^= (ra << 34 | ra >> 30); ra += rb;
        return v_int((long long)ra);
    }
    if (n < 1) { cerr(c, "wrong number of arguments to function %s()", f); return v_null(); }
    if (!strcasecmp(f, "LIKE")) {           /* like(pattern, text [, escape]) = text LIKE pattern */
        if (n < 2 || n > 3) { cerr(c, "wrong number of arguments to function %s()", f); return v_null(); }
        val b = eval(c, e->args[1]);
        if (a.t == T_NULL || b.t == T_NULL) return v_null();
        size_t la, lb; const char *sa = v_str(c->ar, a, &la), *sb = v_str(c->ar, b, &lb);
        if (n == 3) {
            val x = eval(c, e->args[2]);
            if (x.t == T_NULL) return v_null();
            size_t lx; const char *sx = v_str(c->ar, x, &lx);
            if (lx != 1) { cerr(c, "ESCAPE expression must be a single character"); return v_null(); }
            return v_int(like_match_esc(sa, la, sb, lb, (unsigned char)sx[0]));
        }
        return v_int(like_match(sa, la, sb, lb));
    }
    if (!strcasecmp(f, "IIF")) {
        if (n != 3) { cerr(c, "wrong number of arguments to function %s()", f); return v_null(); }
        return a.t != T_NULL && v_truthy(a) ? eval(c, e->args[1]) : eval(c, e->args[2]);
    }
    if (!strcasecmp(f, "NULLIF")) {
        if (n != 2) { cerr(c, "wrong number of arguments to function %s()", f); return v_null(); }
        val b = eval(c, e->args[1]);
        if (a.t == T_NULL || b.t == T_NULL) return a;
        return v_cmp_aff(a, b) == 0 ? v_null() : a;
    }
    if (!strcasecmp(f, "QUOTE")) {
        if (a.t == T_NULL) return v_text("NULL", 4);
        if (a.t != T_TEXT) { size_t l; const char *t = v_str(c->ar, a, &l); return v_text(t, l); }
        sbuf b = {0}; sb_putn(&b, "'", 1);
        for (size_t i = 0; i < a.n; i++) { if (a.s[i] == '\'') sb_putn(&b, "'", 1); sb_putn(&b, a.s + i, 1); }
        sb_putn(&b, "'", 1);
        val r = v_text(ar_strndup(c->ar, b.s, b.n), b.n); free(b.s); return r;
    }
    if (!strcasecmp(f, "CHAR")) {
        sbuf b = {0};
        for (int i = 0; i < n; i++) {
            val v = i ? eval(c, e->args[i]) : a;
            long long u = v.t == T_NULL ? 0 : (long long)v_num(v);
            if (u < 0 || u > 0x10FFFF) u = 0xFFFD;
            char o[4]; size_t k;
            if (u < 0x80) { o[0] = (char)u; k = 1; }
            else if (u < 0x800) { o[0] = (char)(0xC0 | u >> 6); o[1] = (char)(0x80 | (u & 63)); k = 2; }
            else if (u < 0x10000) { o[0] = (char)(0xE0 | u >> 12); o[1] = (char)(0x80 | (u >> 6 & 63)); o[2] = (char)(0x80 | (u & 63)); k = 3; }
            else { o[0] = (char)(0xF0 | u >> 18); o[1] = (char)(0x80 | (u >> 12 & 63)); o[2] = (char)(0x80 | (u >> 6 & 63)); o[3] = (char)(0x80 | (u & 63)); k = 4; }
            sb_putn(&b, o, k);
        }
        val r = v_text(ar_strndup(c->ar, b.s ? b.s : "", b.n), b.n); free(b.s); return r;
    }
    if (!strcasecmp(f, "TYPEOF")) {
        static const char *nm[] = { "null", "integer", "real", "text", "integer" };
        return v_text(nm[a.t], strlen(nm[a.t]));
    }
    if (a.t == T_NULL) return v_null();
    if (!strcasecmp(f, "LOWER") || !strcasecmp(f, "UPPER")) {
        size_t l; const char *s = v_str(c->ar, a, &l);
        char *o = ar_strndup(c->ar, s, l);
        for (size_t i = 0; i < l; i++) o[i] = (char)(f[0] == 'L' || f[0] == 'l' ? tolower((unsigned char)o[i]) : toupper((unsigned char)o[i]));
        return v_text(o, l);
    }
    if (!strcasecmp(f, "LENGTH")) {
        size_t l; const char *s = v_str(c->ar, a, &l);
        long long cnt = 0; for (size_t i = 0; i < l; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) cnt++;
        return v_int(cnt);
    }
    if (!strcasecmp(f, "ABS")) {
        if (a.t == T_INT) return a.i < 0 ? v_negate(c->ar, a) : a;
        if (a.t == T_BIG) return big_neg_p(a) ? v_negate(c->ar, a) : a;
        return v_real(fabs(v_num(a)));
    }
    if (!strcasecmp(f, "ROUND")) {
        int digits = n > 1 ? (int)v_num(eval(c, e->args[1])) : 0;
        double x = v_num(a);
        if (digits < 0) digits = 0;
        if (digits > 30) digits = 30;
        if (!(fabs(x) < 4503599627370496.0)) return v_real(x);
        /* round the exact binary value, as SQLite does (x * 10^d would round twice) */
        char nb[400];
        snprintf(nb, sizeof nb, "%.*f", digits, x);
        return v_real(strtod(nb, NULL));
    }
    if (!strcasecmp(f, "SUBSTR")) {
        size_t l; const char *s = v_str(c->ar, a, &l);
        long long st = n > 1 ? (long long)v_num(eval(c, e->args[1])) : 1;
        long long len = n > 2 ? (long long)v_num(eval(c, e->args[2])) : (long long)l;
        if (st < 0) st = (long long)l + st + 1;
        if (st < 1) { len += st - 1; st = 1; }
        if (st > (long long)l || len <= 0) return v_text("", 0);
        if (st - 1 + len > (long long)l) len = (long long)l - (st - 1);
        return v_text(s + st - 1, (size_t)len);
    }
    if (!strcasecmp(f, "INSTR")) {
        if (n != 2) { cerr(c, "wrong number of arguments to function %s()", f); return v_null(); }
        val b = eval(c, e->args[1]); if (b.t == T_NULL) return v_null();
        size_t l, m; const char *x = v_str(c->ar, a, &l), *y = v_str(c->ar, b, &m);
        if (m == 0) return v_int(1);
        for (size_t i = 0; i + m <= l; i++) if (!memcmp(x + i, y, m)) {
            long long cnt = 1; for (size_t k = 0; k < i; k++) if (((unsigned char)x[k] & 0xC0) != 0x80) cnt++;
            return v_int(cnt);
        }
        return v_int(0);
    }
    if (!strcasecmp(f, "REPLACE")) {
        if (n != 3) { cerr(c, "wrong number of arguments to function %s()", f); return v_null(); }
        val b = eval(c, e->args[1]), r = eval(c, e->args[2]);
        if (b.t == T_NULL || r.t == T_NULL) return v_null();
        size_t l, m, k; const char *x = v_str(c->ar, a, &l), *y = v_str(c->ar, b, &m), *z = v_str(c->ar, r, &k);
        if (m == 0) return v_text(x, l);
        sbuf o = {0};
        for (size_t i = 0; i < l;) { if (i + m <= l && !memcmp(x + i, y, m)) { sb_putn(&o, z, k); i += m; } else { sb_putn(&o, x + i, 1); i++; } }
        val res = v_text(ar_strndup(c->ar, o.s ? o.s : "", o.n), o.n); free(o.s); return res;
    }
    if (!strcasecmp(f, "TRIM") || !strcasecmp(f, "LTRIM") || !strcasecmp(f, "RTRIM")) {
        size_t l, m = 1; const char *x = v_str(c->ar, a, &l), *set = " ";
        if (n > 1) { val b = eval(c, e->args[1]); if (b.t == T_NULL) return v_null(); set = v_str(c->ar, b, &m); }
        int lt = f[0] != 'R' && f[0] != 'r', rt = f[0] != 'L' && f[0] != 'l';
        size_t i = 0, j = l;
        if (lt) while (i < j && memchr(set, x[i], m)) i++;
        if (rt) while (j > i && memchr(set, x[j - 1], m)) j--;
        return v_text(x + i, j - i);
    }
    if (!strcasecmp(f, "UNICODE")) {
        size_t l; const unsigned char *x = (const unsigned char *)v_str(c->ar, a, &l);
        if (!l) return v_null();
        unsigned u = x[0]; int extra = u >= 0xF0 ? 3 : u >= 0xE0 ? 2 : u >= 0xC0 ? 1 : 0;
        if (extra) u &= 0x3Fu >> extra;
        for (int k = 1; k <= extra && (size_t)k < l; k++) u = u << 6 | (x[k] & 63);
        return v_int(u);
    }
    if (!strcasecmp(f, "HEX")) {
        size_t l; const char *x = v_str(c->ar, a, &l);
        char *o = (char *)ar_alloc(c->ar, l * 2 + 1);
        for (size_t i = 0; i < l; i++) { static const char hx[] = "0123456789ABCDEF"; o[2 * i] = hx[(unsigned char)x[i] >> 4]; o[2 * i + 1] = hx[x[i] & 15]; }
        o[l * 2] = 0; return v_text(o, l * 2);
    }
    if (!strcasecmp(f, "SIGN")) {
        if (a.t == T_TEXT) { long long ti; double td; int k = text_num(a.s, a.n, &ti, &td); if (!k) return v_null(); if (k == 1) return v_int(ti > 0 ? 1 : ti < 0 ? -1 : 0); return v_int(td > 0 ? 1 : td < 0 ? -1 : 0); }
        if (a.t == T_INT) return v_int(a.i > 0 ? 1 : a.i < 0 ? -1 : 0);
        if (a.t == T_BIG) return v_int(big_neg_p(a) ? -1 : 1);
        double d = v_num(a); return v_int(d > 0 ? 1 : d < 0 ? -1 : 0);
    }
    if (!strcasecmp(f, "PHI")) {
        size_t l; const char *s = v_str(c->ar, a, &l);
        char *k = ar_strndup(c->ar, s, l);
        char tmp[17]; snprintf(tmp, sizeof tmp, "%016llx", (unsigned long long)zchg_store_phi_addr(k));
        return v_text(ar_strndup(c->ar, tmp, 16), 16);
    }
    cerr(c, "no such function: %s", f);
    return v_null();
}

static val eval(ctx *c, expr *e) {
    if (c->err || !e) return v_null();
    switch (e->op) {
    case X_LIT: return e->lit;
    case X_PARAM: return (c->db && e->fn < c->db->nparams) ? c->db->params[e->fn] : v_null();
    case X_COL:
        if (e->src >= 0) {
            source *s = &c->src[e->src];
            if (e->cix && s->srow >= 0) return s->snap->cols[(size_t)(e->cix - 1) * s->snap->cap + (size_t)s->srow];
            if (e->cix && s->rec) {
                if (s->prec == s->rec && s->aligned) return s->obj.f[e->cix - 1].v;   /* decoded row already open */
                colcache *cc = (colcache *)s->rec->_cols;      /* decoded row cached on the record */
                if (cc && !s->history && cc->aligned && cc->sc == (const void *)s->sc && cc->gen == c->db->gen) {
                    s->obj.f = cc->f; s->obj.n = cc->n; s->aligned = 1; s->prec = s->rec;
                    return cc->f[e->cix - 1].v;
                }
            }
            return col_value(c, s, e);
        }
        for (int i = 0; i < c->nsrc; i++) {
            source *s = &c->src[i];
            if (!s->rec || s->sc) continue;
            jfield *f = jobj_find(src_obj(c, s), e->col);
            if (f) return f->v;
        }
        return v_null();
    case X_NEG: {
        val v = eval(c, e->a);
        if (v.t == T_NULL) return v;
        if (v_isint(v)) return v_negate(c->ar, v);
        return v_real(-v_num(v));
    }
    case X_NOT: { val v = eval(c, e->a); if (v.t == T_NULL) return v; return v_int(!v_truthy(v)); }
    case X_AND: {
        val a = eval(c, e->a);
        if (a.t != T_NULL && !v_truthy(a)) return v_int(0);
        val b = eval(c, e->b);
        if (b.t != T_NULL && !v_truthy(b)) return v_int(0);
        if (a.t == T_NULL || b.t == T_NULL) return v_null();
        return v_int(1);
    }
    case X_OR: {
        val a = eval(c, e->a);
        if (a.t != T_NULL && v_truthy(a)) return v_int(1);
        val b = eval(c, e->b);
        if (b.t != T_NULL && v_truthy(b)) return v_int(1);
        if (a.t == T_NULL || b.t == T_NULL) return v_null();
        return v_int(0);
    }
    case X_ISNULL: { val v = eval(c, e->a); return v_int((v.t == T_NULL) != e->neg); }
    case X_CASE: {
        val b = e->a ? eval(c, e->a) : v_null();
        for (int i = 0; i + 1 < e->nargs; i += 2) {
            val w = eval(c, e->args[i]);
            int hit = e->a ? (b.t != T_NULL && w.t != T_NULL && v_cmp_aff(b, w) == 0) : (w.t != T_NULL && v_truthy(w));
            if (hit) return eval(c, e->args[i + 1]);
        }
        return e->c ? eval(c, e->c) : v_null();
    }
    case X_CAST: return cast_to(c, eval(c, e->a), e->fn);
    case X_LIKE: {
        val a = eval(c, e->a), b = eval(c, e->b);
        if (a.t == T_NULL || b.t == T_NULL) return v_null();
        size_t la, lb; const char *sa = v_str(c->ar, a, &la), *sb = v_str(c->ar, b, &lb);
        if (e->c) {
            val x = eval(c, e->c);
            if (x.t == T_NULL) return v_null();
            size_t lx; const char *sx = v_str(c->ar, x, &lx);
            if (lx != 1) { cerr(c, "ESCAPE expression must be a single character"); return v_null(); }
            return v_int(like_match_esc(sb, lb, sa, la, (unsigned char)sx[0]) != e->neg);
        }
        return v_int(like_match(sb, lb, sa, la) != e->neg);
    }
    case X_BETWEEN: {
        val a = eval(c, e->a), lo = eval(c, e->b), hi = eval(c, e->c);
        if (a.t == T_NULL || lo.t == T_NULL || hi.t == T_NULL) return v_null();
        int in = v_cmp_aff(a, lo) >= 0 && v_cmp_aff(a, hi) <= 0;
        return v_int(in != e->neg);
    }
    case X_IN: {
        val a = eval(c, e->a);
        if (a.t == T_NULL) return v_null();
        int sawnull = 0;
        for (int i = 0; i < e->nargs; i++) {
            val b = eval(c, e->args[i]);
            if (b.t == T_NULL) { sawnull = 1; continue; }
            if (v_cmp_aff(a, b) == 0) return v_int(!e->neg);
        }
        if (sawnull) return v_null();
        return v_int(e->neg);
    }
    case X_BIN: {
        val a = eval(c, e->a), b = eval(c, e->b);
        if (e->fn <= B_GE) {
            if (a.t == T_NULL || b.t == T_NULL) return v_null();
            int k = v_cmp_aff(a, b);
            switch (e->fn) {
            case B_EQ: return v_int(k == 0); case B_NE: return v_int(k != 0);
            case B_LT: return v_int(k < 0);  case B_LE: return v_int(k <= 0);
            case B_GT: return v_int(k > 0);  default: return v_int(k >= 0);
            }
        }
        return arith(c, e->fn, a, b);
    }
    case X_FUNC: return call_func(c, e);
    case X_AGG: return agg_result(c, e);
    }
    return v_null();
}

/* ============================================================================
 * Planning helpers
 * ============================================================================ */

static source *find_src(ctx *c, const char *name, int *idx) {
    for (int i = 0; i < c->nsrc; i++) {
        source *s = &c->src[i];
        if ((s->alias && !strcasecmp(s->alias, name)) || (!s->alias && !strcasecmp(s->tname, name))) { *idx = i; return s; }
    }
    for (int i = 0; i < c->nsrc; i++) if (!strcasecmp(c->src[i].tname, name)) { *idx = i; return &c->src[i]; }
    return NULL;
}

/* sqlite_master's columns over the schema rows: type, name, tbl_name, rootpage, sql */
static int master_col(ctx *c, expr *e) {
    source *m = NULL;
    if (e->tbl) { int idx; m = find_src(c, e->tbl, &idx); if (!m || !m->master) return 0; }
    else { for (int i = 0; i < c->nsrc; i++) if (c->src[i].master) { m = &c->src[i]; break; } if (!m || c->nsrc != 1) return 0; }
    if (!strcasecmp(e->col, "type")) { e->op = X_LIT; e->lit = v_text("table", 5); return 1; }
    if (!strcasecmp(e->col, "rootpage")) { e->op = X_LIT; e->lit = v_int(0); return 1; }
    if (!strcasecmp(e->col, "tbl_name")) e->col = (char *)"name";
    return 0;
}
static int resolve(ctx *c, expr *e, int allow_agg) {
    if (!e || c->err) return c->err ? -1 : 0;
    switch (e->op) {
    case X_COL: {
        if (master_col(c, e)) return 0;
        int sp = spec_of(e->col);
        if (e->tbl) {
            int idx;
            source *s = find_src(c, e->tbl, &idx);
            if (!s) { cerr(c, "no such column: %s.%s", e->tbl, e->col); return -1; }
            e->src = idx;
            if (s->sc && col_index(s->sc, e->col) >= 0) { e->spec = SP_NONE; e->cix = col_index(s->sc, e->col) + 1; return 0; }
            e->spec = sp;
            if (!sp && s->sc) { cerr(c, "no such column: %s.%s", e->tbl, e->col); return -1; }
            return 0;
        }
        for (int i = 0; i < c->nsrc; i++)
            if (c->src[i].sc && col_index(c->src[i].sc, e->col) >= 0) { e->src = i; e->spec = SP_NONE; e->cix = col_index(c->src[i].sc, e->col) + 1; return 0; }
        for (int i = 0; i < c->nsrc; i++)
            if (c->src[i].derived) for (int j = 0; j < c->src[i].nd; j++)
                if (!strcasecmp(c->src[i].dnames[j], e->col)) { e->src = i; e->spec = SP_NONE; e->cix = 0; return 0; }
        if (sp) { if (c->nsrc == 0) { cerr(c, "no such column: %s", e->col); return -1; } e->src = 0; e->spec = sp; return 0; }
        int schemaless = 0;
        for (int i = 0; i < c->nsrc; i++) if (!c->src[i].sc && !c->src[i].derived) schemaless++;
        if (!schemaless && c->s) {
            /* a select-list alias, as SQLite allows in WHERE / GROUP BY / HAVING */
            for (int k = 0; k < c->s->ncols; k++) {
                rcol *rc = &c->s->cols[k];
                if (rc->alias && rc->e && !strcasecmp(rc->alias, e->col) && rc->e != e) {
                    *e = *rc->e;
                    return resolve(c, e, allow_agg);
                }
            }
        }
        if (!schemaless) { cerr(c, "no such column: %s", e->col); return -1; }
        if (c->nsrc == 1) e->src = 0;
        return 0;
    }
    case X_AGG:
        if (!allow_agg) { cerr(c, "misuse of aggregate function"); return -1; }
        if (e->a) resolve(c, e->a, 0);
        if (c->naggs == c->aggcap) { c->aggcap = c->aggcap ? c->aggcap * 2 : 8; c->aggs = (expr **)realloc(c->aggs, sizeof(expr *) * (size_t)c->aggcap); if (!c->aggs) abort(); }
        e->aggi = c->naggs;
        c->aggs[c->naggs++] = e;
        return c->err ? -1 : 0;
    default: break;
    }
    resolve(c, e->a, allow_agg); resolve(c, e->b, allow_agg); resolve(c, e->c, allow_agg);
    for (int i = 0; i < e->nargs; i++) resolve(c, e->args[i], allow_agg);
    return c->err ? -1 : 0;
}

/* bitmask of sources an expression reads; ~0 when unknown */
static unsigned refmask(expr *e) {
    if (!e) return 0;
    if (e->op == X_COL) return e->src < 0 ? ~0u : (1u << e->src);
    if (e->op == X_AGG) return ~0u;
    unsigned m = refmask(e->a) | refmask(e->b) | refmask(e->c);
    for (int i = 0; i < e->nargs; i++) m |= refmask(e->args[i]);
    return m;
}

static int conjuncts(expr *e, expr **out, int max, int n) {
    if (!e || n >= max) return n;
    if (e->op == X_AND) { n = conjuncts(e->a, out, max, n); return conjuncts(e->b, out, max, n); }
    out[n++] = e;
    return n;
}

/* is expr a column of source i usable as an index probe target? */
static int probe_mode(source *s, int i, expr *e) {
    if (!e || e->op != X_COL || e->src != i || s->history) return M_SCAN;
    if (e->spec == SP_PHI) return M_PHI;
    if (e->spec == SP_KEY) return M_KEY;
    if (e->spec == SP_ROWID) return M_PK;
    if (e->spec == SP_NONE && s->sc && s->sc->key >= 0 && !strcasecmp(s->sc->defs[s->sc->key].name, e->col)) return M_PK;
    return M_SCAN;
}

static void plan_source(ctx *c, int i, expr *cond, unsigned allowed) {
    source *s = &c->src[i];
    expr *cj[64];
    int n = conjuncts(cond, cj, 64, 0);
    int best = M_SCAN; expr *bp = NULL, *bi = NULL;
    for (int k = 0; k < n; k++) {
        expr *e = cj[k];
        if (e->op != X_BIN || e->fn != B_EQ) continue;
        for (int side = 0; side < 2; side++) {
            expr *in = side ? e->b : e->a, *pr = side ? e->a : e->b;
            if (refmask(in) != (1u << i)) continue;
            unsigned pm = refmask(pr);
            if (pm & ~allowed) continue;
            int m = probe_mode(s, i, in);
            if (m != M_SCAN) { if (best == M_SCAN || best == M_HASH) { best = m; bp = pr; bi = in; } }
            else if (i > 0 && pm != 0 && best == M_SCAN) { best = M_HASH; bp = pr; bi = in; }
        }
    }
    s->mode = best; s->probe = bp; s->inner = bi;
    /* the join condition is exactly the key equality the probe already met */
    s->on_skip = i > 0 && n == 1 && cond == s->on && (best == M_PK || best == M_KEY || best == M_PHI);
}

/* iterate rows of a source's table (index or history) */
static int rec_in_table(source *s, zchg_store_record_t *r) {
    return r && !r->deleted && strncmp(r->record_type, s->tname, ZCHG_STORE_TYPE_MAX) == 0;
}

static void hist_cb(zchg_store_record_t *r, void *user) {
    source *s = (source *)user;
    if (s->nhist == s->hcap) { s->hcap = s->hcap ? s->hcap * 2 : 64; s->hist = (zchg_store_record_t **)realloc(s->hist, sizeof(*s->hist) * s->hcap); if (!s->hist) abort(); }
    zchg_store_record_t *cp = (zchg_store_record_t *)malloc(sizeof *cp);
    if (!cp) abort();
    *cp = *r;
    cp->_next = (struct zchg_store_record *)(uintptr_t)(s->nhist + 1);   /* copy only: file-order sequence for a stable sort */
    cp->_cols = NULL;
    cp->key = r->key ? xstrdup(r->key) : NULL;
    cp->payload = (char *)malloc(r->payload_len + 1);
    if (!cp->payload) abort();
    memcpy(cp->payload, r->payload, r->payload_len); cp->payload[r->payload_len] = '\0';
    s->hist[s->nhist++] = cp;
}

static int hist_cmp(const void *a, const void *b) {
    const zchg_store_record_t *x = *(zchg_store_record_t *const *)a, *y = *(zchg_store_record_t *const *)b;
    if (x->last_ts != y->last_ts) return x->last_ts < y->last_ts ? -1 : 1;
    uintptr_t a1 = (uintptr_t)x->_next, b1 = (uintptr_t)y->_next;      /* same millisecond: keep file order */
    return a1 < b1 ? -1 : a1 > b1;
}

static void hash_canon(ctx *c, expr *e, sbuf *b, int *isnull) {
    val v = eval(c, e);
    b->n = 0;
    *isnull = v.t == T_NULL;
    if (!*isnull) v_canon(b, v, 1);
}

static void build_hash(ctx *c, int i) {
    source *s = &c->src[i];
    sbuf kb = {0};
    zchg_store_t *st = c->db->store;
    zchg_store_record_t **rows = NULL;
    if (!s->history) zchg_store_prefetch_type(st, s->tname);
    size_t n = s->history ? s->nhist : zchg_store_type_rows(st, s->tname, &rows);
    for (size_t k = 0; k < n && !c->err; k++) {
        zchg_store_record_t *r = s->history ? s->hist[k] : rows[k];
        if (!s->history && r->deleted) continue;
        row_reset(c);
        s->rec = r; s->prec = NULL; s->srow = -1;
        int isnull;
        hash_canon(c, s->inner, &kb, &isnull);
        if (isnull) continue;
        hent *h = ht_get(&s->ht, kb.s, kb.n, 1);
        hent_push(h, r);
    }
    s->rec = NULL; s->srow = -1;
    free(kb.s);
    row_reset(c);
}

/* ============================================================================
 * Row sink: WHERE -> group / distinct / order / emit / update / delete
 * ============================================================================ */

static int emit_vals(ctx *c, val *v) {
    if (c->offset > 0) { c->offset--; return 0; }
    if (c->limit >= 0 && c->emitted >= c->limit) return 1;
    if (c->vcb) {
        c->emitted++;
        if (c->vcb(c->user, c->nout, v, c->oname)) { c->aborted = 1; return 1; }
        return c->limit >= 0 && c->emitted >= c->limit;
    }
    char **sv = (char **)ar_alloc(c->ar, sizeof(char *) * (size_t)(c->nout ? c->nout : 1));
    for (int i = 0; i < c->nout; i++) sv[i] = (char *)v_str(c->ar, v[i], NULL);
    c->emitted++;
    if (c->cb && c->cb(c->user, c->nout, sv, c->oname)) { c->aborted = 1; return 1; }
    if (c->limit >= 0 && c->emitted >= c->limit) return 1;
    return 0;
}

/* evaluate output columns for the current row/group, then dedupe/sort/emit */
static int produce(ctx *c) {
    val *v = (val *)ar_alloc(c->ar, sizeof(val) * (size_t)(c->nout ? c->nout : 1));
    for (int i = 0; i < c->nout; i++) v[i] = eval(c, c->oexpr[i]);
    if (c->err) return 1;
    if (c->s->distinct) {
        sbuf kb = {0};
        for (int i = 0; i < c->nout; i++) v_canon(&kb, v[i], 0);
        hent *h = ht_get(&c->dist, kb.s ? kb.s : "", kb.n, 0);
        if (h) { free(kb.s); return 0; }
        ht_get(&c->dist, kb.s ? kb.s : "", kb.n, 1);
        free(kb.s);
    }
    if (c->s->norder) {
        if (c->nrows == c->rcap) { c->rcap = c->rcap ? c->rcap * 2 : 256; c->rows = (orow *)realloc(c->rows, sizeof(orow) * c->rcap); if (!c->rows) abort(); }
        orow *o = &c->rows[c->nrows++];
        o->out = (val *)malloc(sizeof(val) * (size_t)(c->nout ? c->nout : 1));
        o->keys = (val *)malloc(sizeof(val) * (size_t)c->s->norder);
        if (!o->out || !o->keys) abort();
        for (int i = 0; i < c->nout; i++) o->out[i] = v_keep(v[i]);
        for (int k = 0; k < c->s->norder; k++) {
            ordt *ot = &c->s->order[k];
            o->keys[k] = ot->outcol >= 0 ? v_keep(v[ot->outcol]) : v_keep(eval(c, ot->e));
        }
        return c->err ? 1 : 0;
    }
    return emit_vals(c, v);
}

static group *group_find(ctx *c, const char *k, size_t kl) {
    if (!c->gb) { c->gnb = 1024; c->gb = (group **)calloc(c->gnb, sizeof(group *)); if (!c->gb) abort(); }
    uint64_t h = khash(k, kl);
    for (group *g = c->gb[h % c->gnb]; g; g = g->hnext) if (g->kl == kl && !memcmp(g->k, k, kl)) return g;
    if (c->gcount > c->gnb * 2) {
        size_t nb = c->gnb * 4;
        group **b = (group **)calloc(nb, sizeof(group *));
        if (!b) abort();
        for (group *g = c->ghead; g; g = g->next) { uint64_t y = khash(g->k, g->kl); g->hnext = b[y % nb]; b[y % nb] = g; }
        free(c->gb); c->gb = b; c->gnb = nb;
    }
    group *g = (group *)calloc(1, sizeof(group));
    if (!g) abort();
    g->k = (char *)malloc(kl ? kl : 1); if (!g->k) abort();
    memcpy(g->k, k, kl); g->kl = kl;
    g->recs = (zchg_store_record_t **)calloc((size_t)(c->nsrc ? c->nsrc : 1), sizeof(*g->recs));
    g->st = (aggst *)calloc((size_t)(c->naggs ? c->naggs : 1), sizeof(aggst));
    if (!g->recs || !g->st) abort();
    for (int i = 0; i < c->naggs; i++) g->st[i].allint = 1;
    for (int i = 0; i < c->nsrc; i++) g->recs[i] = c->src[i].rec;
    uint64_t y = khash(k, kl);
    g->hnext = c->gb[y % c->gnb]; c->gb[y % c->gnb] = g;
    if (c->gtail) c->gtail->next = g; else c->ghead = g;
    c->gtail = g; c->gcount++;
    return g;
}

static void agg_step(ctx *c, group *g) {
    for (int i = 0; i < c->naggs; i++) {
        expr *e = c->aggs[i];
        aggst *a = &g->st[i];
        if (!e->a) { a->cnt++; continue; }
        val v = eval(c, e->a);
        if (v.t == T_NULL) continue;
        a->cnt++;
        if (e->fn == A_MIN || e->fn == A_MAX) {
            if (!a->has || (e->fn == A_MIN ? v_cmp(v, a->best) < 0 : v_cmp(v, a->best) > 0)) { v_drop(&a->best); a->best = v_keep(v); }
            a->has = 1;
            continue;
        }
        a->has = 1;
        long long i2; double d;
        if (v.t == T_INT) { a->isum += v.i; kbn_add(a, (double)v.i); }
        else if (v.t == T_REAL) { a->allint = 0; kbn_add(a, v.r); }
        else if (v.t == T_BIG) { uint64_t x[BW]; int n = bw_load(x, v); agg_wide(a, x, n); if (e->fn != A_SUM) kbn_add(a, bw_to_double(x, n)); }
        else {
            int k = text_num(v.s, v.n, &i2, &d);
            if (k == 1) { a->isum += i2; kbn_add(a, d); }
            else if (k == 3) { uint64_t x[BW]; text_big(v.s, v.n, x); agg_wide(a, x, bw_len(x, BW)); if (e->fn != A_SUM) kbn_add(a, d); }
            else { a->allint = 0; kbn_add(a, k ? d : 0.0); }
        }
    }
}

static void pend_push(ctx *c, const char *oldk, const char *newk, char *json, const char *ref) {
    if (c->npend == c->pcap) {
        c->pcap = c->pcap ? c->pcap * 2 : 64;
        c->pk_old = (char **)realloc(c->pk_old, sizeof(char *) * c->pcap);
        c->pk_new = (char **)realloc(c->pk_new, sizeof(char *) * c->pcap);
        c->pj = (char **)realloc(c->pj, sizeof(char *) * c->pcap);
        c->pref = (char **)realloc(c->pref, sizeof(char *) * c->pcap);
        if (!c->pk_old || !c->pk_new || !c->pj || !c->pref) abort();
    }
    c->pk_old[c->npend] = xstrdup(oldk);
    c->pk_new[c->npend] = newk ? xstrdup(newk) : NULL;
    c->pj[c->npend] = json;
    c->pref[c->npend] = ref ? xstrdup(ref) : NULL;
    c->npend++;
}

static int update_row(ctx *c);

static int row_done(ctx *c) {
    expr *where = c->use_resid ? c->resid : c->s->where;
    if (where) {
        val w = eval(c, where);
        if (c->err) return 1;
        if (!v_truthy(w)) return 0;
    }
    if (c->mode == S_DELETE) {
        zchg_store_record_t *r = c->src[0].rec;
        if (!r->key) { cerr(c, "row %016llx was written by v0.2 without its key; delete it with the C API", (unsigned long long)r->phi_addr); return 1; }
        pend_push(c, r->key, NULL, NULL, NULL);
        return 0;
    }
    if (c->mode == S_UPDATE) return update_row(c);
    if (c->grouped && c->s->ngroup == 0) {          /* one group: no key, no lookup */
        if (!c->ghead) group_find(c, "", 0);
        agg_step(c, c->ghead);
        return c->err ? 1 : 0;
    }
    if (c->grouped) {
        sbuf *kb = &c->kb;
        kb->n = 0;
        for (int i = 0; i < c->s->ngroup; i++) v_canon(kb, eval(c, c->s->group[i]), 0);
        if (c->err) return 1;
        group *g = group_find(c, kb->s ? kb->s : "", kb->n);
        agg_step(c, g);
        return c->err ? 1 : 0;
    }
    return produce(c);
}

static int run_level(ctx *c, int lvl);

static int is_const(expr *e) { return e && refmask(e) == 0 && (e->op == X_LIT || e->op == X_PARAM || e->op == X_NEG); }

/* split WHERE into compiled filters + residual expression (once per plan) */
static void compile_filters(ctx *c, arena *pa) {
    if (!c->s->where || c->nsrc < 1 || c->src[0].history || !c->src[0].sc) return;
    expr *cj[64];
    int n = conjuncts(c->s->where, cj, 64, 0);
    if (n >= 64) return;
    c->flt = (struct cfilt *)ar_zalloc(pa, sizeof(struct cfilt) * (size_t)n);
    expr *resid = NULL;
    for (int i = 0; i < n; i++) {
        expr *e = cj[i], *col = NULL, *k = NULL; int fn = -1;
        if (e->op == X_BIN && e->fn <= B_GE) {
            static const int flip[] = { B_EQ, B_NE, B_GT, B_GE, B_LT, B_LE };
            if (e->a->op == X_COL && e->a->src == 0 && e->a->spec == SP_NONE && is_const(e->b)) { col = e->a; k = e->b; fn = e->fn; }
            else if (e->b->op == X_COL && e->b->src == 0 && e->b->spec == SP_NONE && is_const(e->a)) { col = e->b; k = e->a; fn = flip[e->fn]; }
        }
        if (col) { c->flt[c->nflt].col = col; c->flt[c->nflt].fn = fn; c->flt[c->nflt].k = k; c->nflt++; continue; }
        if (!resid) resid = e;
        else { expr *a = (expr *)ar_zalloc(pa, sizeof(expr)); a->op = X_AND; a->src = -1; a->aggi = -1; a->a = resid; a->b = e; resid = a; }
    }
    if (c->nflt) { c->resid = resid; c->use_resid = 1; }
}
static void filters_bind(ctx *c) {
    for (int i = 0; i < c->nflt; i++) {   /* constants: once per run */
        c->flt[i].kv = eval(c, c->flt[i].k);
        c->flt[i].kh = c->flt[i].kv.t == T_TEXT ? khash(c->flt[i].kv.s, c->flt[i].kv.n) : 0;
    }
}
static int filters_pass(ctx *c, zchg_store_record_t *r) {
    source *s = &c->src[0];
    s->rec = r; s->srow = -1;
    jfield *fast = NULL;
    if (r->_cols && cache_ok(c, s, (colcache *)r->_cols)) fast = ((colcache *)r->_cols)->f;
    else { row_reset(c); s->rec = r; s->prec = NULL; src_obj(c, s); if (s->aligned) fast = s->obj.f; }
    s->prec = NULL;
    for (int i = 0; i < c->nflt; i++) {
        struct cfilt *f = &c->flt[i];
        val v = (fast && f->col->cix) ? fast[f->col->cix - 1].v : col_value(c, s, f->col);
        if (v.t == T_NULL || f->kv.t == T_NULL) return 0;
        int k;
        if (v.t == T_INT && f->kv.t == T_INT) k = v.i < f->kv.i ? -1 : v.i > f->kv.i;
        else if (v.t == T_TEXT && f->kv.t == T_TEXT) {
            if (f->fn == B_EQ || f->fn == B_NE) { int eq = v.n == f->kv.n && memcmp(v.s, f->kv.s, v.n) == 0; if (eq != (f->fn == B_EQ)) return 0; continue; }
            k = v_cmp(v, f->kv);
        } else k = v_cmp_aff(v, f->kv);
        switch (f->fn) {
        case B_EQ: if (k) return 0; break;  case B_NE: if (!k) return 0; break;
        case B_LT: if (k >= 0) return 0; break; case B_LE: if (k > 0) return 0; break;
        case B_GT: if (k <= 0) return 0; break; default: if (k < 0) return 0; break;
        }
    }
    return 1;
}

/* rowid order for plain scans (what sqlite3 users expect without ORDER BY) */
typedef struct { zchg_store_record_t *r; int isint; long long i; } skey;
static int skey_cmp(const void *a, const void *b) {
    const skey *x = a, *y = b;
    if (x->isint != y->isint) return x->isint ? -1 : 1;
    if (x->isint == 1) return x->i < y->i ? -1 : x->i > y->i;
    if (x->isint == 0) return strcmp(x->r->key, y->r->key);
    return x->r->phi_addr < y->r->phi_addr ? -1 : x->r->phi_addr > y->r->phi_addr;
}
static skey *sorted_scan(source *s, zchg_store_t *st, size_t *n) {
    size_t cap = 256, k = 0;
    skey *a = (skey *)malloc(sizeof(skey) * cap);
    if (!a) abort();
    zchg_store_record_t **rows;
    size_t nr = zchg_store_type_rows(st, s->tname, &rows);
    for (size_t i = 0; i < nr; i++) {
        zchg_store_record_t *r = rows[i];
        if (r->deleted) continue;
        if (k == cap) { cap *= 2; a = (skey *)realloc(a, sizeof(skey) * cap); if (!a) abort(); }
        a[k].r = r; a[k].isint = 2; a[k].i = 0;
        if (r->key) {
            const char *sl = strchr(r->key, '/');
            const char *t = sl ? sl + 1 : r->key;
            double d;
            a[k].isint = text_num(t, strlen(t), &a[k].i, &d) == 1 ? 1 : 0;
        }
        k++;
    }
    qsort(a, k, sizeof(skey), skey_cmp);
    *n = k;
    return a;
}

static void snap_free(colsnap *n) {
    if (!n) return;
    free(n->recs); free(n->dead); free(n->pk); free(n->pv); free(n->cols); free(n->th); free(n->mk); free(n->mv); ar_free(&n->txt); free(n);
}
static inline size_t snap_slot(long long k, size_t cap) { return (size_t)(((unsigned long long)k * 0x9E3779B97F4A7C15ULL) >> 20) & (cap - 1); }
static long snap_find(const colsnap *n, long long k) {
    if (!n->mcap) return -1;
    for (size_t h = snap_slot(k, n->mcap);; h = (h + 1) & (n->mcap - 1)) {
        if (!n->mv[h]) return -1;
        if (n->mk[h] == k) { long r = (long)n->mv[h] - 1; return n->dead[r] ? -1 : r; }
    }
}
static long snap_rowof(const colsnap *n, zchg_store_record_t *r) {
    uintptr_t k = (uintptr_t)r;
    for (size_t h = snap_slot((long long)(k >> 4), n->pcap);; h = (h + 1) & (n->pcap - 1)) {
        if (!n->pv[h]) return -1;
        if (n->pk[h] == k) return (long)n->pv[h] - 1;
    }
}
/* put record r's columns into row `row` (text copied, interned when it[] is given) */
static int snap_fill(ctx *c, source *tmp, colsnap *n, size_t row, zchg_store_record_t *r,
                     const char **itab, uint64_t *ihash, uint32_t *ilen, size_t icap) {
    schema *sc = tmp->sc;
    row_reset(c);
    tmp->rec = r; tmp->prec = NULL;
    jobj *o = src_obj(c, tmp);
    if (!tmp->aligned || !r->_cols || o->f != ((colcache *)r->_cols)->f) return -1;
    for (int ci = 0; ci < sc->ndefs; ci++) {
        val v = o->f[ci].v;
        uint64_t h = 0;
        if (v.t == T_TEXT) {
            h = khash(v.s, v.n);
            if (itab) {
                const char **it = itab + (size_t)ci * icap; uint64_t *ih = ihash + (size_t)ci * icap; uint32_t *il = ilen + (size_t)ci * icap;
                size_t q = (size_t)(h >> 7) & (icap - 1);
                for (;; q = (q + 1) & (icap - 1)) {
                    if (!it[q]) { it[q] = ar_strndup(&n->txt, v.s, v.n); ih[q] = h; il[q] = (uint32_t)(v.n < 0xFFFFFFFFu ? v.n : 0xFFFFFFFFu); break; }
                    if (ih[q] == h && il[q] == v.n && !memcmp(it[q], v.s, v.n)) break;
                }
                v.s = it[q];
            } else v.s = ar_strndup(&n->txt, v.s, v.n);
        } else if (v.t == T_BIG) v.s = ar_strndup(&n->txt, v.s, v.n);
        n->cols[(size_t)ci * n->cap + row] = v;
        n->th[(size_t)ci * n->cap + row] = h;
    }
    return 0;
}
/* a new row: record map, integer-key map */
static void snap_index(colsnap *n, const char *tname, size_t row, zchg_store_record_t *r) {
    n->recs[row] = r; n->dead[row] = 0;
    uintptr_t k = (uintptr_t)r;
    size_t h = snap_slot((long long)(k >> 4), n->pcap);
    while (n->pv[h]) h = (h + 1) & (n->pcap - 1);
    n->pk[h] = k; n->pv[h] = (uint32_t)(row + 1);
    /* integer key: exactly the digits fmt_int writes (what an integer probe hashes) */
    size_t pl = strlen(tname);
    if (r->key && !strncmp(r->key, tname, pl) && r->key[pl] == '/') {
        const char *d = r->key + pl + 1; long long iv; double dv;
        if (text_num(d, strlen(d), &iv, &dv) == 1) {
            char dg[24]; fmt_int(dg, iv);
            if (!strcmp(dg, d)) {
                size_t q = snap_slot(iv, n->mcap);
                while (n->mv[q]) q = (q + 1) & (n->mcap - 1);
                n->mk[q] = iv; n->mv[q] = (uint32_t)(row + 1);
            }
        }
    }
}
/* bring a snapshot up to `ver` from the store's change log; 0 = done */
static int snap_refresh(ctx *c, source *s, colsnap *n, uint64_t ver) {
    zchg_store_record_t **chg;
    size_t m = zchg_store_type_changes(c->db->store, s->tname, n->ver, &chg);
    if (m == (size_t)-1 || m > n->cap / 4 + 64) return -1;   /* history gone, or cheaper to rebuild */
    source tmp = *s; tmp.history = 0; tmp.srow = -1;
    for (size_t i = 0; i < m; i++) {
        zchg_store_record_t *r = chg[i];
        if (!r) return -1;                                     /* a row left the table */
        long row = snap_rowof(n, r);
        if (row < 0) {
            if (r->deleted) continue;                          /* never a live row here */
            if (n->n == n->cap) return -1;                     /* out of room: rebuild */
            row = (long)n->n++;
            snap_index(n, s->tname, (size_t)row, r);
        }
        if (r->deleted) { n->dead[row] = 1; continue; }
        n->dead[row] = 0;
        if (snap_fill(c, &tmp, n, (size_t)row, r, NULL, NULL, NULL, 0)) return -1;
    }
    row_reset(c);
    n->ver = ver;
    return 0;
}
/* ---- v0.6: column snapshots kept in snap.hdgl (TRACE_COMMIT) ----------------
 * At close each table's snapshot, when it is current, goes to the store as a
 * named blob ("sql/<table>"); the store writes it into snap.hdgl, bound to the
 * last statement's sign. On the next open the first query of the table takes
 * it back instead of decoding every row: rows are found again by address, and
 * a snapshot older than the table is brought up to date from the change log
 * (or rebuilt). Blob: "HSQ1", u32 ncol, ncol x (u16 len, name), u64 version,
 * u64 rows, then per row u64 address, u8 dead, and per column u8 type +
 * 8 bytes (integer, real) or u32 len + bytes (text, big integer). */
typedef struct { uint8_t *p; size_t n, cap; int oom; } blobw;
static void bw_put(blobw *b, const void *d, size_t k) {
    if (b->oom) return;
    if (b->n + k > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        while (nc < b->n + k) nc *= 2;
        uint8_t *q = (uint8_t *)realloc(b->p, nc);
        if (!q) { b->oom = 1; return; }
        b->p = q; b->cap = nc;
    }
    memcpy(b->p + b->n, d, k); b->n += k;
}
static void bw_u(blobw *b, uint64_t v, int k) { uint8_t x[8]; for (int i = 0; i < k; i++) x[i] = (uint8_t)(v >> (8 * i)); bw_put(b, x, (size_t)k); }
static uint64_t br_u(const uint8_t **p, const uint8_t *e, int k, int *bad) {
    if (*bad || e - *p < k) { *bad = 1; return 0; }
    uint64_t v = 0;
    for (int i = k - 1; i >= 0; i--) v = v << 8 | (*p)[i];
    *p += k;
    return v;
}
static void snap_save(hdgl_db *db, schema *sc) {
    colsnap *n = sc->snap;
    if (!n || n->ncol != sc->ndefs || n->ver != zchg_store_type_version(db->store, sc->name)) return;
    if (n->haskept && n->kept == n->ver) return;    /* snap.hdgl already has this one */
    blobw b = { 0 };
    bw_put(&b, "HSQ1", 4);
    bw_u(&b, (uint64_t)n->ncol, 4);
    for (int i = 0; i < sc->ndefs; i++) { size_t l = strlen(sc->defs[i].name); bw_u(&b, l, 2); bw_put(&b, sc->defs[i].name, l); }
    bw_u(&b, n->ver, 8);
    bw_u(&b, n->n, 8);
    for (size_t row = 0; row < n->n; row++) {
        bw_u(&b, n->recs[row]->phi_addr, 8);
        bw_u(&b, n->dead[row], 1);
        for (int ci = 0; ci < n->ncol; ci++) {
            val v = n->cols[(size_t)ci * n->cap + row];
            bw_u(&b, (uint64_t)v.t, 1);
            if (v.t == T_INT) bw_u(&b, (uint64_t)v.i, 8);
            else if (v.t == T_REAL) { uint64_t u; memcpy(&u, &v.r, 8); bw_u(&b, u, 8); }
            else if (v.t == T_TEXT || v.t == T_BIG) { bw_u(&b, v.n, 4); bw_put(&b, v.s, v.n); }
        }
    }
    char nm[64];
    snprintf(nm, sizeof nm, "sql/%s", sc->name);
    if (!b.oom && zchg_store_snap_put(db->store, nm, b.p, b.n) == 0) { n->kept = n->ver; n->haskept = 1; }
    free(b.p);
}
static colsnap *snap_load(ctx *c, source *s) {
    schema *sc = s->sc;
    zchg_store_t *st = c->db->store;
    char nm[64];
    snprintf(nm, sizeof nm, "sql/%s", s->tname);
    size_t bl = 0;
    const uint8_t *p = (const uint8_t *)zchg_store_snap_blob(st, nm, &bl), *e = p + bl;
    if (!p || bl < 4 || memcmp(p, "HSQ1", 4)) return NULL;
    p += 4;
    int bad = 0;
    if ((int)br_u(&p, e, 4, &bad) != sc->ndefs || bad) return NULL;
    for (int i = 0; i < sc->ndefs; i++) {
        size_t l = (size_t)br_u(&p, e, 2, &bad);
        if (bad || (size_t)(e - p) < l || strlen(sc->defs[i].name) != l || memcmp(p, sc->defs[i].name, l)) return NULL;
        p += l;
    }
    uint64_t ver = br_u(&p, e, 8, &bad), rows = br_u(&p, e, 8, &bad);
    if (bad || rows > (uint64_t)(e - p) || rows >= 0x3FFFFFFFu) return NULL;
    colsnap *n = (colsnap *)calloc(1, sizeof *n);
    if (!n) return NULL;
    n->ver = ver; n->gen = c->db->gen; n->ncol = sc->ndefs;
    n->cap = (size_t)rows + (size_t)rows / 4 + 64;
    size_t nc = (size_t)(sc->ndefs ? sc->ndefs : 1);
    n->recs = (zchg_store_record_t **)malloc(sizeof(*n->recs) * n->cap);
    n->dead = (uint8_t *)calloc(n->cap, 1);
    n->cols = (val *)malloc(sizeof(val) * n->cap * nc);
    n->th = (uint64_t *)malloc(sizeof(uint64_t) * n->cap * nc);
    n->mcap = 16; while (n->mcap < n->cap * 2) n->mcap *= 2;
    n->pcap = n->mcap;
    n->mk = (long long *)malloc(sizeof(long long) * n->mcap);
    n->mv = (uint32_t *)calloc(n->mcap, sizeof(uint32_t));
    n->pk = (uintptr_t *)malloc(sizeof(uintptr_t) * n->pcap);
    n->pv = (uint32_t *)calloc(n->pcap, sizeof(uint32_t));
    if (!n->recs || !n->dead || !n->cols || !n->th || !n->mk || !n->mv || !n->pk || !n->pv) { snap_free(n); return NULL; }
    zchg_store_record_t **tr = NULL;
    size_t ntr = zchg_store_type_rows(st, s->tname, &tr), j = 0;
    for (size_t row = 0; row < (size_t)rows && !bad; row++) {
        uint64_t phi = br_u(&p, e, 8, &bad);
        uint8_t dead = (uint8_t)br_u(&p, e, 1, &bad);
        zchg_store_record_t *r = NULL;
        while (!bad && j < ntr && tr[j]->deleted && tr[j]->phi_addr != phi) j++;   /* rows keep the table's order: */
        if (!bad && j < ntr && tr[j]->phi_addr == phi) r = tr[j++];                 /* try the next row first */
        else if (!bad) r = zchg_store_find_addr(st, phi);
        if (!r || strncmp(r->record_type, s->tname, ZCHG_STORE_TYPE_MAX) || snap_rowof(n, r) >= 0) { bad = 1; break; }
        snap_index(n, s->tname, row, r);
        n->dead[row] = dead;
        for (int ci = 0; ci < sc->ndefs && !bad; ci++) {
            val v = v_null();
            uint64_t h = 0;
            int t = (int)br_u(&p, e, 1, &bad);
            if (t == T_INT) v = v_int((long long)br_u(&p, e, 8, &bad));
            else if (t == T_REAL) { uint64_t u = br_u(&p, e, 8, &bad); double d; memcpy(&d, &u, 8); v = v_real(d); }
            else if (t == T_TEXT || t == T_BIG) {
                size_t l = (size_t)br_u(&p, e, 4, &bad);
                if (bad || (size_t)(e - p) < l) { bad = 1; break; }
                v.t = t; v.n = l; v.s = ar_strndup(&n->txt, (const char *)p, l);
                if (t == T_TEXT) h = khash(v.s, v.n);
                p += l;
            } else if (t != T_NULL) bad = 1;
            n->cols[(size_t)ci * n->cap + row] = v;
            n->th[(size_t)ci * n->cap + row] = h;
        }
        n->n = row + 1;
    }
    if (bad || p != e) { snap_free(n); return NULL; }
    n->n = (size_t)rows;
    n->kept = ver; n->haskept = 1;
    return n;
}

/* the table's snapshot, built or brought up to date; NULL if the rows can't
 * all be decoded into the schema's columns */
static colsnap *snap_get(ctx *c, source *s) {
    schema *sc = s->sc;
    if (!sc || s->history) return NULL;
    zchg_store_t *st = c->db->store;
    uint64_t ver = zchg_store_type_version(st, s->tname);
    colsnap *n = sc->snap;
    if (!n && !sc->snap_tried) { sc->snap_tried = 1; n = sc->snap = snap_load(c, s); }   /* v0.6: kept in snap.hdgl */
    if (n && n->gen == c->db->gen && n->ncol == sc->ndefs) {
        if (n->ver == ver) return n;
        if (snap_refresh(c, s, n, ver) == 0) return n;
    }
    snap_free(n); sc->snap = NULL;
    zchg_store_record_t **rows;
    zchg_store_prefetch_type(st, s->tname);
    size_t nr = zchg_store_type_rows(st, s->tname, &rows);
    n = (colsnap *)calloc(1, sizeof *n);
    if (!n) return NULL;
    n->ver = ver; n->gen = c->db->gen; n->ncol = sc->ndefs;
    size_t live = 0;
    for (size_t k = 0; k < nr; k++) live += !rows[k]->deleted;
    n->cap = live + live / 4 + 64;                /* room for rows added later */
    size_t nc = (size_t)(sc->ndefs ? sc->ndefs : 1);
    n->recs = (zchg_store_record_t **)malloc(sizeof(*n->recs) * n->cap);
    n->dead = (uint8_t *)calloc(n->cap, 1);
    n->cols = (val *)malloc(sizeof(val) * n->cap * nc);
    n->th = (uint64_t *)malloc(sizeof(uint64_t) * n->cap * nc);
    n->mcap = 16; while (n->mcap < n->cap * 2) n->mcap *= 2;
    n->pcap = n->mcap;
    n->mk = (long long *)malloc(sizeof(long long) * n->mcap);
    n->mv = (uint32_t *)calloc(n->mcap, sizeof(uint32_t));
    n->pk = (uintptr_t *)malloc(sizeof(uintptr_t) * n->pcap);
    n->pv = (uint32_t *)calloc(n->pcap, sizeof(uint32_t));
    if (!n->recs || !n->dead || !n->cols || !n->th || !n->mk || !n->mv || !n->pk || !n->pv || n->cap >= 0xFFFFFFFFu) { snap_free(n); return NULL; }
    source tmp = *s; tmp.history = 0; tmp.srow = -1;
    /* text interning, per column: equal texts share one copy, packed together */
    size_t icap = 16; while (icap < live * 2) icap *= 2;
    const char **itab = (const char **)calloc(icap * nc, sizeof(char *));
    uint64_t *ihash = (uint64_t *)malloc(sizeof(uint64_t) * icap * nc);
    uint32_t *ilen = (uint32_t *)malloc(sizeof(uint32_t) * icap * nc);
    if (!itab || !ihash || !ilen) { free(itab); free(ihash); free(ilen); snap_free(n); return NULL; }
    size_t row = 0;
    for (size_t k = 0; k < nr; k++) {
        zchg_store_record_t *r = rows[k];
        if (r->deleted) continue;
        if (snap_fill(c, &tmp, n, row, r, itab, ihash, ilen, icap)) { free(itab); free(ihash); free(ilen); snap_free(n); row_reset(c); return NULL; }
        snap_index(n, s->tname, row, r);
        row++;
    }
    free(itab); free(ihash); free(ilen);
    row_reset(c);
    n->n = live;
    sc->snap = n;
    return n;
}
/* compiled WHERE filters against snapshot row k */
static int filters_pass_snap(ctx *c, colsnap *n, size_t k) {
    for (int i = 0; i < c->nflt; i++) {
        struct cfilt *f = &c->flt[i];
        if (!f->col->cix) return -1;
        size_t at = (size_t)(f->col->cix - 1) * n->cap + k;
        if (f->kv.t == T_TEXT && (f->fn == B_EQ || f->fn == B_NE) && n->cols[at].t == T_TEXT) {
            /* text equality: the hashes settle most rows without reading the text */
            int eq = n->th[at] == f->kh && n->cols[at].n == f->kv.n && memcmp(n->cols[at].s, f->kv.s, f->kv.n) == 0;
            if (eq != (f->fn == B_EQ)) return 0;
            continue;
        }
        val v = n->cols[at];
        if (v.t == T_NULL || f->kv.t == T_NULL) return 0;
        int q;
        if (v.t == T_INT && f->kv.t == T_INT) q = v.i < f->kv.i ? -1 : v.i > f->kv.i;
        else if (v.t == T_TEXT && f->kv.t == T_TEXT) {
            if (f->fn == B_EQ || f->fn == B_NE) { int eq = v.n == f->kv.n && memcmp(v.s, f->kv.s, v.n) == 0; if (eq != (f->fn == B_EQ)) return 0; continue; }
            q = v_cmp(v, f->kv);
        } else q = v_cmp_aff(v, f->kv);
        switch (f->fn) {
        case B_EQ: if (q) return 0; break;  case B_NE: if (!q) return 0; break;
        case B_LT: if (q >= 0) return 0; break; case B_LE: if (q > 0) return 0; break;
        case B_GT: if (q <= 0) return 0; break; default: if (q < 0) return 0; break;
        }
    }
    return 1;
}
/* which sources read through a snapshot this run: a full scan of the first
 * table, and integer-key probes into a later table while the first is a
 * full scan (built only when the probed table is at most 4x the scanned one,
 * or its snapshot is still current) */
static void attach_snaps(ctx *c) {
    for (int i = 0; i < c->nsrc; i++) { c->src[i].snap = NULL; c->src[i].srow = -1; }
    if (!c->nsrc) return;
    source *s0 = &c->src[0];
    if (s0->mode != M_SCAN || s0->history || c->presort || !s0->sc) return;
    for (int i = 0; i < c->nflt; i++) if (!c->flt[i].col->cix) return;
    s0->snap = snap_get(c, s0);
    if (!s0->snap) return;
    for (int i = 1; i < c->nsrc; i++) {
        source *s = &c->src[i];
        if (s->mode != M_PK || s->history || !s->sc) continue;
        schema *sc = s->sc;
        int have = sc->snap && sc->snap->gen == c->db->gen && sc->snap->ncol == sc->ndefs;
        if (!have) {
            size_t nr = zchg_store_type_rows(c->db->store, s->tname, NULL);
            if (nr > 4 * s0->snap->n + 1024) continue;
        }
        s->snap = snap_get(c, s);
    }
    s0->snap = snap_get(c, s0);     /* still current: a later build cannot change it */
}

static int try_rec(ctx *c, int lvl, zchg_store_record_t *r, int *matched) {
    source *s = &c->src[lvl];
    if (lvl == 0) row_reset(c);
    s->rec = r; s->prec = NULL; s->srow = -1;
    if (lvl > 0 && s->on && !s->on_skip) {
        val v = eval(c, s->on);
        if (c->err) return 1;
        if (!v_truthy(v)) return 0;
    }
    *matched = 1;
    return run_level(c, lvl + 1);
}
/* the same for row k of the source's column snapshot */
static int try_snap(ctx *c, int lvl, size_t k, int *matched) {
    source *s = &c->src[lvl];
    if (lvl == 0) row_reset(c);
    s->rec = s->snap->recs[k]; s->prec = NULL; s->srow = (long)k;
    if (lvl > 0 && s->on && !s->on_skip) {
        val v = eval(c, s->on);
        if (c->err) return 1;
        if (!v_truthy(v)) return 0;
    }
    *matched = 1;
    return run_level(c, lvl + 1);
}

static int run_level(ctx *c, int lvl) {
    if (c->err) return 1;
    if (lvl == c->nsrc) return row_done(c);
    source *s = &c->src[lvl];
    zchg_store_t *st = c->db->store;
    int matched = 0, stop = 0;
    switch (s->mode) {
    case M_PK: case M_KEY: case M_PHI: {
        val pv = eval(c, s->probe);
        if (c->err) return 1;
        if (pv.t == T_TEXT && s->mode == M_PK && s->sc && s->sc->key >= 0)    /* the key column's affinity, as on INSERT */
            pv = affinity_c(c->ar, s->sc->defs[s->sc->key].aff, pv);
        zchg_store_record_t *r = NULL;
        if (pv.t == T_INT && s->mode == M_PK && s->snap) {   /* integer key in the snapshot's key map */
            long k = snap_find(s->snap, pv.i);
            if (k >= 0) stop = try_snap(c, lvl, (size_t)k, &matched);
            break;
        }
        if (pv.t == T_INT && s->mode == M_PK) {          /* integer key: digits straight to the hash */
            char dg[24]; size_t l = fmt_int(dg, pv.i);
            r = zchg_store_get_by_addr(st, zchg_compute_phi_tau_from(s->prefix_phi, dg, l));
            if (r && !rec_in_table(s, r)) r = NULL;
        } else if (pv.t != T_NULL) {
            size_t l; const char *t = v_str(c->ar, pv, &l);
            if (s->mode == M_PHI) {
                char *e;
                char *tt = ar_strndup(c->ar, t, l);
                unsigned long long a = strtoull(tt, &e, 16);
                if (*e == '\0' && l > 0) r = zchg_store_get_by_addr(st, a);
            } else if (s->mode == M_KEY) {
                r = zchg_store_get(st, ar_strndup(c->ar, t, l));
            } else {
                long long i; double d;
                (void)i; (void)d;   /* a REAL key: the text its row's key was written with */
                if (pv.t == T_REAL) { char *pt = pk_text(pv); l = strlen(pt); t = ar_strndup(c->ar, pt, l); free(pt); }
                r = zchg_store_get_by_addr(st, zchg_compute_phi_tau_from(s->prefix_phi, t, l));
            }
            if (r && !rec_in_table(s, r)) r = NULL;
        }
        if (r) stop = try_rec(c, lvl, r, &matched);
        break;
    }
    case M_HASH: {
        int isnull;
        hash_canon(c, s->probe, &c->kb, &isnull);
        hent *h = isnull ? NULL : ht_get(&s->ht, c->kb.s, c->kb.n, 0);
        if (h) for (int k = 0; k < h->n && !stop; k++) stop = try_rec(c, lvl, h->r[k], &matched);
        break;
    }
    default:
        if (s->history) {
            for (size_t k = 0; k < s->nhist && !stop; k++) stop = try_rec(c, lvl, s->hist[k], &matched);
        } else if (lvl == 0 && c->presort) {
            size_t n = 0;
            skey *a = sorted_scan(s, st, &n);
            for (size_t k = 0; k < n && !stop; k++) {
                if (c->nflt && !filters_pass(c, a[k].r)) continue;
                stop = try_rec(c, lvl, a[k].r, &matched);
            }
            free(a);
        } else if (lvl == 0 && s->snap) {
            colsnap *n = s->snap;
            for (size_t k = 0; k < n->n && !stop; k++) {
                if (n->dead[k]) continue;
                if (c->nflt && !filters_pass_snap(c, n, k)) continue;
                stop = try_snap(c, lvl, k, &matched);
            }
        } else {
            zchg_store_record_t **rows;
            zchg_store_prefetch_type(st, s->tname);
            size_t nr = zchg_store_type_rows(st, s->tname, &rows);
            int fl = lvl == 0 && c->nflt;
            for (size_t k = 0; k < nr && !stop; k++) {
                if (rows[k]->deleted) continue;
                if (fl && !filters_pass(c, rows[k])) continue;
                stop = try_rec(c, lvl, rows[k], &matched);
            }
        }
        break;
    }
    if (!stop && !matched && s->left && !c->err) {
        s->rec = NULL; s->prec = NULL; s->srow = -1;
        stop = run_level(c, lvl + 1);
    }
    s->rec = NULL; s->prec = NULL; s->srow = -1;
    return stop || c->err;
}

/* ============================================================================
 * Statement setup / teardown
 * ============================================================================ */

static void add_out(ctx *c, expr *e, const char *name, int *cap) {
    if (c->nout == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        c->oexpr = (expr **)realloc(c->oexpr, sizeof(expr *) * (size_t)*cap);
        c->oname = (char **)realloc(c->oname, sizeof(char *) * (size_t)*cap);
        if (!c->oexpr || !c->oname) abort();
    }
    c->oexpr[c->nout] = e;
    c->oname[c->nout] = xstrdup(name);
    c->nout++;
}

/* discover columns of a schemaless source (first-seen order over its rows) */
static void discover_cols(ctx *c, int i, arena *pa) {
    source *s = &c->src[i];
    zchg_store_t *st = c->db->store;
    char **cols = NULL; int n = 0, cap = 0;
    zchg_store_record_t **rows = NULL;
    if (!s->history) zchg_store_prefetch_type(st, s->tname);
    size_t total = s->history ? s->nhist : zchg_store_type_rows(st, s->tname, &rows);
    for (size_t k = 0; k < total; k++) {
        zchg_store_record_t *r = s->history ? s->hist[k] : rows[k];
        if (!s->history && r->deleted) continue;
        row_reset(c);
        s->rec = r; s->prec = NULL; s->srow = -1;
        jobj *o = src_obj(c, s);
        for (int f = 0; f < o->n; f++) {
            int seen = 0;
            for (int j = 0; j < n; j++) if (!strcasecmp(cols[j], o->f[f].k)) { seen = 1; break; }
            if (seen) continue;
            if (n == cap) { cap = cap ? cap * 2 : 8; char **nc = (char **)ar_alloc(pa, sizeof(char *) * (size_t)cap); if (n) memcpy(nc, cols, sizeof(char *) * (size_t)n); cols = nc; }
            cols[n++] = ar_strndup(pa, o->f[f].k, strlen(o->f[f].k));
        }
    }
    s->rec = NULL; s->srow = -1;
    row_reset(c);
    s->cols = cols; s->ncols = n;
}

static void ctx_free(ctx *c) {
    for (int i = 0; i < c->nsrc; i++) {
        source *s = &c->src[i];
        ht_free(&s->ht);
        for (size_t k = 0; k < s->nhist; k++) { free(s->hist[k]->key); free(s->hist[k]->payload); free(s->hist[k]); }
        free(s->hist);
        for (int k = 0; k < s->nd; k++) free(s->dnames[k]);
        free(s->dnames);
    }
    free(c->src);
    free(c->kb.s); c->kb.s = NULL; c->kb.n = c->kb.cap = 0;
    for (int i = 0; i < c->nout; i++) free(c->oname[i]);
    free(c->oexpr); free(c->oname);
    for (group *g = c->ghead, *n; g; g = n) {
        n = g->next;
        for (int i = 0; i < c->naggs; i++) { v_drop(&g->st[i].best); free(g->st[i].wsum); }
        free(g->k); free(g->recs); free(g->st); free(g);
    }
    free(c->gb);
    free(c->aggs);
    ht_free(&c->dist);
    for (size_t i = 0; i < c->nrows; i++) {
        for (int k = 0; k < c->nout; k++) v_drop(&c->rows[i].out[k]);
        for (int k = 0; k < c->s->norder; k++) v_drop(&c->rows[i].keys[k]);
        free(c->rows[i].out); free(c->rows[i].keys);
    }
    free(c->rows);
    for (size_t i = 0; i < c->npend; i++) { free(c->pk_old[i]); free(c->pk_new[i]); free(c->pj[i]); free(c->pref[i]); }
    free(c->pk_old); free(c->pk_new); free(c->pj); free(c->pref);
}

/* rows of a SELECT (plain or compound), collected with their column names */
typedef struct { int ncol, named; char **names; val *v; size_t n, cap; } rowset;
static int rowset_cb(void *u, int ncol, const val *v, char **names) {
    rowset *r = (rowset *)u;
    if (!v) {
        if (!r->named) {
            r->ncol = ncol; r->named = 1;
            r->names = (char **)calloc((size_t)(ncol ? ncol : 1), sizeof(char *));
            if (!r->names) abort();
            for (int i = 0; i < ncol; i++) r->names[i] = xstrdup(names[i] ? names[i] : "");
        }
        return 0;
    }
    if ((r->n + 1) * (size_t)ncol > r->cap) {
        r->cap = r->cap ? r->cap * 2 : 64;
        while (r->cap < (r->n + 1) * (size_t)ncol) r->cap *= 2;
        r->v = (val *)realloc(r->v, r->cap * sizeof(val));
        if (!r->v) abort();
    }
    for (int i = 0; i < ncol; i++) r->v[r->n * (size_t)ncol + i] = v_keep(v[i]);
    r->n++;
    return 0;
}
static void rowset_free(rowset *r) {
    for (size_t i = 0; i < r->n * (size_t)r->ncol; i++) v_drop(&r->v[i]);
    free(r->v);
    for (int i = 0; i < r->ncol; i++) free(r->names[i]);
    free(r->names);
    memset(r, 0, sizeof *r);
}
static int select_rows_x(hdgl_db *db, stmt *s, rowset *out, char **err, int whole);
#define select_rows(db, s, out, err) select_rows_x((db), (s), (out), (err), 1)
/* ( SELECT ... ) in FROM: run it now; its rows become in-memory records (JSON, like stored rows) */
static int derive_source(ctx *c, source *src, stmt *sub) {
    rowset rs; memset(&rs, 0, sizeof rs);
    char *e = NULL;
    if (select_rows(c->db, sub, &rs, &e) != HDGL_OK) { c->err = e ? e : xstrdup("error in subquery"); rowset_free(&rs); return -1; }
    src->derived = 1; src->history = 1; src->srow = -1;
    src->nd = rs.ncol; src->dnames = rs.names; rs.names = NULL;
    src->hcap = rs.n ? rs.n : 1;
    src->hist = (zchg_store_record_t **)calloc(src->hcap, sizeof(zchg_store_record_t *));
    if (!src->hist) abort();
    for (size_t k = 0; k < rs.n; k++) {
        sbuf b = {0};
        sb_putn(&b, "{", 1);
        for (int j = 0; j < rs.ncol; j++) {
            if (j) sb_putn(&b, ",", 1);
            json_put_str(&b, src->dnames[j], strlen(src->dnames[j]));
            sb_putn(&b, ":", 1);
            json_put_val(&b, rs.v[k * (size_t)rs.ncol + j]);
        }
        sb_putn(&b, "}", 1);
        zchg_store_record_t *r = (zchg_store_record_t *)calloc(1, sizeof *r);
        if (!r) abort();
        snprintf(r->record_type, sizeof r->record_type, "%s", src->tname);
        r->payload = b.s; r->payload_len = b.n;
        src->hist[src->nhist++] = r;
    }
    int keep = rs.ncol; rs.ncol = 0;      /* names now belong to the source */
    for (size_t i = 0; i < rs.n * (size_t)keep; i++) v_drop(&rs.v[i]);
    free(rs.v);
    return 0;
}

static int setup_sources(ctx *c, stmt *s) {
    c->nsrc = s->nsrc;
    if (s->nsrc > 31) { cerr(c, "too many tables in one statement (max 31)"); return -1; }
    c->src = (source *)calloc((size_t)(s->nsrc ? s->nsrc : 1), sizeof(source));
    if (c->src) for (int q = 0; q < (s->nsrc ? s->nsrc : 1); q++) c->src[q].srow = -1;
    if (!c->src) abort();
    for (int i = 0; i < s->nsrc; i++) {
        source *src = &c->src[i];
        if (strlen(s->src[i].name) > ZCHG_STORE_TYPE_MAX) { cerr(c, "no such table: %s", s->src[i].name); return -1; }
        snprintf(src->tname, sizeof src->tname, "%s", s->src[i].name);
        src->alias = s->src[i].alias;
        if (s->src[i].sub) { if (derive_source(c, src, s->src[i].sub)) return -1; src->left = s->src[i].left; src->on = s->src[i].on; continue; }
        if (!strcasecmp(src->tname, "sqlite_master") || !strcasecmp(src->tname, "sqlite_schema")) {
            snprintf(src->tname, sizeof src->tname, "%s", SCHEMA_TYPE); src->master = 1;
            if (!src->alias) src->alias = s->src[i].name;
        } else if (!strcasecmp(src->tname, "sqlite_temp_master") || !strcasecmp(src->tname, "sqlite_temp_schema")) {
            snprintf(src->tname, sizeof src->tname, "%s", "__schema_temp"); src->master = 1;   /* no temp tables: no rows */
            if (!src->alias) src->alias = s->src[i].name;
        }
        src->sc = find_schema(c->db, src->tname);
        if (src->sc) snprintf(src->tname, sizeof src->tname, "%s", src->sc->name);
        else if (c->db->strict_tables && !src->master && !s->src[i].history) {
            /* no declared table and no record of that type ever stored: an unknown name */
            zchg_store_record_t **any = NULL;
            if (!zchg_store_type_rows(c->db->store, src->tname, &any)) { cerr(c, "no such table: %s", s->src[i].name); return -1; }
        }
        {
            char pre[ZCHG_STORE_TYPE_MAX + 2];
            size_t tl = strlen(src->tname);
            memcpy(pre, src->tname, tl); pre[tl] = '/';
            src->prefix_phi = zchg_compute_phi_tau(pre, tl + 1);
        }
        src->history = s->src[i].history;
        src->left = s->src[i].left;
        src->on = s->src[i].on;
        if (src->history) {
            zchg_store_frames(c->db->store, 0, src->tname, hist_cb, src);
            if (src->nhist > 1) qsort(src->hist, src->nhist, sizeof(*src->hist), hist_cmp);
        }
    }
    return 0;
}

static void sort_rows(ctx *c) {
    /* stable merge sort over c->rows by order keys */
    size_t n = c->nrows;
    if (n < 2) return;
    orow *tmp = (orow *)malloc(sizeof(orow) * n);
    if (!tmp) abort();
    for (size_t w = 1; w < n; w *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * w) {
            size_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            size_t a = lo, b = mid, o = lo;
            while (a < mid && b < hi) {
                int k = 0;
                for (int j = 0; j < c->s->norder && !k; j++) {
                    k = v_cmp(c->rows[a].keys[j], c->rows[b].keys[j]);
                    if (c->s->order[j].desc) k = -k;
                }
                tmp[o++] = k <= 0 ? c->rows[a++] : c->rows[b++];
            }
            while (a < mid) tmp[o++] = c->rows[a++];
            while (b < hi) tmp[o++] = c->rows[b++];
        }
        memcpy(c->rows, tmp, sizeof(orow) * n);
    }
    free(tmp);
}

static long long const_int(ctx *c, expr *e, long long dflt) {
    if (!e) return dflt;
    if (refmask(e)) { cerr(c, "LIMIT/OFFSET must be constant"); return dflt; }
    val v = eval(c, e);
    if (v.t == T_BIG) return big_neg_p(v) ? (-9223372036854775807LL - 1) : 9223372036854775807LL;
    return v.t == T_NULL ? dflt : (long long)v_num(v);
}

/* ============================================================================
 * SELECT
 * ============================================================================ */

static int exec_select(hdgl_db *db, stmt *s, arena *pa, hdgl_callback cb, void *user, char **err) {
    ctx C; memset(&C, 0, sizeof C);
    ctx *c = &C;
    arena row = {0};
    ordt *saved_order = s->order; int saved_norder = s->norder;
    c->db = db; c->s = s; c->ar = &row; c->cb = cb; c->user = user; c->mode = S_SELECT;
    c->vcb = db->vcb;
    if (setup_sources(c, s) == 0) {
        /* output columns */
        int ocap = 0;
        for (int i = 0; i < s->ncols && !c->err; i++) {
            rcol *rc = &s->cols[i];
            if (!rc->star) {
                const char *nm = rc->alias ? rc->alias : (rc->e->op == X_COL ? rc->e->col : rc->text);
                add_out(c, rc->e, nm, &ocap);
                continue;
            }
            if (c->nsrc == 0) { cerr(c, "no tables specified"); break; }
            int any = 0;
            for (int k = 0; k < c->nsrc; k++) {
                source *src = &c->src[k];
                if (rc->star_tbl && strcasecmp(rc->star_tbl, src->alias ? src->alias : src->tname) && strcasecmp(rc->star_tbl, src->tname)) continue;
                any = 1;
                if (src->sc) {
                    for (int j = 0; j < src->sc->ndefs; j++) {
                        expr *e = (expr *)ar_zalloc(pa, sizeof(expr));
                        e->op = X_COL; e->src = k; e->spec = SP_NONE; e->aggi = -1; e->col = src->sc->defs[j].name;
                        add_out(c, e, e->col, &ocap);
                    }
                } else if (src->master) {
                    static const char *mc[] = { "type", "name", "tbl_name", "rootpage", "sql" };
                    for (int j = 0; j < 5; j++) {
                        expr *e = (expr *)ar_zalloc(pa, sizeof(expr));
                        e->op = X_COL; e->src = -1; e->spec = SP_NONE; e->aggi = -1; e->col = (char *)mc[j]; e->tbl = (char *)(src->alias ? src->alias : src->tname);
                        add_out(c, e, mc[j], &ocap);
                    }
                } else if (src->derived) {
                    for (int j = 0; j < src->nd; j++) {
                        expr *e = (expr *)ar_zalloc(pa, sizeof(expr));
                        e->op = X_COL; e->src = k; e->spec = SP_NONE; e->aggi = -1; e->col = src->dnames[j];
                        add_out(c, e, e->col, &ocap);
                    }
                } else {
                    discover_cols(c, k, pa);
                    for (int j = 0; j < src->ncols; j++) {
                        expr *e = (expr *)ar_zalloc(pa, sizeof(expr));
                        e->op = X_COL; e->src = k; e->spec = SP_NONE; e->aggi = -1; e->col = src->cols[j];
                        add_out(c, e, e->col, &ocap);
                    }
                }
            }
            if (!any) cerr(c, "no such table: %s", rc->star_tbl);
        }
        /* resolve */
        for (int i = 0; i < c->nout && !c->err; i++) resolve(c, c->oexpr[i], 1);
        if (!c->err && c->vcb) { db->hctx = c; c->vcb(c->user, c->nout, NULL, c->oname); db->hctx = NULL; }   /* the columns, before any row */
        for (int i = 0; i < c->nsrc && !c->err; i++) resolve(c, c->src[i].on, 0);
        if (!c->err) resolve(c, s->where, 0);
        for (int i = 0; i < s->ngroup && !c->err; i++) resolve(c, s->group[i], 0);
        if (!c->err) resolve(c, s->having, 1);
        for (int i = 0; i < s->norder && !c->err; i++) {
            ordt *o = &s->order[i];
            if (o->e->op == X_LIT && o->e->lit.t == T_INT) {
                if (o->e->lit.i < 1 || o->e->lit.i > c->nout) { cerr(c, "ORDER BY term out of range"); break; }
                o->outcol = (int)o->e->lit.i - 1; continue;
            }
            if (o->e->op == X_COL && !o->e->tbl) {
                for (int k = 0; k < s->ncols; k++) if (s->cols[k].alias && !strcasecmp(s->cols[k].alias, o->e->col)) {
                    /* map alias to output index */
                    for (int q = 0; q < c->nout; q++) if (!strcasecmp(c->oname[q], o->e->col)) { o->outcol = q; break; }
                    break;
                }
                if (o->outcol >= 0) continue;
            }
            resolve(c, o->e, 1);
        }
        c->grouped = s->ngroup > 0 || c->naggs > 0;
        /* SQLite-like default order: GROUP BY output sorted by the group terms,
           plain scans in rowid order */
        if (s->ngroup && !s->norder) {
            s->order = (ordt *)ar_alloc(pa, sizeof(ordt) * (size_t)s->ngroup);
            for (int i = 0; i < s->ngroup; i++) { s->order[i].e = s->group[i]; s->order[i].desc = 0; s->order[i].outcol = -1; }
            s->norder = s->ngroup;
        }
        c->presort = !c->grouped && !s->norder;
        if (s->having && !c->grouped) cerr(c, "a GROUP BY clause is required before HAVING");
        c->limit = const_int(c, s->limit, -1);
        c->offset = const_int(c, s->offset, 0);
        if (c->offset < 0) c->offset = 0;
        /* plan + build hashes */
        if (!c->err) {
            for (int i = 0; i < c->nsrc; i++) {
                unsigned allowed = (1u << i) - 1;
                plan_source(c, i, i == 0 ? s->where : c->src[i].on, allowed);
                if (c->src[i].mode == M_HASH) build_hash(c, i);
            }
            if (c->nsrc && c->src[0].mode == M_SCAN) { compile_filters(c, pa); filters_bind(c); }
            if (!c->err) attach_snaps(c);
        }
        if (!c->err) {
            if (c->grouped && (s->norder || s->distinct)) c->limit = c->limit; /* applied at emit */
            long long lim = c->limit;
            long long off = c->offset;
            if (c->grouped || s->norder) { c->limit = -1; c->offset = 0; }
            if (c->nsrc == 0) { row_reset(c); row_done(c); }
            else if (c->limit != 0) run_level(c, 0);
            if (c->grouped && !c->err && !c->aborted) {
                if (!c->ghead && s->ngroup == 0) {
                    for (int i = 0; i < c->nsrc; i++) { c->src[i].rec = NULL; c->src[i].srow = -1; }
                    group_find(c, "", 0);
                }
                if (!s->norder) { c->limit = lim; c->offset = off; }
                for (group *g = c->ghead; g && !c->err; g = g->next) {
                    row_reset(c);
                    for (int i = 0; i < c->nsrc; i++) { c->src[i].rec = g->recs[i]; c->src[i].prec = NULL; c->src[i].srow = -1; }
                    c->g = g;
                    if (s->having) { val h = eval(c, s->having); if (!v_truthy(h)) continue; }
                    if (produce(c)) break;
                }
                c->g = NULL;
            }
            if (s->norder && !c->err && !c->aborted) {
                sort_rows(c);
                c->limit = lim; c->offset = off; c->emitted = 0;
                for (size_t i = 0; i < c->nrows; i++) { row_reset(c); if (emit_vals(c, c->rows[i].out)) break; }
            }
        }
    }
    int rc = HDGL_OK;
    if (c->err) { if (err) *err = c->err; else free(c->err); c->err = NULL; rc = HDGL_ERROR; }
    else if (c->aborted) rc = HDGL_ABORT;
    ctx_free(c);
    ar_free(&row);
    s->order = saved_order; s->norder = saved_norder;      /* a prepared statement runs again */
    return rc;
}

/* row order for compound SELECTs: every column, or the ORDER BY terms */
typedef struct { const int *col; const int *desc; int nk, ncol; } rkey;
static int row_cmp(const val *a, const val *b, const rkey *k) {
    if (!k->nk) { for (int i = 0; i < k->ncol; i++) { int r = v_cmp(a[i], b[i]); if (r) return r; } return 0; }
    for (int i = 0; i < k->nk; i++) { int r = v_cmp(a[k->col[i]], b[k->col[i]]); if (r) return k->desc[i] ? -r : r; }
    return 0;
}
static void rows_sort(val **a, size_t n, const rkey *k) {       /* stable merge sort */
    if (n < 2) return;
    val **t = (val **)malloc(sizeof(val *) * n);
    if (!t) abort();
    for (size_t w = 1; w < n; w *= 2)
        for (size_t lo = 0; lo < n; lo += 2 * w) {
            size_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n, x = lo, y = mid, o = lo;
            while (x < mid && y < hi) t[o++] = row_cmp(a[x], a[y], k) <= 0 ? a[x++] : a[y++];
            while (x < mid) t[o++] = a[x++];
            while (y < hi) t[o++] = a[y++];
            memcpy(a + lo, t + lo, sizeof(val *) * (hi - lo));
        }
    free(t);
}
/* sorted, one of each */
static size_t rows_distinct(val **a, size_t n, const rkey *all) {
    rows_sort(a, n, all);
    size_t m = 0;
    for (size_t i = 0; i < n; i++) if (!m || row_cmp(a[m - 1], a[i], all)) a[m++] = a[i];
    return m;
}
static int rows_has(val **a, size_t n, const val *r, const rkey *all) {
    size_t lo = 0, hi = n;
    while (lo < hi) { size_t mid = (lo + hi) / 2; int k = row_cmp(a[mid], r, all); if (!k) return 1; if (k < 0) lo = mid + 1; else hi = mid; }
    return 0;
}

/* SELECT ... UNION [ALL] | INTERSECT | EXCEPT SELECT ... [ORDER BY] [LIMIT]:
 * each part runs as its own SELECT; the parts combine left to right. */
static int exec_compound(hdgl_db *db, stmt *s, hdgl_callback cb, void *user, char **err) {
    int nparts = 0;
    for (stmt *t = s; t; t = t->next) nparts++;
    rowset *rs = (rowset *)calloc((size_t)nparts, sizeof(rowset));
    if (!rs) abort();
    ordt *so = s->order; int sno = s->norder; expr *sl = s->limit, *sf = s->offset;
    s->order = NULL; s->norder = 0; s->limit = NULL; s->offset = NULL;     /* those belong to the whole compound */
    int rc = HDGL_OK, k = 0;
    for (stmt *t = s; t && rc == HDGL_OK; t = t->next, k++) {
        rc = select_rows_x(db, t, &rs[k], err, 0);      /* this part alone */
        if (rc == HDGL_OK && k && rs[k].ncol != rs[0].ncol) {
            static const char *opn[] = { "", "UNION", "UNION ALL", "INTERSECT", "EXCEPT" };
            char m[160]; stmt *q = s; for (int j = 1; j < k; j++) q = q->next;
            snprintf(m, sizeof m, "SELECTs to the left and right of %s do not have the same number of result columns", opn[q->cop]);
            *err = xstrdup(m); rc = HDGL_ERROR;
        }
    }
    s->order = so; s->norder = sno; s->limit = sl; s->offset = sf;
    int ncol = rs[0].ncol;
    rkey all = { NULL, NULL, 0, ncol };
    val **acc = NULL; size_t na = 0;
    if (rc == HDGL_OK) {
        size_t total = 0;
        for (int j = 0; j < nparts; j++) total += rs[j].n;
        acc = (val **)malloc(sizeof(val *) * (total ? total : 1));
        if (!acc) abort();
        for (size_t i = 0; i < rs[0].n; i++) acc[na++] = &rs[0].v[i * (size_t)ncol];
        stmt *t = s;
        for (int j = 1; j < nparts; j++, t = t->next) {
            int op = t->cop;
            if (op == 1 || op == 2) {
                for (size_t i = 0; i < rs[j].n; i++) acc[na++] = &rs[j].v[i * (size_t)ncol];
                if (op == 1) na = rows_distinct(acc, na, &all);
            } else {
                val **rb = (val **)malloc(sizeof(val *) * (rs[j].n ? rs[j].n : 1));
                if (!rb) abort();
                for (size_t i = 0; i < rs[j].n; i++) rb[i] = &rs[j].v[i * (size_t)ncol];
                size_t nb = rows_distinct(rb, rs[j].n, &all);
                na = rows_distinct(acc, na, &all);
                size_t m = 0;
                for (size_t i = 0; i < na; i++) if (rows_has(rb, nb, acc[i], &all) == (op == 3)) acc[m++] = acc[i];
                na = m;
                free(rb);
            }
        }
    }
    /* ORDER BY: a result column by number or by name */
    int *oc = NULL, *od = NULL;
    if (rc == HDGL_OK && s->norder) {
        oc = (int *)calloc((size_t)s->norder, sizeof(int)); od = (int *)calloc((size_t)s->norder, sizeof(int));
        if (!oc || !od) abort();
        for (int i = 0; i < s->norder && rc == HDGL_OK; i++) {
            expr *e = s->order[i].e; int at = -1;
            if (e->op == X_LIT && e->lit.t == T_INT) { if (e->lit.i >= 1 && e->lit.i <= ncol) at = (int)e->lit.i - 1; }
            else if (e->op == X_COL)
                for (stmt *t = s; t && at < 0; t = t->next)          /* an output name of any part, as SQLite does */
                    for (int j = 0; j < t->ncols && at < 0; j++) {
                        rcol *r = &t->cols[j];
                        const char *nm = r->alias ? r->alias : (r->e && r->e->op == X_COL ? r->e->col : NULL);
                        if (nm && !strcasecmp(nm, e->col) && j < ncol) at = j;
                    }
            if (at < 0 && e->op == X_COL) for (int j = 0; j < ncol; j++) if (!strcasecmp(rs[0].names[j], e->col)) { at = j; break; }
            if (at < 0) {
                static const char *nth[] = { "1st", "2nd", "3rd" };
                char m[120]; char nb[16]; snprintf(nb, sizeof nb, "%dth", i + 1);
                snprintf(m, sizeof m, "%s ORDER BY term does not match any column in the result set", i < 3 ? nth[i] : nb);
                *err = xstrdup(m); rc = HDGL_ERROR; break;
            }
            oc[i] = at; od[i] = s->order[i].desc;
        }
        if (rc == HDGL_OK) { rkey ok = { oc, od, s->norder, ncol }; rows_sort(acc, na, &ok); }
    }
    /* LIMIT / OFFSET, then the rows */
    arena row = {0};
    if (rc == HDGL_OK) {
        ctx C; memset(&C, 0, sizeof C);
        C.db = db; C.ar = &row;
        long long lim = const_int(&C, s->limit, -1), off = const_int(&C, s->offset, 0);
        if (C.err) { *err = C.err; C.err = NULL; rc = HDGL_ERROR; }
        ctx_free(&C);
        if (off < 0) off = 0;
        if (rc == HDGL_OK) {
            int stop = 0;
            if (db->vcb) stop = db->vcb(user, ncol, NULL, rs[0].names);
            for (size_t i = (size_t)off; !stop && i < na && (lim < 0 || (long long)(i - (size_t)off) < lim); i++) {
                if (db->vcb) { if (db->vcb(user, ncol, acc[i], rs[0].names)) { rc = HDGL_ABORT; break; } continue; }
                char **sv = (char **)ar_alloc(&row, sizeof(char *) * (size_t)(ncol ? ncol : 1));
                for (int j = 0; j < ncol; j++) sv[j] = (char *)v_str(&row, acc[i][j], NULL);
                if (cb && cb(user, ncol, sv, rs[0].names)) { rc = HDGL_ABORT; break; }
            }
        }
    }
    ar_free(&row);
    free(oc); free(od); free(acc);
    for (int j = 0; j < nparts; j++) rowset_free(&rs[j]);
    free(rs);
    return rc;
}
static int select_rows_x(hdgl_db *db, stmt *s, rowset *out, char **err, int whole) {
    int (*keep)(void *, int, const struct val_ *, char **) = db->vcb;
    const struct ctx *kh = db->hctx;
    db->vcb = rowset_cb;
    arena pa = {0};
    int rc = whole && s->next ? exec_compound(db, s, NULL, out, err) : exec_select(db, s, &pa, NULL, out, err);
    ar_free(&pa);
    db->vcb = keep; db->hctx = kh;
    if (rc == HDGL_OK && !out->named) { out->named = 1; }
    return rc;
}

/* ============================================================================
 * Writes: INSERT / UPDATE / DELETE / CREATE / DROP
 * ============================================================================ */

/* text form of a primary key value */
static char *pk_text(val v) {
    char tmp[64];
    if (v.t == T_INT) fmt_int(tmp, v.i);
    else if (v.t == T_BIG) { char dg[BDIG]; uint64_t x[BW]; int n = bw_load(x, v); bw_to_dec(x, n, dg); return xstrdup(dg); }
    else if (v.t == T_REAL) { if (v.r == floor(v.r) && fabs(v.r) < 9e18) fmt_int(tmp, (long long)v.r); else fmt_g17(tmp, sizeof tmp, v.r); }
    else if (v.t == T_TEXT) { char *p = (char *)malloc(v.n + 1); if (!p) abort(); memcpy(p, v.s, v.n); p[v.n] = '\0'; return p; }
    else return NULL;
    return xstrdup(tmp);
}
static char *make_key(const char *table, const char *pk) {
    size_t a = strlen(table), b = strlen(pk);
    char *k = (char *)malloc(a + b + 2);
    if (!k) abort();
    memcpy(k, table, a); k[a] = '/'; memcpy(k + a + 1, pk, b + 1);
    return k;
}
/* the parent row's phi address as 16 hex; 0 when "reft/pk" is longer than a
 * key can be (no such row can exist; the asm build does the same) */
static int ref_hex(const char *reft, const char *pk, char out[17]) {
    char kb[256]; size_t a = strlen(reft), b = strlen(pk);
    if (a + b + 1 > ZCHG_STORE_KEY_MAX) return 0;
    char *k = a + b + 2 <= sizeof kb ? kb : (char *)malloc(a + b + 2);
    if (!k) abort();
    memcpy(k, reft, a); k[a] = '/'; memcpy(k + a + 1, pk, b + 1);
    unsigned long long h = (unsigned long long)zchg_compute_phi_tau(k, a + b + 1);
    if (k != kb) free(k);
    static const char hx[] = "0123456789abcdef";
    for (int i = 15; i >= 0; i--) { out[i] = hx[h & 15]; h >>= 4; }
    out[16] = '\0';
    return 1;
}

/* column affinity from the declared type, SQLite-style */
/* SQLite's type-affinity rules, read once per column: 0 none, 1 INTEGER, 2 TEXT, 3 BLOB, 4 REAL, 5 NUMERIC */
/* as sqlite3 tells them apart: a clash on an INTEGER PRIMARY KEY (the rowid) is
 * SQLITE_CONSTRAINT_PRIMARYKEY, on any other key SQLITE_CONSTRAINT_UNIQUE */
static int unique_code(schema *sc) {
    return sc->key < 0 || (sc->defs[sc->key].type && !strcasecmp(sc->defs[sc->key].type, "INTEGER")) ? 1555 : 2067;
}
static int aff_code(const char *type) {
    if (!type || !*type) return 0;
    char up[64]; size_t n = strlen(type); if (n > 63) n = 63;
    for (size_t i = 0; i < n; i++) up[i] = (char)toupper((unsigned char)type[i]);
    up[n] = '\0';
    if (strstr(up, "INT")) return 1;
    if (strstr(up, "CHAR") || strstr(up, "CLOB") || strstr(up, "TEXT")) return 2;
    if (strstr(up, "BLOB")) return 3;
    if (strstr(up, "REAL") || strstr(up, "FLOA") || strstr(up, "DOUB")) return 4;
    return 5;
}

static val affinity_c(arena *a, int code, val v) {
    if (code == 0 || v.t == T_NULL) return v;
    long long i; double d;
    if (code == 1) {
        if (v.t == T_TEXT) { int k = text_num(v.s, v.n, &i, &d); if (k == 1) return v_int(i); if (k == 3) return text_bigval(a, v.s, v.n); if (k == 2) return d == floor(d) && fabs(d) < 9e18 ? v_int((long long)d) : v_real(d); }
        if (v.t == T_REAL && v.r == floor(v.r) && fabs(v.r) < 9e18) return v_int((long long)v.r);
        return v;
    }
    if (code == 2) {
        if (v.t != T_TEXT) { size_t l; const char *s = v_str(a, v, &l); return v_text(s, l); }
        return v;
    }
    if (code == 3) return v;
    if (code == 4) {
        if (v.t == T_TEXT) { if (text_num(v.s, v.n, &i, &d)) return v_real(d); return v; }
        if (v.t == T_INT) return v_real((double)v.i);
        if (v.t == T_BIG) return v_real(big_num(v));
        if (v.t == T_REAL && v.r == 0.0) return v_real(0.0);   /* stored -0.0 reads back as 0.0, as in SQLite */
        return v;
    }
    /* NUMERIC */
    if (v.t == T_TEXT) { int k = text_num(v.s, v.n, &i, &d); if (k == 1) return v_int(i); if (k == 2) return v_real(d); if (k == 3) return text_bigval(a, v.s, v.n); }
    return v;
}
#define affinity(ar, def, v) affinity_c((ar), (def).aff, (v))

typedef struct { long long mx; int any; } rowid_scan;
static void rowid_cb(zchg_store_record_t *r, void *u) {
    rowid_scan *rs = (rowid_scan *)u;
    if (!r->key) return;
    const char *sl = strchr(r->key, '/');
    if (!sl) return;
    long long i; double d;
    if (text_num(sl + 1, strlen(sl + 1), &i, &d) == 1) { if (!rs->any || i > rs->mx) rs->mx = i; rs->any = 1; }
}
/* one past the largest; the smallest 64-bit value stands for "none left"
 * (the largest key is 2^63 - 1): never a wrap to negative rowids */
#define ROWID_FULL (-9223372036854775807LL - 1)
static long long rowid_after(long long i) { return i == 9223372036854775807LL ? ROWID_FULL : i + 1; }
static int next_rowid(hdgl_db *db, schema *sc, long long *out) {
    if (!sc->rowid_known) {
        rowid_scan rs = { 0, 0 };
        zchg_store_scan_type_keys(db->store, sc->name, rowid_cb, &rs);
        sc->next_rowid = rs.any ? rowid_after(rs.mx) : 1;
        sc->rowid_known = 1;
    }
    if (sc->next_rowid == ROWID_FULL) return -1;
    *out = sc->next_rowid;
    sc->next_rowid = rowid_after(sc->next_rowid);
    return 0;
}
static void bump_rowid(schema *sc, const char *pk) {
    long long i; double d;
    if (sc->rowid_known && sc->next_rowid != ROWID_FULL && text_num(pk, strlen(pk), &i, &d) == 1 && i >= sc->next_rowid) sc->next_rowid = rowid_after(i);
}

/* serialize column values in schema order, then any extras */
static char *row_json(schema *sc, val *vals, int *has, jobj *extra) {
    sbuf b = {0};
    sb_putn(&b, "{", 1);
    int first = 1;
    for (int i = 0; i < sc->ndefs; i++) {
        if (!has[i]) continue;
        if (!first) sb_putn(&b, ",", 1);
        first = 0;
        sb_putn(&b, sc->defs[i].jname, sc->defs[i].jnl);
        json_put_val(&b, vals[i]);
    }
    if (extra) for (int f = 0; f < extra->n; f++) {
        if (col_index(sc, extra->f[f].k) >= 0) continue;
        if (!first) sb_putn(&b, ",", 1);
        first = 0;
        json_put_str(&b, extra->f[f].k, strlen(extra->f[f].k));
        sb_putn(&b, ":", 1);
        json_put_val(&b, extra->f[f].v);
    }
    sb_putn(&b, "}", 1);
    return b.s;
}


/* ROLLBACK: inside BEGIN, the first write to each key notes what the key held
 * before it (or that it held nothing). ROLLBACK writes those states back, then
 * seals the batch: the frames of the undone writes stay in the lattice's
 * history, and the live rows are as they were at BEGIN. */
struct undo { char *key; int had; char type[ZCHG_STORE_TYPE_MAX + 1]; char ref[ZCHG_STORE_REF_LEN]; char *json; size_t jlen; };
static void tx_note(hdgl_db *db, const char *key) {
    if (!db->intx || !key) return;
    if (db->nundo * 2 >= db->ucap) {
        size_t nc = db->ucap ? db->ucap * 2 : 1024;
        size_t *ns = (size_t *)calloc(nc, sizeof(size_t));
        if (!ns) abort();
        for (size_t i = 0; i < db->nundo; i++) {
            size_t h = (size_t)khash(db->undo[i].key, strlen(db->undo[i].key)) & (nc - 1);
            while (ns[h]) h = (h + 1) & (nc - 1);
            ns[h] = i + 1;
        }
        free(db->uset); db->uset = ns; db->ucap = nc;
    }
    size_t kl = strlen(key), h = (size_t)khash(key, kl) & (db->ucap - 1);
    size_t *slot = NULL;
    while (db->uset[h]) {
        if (!strcmp(db->undo[db->uset[h] - 1].key, key)) {
            if (db->uset[h] - 1 >= db->spmark) return;          /* already noted since the newest savepoint */
            slot = &db->uset[h]; break;                         /* noted before it: note its state again */
        }
        h = (h + 1) & (db->ucap - 1);
    }
    if (db->nundo == db->cundo) { db->cundo = db->cundo ? db->cundo * 2 : 256; db->undo = (struct undo *)realloc(db->undo, db->cundo * sizeof(struct undo)); if (!db->undo) abort(); }
    struct undo *u = &db->undo[db->nundo];
    memset(u, 0, sizeof *u);
    u->key = xstrdup(key);
    zchg_store_record_t *r = zchg_store_get(db->store, key);
    if (r && !r->deleted) {
        u->had = 1;
        memcpy(u->type, r->record_type, sizeof u->type);
        memcpy(u->ref, r->lattice_ref, sizeof u->ref);
        u->json = (char *)malloc(r->payload_len + 1);
        if (!u->json) abort();
        memcpy(u->json, r->payload, r->payload_len); u->json[r->payload_len] = 0; u->jlen = r->payload_len;
    }
    if (slot) *slot = ++db->nundo; else db->uset[h] = ++db->nundo;
}
static void tx_forget(hdgl_db *db) {
    for (size_t i = 0; i < db->nundo; i++) { free(db->undo[i].key); free(db->undo[i].json); }
    free(db->undo); free(db->uset);
    db->undo = NULL; db->uset = NULL; db->nundo = db->cundo = db->ucap = 0;
    for (int i = 0; i < db->nsvp; i++) free(db->svp[i].name);
    free(db->svp); db->svp = NULL; db->nsvp = db->csvp = 0; db->spmark = 0;
}
static int w_put(hdgl_db *db, const char *key, const char *type, const char *ref, const char *json, size_t n) {
    tx_note(db, key);
    return zchg_store_put(db->store, key, type, ref, json, n);
}
static int w_del(hdgl_db *db, const char *key) {
    tx_note(db, key);
    return zchg_store_delete(db->store, key);
}
static void db_reload_schemas(hdgl_db *db);
/* put every key noted from undo[from] on back as it was, newest first */
static int tx_undo_from(hdgl_db *db, size_t from) {
    int rc = ZCHG_OK, schemas = 0;
    for (size_t i = db->nundo; i-- > from;) {
        struct undo *u = &db->undo[i];
        zchg_store_record_t *r = zchg_store_get(db->store, u->key);
        int now = r && !r->deleted;
        if ((u->had && !strcmp(u->type, SCHEMA_TYPE)) || (now && !strcmp(r->record_type, SCHEMA_TYPE))) schemas = 1;
        int prc = ZCHG_OK;
        if (u->had) {
            if (!now || strcmp(r->record_type, u->type) || strcmp(r->lattice_ref, u->ref) || r->payload_len != u->jlen || memcmp(r->payload, u->json, u->jlen))
                prc = zchg_store_put(db->store, u->key, u->type, u->ref[0] ? u->ref : NULL, u->json, u->jlen);
        } else if (now) prc = zchg_store_delete(db->store, u->key);
        if (prc != ZCHG_OK) rc = prc;
    }
    for (schema *sc = db->schemas; sc; sc = sc->next) sc->rowid_known = 0;
    if (schemas) db_reload_schemas(db);
    return rc;
}
static int tx_rollback(hdgl_db *db) { int rc = tx_undo_from(db, 0); tx_forget(db); return rc; }
/* ROLLBACK TO: back to the savepoint's state; the savepoint stays */
static int tx_rollback_to(hdgl_db *db, size_t mark) {
    int rc = tx_undo_from(db, mark);
    for (size_t i = mark; i < db->nundo; i++) { free(db->undo[i].key); free(db->undo[i].json); }
    db->nundo = mark;
    free(db->uset); db->uset = NULL; db->ucap = 0;              /* rebuilt at the next note */
    return rc;
}
static int svp_find(hdgl_db *db, const char *name) {
    for (int i = db->nsvp; i-- > 0;) if (!strcasecmp(db->svp[i].name, name)) return i;
    return -1;
}

static int put_row(hdgl_db *db, schema *sc, const char *key, const char *json, const char *ref) {
    int rc = w_put(db, key, sc->name, ref, json, strlen(json));
    return rc;
}

/* Write n rows into sc. Values come from the statement's VALUES expressions
 * (s), or, when mat is given, from n * nc literal values already read off the
 * SQL text by fast_insert. map[i] is the schema column of value i. */
static int insert_rows(hdgl_db *db, schema *sc, stmt *s, const int *map, int nc, int n,
                       int conflict, const val *mat, char **err) {
    char msg[256];
    ctx C; memset(&C, 0, sizeof C);
    arena row = {0};
    C.db = db; C.ar = &row;
    char **keys = (char **)calloc((size_t)(n ? n : 1), sizeof(char *));
    char **jsons = (char **)calloc((size_t)(n ? n : 1), sizeof(char *));
    char **refs = (char **)calloc((size_t)(n ? n : 1), sizeof(char *));
    char **pks = (char **)calloc((size_t)(n ? n : 1), sizeof(char *));
    uint64_t *phis = (uint64_t *)calloc((size_t)(n ? n : 1), sizeof(uint64_t));
    long long *pkis = (long long *)calloc((size_t)(n ? n : 1), sizeof(long long));
    val *vals = (val *)malloc(sizeof(val) * (size_t)(sc->ndefs ? sc->ndefs : 1));
    int *has = (int *)malloc(sizeof(int) * (size_t)(sc->ndefs ? sc->ndefs : 1));
    if (!keys || !jsons || !refs || !pks || !phis || !pkis || !vals || !has) abort();
    int rc = HDGL_OK;
    long long saved_rowid = sc->next_rowid; int saved_known = sc->rowid_known;
    for (int r = 0; r < n && rc == HDGL_OK; r++) {
        row_reset(&C);
        for (int i = 0; i < sc->ndefs; i++) { vals[i] = v_null(); has[i] = 0; }
        if (mat) {
            for (int i = 0; i < nc; i++) { vals[map[i]] = affinity(&row, sc->defs[map[i]], mat[(size_t)r * (size_t)nc + (size_t)i]); has[map[i]] = 1; }
        } else {
        int cnt = 0; while (s->rows[r][cnt]) cnt++;
        if (cnt != nc) { snprintf(msg, sizeof msg, "%d values for %d columns", cnt, nc); *err = xstrdup(msg); rc = HDGL_ERROR; break; }
        for (int i = 0; i < nc; i++) {
            if (refmask(s->rows[r][i])) { *err = xstrdup("column references are not allowed in VALUES"); rc = HDGL_ERROR; break; }
            if (resolve(&C, s->rows[r][i], 0) || (vals[map[i]] = eval(&C, s->rows[r][i]), C.err)) { *err = C.err; C.err = NULL; rc = HDGL_ERROR; break; }
            vals[map[i]] = affinity(&row, sc->defs[map[i]], vals[map[i]]);
            has[map[i]] = 1;
        }
        }
        if (rc) break;
        for (int i = 0; i < sc->ndefs; i++) {
            if (!has[i] && sc->defs[i].has_def) { vals[i] = affinity(&row, sc->defs[i], sc->defs[i].def); has[i] = 1; }
        }
        /* key */
        char *pk = NULL; long long pki = 0; int pkint = 0;
        if (sc->key >= 0 && has[sc->key] && vals[sc->key].t == T_INT) { pki = vals[sc->key].i; pkint = 1; }
        else if (sc->key >= 0 && has[sc->key] && vals[sc->key].t != T_NULL) pk = pk_text(vals[sc->key]);
        else {
            if (next_rowid(db, sc, &pki)) { *err = xstrdup("no rowid after 9223372036854775807: give the key"); rc = HDGL_ERROR; break; }
            pkint = 1;
            if (sc->key >= 0) { vals[sc->key] = v_int(pki); has[sc->key] = 1; }
        }
        for (int i = 0; i < sc->ndefs; i++) {
            if (sc->defs[i].notnull && (!has[i] || vals[i].t == T_NULL)) {
                snprintf(msg, sizeof msg, "NOT NULL constraint failed: %s.%s", sc->name, sc->defs[i].name);
                *err = xstrdup(msg); rc = HDGL_ERROR; break;
            }
        }
        if (rc) { free(pk); break; }
        if (pkint) {                  /* integer key: "table/<digits>" in one allocation, no text pk kept */
            size_t tl = strlen(sc->name);
            char *k = (char *)malloc(tl + 26); if (!k) abort();
            memcpy(k, sc->name, tl); k[tl] = '/'; fmt_int(k + tl + 1, pki);
            keys[r] = k; pkis[r] = pki;
        } else {
            if (strlen(pk) + strlen(sc->name) + 1 > ZCHG_STORE_KEY_MAX) { *err = xstrdup("primary key too long"); free(pk); rc = HDGL_ERROR; break; }
            pks[r] = pk;
            keys[r] = make_key(sc->name, pk);
        }
        if (sc->ref >= 0 && has[sc->ref] && vals[sc->ref].t != T_NULL) {
            char *rp = pk_text(vals[sc->ref]);
            refs[r] = (char *)malloc(17); if (!refs[r]) abort();
            if (!ref_hex(sc->defs[sc->ref].reft, rp, refs[r])) { free(refs[r]); refs[r] = NULL; }
            free(rp);
        }
        jsons[r] = row_json(sc, vals, has, NULL);
        phis[r] = zchg_store_phi_addr(keys[r]);
    }
    /* conflicts: check every row before writing any */
    if (rc == HDGL_OK && conflict != 1) {
        /* rows of this statement, as a small open-address set of phi addresses */
        size_t cap = 16; while (cap < (size_t)n * 2) cap *= 2;
        uint64_t *set = (uint64_t *)calloc(cap, sizeof(uint64_t));
        if (!set) abort();
        for (int r = 0; r < n; r++) {
            uint64_t phi = phis[r];
            zchg_store_record_t *hit = zchg_store_get_by_addr(db->store, phi);
            int dup = hit != NULL && !hit->deleted;
            uint64_t tag = phi | 1ULL;          /* 0 marks an empty slot */
            size_t h = (size_t)((phi * 0x9e3779b97f4a7c15ULL) >> 32) & (cap - 1);
            while (set[h] && !(set[h] == tag)) h = (h + 1) & (cap - 1);
            if (!dup && set[h] == tag) {
                for (int q = 0; q < r && !dup; q++) if (keys[q] && !strcmp(keys[q], keys[r])) dup = 1;
            }
            if (!dup) set[h] = tag;
            if (dup) {
                if (conflict == 2) { free(keys[r]); keys[r] = NULL; continue; }
                snprintf(msg, sizeof msg, "UNIQUE constraint failed: %s.%s", sc->name, sc->key >= 0 ? sc->defs[sc->key].name : "rowid");
                db->xcode = unique_code(sc);
                *err = xstrdup(msg); rc = HDGL_ERROR; break;
            }
        }
        free(set);
    }
    db->changes = 0;
    if (rc == HDGL_OK) {
        for (int r = 0; r < n; r++) {
            if (!keys[r]) continue;
            tx_note(db, keys[r]);
            int prc = zchg_store_put_phi_own(db->store, keys[r], phis[r], sc->name, refs[r], jsons[r], strlen(jsons[r]));
            keys[r] = NULL; jsons[r] = NULL;       /* the store keeps them as the record's own */
            if (prc != ZCHG_OK) { snprintf(msg, sizeof msg, "store write failed (%d)", prc); *err = xstrdup(msg); rc = HDGL_ERROR; break; }
            if (pks[r]) bump_rowid(sc, pks[r]);
            else if (sc->rowid_known && sc->next_rowid != ROWID_FULL && pkis[r] >= sc->next_rowid) sc->next_rowid = rowid_after(pkis[r]);
            { long long li; double ld;
              if (!pks[r]) db->last_rowid = pkis[r];
              else if (text_num(pks[r], strlen(pks[r]), &li, &ld) == 1) db->last_rowid = li; }
            db->changes++;
        }
    } else { sc->next_rowid = saved_rowid; sc->rowid_known = saved_known; }
    for (int r = 0; r < n; r++) { free(keys[r]); free(jsons[r]); free(refs[r]); free(pks[r]); }
    free(keys); free(jsons); free(refs); free(pks); free(phis); free(pkis); free(vals); free(has);
    free(C.err);
    ar_free(&row);
    return rc;
}

static int exec_insert(hdgl_db *db, stmt *s, char **err) {
    schema *sc = find_schema(db, s->table);
    char msg[256];
    if (!sc) { snprintf(msg, sizeof msg, "no such table: %s", s->table); *err = xstrdup(msg); return HDGL_ERROR; }
    int nc = s->nicols ? s->nicols : sc->ndefs;
    int *map = (int *)malloc(sizeof(int) * (size_t)(nc ? nc : 1));
    if (!map) abort();
    for (int i = 0; i < nc; i++) {
        map[i] = s->nicols ? col_index(sc, s->icols[i]) : i;
        if (map[i] < 0) { snprintf(msg, sizeof msg, "table %s has no column named %s", sc->name, s->icols[i]); *err = xstrdup(msg); free(map); return HDGL_ERROR; }
    }
    int rc = insert_rows(db, sc, s, map, nc, s->nrows, s->conflict, NULL, err);
    free(map);
    return rc;
}

/* ----------------------------------------------------------------------------
 * The insert lane: INSERT INTO t [(cols)] VALUES (lit, ...), ... where every
 * value is a plain literal (integer up to 18 digits, decimal, 'text', NULL,
 * with an optional leading minus) is read straight off the SQL text into
 * values, with no tokens or expression tree. Anything else (expressions,
 * parameters, OR REPLACE, quoted names, comments, more statements) returns
 * FI_NO and takes the general parser; nothing is written before that call.
 * The values then go through the same insert_rows as the general path.
 * ---------------------------------------------------------------------------- */
#define FI_NO (-100)
static int fi_idc(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$'; }
static int fi_kw(const char **pp, const char *kw) {
    const char *p = *pp; size_t n = strlen(kw);
    if (strncasecmp(p, kw, n) || fi_idc(p[n])) return 0;
    *pp = p + n; return 1;
}
static void fi_ws(const char **pp) { while (isspace((unsigned char)**pp)) (*pp)++; }
static int fi_ident(const char **pp, const char **s, size_t *n) {
    const char *p = *pp;
    if (!(isalpha((unsigned char)*p) || *p == '_')) return 0;
    *s = p; while (fi_idc(*p)) p++;
    *n = (size_t)(p - *s); *pp = p; return 1;
}
/* one literal; 0 = not a plain literal */
static int fi_lit(const char **pp, arena *a, val *out) {
    const char *p = *pp;
    if (*p == '\'') {
        const char *st = ++p; int quotes = 0;
        for (;;) {
            if (!*p) return 0;
            if (*p == '\'') { if (p[1] == '\'') { quotes = 1; p += 2; continue; } break; }
            p++;
        }
        size_t n = (size_t)(p - st);
        if (!quotes) *out = v_text(st, n);
        else {
            char *c = (char *)ar_alloc(a, n + 1), *o = c;
            for (size_t k = 0; k < n; k++) { *o++ = st[k]; if (st[k] == '\'') k++; }
            *o = '\0';
            *out = v_text(c, (size_t)(o - c));
        }
        *pp = p + 1; return 1;
    }
    if (fi_kw(&p, "NULL")) { *out = v_null(); *pp = p; return 1; }
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    if (!isdigit((unsigned char)*p)) return 0;
    const char *st = p;
    unsigned long long u = 0; int nd = 0;
    while (isdigit((unsigned char)*p)) { u = u * 10 + (unsigned)(*p - '0'); p++; nd++; }
    if (*p == '.') {
        p++; while (isdigit((unsigned char)*p)) p++;
        if (*p == 'e' || *p == 'E' || *p == '.' || fi_idc(*p)) return 0;
        char buf[64]; size_t n = (size_t)(p - st);
        if (n >= sizeof buf) return 0;
        memcpy(buf, st, n); buf[n] = '\0';
        double d;
        {   /* digits.digits with at most 15 digits: m / 10^f is one correctly
             * rounded division of two exact doubles, the same value strtod gives */
            static const double P10[] = { 1e0,1e1,1e2,1e3,1e4,1e5,1e6,1e7,1e8,1e9,1e10,1e11,1e12,1e13,1e14,1e15 };
            unsigned long long m = 0; int digs = 0, f = 0, after = 0;
            for (size_t k = 0; k < n; k++) {
                if (buf[k] == '.') { after = 1; continue; }
                m = m * 10 + (unsigned)(buf[k] - '0'); digs++; if (after) f++;
            }
            if (digs <= 15) d = (double)m / P10[f];
            else d = strtod(buf, NULL);
        }
        *out = v_real(neg ? -d : d);
    } else {
        if (nd > 18 || fi_idc(*p)) return 0;
        long long i = (long long)u;
        *out = v_int(neg ? -i : i);
    }
    *pp = p; return 1;
}
static int fast_insert(hdgl_db *db, const char *sql, char **err) {
    const char *p = sql;
    fi_ws(&p);
    if (!fi_kw(&p, "INSERT")) return FI_NO;
    fi_ws(&p);
    if (!fi_kw(&p, "INTO")) return FI_NO;
    fi_ws(&p);
    const char *tn; size_t tl;
    if (!fi_ident(&p, &tn, &tl) || tl > ZCHG_STORE_TYPE_MAX) return FI_NO;
    char tname[ZCHG_STORE_TYPE_MAX + 1]; memcpy(tname, tn, tl); tname[tl] = '\0';
    schema *sc = find_schema(db, tname);
    if (!sc) return FI_NO;
    int mapbuf[64]; int nc = 0;
    fi_ws(&p);
    if (*p == '(') {
        p++;
        for (;;) {
            fi_ws(&p);
            const char *cn; size_t cl; char cname[128];
            if (!fi_ident(&p, &cn, &cl) || cl >= sizeof cname || nc == 64) return FI_NO;
            memcpy(cname, cn, cl); cname[cl] = '\0';
            int ci = col_index(sc, cname);
            if (ci < 0) return FI_NO;
            for (int k = 0; k < nc; k++) if (mapbuf[k] == ci) return FI_NO;
            mapbuf[nc++] = ci;
            fi_ws(&p);
            if (*p == ',') { p++; continue; }
            if (*p == ')') { p++; break; }
            return FI_NO;
        }
        fi_ws(&p);
    } else {
        if (sc->ndefs > 64) return FI_NO;
        for (int i = 0; i < sc->ndefs; i++) mapbuf[nc++] = i;
    }
    if (!fi_kw(&p, "VALUES")) return FI_NO;
    arena a = {0};
    size_t cap = 0, nv = 0; val *mat = NULL;
    int nrows = 0;
    for (;;) {
        fi_ws(&p);
        if (*p != '(') goto no;
        p++;
        for (int i = 0; i < nc; i++) {
            fi_ws(&p);
            if (nv == cap) { size_t nc2 = cap ? cap * 2 : 256; val *nm = (val *)realloc(mat, nc2 * sizeof(val)); if (!nm) abort(); mat = nm; cap = nc2; }
            if (!fi_lit(&p, &a, &mat[nv++])) goto no;
            fi_ws(&p);
            if (*p != (i + 1 < nc ? ',' : ')')) goto no;
            p++;
        }
        nrows++;
        fi_ws(&p);
        if (*p == ',') { p++; continue; }
        if (*p == ';') { p++; fi_ws(&p); }
        if (*p) goto no;
        break;
    }
    zchg_store_batch_begin(db->store);
    int rc = insert_rows(db, sc, NULL, mapbuf, nc, nrows, 0, mat, err);
    zchg_store_batch_end(db->store);
    free(mat); ar_free(&a);
    return rc;
no:
    free(mat); ar_free(&a);
    return FI_NO;
}

static int update_row(ctx *c) {
    source *s = &c->src[0];
    zchg_store_record_t *r = s->rec;
    schema *sc = s->sc;
    if (!r->key) { cerr(c, "row %016llx was written by v0.2 without its key; update it with the C API", (unsigned long long)r->phi_addr); return 1; }
    val *vals = (val *)ar_alloc(c->ar, sizeof(val) * (size_t)(sc->ndefs ? sc->ndefs : 1));
    int *has = (int *)ar_alloc(c->ar, sizeof(int) * (size_t)(sc->ndefs ? sc->ndefs : 1));
    jobj *o = src_obj(c, s);
    for (int i = 0; i < sc->ndefs; i++) {
        jfield *f = jobj_find(o, sc->defs[i].name);
        vals[i] = f ? f->v : v_null(); has[i] = f != NULL;
    }
    val *nv = (val *)ar_alloc(c->ar, sizeof(val) * (size_t)c->s->nset);
    for (int k = 0; k < c->s->nset; k++) nv[k] = eval(c, c->s->setv[k]);
    if (c->err) return 1;
    for (int k = 0; k < c->s->nset; k++) {
        int ci = col_index(sc, c->s->setc[k]);
        vals[ci] = affinity(c->ar, sc->defs[ci], nv[k]); has[ci] = 1;
    }
    for (int i = 0; i < sc->ndefs; i++)
        if (sc->defs[i].notnull && (!has[i] || vals[i].t == T_NULL)) { cerr(c, "NOT NULL constraint failed: %s.%s", sc->name, sc->defs[i].name); return 1; }
    char *newk = NULL;
    if (sc->key >= 0) {
        if (vals[sc->key].t == T_NULL) { cerr(c, "NOT NULL constraint failed: %s.%s", sc->name, sc->defs[sc->key].name); return 1; }
        char *pk = pk_text(vals[sc->key]);
        newk = make_key(sc->name, pk);
        free(pk);
    }
    char ref[17]; int hasref = 0;
    if (sc->ref >= 0 && has[sc->ref] && vals[sc->ref].t != T_NULL) {
        char *rp = pk_text(vals[sc->ref]);
        hasref = ref_hex(sc->defs[sc->ref].reft, rp, ref);
        free(rp);
    }
    char *json = row_json(sc, vals, has, o);
    pend_push(c, r->key, newk ? newk : r->key, json, hasref ? ref : NULL);
    free(newk);
    return 0;
}

/* Rows an UPDATE, DELETE or DROP writes go out in key order, the order the asm
 * build (asm/hdgl_sql.asm) also uses, so both leave the same frames in the same
 * order: integer keys first by value, then text keys by bytes (shorter first). */
static int key_int(const char *s, size_t n, long long *v) {
    size_t i = 0; int neg = 0;                  /* -?digits that fit in 64 bits (as asm .q_text_int) */
    if (n && s[0] == '-') { neg = 1; i = 1; }
    if (i >= n) return 0;
    for (size_t j = i; j < n; j++) if (s[j] < '0' || s[j] > '9') return 0;
    while (i < n - 1 && s[i] == '0') i++;
    if (n - i > 19) return 0;
    unsigned long long u = 0;
    for (; i < n; i++) u = (u << 3) + (u << 1) + (unsigned)(s[i] - '0');
    if (u > (neg ? 9223372036854775808ULL : 9223372036854775807ULL)) return 0;
    *v = neg ? (long long)(0ULL - u) : (long long)u;
    return 1;
}
static int key_order(const void *pa, const void *pb) {
    const char *a = strchr(*(char *const *)pa, '/'), *b = strchr(*(char *const *)pb, '/');
    a = a ? a + 1 : *(char *const *)pa; b = b ? b + 1 : *(char *const *)pb;
    size_t na = strlen(a), nb = strlen(b);
    long long va, vb;
    int ia = key_int(a, na, &va), ib = key_int(b, nb, &vb);
    if (ia != ib) return ia ? -1 : 1;
    if (ia && va != vb) return va < vb ? -1 : 1;
    int c = memcmp(a, b, na < nb ? na : nb);
    if (c) return c;
    return na < nb ? -1 : na > nb;
}
/* pending rows of an UPDATE/DELETE, put in key order (all four lists together) */
static void pend_sort(ctx *c) {
    size_t n = c->npend;
    if (n < 2) return;
    size_t *perm = (size_t *)malloc(n * sizeof(size_t));
    char **o = (char **)malloc(n * 4 * sizeof(char *));
    if (!perm || !o) abort();
    for (size_t i = 0; i < n; i++) perm[i] = i;
    for (size_t gap = n / 2; gap > 0; gap /= 2)          /* shell sort of a permutation */
        for (size_t i = gap; i < n; i++) {
            size_t t = perm[i], j = i;
            while (j >= gap && key_order(&c->pk_old[perm[j - gap]], &c->pk_old[t]) > 0) { perm[j] = perm[j - gap]; j -= gap; }
            perm[j] = t;
        }
    for (size_t i = 0; i < n; i++) { o[i] = c->pk_old[perm[i]]; o[n + i] = c->pk_new[perm[i]]; o[2 * n + i] = c->pj[perm[i]]; o[3 * n + i] = c->pref[perm[i]]; }
    for (size_t i = 0; i < n; i++) { c->pk_old[i] = o[i]; c->pk_new[i] = o[n + i]; c->pj[i] = o[2 * n + i]; c->pref[i] = o[3 * n + i]; }
    free(perm); free(o);
}

static int exec_update_delete(hdgl_db *db, stmt *s, char **err) {
    ctx C; memset(&C, 0, sizeof C);
    ctx *c = &C;
    arena row = {0};
    srcdef one; memset(&one, 0, sizeof one);
    one.name = s->table;
    stmt sel = *s;
    sel.src = &one; sel.nsrc = 1;
    c->db = db; c->s = &sel; c->ar = &row; c->mode = s->kind;
    db->changes = 0;
    int rc = HDGL_OK;
    schema *sc = find_schema(db, s->table);
    if (!sc) cerr(c, "no such table: %s", s->table);
    if (!c->err) setup_sources(c, &sel);
    if (!c->err && s->kind == S_UPDATE) {
        for (int k = 0; k < s->nset; k++) {
            if (col_index(sc, s->setc[k]) < 0) { cerr(c, "no such column: %s", s->setc[k]); break; }
            resolve(c, s->setv[k], 0);
        }
    }
    if (!c->err) resolve(c, s->where, 0);
    if (!c->err) {
        c->limit = -1;
        plan_source(c, 0, s->where, 0);
        run_level(c, 0);
    }
    if (!c->err && s->kind == S_UPDATE) {
        /* key changes must not land on another live row (or on each other) */
        for (size_t i = 0; i < c->npend && !c->err; i++) {
            if (!strcmp(c->pk_old[i], c->pk_new[i])) continue;
            int clash = 0;
            zchg_store_record_t *hit = zchg_store_get(db->store, c->pk_new[i]);
            if (hit) {
                clash = 1;
                for (size_t q = 0; q < c->npend; q++) if (!strcmp(c->pk_old[q], c->pk_new[i]) && strcmp(c->pk_new[q], c->pk_old[q])) clash = 0;
            }
            for (size_t q = 0; q < i && !clash; q++) if (!strcmp(c->pk_new[q], c->pk_new[i])) clash = 1;
            if (clash) { cerr(c, "UNIQUE constraint failed: %s.%s", sc->name, sc->defs[sc->key].name); db->xcode = unique_code(sc); }
        }
    }
    if (!c->err) {
        pend_sort(c);
        for (size_t i = 0; i < c->npend; i++) {
            int prc;
            if (s->kind == S_DELETE) { prc = w_del(db, c->pk_old[i]); sc->rowid_known = 0; }
            else {
                if (strcmp(c->pk_old[i], c->pk_new[i])) {
                    sc->rowid_known = 0;      /* the largest rowid may have gone: next one is max + 1 again, as in SQLite */
                    zchg_store_record_t *still = zchg_store_get(db->store, c->pk_old[i]);
                    int reused = 0;
                    for (size_t q = 0; q < i; q++) if (!strcmp(c->pk_new[q], c->pk_old[i])) reused = 1;
                    if (still && !reused) w_del(db, c->pk_old[i]);
                    const char *sl = strchr(c->pk_new[i], '/');
                    if (sl) bump_rowid(sc, sl + 1);
                }
                prc = put_row(db, sc, c->pk_new[i], c->pj[i], c->pref[i]);
            }
            if (prc != ZCHG_OK) { cerr(c, "store write failed (%d)", prc); break; }
            db->changes++;
        }
    }
    if (c->err) { *err = c->err; c->err = NULL; rc = HDGL_ERROR; }
    ctx_free(c);
    ar_free(&row);
    return rc;
}

static int exec_create(hdgl_db *db, stmt *s, char **err) {
    char msg[256];
    if (find_schema(db, s->table)) {
        if (s->ifne) return HDGL_OK;
        snprintf(msg, sizeof msg, "table %s already exists", s->table); *err = xstrdup(msg); return HDGL_ERROR;
    }
    size_t len = (size_t)(s->sql_end - s->sql_start);
    char *sql = (char *)malloc(len + 1);
    if (!sql) abort();
    memcpy(sql, s->sql_start, len); sql[len] = '\0';
    while (len && (isspace((unsigned char)sql[len - 1]) || sql[len - 1] == ';')) sql[--len] = '\0';
    schema *sc = schema_from_sql(sql, err);
    if (!sc) { free(sql); return HDGL_ERROR; }
    if (sc->ref >= 0 && strcasecmp(sc->defs[sc->ref].reft, sc->name) && !find_schema(db, sc->defs[sc->ref].reft)) {
        /* SQLite allows forward references; so do we */
    }
    sbuf b = {0};
    sb_puts(&b, "{\"name\":"); json_put_str(&b, sc->name, strlen(sc->name));
    sb_puts(&b, ",\"sql\":"); json_put_str(&b, sql, len);
    sb_puts(&b, "}");
    char *key = make_key(SCHEMA_TYPE, sc->name);
    int prc = w_put(db, key, SCHEMA_TYPE, NULL, b.s, b.n);
    free(key); free(b.s); free(sql);
    if (prc != ZCHG_OK) { free_schema(sc); *err = xstrdup("store write failed"); return HDGL_ERROR; }
    sc->next = db->schemas; db->schemas = sc;
    db->gen++;
    return HDGL_OK;
}

typedef struct { char **k; size_t n, cap; int legacy; } keylist;
static void keys_cb(zchg_store_record_t *r, void *u) {
    keylist *kl = (keylist *)u;
    if (!r->key) { kl->legacy++; return; }
    if (kl->n == kl->cap) { kl->cap = kl->cap ? kl->cap * 2 : 64; kl->k = (char **)realloc(kl->k, sizeof(char *) * kl->cap); if (!kl->k) abort(); }
    kl->k[kl->n++] = xstrdup(r->key);
}

static int exec_drop(hdgl_db *db, stmt *s, char **err) {
    char msg[256];
    schema *sc = find_schema(db, s->table);
    if (!sc) {
        if (s->ifne) return HDGL_OK;
        snprintf(msg, sizeof msg, "no such table: %s", s->table); *err = xstrdup(msg); return HDGL_ERROR;
    }
    keylist kl = { 0 };
    zchg_store_scan_type_keys(db->store, sc->name, keys_cb, &kl);
    if (kl.n > 1) qsort(kl.k, kl.n, sizeof(char *), key_order);
    for (size_t i = 0; i < kl.n; i++) { w_del(db, kl.k[i]); free(kl.k[i]); }
    free(kl.k);
    char *key = make_key(SCHEMA_TYPE, sc->name);
    w_del(db, key);
    free(key);
    for (schema **pp = &db->schemas; *pp; pp = &(*pp)->next) if (*pp == sc) { *pp = sc->next; break; }
    free_schema(sc);
    db->gen++;
    db->changes = (int)kl.n;
    return HDGL_OK;
}

/* ============================================================================
 * hdgl_exec
 * ============================================================================ */

static int run_stmt(hdgl_db *db, stmt *s, arena *run, hdgl_callback cb, void *user, char **err) {
    int rc = HDGL_OK;
    switch (s->kind) {
    case S_SELECT: rc = s->next ? exec_compound(db, s, cb, user, err) : exec_select(db, s, run, cb, user, err); break;
    case S_INSERT: zchg_store_batch_begin(db->store); rc = exec_insert(db, s, err); zchg_store_batch_end(db->store); break;
    case S_UPDATE: case S_DELETE: zchg_store_batch_begin(db->store); rc = exec_update_delete(db, s, err); zchg_store_batch_end(db->store); break;
    case S_CREATE: rc = exec_create(db, s, err); break;
    case S_DROP: zchg_store_batch_begin(db->store); rc = exec_drop(db, s, err); zchg_store_batch_end(db->store); break;
    /* BEGIN ... COMMIT is one signed unit: its sign is written once, at COMMIT,
     * so after a crash either every statement in it shows or none does */
    case S_BEGIN: if (!db->intx) { zchg_store_batch_begin(db->store); db->intx = 1; } break;
    case S_COMMIT:
        tx_forget(db);
        if (db->intx) { db->intx = 0; if (zchg_store_batch_end(db->store) != ZCHG_OK) { *err = xstrdup("store write failed"); rc = HDGL_ERROR; } }
        else zchg_store_flush(db->store);
        break;
    case S_SAVEPOINT: {
        int began = 0;
        if (!db->intx) { zchg_store_batch_begin(db->store); db->intx = 1; began = 1; }   /* outside BEGIN it starts one */
        if (db->nsvp == db->csvp) { db->csvp = db->csvp ? db->csvp * 2 : 8; db->svp = (struct svp *)realloc(db->svp, sizeof(struct svp) * (size_t)db->csvp); if (!db->svp) abort(); }
        db->svp[db->nsvp].name = xstrdup(s->table); db->svp[db->nsvp].mark = db->nundo; db->svp[db->nsvp].began = began;
        db->nsvp++; db->spmark = db->nundo;
        break;
    }
    case S_RELEASE: {
        int i = svp_find(db, s->table);
        if (i < 0) { { char m[300]; snprintf(m, sizeof m, "no such savepoint: %s", s->table); *err = xstrdup(m); } rc = HDGL_ERROR; break; }
        int began = db->svp[i].began;
        for (int k = i; k < db->nsvp; k++) free(db->svp[k].name);
        db->nsvp = i;
        db->spmark = i ? db->svp[i - 1].mark : 0;
        if (began) {                                   /* releasing the outermost one commits */
            tx_forget(db); db->intx = 0;
            if (zchg_store_batch_end(db->store) != ZCHG_OK) { *err = xstrdup("store write failed"); rc = HDGL_ERROR; }
        }
        break;
    }
    case S_ROLLBACK:
        if (s->table) {
            int i = svp_find(db, s->table);
            if (i < 0) { { char m[300]; snprintf(m, sizeof m, "no such savepoint: %s", s->table); *err = xstrdup(m); } rc = HDGL_ERROR; break; }
            for (int k = i + 1; k < db->nsvp; k++) free(db->svp[k].name);
            db->nsvp = i + 1; db->spmark = db->svp[i].mark;
            if (tx_rollback_to(db, db->svp[i].mark) != ZCHG_OK) { *err = xstrdup("store write failed"); rc = HDGL_ERROR; }
            break;
        }
        if (!db->intx) { *err = xstrdup("cannot rollback - no transaction is active"); rc = HDGL_ERROR; break; }
        if (tx_rollback(db) != ZCHG_OK) { *err = xstrdup("store write failed"); rc = HDGL_ERROR; }
        db->intx = 0;
        if (zchg_store_batch_end(db->store) != ZCHG_OK && rc == HDGL_OK) { *err = xstrdup("store write failed"); rc = HDGL_ERROR; }
        break;
    }
    if (s->kind == S_INSERT || s->kind == S_UPDATE || s->kind == S_DELETE) db->total_changes += db->changes;
    return rc;
}

static int hdgl_exec_(hdgl_db *db, const char *sql, hdgl_callback cb, void *user, char **errmsg);
int hdgl_exec(hdgl_db *db, const char *sql, hdgl_callback cb, void *user, char **errmsg) {
    if (!db || !sql) { if (errmsg) *errmsg = NULL; return HDGL_ERROR; }
    zchg_store_tier_enter(db->store);              /* v0.6: ECHO waits for the statement to end */
    int rc = hdgl_exec_(db, sql, cb, user, errmsg);
    zchg_store_tier_leave(db->store);
    return rc;
}
static int hdgl_exec_(hdgl_db *db, const char *sql, hdgl_callback cb, void *user, char **errmsg) {
    if (errmsg) *errmsg = NULL;
    if (!db || !sql) return HDGL_ERROR;
    tok *t; int n;
    char *err = NULL;
    {   /* the insert lane: plain-literal INSERTs skip the tokenizer and parser */
        int frc = fast_insert(db, sql, &err);
        if (frc != FI_NO) { if (errmsg) *errmsg = err; else free(err); return frc; }
    }
    if (tokenize(sql, strlen(sql), &t, &n, &err)) { if (errmsg) *errmsg = err; else free(err); return HDGL_ERROR; }
    int i = 0, rc = HDGL_OK;
    while (rc == HDGL_OK) {
        while (i < n && is_op(&t[i], ";")) i++;
        if (i >= n) break;
        arena pa = {0};
        parser p = { t, i, n, &pa, NULL, sql, 0 };
        stmt s;
        p_stmt(&p, &s);
        if (p.err) { err = p.err; rc = HDGL_ERROR; ar_free(&pa); break; }
        if (p.nparam) { err = xstrdup("statement has ? parameters: use hdgl_prepare / hdgl_bind_*"); rc = HDGL_ERROR; ar_free(&pa); break; }
        i = p.i;
        rc = run_stmt(db, &s, &pa, cb, user, &err);
        ar_free(&pa);
    }
    free(t);
    if (rc == HDGL_ABORT && !err) err = xstrdup("query aborted by callback");
    if (errmsg) *errmsg = err; else free(err);
    return rc;
}

/* ============================================================================
 * Prepared statements: parse and plan inputs once, bind, run many times
 * ============================================================================ */

struct hdgl_stmt {
    ctx *fast;           /* cached plan for key-probe SELECTs (the fast lane) */
    arena fast_ar, fast_pa;
    unsigned fast_gen;
    int fast_state;      /* 0 untried, 1 ready, -1 not eligible */
    hdgl_db *db;
    char *sql;
    tok *t;
    arena ar;
    stmt s;
    int nparam;
    val *bind;
    char **owned;        /* text bound by copy */
    /* hdgl_step: the run's rows, kept until the next reset */
    int state;           /* 0 not run, 1 on rows, 2 done */
    int hdr_only;        /* collecting column names only */
    int ncol, ncol_known;
    char **names;
    char **odecl, **otab, **ocol;   /* per column: declared type, table, column it comes from (NULL: an expression) */
    arena rar;
    val *rows; size_t nrows, crows; long pos;
};

/* the first FROM name, in any part or subquery, that is no table and has no rows */
static const char *unknown_table(hdgl_db *db, stmt *s) {
    for (; s; s = s->next)
        for (int k = 0; k < s->nsrc; k++) {
            srcdef *d = &s->src[k];
            if (d->sub) { const char *b = unknown_table(db, d->sub); if (b) return b; continue; }
            const char *nm = d->name;
            if (!nm || d->history || !strncasecmp(nm, "sqlite_", 7) || find_schema(db, nm)) continue;
            zchg_store_record_t **any = NULL;
            if (strlen(nm) <= ZCHG_STORE_TYPE_MAX && zchg_store_type_rows(db->store, nm, &any)) continue;
            return nm;
        }
    return NULL;
}
int hdgl_prepare(hdgl_db *db, const char *sql, hdgl_stmt **out, char **errmsg) {
    if (errmsg) *errmsg = NULL;
    if (!db || !sql || !out) return HDGL_ERROR;
    *out = NULL;
    hdgl_stmt *st = (hdgl_stmt *)calloc(1, sizeof *st);
    if (!st) return HDGL_ERROR;
    st->db = db;
    st->sql = xstrdup(sql);
    int n; char *err = NULL;
    if (tokenize(st->sql, strlen(st->sql), &st->t, &n, &err)) { free(st->sql); free(st); if (errmsg) *errmsg = err; else free(err); return HDGL_ERROR; }
    int i = 0;
    while (i < n && is_op(&st->t[i], ";")) i++;
    parser p = { st->t, i, n, &st->ar, NULL, st->sql, 0 };
    p_stmt(&p, &st->s);
    if (!p.err) { while (p.i < n && is_op(&st->t[p.i], ";")) p.i++; if (p.i < n) p.err = xstrdup("hdgl_prepare takes one statement"); }
    if (p.err) { hdgl_finalize(st); if (errmsg) *errmsg = p.err; else free(p.err); return HDGL_ERROR; }
    if (db->strict_tables) {                  /* sqlite3 API: unknown table names fail at prepare */
        const char *bad = unknown_table(db, &st->s);
        if (bad) {
            char m[300]; snprintf(m, sizeof m, "no such table: %s", bad);
            hdgl_finalize(st); if (errmsg) *errmsg = xstrdup(m); return HDGL_ERROR;
        }
    }
    st->nparam = p.nparam;
    if (st->nparam) {
        st->bind = (val *)calloc((size_t)st->nparam, sizeof(val));
        st->owned = (char **)calloc((size_t)st->nparam, sizeof(char *));
        if (!st->bind || !st->owned) { hdgl_finalize(st); return HDGL_ERROR; }
    }
    *out = st;
    return HDGL_OK;
}

int hdgl_bind_count(hdgl_stmt *st) { return st ? st->nparam : 0; }

static int bind_slot(hdgl_stmt *st, int i) {
    if (!st || i < 1 || i > st->nparam) return -1;
    free(st->owned[i - 1]); st->owned[i - 1] = NULL;
    return i - 1;
}
int hdgl_bind_null(hdgl_stmt *st, int i) { int k = bind_slot(st, i); if (k < 0) return HDGL_ERROR; st->bind[k] = v_null(); return HDGL_OK; }
int hdgl_bind_int(hdgl_stmt *st, int i, long long v) { int k = bind_slot(st, i); if (k < 0) return HDGL_ERROR; st->bind[k] = v_int(v); return HDGL_OK; }
int hdgl_bind_double(hdgl_stmt *st, int i, double v) { int k = bind_slot(st, i); if (k < 0) return HDGL_ERROR; st->bind[k] = v_real(v); return HDGL_OK; }
int hdgl_bind_text(hdgl_stmt *st, int i, const char *s, int len) {
    int k = bind_slot(st, i);
    if (k < 0) return HDGL_ERROR;
    if (!s) { st->bind[k] = v_null(); return HDGL_OK; }
    size_t n = len < 0 ? strlen(s) : (size_t)len;
    char *c = (char *)malloc(n + 1);
    if (!c) return HDGL_ERROR;
    memcpy(c, s, n); c[n] = '\0';
    st->owned[k] = c;
    st->bind[k] = v_text(c, n);
    return HDGL_OK;
}

/* Fast lane: a SELECT on one declared table whose WHERE pins a key
 * (pk / rowid / _key / _phi = constant or ?) keeps its resolved plan between
 * runs. Each run is then: bind -> build key -> one index probe -> emit. */
static void fast_drop(hdgl_stmt *st) {
    if (st->fast) { ctx_free(st->fast); free(st->fast->err); free(st->fast); st->fast = NULL; }
    ar_free(&st->fast_ar); ar_free(&st->fast_pa);
    st->fast_state = 0;
}
static int fast_init(hdgl_stmt *st) {
    stmt *s = &st->s;
    st->fast_state = -1;
    if (s->kind != S_SELECT || s->next || s->nsrc != 1 || s->src[0].history || s->src[0].sub || s->ngroup || s->having ||
        s->norder || s->distinct || s->limit || s->offset || !s->where) return -1;
    if (!find_schema(st->db, s->src[0].name)) return -1;
    ctx *c = (ctx *)calloc(1, sizeof(ctx));
    if (!c) return -1;
    c->db = st->db; c->s = s; c->ar = &st->fast_ar; c->mode = S_SELECT;
    int ocap = 0;
    if (setup_sources(c, s) == 0) {
        for (int i = 0; i < s->ncols && !c->err; i++) {
            rcol *rc = &s->cols[i];
            if (!rc->star) { add_out(c, rc->e, rc->alias ? rc->alias : (rc->e->op == X_COL ? rc->e->col : rc->text), &ocap); continue; }
            schema *sc = c->src[0].sc;
            for (int j = 0; j < sc->ndefs; j++) {
                expr *e = (expr *)ar_zalloc(&st->fast_pa, sizeof(expr));
                e->op = X_COL; e->src = 0; e->spec = SP_NONE; e->aggi = -1; e->col = sc->defs[j].name;
                add_out(c, e, e->col, &ocap);
            }
        }
        for (int i = 0; i < c->nout && !c->err; i++) resolve(c, c->oexpr[i], 1);
        if (!c->err) resolve(c, s->where, 0);
        if (!c->err && c->naggs == 0) plan_source(c, 0, s->where, 0);
    }
    if (c->err || c->naggs || c->src[0].mode == M_SCAN || c->src[0].mode == M_HASH) {
        free(c->err); c->err = NULL; ctx_free(c); free(c); ar_free(&st->fast_pa); ar_free(&st->fast_ar);
        return -1;
    }
    st->fast = c; st->fast_gen = st->db->gen; st->fast_state = 1;
    return 0;
}
static int fast_run(hdgl_stmt *st, hdgl_callback cb, void *user, char **err) {
    ctx *c = st->fast;
    c->cb = cb; c->user = user; c->aborted = 0;
    c->vcb = st->db->vcb;
    if (c->vcb) { st->db->hctx = c; c->vcb(user, c->nout, NULL, c->oname); st->db->hctx = NULL; }
    c->limit = -1; c->offset = 0; c->emitted = 0;
    row_reset(c);
    run_level(c, 0);
    if (c->err) { *err = c->err; c->err = NULL; return HDGL_ERROR; }
    return c->aborted ? HDGL_ABORT : HDGL_OK;
}

int hdgl_run(hdgl_stmt *st, hdgl_callback cb, void *user, char **errmsg) {
    if (errmsg) *errmsg = NULL;
    if (!st) return HDGL_ERROR;
    char *err = NULL;
    arena run = {0};
    st->db->params = st->bind; st->db->nparams = st->nparam;
    if (st->fast_state == 1 && st->fast_gen != st->db->gen) fast_drop(st);
    if (st->fast_state == 0) fast_init(st);
    int rc;
    zchg_store_tier_enter(st->db->store);          /* v0.6: ECHO waits for the statement to end */
    if (st->fast_state == 1) rc = fast_run(st, cb, user, &err);
    else rc = run_stmt(st->db, &st->s, &run, cb, user, &err);
    zchg_store_tier_leave(st->db->store);
    st->db->params = NULL; st->db->nparams = 0;
    ar_free(&run);
    if (rc == HDGL_ABORT && !err) err = xstrdup("query aborted by callback");
    if (errmsg) *errmsg = err; else free(err);
    return rc;
}

static void meta_free(hdgl_stmt *st);
void hdgl_finalize(hdgl_stmt *st) {
    if (!st) return;
    fast_drop(st);
    meta_free(st);
    free(st->rows); ar_free(&st->rar);
    if (st->owned) for (int i = 0; i < st->nparam; i++) free(st->owned[i]);
    free(st->owned); free(st->bind);
    ar_free(&st->ar);
    free(st->t); free(st->sql);
    free(st);
}

/* ============================================================================
 * Step API (the sqlite3 shape): hdgl_step / hdgl_column_* / hdgl_reset
 * The first step runs the statement and keeps its rows (typed values, text
 * copied); each step then moves one row. Values stay valid until the next
 * reset (or the step after the last row).
 * ============================================================================ */

static void meta_free(hdgl_stmt *st) {
    for (int i = 0; st->odecl && i < st->ncol; i++) { free(st->odecl[i]); free(st->otab[i]); free(st->ocol[i]); }
    free(st->odecl); free(st->otab); free(st->ocol);
    st->odecl = st->otab = st->ocol = NULL;
}
/* where each output column comes from: a plain column of a declared table */
static void meta_take(hdgl_stmt *st, const ctx *c, int ncol) {
    if (st->odecl || !c) return;
    st->odecl = (char **)calloc((size_t)(ncol ? ncol : 1), sizeof(char *));
    st->otab = (char **)calloc((size_t)(ncol ? ncol : 1), sizeof(char *));
    st->ocol = (char **)calloc((size_t)(ncol ? ncol : 1), sizeof(char *));
    if (!st->odecl || !st->otab || !st->ocol) abort();
    for (int i = 0; i < ncol && i < c->nout; i++) {
        const expr *e = c->oexpr[i];
        if (!e || e->op != X_COL || e->src < 0 || e->src >= c->nsrc) continue;
        const source *src = &c->src[e->src];
        if (!src->sc) continue;
        if (e->spec == SP_ROWID && src->sc->key < 0) {
            st->odecl[i] = xstrdup("INTEGER"); st->otab[i] = xstrdup(src->sc->name); st->ocol[i] = xstrdup("rowid"); continue;
        }
        if (e->spec != SP_NONE && e->spec != SP_ROWID) continue;
        int j = e->cix > 0 ? e->cix - 1 : (e->col ? col_index(src->sc, e->col) : -1);
        if (e->spec == SP_ROWID) j = src->sc->key;
        if (j < 0 || j >= src->sc->ndefs) continue;
        const coldef *d = &src->sc->defs[j];
        st->odecl[i] = d->type && *d->type ? xstrdup(d->type) : NULL;
        st->otab[i] = xstrdup(src->sc->name);
        st->ocol[i] = xstrdup(d->name);
    }
}

static int step_collect(void *user, int ncol, const val *v, char **names) {
    hdgl_stmt *st = (hdgl_stmt *)user;
    if (!v) {                                   /* the columns, before any row */
        if (st->ncol_known && st->ncol != ncol) meta_free(st);
        meta_take(st, st->db->hctx, ncol);
        st->ncol = ncol; st->ncol_known = 1;
        st->names = (char **)ar_alloc(&st->rar, sizeof(char *) * (size_t)(ncol ? ncol : 1));
        for (int i = 0; i < ncol; i++) st->names[i] = ar_strndup(&st->rar, names[i] ? names[i] : "", names[i] ? strlen(names[i]) : 0);
        return 0;
    }
    if (st->hdr_only) return 1;
    if ((st->nrows + 1) * (size_t)ncol > st->crows) {
        st->crows = st->crows ? st->crows * 2 : 64;
        while (st->crows < (st->nrows + 1) * (size_t)ncol) st->crows *= 2;
        st->rows = (val *)realloc(st->rows, st->crows * sizeof(val));
        if (!st->rows) abort();
    }
    val *o = &st->rows[st->nrows * (size_t)ncol];
    for (int i = 0; i < ncol; i++) {
        o[i] = v[i];
        if (v[i].t == T_TEXT) o[i].s = ar_strndup(&st->rar, v[i].s ? v[i].s : "", v[i].s ? v[i].n : 0);
        else if (v[i].t == T_BIG) o[i].s = ar_strndup(&st->rar, v[i].s, v[i].n);
    }
    st->nrows++;
    return 0;
}

static void db_set_err(hdgl_db *db, char *err) { free(db->errmsg); db->errmsg = err; }

int hdgl_reset(hdgl_stmt *st) {
    if (!st) return HDGL_ERROR;
    st->state = 0; st->nrows = 0; st->pos = -1;
    if (st->ncol_known) {                       /* keep the names across the reset */
        char **keep = (char **)malloc(sizeof(char *) * (size_t)(st->ncol ? st->ncol : 1));
        if (!keep) abort();
        for (int i = 0; i < st->ncol; i++) keep[i] = xstrdup(st->names[i]);
        ar_reset(&st->rar);
        st->names = (char **)ar_alloc(&st->rar, sizeof(char *) * (size_t)(st->ncol ? st->ncol : 1));
        for (int i = 0; i < st->ncol; i++) { st->names[i] = ar_strndup(&st->rar, keep[i], strlen(keep[i])); free(keep[i]); }
        free(keep);
    } else ar_reset(&st->rar);
    return HDGL_OK;
}

int hdgl_step(hdgl_stmt *st) {
    if (!st) return HDGL_ERROR;
    if (st->state == 2) hdgl_reset(st);        /* a step after DONE runs it again, as sqlite3 does */
    if (st->state == 0) {
        hdgl_db *db = st->db;
        char *err = NULL;
        st->nrows = 0; st->pos = -1; st->hdr_only = 0;
        db->xcode = 0;
        if (st->s.kind != S_SELECT) { st->ncol = 0; st->ncol_known = 1; }
        db->vcb = step_collect;
        int rc = hdgl_run(st, NULL, st, &err);
        db->vcb = NULL;
        if (rc != HDGL_OK) { db_set_err(db, err ? err : xstrdup("error")); st->state = 2; return HDGL_ERROR; }
        db_set_err(db, NULL);
        st->state = 1;
    }
    if (st->state == 1 && (size_t)(++st->pos) < st->nrows) return HDGL_ROW;
    st->state = 2;
    return HDGL_DONE;
}

int hdgl_column_count(hdgl_stmt *st) {
    if (!st) return 0;
    if (!st->ncol_known) {
        if (st->s.kind != S_SELECT) { st->ncol = 0; st->ncol_known = 1; return 0; }
        /* before the first step: run up to the first row (a SELECT writes nothing) */
        hdgl_db *db = st->db; char *err = NULL;
        size_t keep_n = st->nrows;
        st->hdr_only = 1; db->vcb = step_collect;
        hdgl_run(st, NULL, st, &err);
        db->vcb = NULL; st->hdr_only = 0; st->nrows = keep_n;
        free(err);
        if (!st->ncol_known) { st->ncol = 0; st->ncol_known = 1; }
    }
    return st->ncol;
}
const char *hdgl_column_name(hdgl_stmt *st, int i) {
    if (i < 0 || i >= hdgl_column_count(st)) return NULL;
    return st->names[i];
}
static const val *cell(hdgl_stmt *st, int i) {
    if (!st || st->state != 1 || st->pos < 0 || (size_t)st->pos >= st->nrows || i < 0 || i >= st->ncol) return NULL;
    return &st->rows[(size_t)st->pos * (size_t)st->ncol + (size_t)i];
}
static const char *meta_at(hdgl_stmt *st, char ***arr, int i) {
    if (i < 0 || i >= hdgl_column_count(st) || !*arr) return NULL;
    return (*arr)[i];
}
const char *hdgl_column_decltype(hdgl_stmt *st, int i) { return st ? meta_at(st, &st->odecl, i) : NULL; }
const char *hdgl_column_table(hdgl_stmt *st, int i) { return st ? meta_at(st, &st->otab, i) : NULL; }
const char *hdgl_column_origin(hdgl_stmt *st, int i) { return st ? meta_at(st, &st->ocol, i) : NULL; }
int hdgl_column_type(hdgl_stmt *st, int i) {
    const val *v = cell(st, i);
    if (!v) return HDGL_NULL;
    switch (v->t) { case T_INT: return HDGL_INTEGER; case T_REAL: return HDGL_FLOAT; case T_TEXT: case T_BIG: return HDGL_TEXT; default: return HDGL_NULL; }   /* past 64 bits: the exact digits */
}
long long hdgl_column_int(hdgl_stmt *st, int i) {
    const val *v = cell(st, i);
    if (!v) return 0;
    if (v->t == T_INT) return v->i;
    if (v->t == T_REAL) return (long long)v->r;
    if (v->t == T_TEXT) return strtoll(v->s, NULL, 10);
    if (v->t == T_BIG) return big_neg_p(*v) ? (-9223372036854775807LL - 1) : 9223372036854775807LL;
    return 0;
}
double hdgl_column_double(hdgl_stmt *st, int i) {
    const val *v = cell(st, i);
    if (!v) return 0;
    if (v->t == T_INT) return (double)v->i;
    if (v->t == T_REAL) return v->r;
    if (v->t == T_TEXT) return strtod(v->s, NULL);
    if (v->t == T_BIG) return big_num(*v);
    return 0;
}
const char *hdgl_column_text(hdgl_stmt *st, int i, int *len) {
    const val *v = cell(st, i);
    if (!v || v->t == T_NULL) { if (len) *len = 0; return NULL; }
    if (v->t == T_TEXT) { if (len) *len = (int)v->n; return v->s; }
    size_t l = 0;
    const char *t = v_str(&st->rar, *v, &l);
    if (len) *len = (int)l;
    return t;
}
int hdgl_extended_errcode(hdgl_db *db) { return db ? db->xcode : 0; }
const char *hdgl_errmsg(hdgl_db *db) { return db && db->errmsg ? db->errmsg : "not an error"; }
long long hdgl_last_rowid(hdgl_db *db) { return db ? db->last_rowid : 0; }
long long hdgl_total_changes(hdgl_db *db) { return db ? db->total_changes : 0; }
int hdgl_in_batch(hdgl_db *db) { return db ? db->intx : 0; }
int hdgl_stmt_readonly(hdgl_stmt *st) { return st && st->s.kind == S_SELECT; }
const char *hdgl_stmt_sql(hdgl_stmt *st) { return st ? st->sql : NULL; }
hdgl_db *hdgl_stmt_db(hdgl_stmt *st) { return st ? st->db : NULL; }
