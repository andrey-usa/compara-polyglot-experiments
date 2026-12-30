#define _GNU_SOURCE
#include <fcntl.h>
#include <immintrin.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int32_t i32; typedef int64_t i64;
#define INL static inline __attribute__((always_inline))
#define COLD static __attribute__((noinline, cold))
#define NOINL static __attribute__((noinline))
static inline unsigned long long rotl(unsigned long long x, int k) { return x << k | x >> (64 - k); }
#define unlikely(x) __builtin_expect(!!(x), 0)
#ifndef G
#define G 2      /* groups of 8 rows in flight */
#endif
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
#define PF 0     /* software prefetch distance in bytes past the row, 0 = none */
#endif
#ifndef MODE
#define MODE 0   /* 0 one mmap, 1 pread into a buffer, 2 repeat a small buffer in cache (compute only), 3 mmap + populate per window */
#endif
#define L (8 * G)
#define SLOTS (1u << BITS)
#define LSLOTS (1u << 14)
#define INC (1ull << 40)

typedef struct { u8 key[32]; u64 sc; i32 min, max; u32 len, pad0; u64 pad1; } Slot;           /* 64 */
typedef struct { u8 key[32]; u64 sc; i32 min, max; u32 len, pad0; u64 pad1; u8 rest[96]; u8 pad2[32]; } Long; /* 192 */
typedef struct { Slot *t; Long *l; u32 n, nl; } Tab;

static const u8 MASK[64] __attribute__((aligned(64))) = {[0 ... 31] = 0xff};
static atomic_ulong cursor;
static u64 fsize; static int fd; static u8 *file; static int nthreads;

INL u32 hash_1(u64 w, u32 len) { u32 h = (u32)w ^ (u32)(w >> 32) ^ len; return (h * 0x9E3779B1u) >> (32 - BITS); }

COLD Slot *find_short(Tab *T, __m256i k, u32 len) {
  u32 h = hash_1((u64)_mm_cvtsi128_si64(_mm256_castsi256_si128(k)), len);
  for (;;) {
    Slot *s = &T->t[h];
    if (!s->len) { _mm256_store_si256((void *)s->key, k); s->len = len; s->sc = 0; s->min = 9999; s->max = -9999; T->n++; return s; }
    __m256i x = _mm256_xor_si256(_mm256_load_si256((void *)s->key), k);
    if (_mm256_testz_si256(x, x)) return s;
    h = (h + 1) & (SLOTS - 1);
  }
}
/* A name of 32 bytes or more. */
NOINL Slot *find_long(Tab *T, const u8 *p, u32 *plen) {
  __m256i semi = _mm256_set1_epi8(';');
  __m256i a = _mm256_loadu_si256((void *)p), b = _mm256_loadu_si256((void *)(p + 32)), c = _mm256_loadu_si256((void *)(p + 64)), d = _mm256_loadu_si256((void *)(p + 96));
  u64 m1 = (u32)_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, semi)) | (u64)(u32)_mm256_movemask_epi8(_mm256_cmpeq_epi8(c, semi)) << 32;
  u32 m2 = _mm256_movemask_epi8(_mm256_cmpeq_epi8(d, semi));
  u32 r = m1 ? _tzcnt_u64(m1) : 64 + _tzcnt_u32(m2); /* bytes past 32 */
  u32 len = 32 + r; *plen = len;
  static const u8 M[192] __attribute__((aligned(64))) = {[0 ... 95] = 0xff};
  b = _mm256_and_si256(b, _mm256_loadu_si256((void *)(M + 96 - r)));
  c = _mm256_and_si256(c, _mm256_loadu_si256((void *)(M + 96 + 32 - r)));
  d = _mm256_and_si256(d, _mm256_loadu_si256((void *)(M + 96 + 64 - r)));
  u64 w0, w1, w2; memcpy(&w0, p, 8); memcpy(&w1, p + 8, 8); memcpy(&w2, p + len - 8, 8);
  u64 h = (w0 ^ rotl(w1, 23) ^ rotl(w2, 41)) * 0x9E3779B97F4A7C15ull; u32 i = h >> 50;
  for (;;) {
    Long *s = &T->l[i];
    if (!s->len) {
      _mm256_store_si256((void *)s->key, a); _mm256_store_si256((void *)s->rest, b); _mm256_storeu_si256((void *)(s->rest + 32), c); _mm256_storeu_si256((void *)(s->rest + 64), d);
      s->len = len; s->min = 9999; s->max = -9999; T->nl++; return (Slot *)s;
    }
    __m256i x = _mm256_xor_si256(_mm256_load_si256((void *)s->key), a);
    x = _mm256_or_si256(x, _mm256_xor_si256(_mm256_load_si256((void *)s->rest), b));
    x = _mm256_or_si256(x, _mm256_xor_si256(_mm256_loadu_si256((void *)(s->rest + 32)), c));
    x = _mm256_or_si256(x, _mm256_xor_si256(_mm256_loadu_si256((void *)(s->rest + 64)), d));
    if (_mm256_testz_si256(x, x)) return (Slot *)s;
    i = (i + 1) & (LSLOTS - 1);
  }
}
INL void upd(Slot *s, i64 v) { s->sc += v + INC; if (unlikely(v < s->min)) s->min = v; if (unlikely(v > s->max)) s->max = v; }

/* One row, any place: used where a lane has run out. */
NOINL const u8 *one_row(Tab *T, const u8 *p) {
  __m256i raw = _mm256_loadu_si256((void *)p);
  u32 n = _tzcnt_u32(_mm256_movemask_epi8(_mm256_cmpeq_epi8(raw, _mm256_set1_epi8(';')))); Slot *s;
  if (n == 32) s = find_long(T, p, &n); else s = find_short(T, _mm256_and_si256(raw, _mm256_loadu_si256((void *)(MASK + 32 - n))), n);
  p += n + 1; int neg = *p == '-'; p += neg; int v = *p++ - '0'; if (*p != '.') v = v * 10 + *p++ - '0'; v = v * 10 + p[1] - '0'; p += 3;
  upd(s, neg ? -v : v); return p;
}
#define R8(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7)

/* Eight rows. o: row offsets from base; returns the next offsets. */
INL __m256i step(const u8 *restrict base, u32 *restrict o, __m256i vo, Tab *restrict T) {
  const __m256i semi = _mm256_set1_epi8(';');
#define A(i) const u8 *p##i = base + o[i]; __m256i k##i = _mm256_loadu_si256((void *)p##i); u64 n##i = _tzcnt_u32(_mm256_movemask_epi8(_mm256_cmpeq_epi8(k##i, semi)));
  R8(A)
#if PF
#define P(i) _mm_prefetch(p##i + PF, _MM_HINT_T0);
  R8(P)
#endif
#define M(i) k##i = _mm256_and_si256(k##i, _mm256_loadu_si256((void *)(MASK + 32 - n##i)));
  R8(M)
  __m256i vn = _mm256_set_epi32(n7, n6, n5, n4, n3, n2, n1, n0);
  /* hash the first eight bytes and the length */
  __m256i a = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi64(_mm256_castsi256_si128(k0), _mm256_castsi256_si128(k1))), _mm_unpacklo_epi64(_mm256_castsi256_si128(k4), _mm256_castsi256_si128(k5)), 1);
  __m256i b = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi64(_mm256_castsi256_si128(k2), _mm256_castsi256_si128(k3))), _mm_unpacklo_epi64(_mm256_castsi256_si128(k6), _mm256_castsi256_si128(k7)), 1);
  __m256i lo = (__m256i)_mm256_shuffle_ps((__m256)a, (__m256)b, 0x88), hi = (__m256i)_mm256_shuffle_ps((__m256)a, (__m256)b, 0xdd);
  __m256i h = _mm256_srli_epi32(_mm256_mullo_epi32(_mm256_xor_si256(_mm256_xor_si256(lo, hi), vn), _mm256_set1_epi32(0x9E3779B1u)), 32 - BITS);
  u32 hx[8] __attribute__((aligned(32))); _mm256_store_si256((void *)hx, h);
#define S(i) Slot *s##i = &T->t[hx[i]];
  R8(S)
  int lm = _mm256_movemask_ps((__m256)_mm256_cmpeq_epi32(vn, _mm256_set1_epi32(32)));
  if (unlikely(lm)) {
    u32 r;
#define LG(i) if (n##i == 32) { s##i = find_long(T, p##i, &r); n##i = r; }
    R8(LG)
    vn = _mm256_set_epi32(n7, n6, n5, n4, n3, n2, n1, n0);
  }
#define D(i) _mm256_xor_si256(k##i, _mm256_load_si256((void *)s##i->key))
#define O _mm256_or_si256
  __m256i d = O(O(O(D(0), D(1)), O(D(2), D(3))), O(O(D(4), D(5)), O(D(6), D(7))));
  if (unlikely(!_mm256_testz_si256(d, d))) {
#define F(i) { __m256i x = D(i); if (!_mm256_testz_si256(x, x)) s##i = find_short(T, k##i, n##i); }
    R8(F)
  }
  /* temperatures: eight bytes from two before the ';' */
#define W(i) (p##i + n##i - 2)
  __m256i nl = _mm256_inserti128_si256(_mm256_castsi128_si256((__m128i)_mm_loadh_pd(_mm_load_sd((double *)W(0)), (double *)W(1))), (__m128i)_mm_loadh_pd(_mm_load_sd((double *)W(4)), (double *)W(5)), 1);
  __m256i nh = _mm256_inserti128_si256(_mm256_castsi128_si256((__m128i)_mm_loadh_pd(_mm_load_sd((double *)W(2)), (double *)W(3))), (__m128i)_mm_loadh_pd(_mm_load_sd((double *)W(6)), (double *)W(7)), 1);
  __m256i lw = (__m256i)_mm256_shuffle_ps((__m256)nl, (__m256)nh, 0x88), hw = (__m256i)_mm256_shuffle_ps((__m256)nl, (__m256)nh, 0xdd);
  __m256i neg = _mm256_cmpeq_epi8(lw, _mm256_set1_epi16(';' + ('-' << 8)));                 /* byte 3 set: '-' ; byte 2 always set */
  __m256i hp = O(_mm256_slli_epi32(hw, 8), _mm256_srli_epi32(lw, 24));                         /* digits from byte 3 */
  __m256i t = (__m256i)_mm256_blendv_ps((__m256)hp, (__m256)hw, (__m256)neg);
  __m256i sh = _mm256_srli_epi32(_mm256_cmpeq_epi8(t, _mm256_set1_epi8('\n')), 31);           /* 1 for d.d */
  t = _mm256_subs_epu8(_mm256_sllv_epi32(t, _mm256_slli_epi32(sh, 3)), _mm256_set1_epi8('0'));
  t = _mm256_madd_epi16(_mm256_maddubs_epi16(t, _mm256_set1_epi32(0x01000a64)), _mm256_set1_epi32(0x00010001));
  t = _mm256_sign_epi32(t, neg);
  vo = _mm256_add_epi32(_mm256_add_epi32(vo, vn), _mm256_sub_epi32(_mm256_add_epi32(_mm256_set1_epi32(6), _mm256_srli_epi32(neg, 31)), sh));
  _mm256_store_si256((void *)o, vo);
  i32 v[8] __attribute__((aligned(32))); _mm256_store_si256((void *)v, t);
#define U(i) upd(s##i, v[i]);
  R8(U)
  return vo;
}
INL int at_end(__m256i vo, __m256i ve) { return _mm256_movemask_ps((__m256)_mm256_cmpgt_epi32(ve, vo)) != 0xff; }

/* All rows that start in [from, to) of base; the one that starts before from is not ours. */
NOINL void scan(Tab *T, const u8 *base, u64 from, u64 to, int first) {
  u32 o[L] __attribute__((aligned(32))), e[L] __attribute__((aligned(32))); __m256i vo[G], ve[G];
  u64 next = from; int live = 0;
  if (to - from < 4 * SEG * (u64)L / 4) { const u8 *p = base + from; if (!first) p = (u8 *)memchr(p - 1, '\n', 200) + 1; while (p < base + to) p = one_row(T, p); return; }
#define FILL(i) { o[i] = next == from && first ? next : (u64)((u8 *)memchr(base + next - 1, '\n', 200) + 1 - base); next += SEG; if (next > to) next = to; e[i] = next; }
  for (int i = 0; i < L; i++) FILL(i)
  for (int g = 0; g < G; g++) { vo[g] = _mm256_load_si256((void *)(o + 8 * g)); ve[g] = _mm256_load_si256((void *)(e + 8 * g)); }
  (void)live;
  for (;;) {
#pragma clang loop unroll(full)
    for (int g = 0; g < G; g++) vo[g] = step(base, o + 8 * g, vo[g], T);
    int f = 0;
#pragma clang loop unroll(full)
    for (int g = 0; g < G; g++) f |= at_end(vo[g], ve[g]);
    if (unlikely(f)) {
      if (next >= to) break;
      for (int i = 0; i < L; i++) while (o[i] >= e[i] && next < to) FILL(i)
      for (int g = 0; g < G; g++) { vo[g] = _mm256_load_si256((void *)(o + 8 * g)); ve[g] = _mm256_load_si256((void *)(e + 8 * g)); }
      for (int i = 0; i < L; i++) if (o[i] >= e[i]) goto out;
    }
  }
out:
  for (int i = 0; i < L; i++) { const u8 *p = base + o[i]; while (p < base + e[i]) p = one_row(T, p); }
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void *huge(u64 n) { u8 *m = mmap(0, n + (2 << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); m = (u8 *)(((u64)m + (2 << 20) - 1) & ~(u64)((2 << 20) - 1)); madvise(m, n, MADV_HUGEPAGE); return m; }
static Tab tabs[256]; static double busy[256];
static void *work(void *arg) {
  long id = (long)arg; Tab *T = &tabs[id]; T->t = huge(sizeof(Slot) * SLOTS); T->l = huge(sizeof(Long) * LSLOTS); double t0 = now();
#if MODE == 2
  u64 n = 1 << 20; u8 *b = huge(4 << 20); b += 4096; if (pread(fd, b, n, 0) < 0) return 0; while (b[n - 1] != '\n') n--; memset(b + n, 0, 256);
  for (u64 k = 0; k < fsize / nthreads / n; k++) scan(T, b, 0, n, 1);
#elif MODE == 1
  u8 *b = huge(WIN + (2 << 20)) ; b += 4096;
  for (;;) { u64 a = atomic_fetch_add(&cursor, WIN); if (a >= fsize) break; u64 z = a + WIN > fsize ? fsize : a + WIN;
    u64 lead = a ? 1 : 0; i64 want = z - a + 256 + lead, got = pread(fd, b - lead, want, a - lead); if (got < want) memset(b - lead + got, 0, want - got); scan(T, b, 0, z - a, a == 0); }
#else
  for (;;) { u64 a = atomic_fetch_add(&cursor, WIN); if (a >= fsize) break; u64 z = a + WIN > fsize ? fsize : a + WIN;
#if MODE == 3
    madvise(file + a, z - a, MADV_POPULATE_READ);
#endif
    scan(T, file + a, 0, z - a, a == 0);
#if MODE == 3
    madvise(file + a, z - a, MADV_DONTNEED);
#endif
  }
#endif
  busy[id] = now() - t0; return 0;
}
typedef struct { const u8 *name; u32 len; u64 cnt; i64 sum; i32 min, max; } Row;
static int cmp(const void *a, const void *b) { const Row *x = a, *y = b; int c = memcmp(x->name, y->name, x->len < y->len ? x->len : y->len); return c ? c : (int)x->len - (int)y->len; }
static double r1(double v) { return __builtin_floor(v * 10 + 0.5) / 10 + 0.0; }
int main(int c, char **v) {
  double t0 = now(); fd = open(v[1], O_RDONLY); struct stat st; fstat(fd, &st); fsize = st.st_size; nthreads = getenv("T") ? atoi(getenv("T")) : sysconf(_SC_NPROCESSORS_ONLN);
#if MODE == 0 || MODE == 3
  file = mmap(0, fsize + 3 * 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); file += 4096; mmap(file, fsize, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
#endif
  pthread_t th[256]; for (long i = 1; i < nthreads; i++) pthread_create(&th[i], 0, work, (void *)i); work(0); for (int i = 1; i < nthreads; i++) pthread_join(th[i], 0);
  double t1 = now(); Row *rows = malloc(sizeof(Row) * 30000 * nthreads); u32 n = 0;
  for (int i = 0; i < nthreads; i++) {
    for (u32 j = 0; j < SLOTS; j++) if (tabs[i].t[j].len) { Slot *s = &tabs[i].t[j]; u64 q = s->sc; i64 sum = (i64)(q << 24) >> 24; rows[n++] = (Row){s->key, s->len, (q - sum) >> 40, sum, s->min, s->max}; }
    for (u32 j = 0; j < LSLOTS; j++) if (tabs[i].l[j].len) { Long *s = &tabs[i].l[j]; u64 q = s->sc; i64 sum = (i64)(q << 24) >> 24; memmove(s->key + 64, s->key + 64, 0); u8 *nm = malloc(128); memcpy(nm, s->key, 32); memcpy(nm + 32, s->rest, 96); rows[n++] = (Row){nm, s->len, (q - sum) >> 40, sum, s->min, s->max}; }
  }
  qsort(rows, n, sizeof(Row), cmp); u32 m = 0;
  for (u32 i = 0; i < n; i++) if (m && !cmp(&rows[m - 1], &rows[i])) { Row *a = &rows[m - 1], *b = &rows[i]; a->cnt += b->cnt; a->sum += b->sum; if (b->min < a->min) a->min = b->min; if (b->max > a->max) a->max = b->max; } else rows[m++] = rows[i];
  char *out = malloc(m * 130 + 10), *w = out; *w++ = '{'; for (u32 i = 0; i < m; i++) { Row *r = &rows[i]; w += sprintf(w, "%s%.*s=%.1f/%.1f/%.1f", i ? ", " : "", r->len, r->name, r->min / 10.0, r1(r->sum / 10.0 / r->cnt), r->max / 10.0); } *w++ = '}'; *w++ = '\n';
  if (write(1, out, w - out) < 0) return 1;
  if (getenv("V")) { fprintf(stderr, "scan %.3f rest %.3f busy", t1 - t0, now() - t1); for (int i = 0; i < nthreads; i++) fprintf(stderr, " %.3f", busy[i]); fprintf(stderr, " names %u+%u\n", tabs[0].n, tabs[0].nl); }
  _exit(0);
}
