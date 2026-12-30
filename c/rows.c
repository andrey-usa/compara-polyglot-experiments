#define _GNU_SOURCE
#include <fcntl.h>
#include <immintrin.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
typedef uint8_t u8; typedef uint32_t u32; typedef uint64_t u64; typedef int32_t i32; typedef int64_t i64; typedef __m256i V; typedef __m128i X;
#define INL static inline __attribute__((always_inline))
#define COLD static __attribute__((noinline, cold))
#define NOINL static __attribute__((noinline))
#define unlikely(x) __builtin_expect(!!(x), 0)
#ifndef BITS
#define BITS 17
#endif
#ifndef SEG
#define SEG (64 << 10)
#endif
#ifndef WIN
#define WIN (8 << 20)
#endif
#ifndef PF
#define PF 0
#endif
#ifndef MODE
#define MODE 0
#endif
#ifndef CN
#define CN (1 << 20)
#endif
#ifndef MUL
#define MUL 0x9E3779B1u
#endif
#define SLOTS (1u << BITS)
#define LBITS 14
#define LSLOTS (1u << LBITS)
#define SHORT 31                /* the longest name in the main table */
#define SUMBITS 36
#define BIAS 1000
typedef struct { u64 sc; i32 min, neg; } Acc;
typedef struct { u8 key[32]; Acc a[2]; } Slot;                               /* 64 bytes */
typedef struct { u8 pad[28]; u32 len; Acc a[2]; u8 name[128]; } Long;          /* 192 */
typedef struct { u64 cnt; i64 sum; i32 min, max; } Tot;
typedef struct { u8 *base; Long *l; u32 n, nl; u32 *used; u32 *lused; Tot *tot, *ltot; const u8 *p[32], *e[32]; int budget; u32 done; const u8 *q[32]; } Tab;

static const u8 FIRST[64] __attribute__((aligned(64))) = {[0 ... 31] = 0xff};  /* [FIRST + 32 - n] keeps the first n of 32 */
static atomic_ulong cursor; static u64 fsize; static int fd; static u8 *file; static int nthreads;

INL V ld(const void *p) { return _mm256_loadu_si256(p); }
/* the first eight bytes of the name */
INL V hash8(V lo, V hi) {
  V x = _mm256_xor_si256(lo, _mm256_slli_epi32(hi, 5));
  return _mm256_and_si256(_mm256_srli_epi32(_mm256_mullo_epi32(x, _mm256_set1_epi32(MUL)), 32 - BITS - 6), _mm256_set1_epi32((SLOTS - 1) << 6));
}
INL u32 hash1(V k) { u64 w = _mm_cvtsi128_si64(_mm256_castsi256_si128(k)); u32 x = ((u32)w ^ (u32)(w >> 32) << 5) * MUL; return x >> (32 - BITS - 6) & (SLOTS - 1) << 6; }
static const Acc EMPTY = {0, 0x7fffffff, 0x7fffffff};
NOINL u32 find_short(Tab *T, V k) {
  u32 h = hash1(k);
  for (;;) {
    Slot *s = (Slot *)(T->base + h); V x = _mm256_xor_si256(_mm256_load_si256((V *)s->key), k); if (_mm256_testz_si256(x, x)) return h;
    if (!s->key[0]) { _mm256_store_si256((V *)s->key, k); s->a[0] = s->a[1] = EMPTY; T->used[T->n] = h; T->tot[T->n++] = (Tot){0, 0, 9999, -9999}; return h; }
    h = (h + 64) & (SLOTS - 1) << 6;
  }
}
NOINL u32 find_long(Tab *T, const u8 *p, u32 n) {
  static const u8 M[256] __attribute__((aligned(64))) = {[0 ... 127] = 0xff};
  V a = _mm256_and_si256(ld(p), ld(M + 128 - n)), b = _mm256_and_si256(ld(p + 32), ld(M + 160 - n)), c = _mm256_and_si256(ld(p + 64), ld(M + 192 - n)), d = _mm256_and_si256(ld(p + 96), ld(M + 224 - n));
  u64 w0, w1, w2; memcpy(&w0, p, 8); memcpy(&w1, p + 8, 8); memcpy(&w2, p + n - 8, 8);
  u64 h = ((w0 * 0x9E3779B97F4A7C15ull ^ w1) * 0x9E3779B97F4A7C15ull ^ w2) * 0x9E3779B97F4A7C15ull; u32 i = h >> (64 - LBITS);
  for (;;) {
    Long *s = &T->l[i];
    if (!s->len) { memset(s->name, 0, 128); memcpy(s->name, p, n); s->len = n; s->a[0] = s->a[1] = EMPTY; T->lused[T->nl] = i; T->ltot[T->nl++] = (Tot){0, 0, 9999, -9999}; return (u8 *)s - T->base; }
    V x = _mm256_or_si256(_mm256_or_si256(_mm256_xor_si256(ld(s->name), a), _mm256_xor_si256(ld(s->name + 32), b)), _mm256_or_si256(_mm256_xor_si256(ld(s->name + 64), c), _mm256_xor_si256(ld(s->name + 96), d)));
    if (_mm256_testz_si256(x, x)) return (u8 *)s - T->base;
    i = (i + 1) & (LSLOTS - 1);
  }
}
INL u32 name_len(const u8 *p) {
  V semi = _mm256_set1_epi8(';'); u64 m = (u32)_mm256_movemask_epi8(_mm256_cmpeq_epi8(ld(p), semi)) | (u64)(u32)_mm256_movemask_epi8(_mm256_cmpeq_epi8(ld(p + 32), semi)) << 32;
  if (m) return _tzcnt_u64(m);
  m = (u32)_mm256_movemask_epi8(_mm256_cmpeq_epi8(ld(p + 64), semi)) | (u64)(u32)_mm256_movemask_epi8(_mm256_cmpeq_epi8(ld(p + 96), semi)) << 32; return 64 + _tzcnt_u64(m);
}
INL void upd(Tab *T, u32 off, i32 v) { Acc *a = (Acc *)(T->base + off + 32); a->sc += v | 1ull << SUMBITS; if (v < a->min) a->min = v; if (-v < a->neg) a->neg = -v; }
INL const u8 *one_row(Tab *T, const u8 *p) {
  u32 n = name_len(p), off = n <= SHORT ? find_short(T, _mm256_and_si256(ld(p), ld(FIRST + 32 - n))) : find_long(T, p, n);
  p += n + 1; int neg = *p == '-'; p += neg; int v = *p++ - '0'; if (*p != '.') v = v * 10 + *p++ - '0'; v = v * 10 + p[1] - '0'; upd(T, off, BIAS + (neg ? -v : v)); return p + 3;
}
/* A bit for the ';' of the row at p and one for its end, if they are within 32 bytes. */
INL u32 ends(V x) { const V t = _mm256_broadcastsi128_si256(_mm_setr_epi8(1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '\n', ';', 0, 0, 0, 0)); return _mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_shuffle_epi8(t, x), x)); }
#define R8(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7)
#define O _mm256_or_si256
#define SHUF(a, b, i) _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b), i))


#ifndef G
#define G 1
#endif
#define L (8 * G)
#define oa off[0]
#define ob off[4]
#define oc off[1]
#define od off[5]
#define oe off[2]
#define of off[6]
#define og off[3]
#define oh off[7]
#define KEY(o) _mm256_load_si256((V *)(base + (o)))
#ifndef ORDER
#define ORDER 2
#endif
#define D(i, o) _mm256_xor_si256(k##i, KEY(o))
//#define CROSS ab = _mm256_permute2x128_si256(k0, k1, 0x31), cd = _mm256_permute2x128_si256(k2, k3, 0x31), ef = _mm256_permute2x128_si256(k4, k5, 0x31), gh = _mm256_permute2x128_si256(k6, k7, 0x31)
/* The row of this lane is longer than 32 bytes: do such rows here, one at a time, until a shorter one. A lane that runs out meanwhile gets a row that counts for nothing. */
static const u8 SPARE[192] __attribute__((aligned(64))) = "################################\n\1;0.0\n#################################################";
NOINL const u8 *long_rows(Tab *T, const u8 *p, int i) {
  const u8 *a = p; u32 m;
  do {
    p = one_row(T, p); if (p >= T->e[i]) { T->budget = -(1 << 30); T->done |= 1u << i; T->q[i] = p; return SPARE + 33; }
    m = ends(ld(p));
  } while (!(m & (m - 1)));
  T->budget -= (p - a + 31) / 32; return p;
}
INL V quads(const u8 *a, const u8 *c, const u8 *b, const u8 *d) { return _mm256_inserti128_si256(_mm256_castsi128_si256((X)_mm_loadh_pd(_mm_load_sd((double *)a), (double *)c)), (X)_mm_loadh_pd(_mm_load_sd((double *)b), (double *)d), 1); }
INL V firsts(V a, V c, V b, V d) { return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi64(_mm256_castsi256_si128(a), _mm256_castsi256_si128(c))), _mm_unpacklo_epi64(_mm256_castsi256_si128(b), _mm256_castsi256_si128(d)), 1); }
/* Some name of the round is not where its hash says: find all eight. q: the ends of the rows. */
NOINL void lookup(Tab *T, const u8 **q, u32 *off) {
  for (int i = 0; i < 8; i++) {
    const u8 *p = q[i] - 1 - _lzcnt_u32(_mm256_movemask_epi8(_mm256_cmpeq_epi8(ld(q[i] - 33), _mm256_set1_epi8('\n')))); V r = ld(p);
    off[(i & 1) * 4 + (i >> 1)] = find_short(T, _mm256_and_si256(r, ld(FIRST + 32 - (u64)_tzcnt_u32(ends(r)))));
  }
}
/* Rounds of eight rows, one per lane. The stages of neighbouring rounds overlap: the names of a round are compared while the next rows are being
   split, so that every value has had time to arrive. */
NOINL void run(Tab *T, int k) {
  u8 *const base = T->base; const u8 *p[L], *q[L]; u32 off[8] __attribute__((aligned(32))); V d;
  for (int i = 0; i < L; i++) p[i] = T->p[i];
  V k0, k1, k2, k3, k4, k5, k6, k7, x;
#if ORSLOW /* one test for the eight lanes */
#define SPLIT(i) q[i] = p[i]; { V r = ld(p[i]); u32 m = ends(r), e = _tzcnt_u32(m & (m - 1)); far |= e; k##i = _mm256_and_si256(r, ld(FIRST + 32 - (u64)_tzcnt_u32(m))); p[i] += e + 1ull; }
#define FAR if (unlikely(far & 32)) { for (int i = 0; i < 8; i++) if (p[i] - q[i] == 33) p[i] = long_rows(T, q[i], i); else p[i] = q[i]; k += T->budget; T->budget = 0; const u8 *o[8]; memcpy(o, q, 64); SPLIT(0) SPLIT(1) SPLIT(2) SPLIT(3) SPLIT(4) SPLIT(5) SPLIT(6) SPLIT(7) memcpy(q, o, 64); }
#else
#define SPLIT(i) q[i] = p[i]; { V r = ld(p[i]); u32 m = ends(r), e = m & (m - 1); if (unlikely(!e)) { p[i] = long_rows(T, p[i], i); k += T->budget; T->budget = 0; r = ld(p[i]); m = ends(r); e = m & (m - 1); } \
    e = _tzcnt_u32(e); k##i = _mm256_and_si256(r, ld(FIRST + 32 - (u64)_tzcnt_u32(m))); p[i] += e + 1ull; }
#define FAR
#endif
#define HASH { V n1 = firsts(k0, k2, k1, k3), n2 = firsts(k4, k6, k5, k7);  /* lanes a c e g | b d f h */ \
    _mm256_store_si256((V *)off, hash8(SHUF(n1, n2, 0x88), SHUF(n1, n2, 0xdd))); __asm__("" : "+m"(off)); }
  /* the eight bytes before the end of the row: lo = .. .. .. c0, hi = c1 c2 '.' c4; c1 is a digit, '-' or ';' */
#define TEMP { V t1 = quads(p[0] - 9, p[2] - 9, p[1] - 9, p[3] - 9), t2 = quads(p[4] - 9, p[6] - 9, p[5] - 9, p[7] - 9), lo = SHUF(t1, t2, 0x88), hi = SHUF(t1, t2, 0xdd); \
    V ng = _mm256_srai_epi32(O(_mm256_slli_epi32(_mm256_cmpeq_epi8(hi, _mm256_set1_epi32(0x01010100 | '-')), 24), _mm256_andnot_si256(_mm256_slli_epi32(_mm256_cmpeq_epi8(hi, _mm256_set1_epi32(0x01010100 | ';')), 24), _mm256_cmpeq_epi8(lo, _mm256_set1_epi32('-' << 24 | 0x010101)))), 31); \
    x = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(_mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0)), hi); \
    x = _mm256_madd_epi16(_mm256_maddubs_epi16(x, _mm256_set1_epi32(0x01000a64)), _mm256_set1_epi16(1)); \
    x = _mm256_add_epi32(_mm256_sub_epi32(_mm256_xor_si256(x, ng), ng), _mm256_set1_epi32(BIAS)); }
#define CHECK if (unlikely(!_mm256_testz_si256(d, d))) lookup(T, q, off);
#define PAIR(z, oa, ob) { V v = z; X *pa = (X *)(base + 32 + (oa)), *pb = (X *)(base + 48 + (ob)); V old = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_load_si128(pa)), _mm_load_si128(pb), 1); \
    V nw = _mm256_blend_epi32(_mm256_add_epi64(old, v), _mm256_min_epi32(old, v), 0xcc); _mm_store_si128(pa, _mm256_castsi256_si128(nw)); _mm_store_si128(pb, _mm256_extracti128_si256(nw, 1)); }
#define ADD { V inc = _mm256_set1_epi32(1 << (SUMBITS - 32)), mx = _mm256_sub_epi32(_mm256_setzero_si256(), x); \
    V s1 = _mm256_unpacklo_epi32(x, inc), s2 = _mm256_unpackhi_epi32(x, inc), M1 = _mm256_unpacklo_epi32(x, mx), M2 = _mm256_unpackhi_epi32(x, mx); \
    PAIR(_mm256_unpacklo_epi64(s1, M1), oa, ob) PAIR(_mm256_unpackhi_epi64(s1, M1), oc, od) PAIR(_mm256_unpacklo_epi64(s2, M2), oe, of) PAIR(_mm256_unpackhi_epi64(s2, M2), og, oh) }
#define C(i, o) d = O(d, D(i, o));
  u32 far = 0;
  R8(SPLIT) FAR
  for (;;) {
#if ORDER == 0   /* no overlap: the whole round at once */
    HASH d = _mm256_setzero_si256(); C(0, oa) C(1, ob) C(2, oc) C(3, od) C(4, oe) C(5, of) C(6, og) C(7, oh)
    for (int i = 0; i < 8; i++) q[i] = p[i];
    CHECK TEMP ADD if (--k <= 0) break; far = 0; R8(SPLIT) FAR
#elif ORDER == 1 /* the temperature between hash and compare */
    HASH TEMP d = _mm256_setzero_si256(); C(0, oa) C(1, ob) C(2, oc) C(3, od) C(4, oe) C(5, of) C(6, og) C(7, oh)
    for (int i = 0; i < 8; i++) q[i] = p[i];
    CHECK ADD if (--k <= 0) break; far = 0; R8(SPLIT) FAR
#else
    HASH TEMP
    d = _mm256_xor_si256(k0, KEY(oa)); if (--k <= 0) { C(1, ob) C(2, oc) C(3, od) C(4, oe) C(5, of) C(6, og) C(7, oh) for (int i = 0; i < 8; i++) q[i] = p[i]; CHECK ADD break; }
    far = 0; SPLIT(0) C(1, ob) SPLIT(1) C(2, oc) SPLIT(2) C(3, od) SPLIT(3) C(4, oe) SPLIT(4) C(5, of) SPLIT(5) C(6, og) SPLIT(6) C(7, oh) SPLIT(7)
    CHECK ADD FAR
#endif
  }
  for (int i = 0; i < L; i++) T->p[i] = p[i];
  if (T->done) { for (int i = 0; i < L; i++) if (T->done >> i & 1) T->p[i] = T->q[i]; T->done = 0; }
}
INL const u8 *row_after(const u8 *p) { return (u8 *)memchr(p - 1, '\n', 256) + 1; } /* first row that starts at p or later */
/* All rows that start in [from, to). */
NOINL void scan(Tab *T, const u8 *from, const u8 *to) {
  const u8 **e = T->e, *next = from; for (int i = 0; i < L; i++) T->p[i] = e[i] = to;
  for (;;) {
    for (int i = 0; i < L; i++) {
      while (e[i] - T->p[i] < 32) {           /* a fast row is 32 bytes at most: this lane needs more input */
        while (T->p[i] < e[i]) T->p[i] = one_row(T, T->p[i]);
        if (next < to) { const u8 *a = next; next = to - next > SEG + SEG / 2 ? next + SEG : to; T->p[i] = row_after(a); e[i] = next; continue; }
        int j = 0; for (int q = 1; q < L; q++) if (e[q] - T->p[q] > e[j] - T->p[j]) j = q;
        if (e[j] - T->p[j] < 1024) goto tail;
        const u8 *mid = row_after(T->p[j] + (e[j] - T->p[j]) / 2); T->p[i] = mid; e[i] = e[j]; e[j] = mid; /* half of the longest */
      }
    }
    i64 least = e[0] - T->p[0]; for (int i = 1; i < L; i++) if (e[i] - T->p[i] < least) least = e[i] - T->p[i];
    run(T, least / 32);
  }
tail:
  for (int i = 0; i < L; i++) while (T->p[i] < e[i]) T->p[i] = one_row(T, T->p[i]);
}
INL void fold(Tot *t, Acc *a) { for (int i = 0; i < 2; i++) { u64 c = a[i].sc >> SUMBITS; t->cnt += c; t->sum += (i64)(a[i].sc & ((1ull << SUMBITS) - 1)) - (i64)c * BIAS; a[i].sc = 0; if (c) { if (a[i].min - BIAS < t->min) t->min = a[i].min - BIAS; if (-a[i].neg - BIAS > t->max) t->max = -a[i].neg - BIAS; } } }
static void flush(Tab *T) { for (u32 i = 0; i < T->n; i++) fold(&T->tot[i], ((Slot *)(T->base + T->used[i]))->a); for (u32 i = 0; i < T->nl; i++) fold(&T->ltot[i], T->l[T->lused[i]].a); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *huge(u64 n) { n = (n + (2 << 20) - 1) & -(u64)(2 << 20); u8 *m = mmap(0, n + (2 << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); m = (u8 *)(((u64)m + (2 << 20) - 1) & -(u64)(2 << 20)); madvise(m, n, MADV_HUGEPAGE); return m; }
static Tab tabs[256]; static double busy[256];
static void *work(void *arg) {
  long id = (long)arg; Tab *T = &tabs[id]; double t0 = now(); T->base = huge(sizeof(Slot) * SLOTS + sizeof(Long) * LSLOTS); T->l = (Long *)(T->base + sizeof(Slot) * SLOTS);
  T->used = malloc(80000); T->lused = malloc(80000); T->tot = malloc(20000 * sizeof(Tot)); T->ltot = malloc(20000 * sizeof(Tot)); u64 done = 0;
#if MODE == 2
  u64 n = CN; u8 *b = huge(4 << 20); b += 4096; if (pread(fd, b, n, 0) < 0) return 0; while (b[n - 1] != '\n') n--; b[-1] = '\n'; memset(b + n, 0, 256);
  for (u64 k = 0; k < fsize / nthreads / n; k++) { scan(T, b, b + n); if ((done += n) > (128 << 20)) flush(T), done = 0; }
#elif MODE == 1
  u8 *b = (u8 *)huge(WIN + (2 << 20)) + 4096;
  for (;;) { u64 a = atomic_fetch_add(&cursor, WIN); if (a >= fsize) break; u64 z = a + WIN > fsize ? fsize : a + WIN;
    u64 lead = a ? 64 : 0; i64 want = z - a + 256 + lead, got = pread(fd, b - lead, want, a - lead); if (got < want) memset(b - lead + got, 0, want - got); if (!a) b[-1] = '\n'; scan(T, b, b + (z - a)); if ((done += WIN) > (128 << 20)) flush(T), done = 0; }
#elif MODE == 4
  u8 *r = mmap(0, WIN + (8 << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); r = (u8 *)(((u64)r + (4 << 20) - 1) & -(u64)(2 << 20));
  for (;;) { u64 a = atomic_fetch_add(&cursor, WIN); if (a >= fsize) break; u64 z = a + WIN > fsize ? fsize : a + WIN, m = z + 4096 > fsize ? fsize : z + 4096;
    if (!a) r[-1] = '\n'; u64 lead = a ? 2 << 20 : 0; mmap(r - lead, m - a + lead, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, a - lead);
    scan(T, r, r + (z - a)); if ((done += WIN) > (128 << 20)) flush(T), done = 0; }
#else
  for (;;) { u64 a = atomic_fetch_add(&cursor, WIN); if (a >= fsize) break; u64 z = a + WIN > fsize ? fsize : a + WIN;
#if MODE == 3
    madvise(file + a, z - a, MADV_POPULATE_READ);
#endif
    scan(T, file + a, file + z); if ((done += WIN) > (128 << 20)) flush(T), done = 0;
#if MODE == 3
    madvise(file + a, z - a, MADV_DONTNEED);
#endif
  }
#endif
  flush(T); busy[id] = now() - t0; return 0;
}
typedef struct { const u8 *name; u32 len; Tot t; } Row;
static int cmp(const void *a, const void *b) { const Row *x = a, *y = b; int c = memcmp(x->name, y->name, x->len < y->len ? x->len : y->len); return c ? c : (int)x->len - (int)y->len; }
/* half up, exact */
static double mean(i64 s, i64 n) { i64 a = 2 * s + n, b = 2 * n, q = a / b; if (a % b < 0) q--; return q / 10.0; }
int main(int c, char **v) {
#if FORK
  int pp[2]; if (pipe(pp)) return 1; if (fork()) { close(pp[1]); char x = 1; if (read(pp[0], &x, 1) != 1) return 1; _exit(x); }
#endif
  double t0 = now(); fd = open(v[1], O_RDONLY); struct stat st; fstat(fd, &st); fsize = getenv("SIZE") ? atol(getenv("SIZE")) : st.st_size; nthreads = getenv("T") ? atoi(getenv("T")) : sysconf(_SC_NPROCESSORS_ONLN);
#if MODE == 0 || MODE == 3
  file = mmap(0, fsize + (6 << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); file = (u8 *)(((u64)file + (4 << 20) - 1) & -(u64)(2 << 20)); mmap(file, fsize, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0); file[-1] = '\n';
#endif
  pthread_t th[256]; for (long i = 1; i < nthreads; i++) pthread_create(&th[i], 0, work, (void *)i); work(0); for (int i = 1; i < nthreads; i++) pthread_join(th[i], 0);
  double t1 = now(); Row *rows = malloc(sizeof(Row) * 30000 * nthreads); u32 n = 0;
  for (int i = 0; i < nthreads; i++) { Tab *T = &tabs[i];
    for (u32 j = 0; j < T->n; j++) { u8 *k = T->base + T->used[j]; u32 z = strlen((char *)k); if (z == 1 && *k == 1) continue; rows[n++] = (Row){k, z, T->tot[j]}; }
    for (u32 j = 0; j < T->nl; j++) { Long *s = &T->l[T->lused[j]]; rows[n++] = (Row){s->name, s->len, T->ltot[j]}; } }
  qsort(rows, n, sizeof(Row), cmp); u32 m = 0;
  for (u32 i = 0; i < n; i++) if (m && !cmp(&rows[m - 1], &rows[i])) { Tot *a = &rows[m - 1].t, *b = &rows[i].t; a->cnt += b->cnt; a->sum += b->sum; if (b->min < a->min) a->min = b->min; if (b->max > a->max) a->max = b->max; } else rows[m++] = rows[i];
  char *out = malloc(m * 130 + 10), *w = out; *w++ = '{'; for (u32 i = 0; i < m; i++) { Row *r = &rows[i]; w += sprintf(w, "%s%.*s=%.1f/%.1f/%.1f", i ? ", " : "", r->len, r->name, r->t.min / 10.0, mean(r->t.sum, r->t.cnt + !r->t.cnt), r->t.max / 10.0); } *w++ = '}'; *w++ = '\n';
  if (write(1, out, w - out) < 0) return 1;
#if FORK
  close(1); char x = 0; if (write(pp[1], &x, 1) < 0) return 1;
#endif
  if (getenv("V")) { fprintf(stderr, "scan %.3f rest %.3f busy", t1 - t0, now() - t1); for (int i = 0; i < nthreads; i++) fprintf(stderr, " %.3f", busy[i]); fprintf(stderr, " names %u+%u\n", tabs[0].n, tabs[0].nl); }
  _exit(0);
}
