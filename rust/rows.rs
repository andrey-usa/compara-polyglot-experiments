//! One Billion Row Challenge: lowest, mean and highest temperature of every station.
//! usage: rows FILE. The input has to follow the rules of the challenge: a malformed row is not noticed and gives a wrong result.
//!
//! Eight cursors ("lanes") walk through eight pieces of the input, and every round takes one row from each: their names are hashed, their numbers read
//! and their sums updated in one go, with AVX2. The stages of neighbouring rounds overlap, so that a value has arrived by the time it is needed.
//! There are two ways to get at the file, and the program tries both and keeps the faster: copying it into a small buffer wins on AMD, mapping it on Intel.
use std::arch::asm;
use std::arch::x86_64::*;
use std::fs::File;
use std::hint::{cold_path, select_unpredictable};
use std::io::Write;
use std::os::fd::AsRawFd;
use std::os::unix::fs::{FileExt, MetadataExt};
use std::ptr::{null_mut, read_volatile, write_volatile};
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};
use std::time::{Duration, Instant};

const SMALL: u32 = 15; // log2 of the slots,
const LARGE: u32 = 17; // and of more than
const MANY: usize = 11_000; // so many names
const FEW: usize = 600; // up to so many, a good factor for the hash is enough to keep them apart
const GROUPS: usize = 4096; // and more are moved in so many groups
const PATIENCE: u32 = 500; // so many rounds may have a name that isn't where its hash says before the table is arranged anew
const LONG_BITS: u32 = 16;
const LONGS: usize = 1 << LONG_BITS;
const MAX_NAMES: usize = 40_000;
const UNIT: u64 = 8 << 20; // what a thread takes from the file at a time,
const WINDOW: u64 = 1 << 20; // and what it copies of that at a time
const HUGE: u64 = 2 << 20;
const AHEAD: usize = 384; // how far to prefetch in a mapped file: the table's cache misses make the processor's own prefetching lose its way
const PIECE: usize = 70_000; // what a lane gets at a time; no power of two, or the lanes would compete for the same cache sets
const CALM: i32 = 256; // after so many rounds without a surprise the quick loop is tried,
const QUICK_ROUNDS: i32 = 1024; // and it runs so many before its places in the file are kept
const ROW: isize = 33; // the most that a round takes of a lane, except for longer rows, which it counts
const FLUSH: u64 = 2 * UNIT; // after so many bytes the sums are moved to the totals: at most 2.8 million rows, half of them in each sum
const FLUSH_MOVED: u64 = 128 << 20; // the same for a table that is `moved`
const SUM_BITS: u32 = 36;
const BIAS: i32 = 1000; // keeps the sums above zero
const MUL: u32 = 0x9E37_79B1; // the first factor
const K: u64 = 0x9E37_79B9_7F4A_7C15;

#[derive(Clone, Copy)]
#[repr(C, align(16))]
struct Acc {
    sum: u64, // of (t + 1000) << 32 | (1000 - t), which gives the sum of t and the count: see flush. In a `moved` table: count << 36 | sum of (t + 1000)
    min: i32, // lowest of t + 1000 and of 1000 - t; in a `moved` table of -(t + 1000)
    neg: i32,
}
/// Lanes 0, 2, 4, 6 use the first accumulator and 1, 3, 5, 7 the second, so two rows of one station can be added at once.
#[derive(Clone, Copy)]
#[repr(C, align(64))]
struct Slot {
    key: [u8; 32], // a name of up to 27 bytes, or the stand-in of a longer one
    acc: [Acc; 2],
}
#[derive(Clone, Copy)]
#[repr(C, align(128))]
struct Long {
    name: [u8; 128], // with zeros after its end; all zeros: a free entry
}
const EMPTY: [Acc; 2] = [Acc { sum: 0, min: i32::MAX, neg: i32::MAX }; 2];
#[derive(Clone, Copy)]
struct Total {
    n: u64,
    sum: i64,
    min: i32,
    max: i32,
}
struct Table {
    base: *mut u8,
    long: *mut Long,
    longs: usize,
    bits: u32,
    factor: u32,
    moved: bool,
    clashes: u32, // rounds with a name that wasn't where its hash says, since the last arrangement,
    patience: u32, // and how many are put up with
    wait: i32, // rounds to go without a surprise before the quick loop is tried again
    waits: i32,
    wide: bool, // a name of 27 bytes is known, for which it can't be used
    used: Vec<u32>,
    totals: Vec<Total>,
    p: [*const u8; 8],
    end: [*const u8; 8],
    moves: Moves, // what is added to the slots of each group of names (by exclusive or), if `moved`
}
#[repr(align(64))]
struct Moves([u32; GROUPS]);

#[repr(align(64))]
struct Bytes<const N: usize>([u8; N]);
const fn ones<const N: usize>(n: usize) -> Bytes<N> {
    let (mut b, mut i) = ([0; N], 0);
    while i < n {
        b[i] = 0xff;
        i += 1;
    }
    Bytes(b)
}
static FIRST: Bytes<64> = ones(32); // FIRST[32 - n..] keeps the first n of 32 bytes
static FIRST128: Bytes<256> = ones(128);

extern "C" {
    fn mmap(at: *mut u8, n: usize, prot: i32, flags: i32, fd: i32, offset: i64) -> *mut u8;
    fn madvise(at: *mut u8, n: usize, advice: i32) -> i32;
}
const READ: i32 = 1;
const READ_WRITE: i32 = 3;
const PRIVATE: i32 = 2;
const FIXED: i32 = 16;
const ANONYMOUS: i32 = 32;
const HUGEPAGE: i32 = 14;

/// Zeroed memory that starts at a multiple of 2 MB, `lead` bytes after the start of the mapping at least.
unsafe fn reserve(n: usize, lead: u64) -> *mut u8 {
    let m = mmap(null_mut(), n + (lead + HUGE) as usize, READ_WRITE, PRIVATE | ANONYMOUS, -1, 0);
    assert!(m as isize != -1, "out of memory");
    ((m as u64 + lead + HUGE - 1) & HUGE.wrapping_neg()) as *mut u8
}

/// Has the value computed here, not where it is used: the compiler would let it wait in memory.
macro_rules! hold {
    ($x:ident) => {
        asm!("/* {0} */", inout(reg) $x, options(pure, nomem, nostack, preserves_flags))
    };
}
/// The same, and it is done also when the value turns out not to be needed: else it is put off, past the way out of the quick loop.
macro_rules! hold_here {
    ($class:ident $x:ident) => {
        asm!("/* {0} */", inout($class) $x, options(nomem, nostack, preserves_flags))
    };
}
macro_rules! hold_vector {
    ($x:ident) => {
        asm!("/* {0} */", inout(ymm_reg) $x, options(pure, nomem, nostack, preserves_flags))
    };
}

#[inline(always)]
unsafe fn load<T>(p: *const T) -> __m256i {
    _mm256_loadu_si256(p as *const __m256i)
}
#[inline(always)]
unsafe fn same(a: __m256i, b: __m256i) -> bool {
    let x = _mm256_xor_si256(a, b);
    _mm256_testz_si256(x, x) != 0
}
/// A bit for the ';' of the row and one for its end, if they are among these 32 bytes.
#[inline(always)]
unsafe fn ends(x: __m256i) -> u32 {
    let t = _mm256_broadcastsi128_si256(_mm_setr_epi8(1, 0, 0, 0, 0, 0, 0, 0, 0, 0, b'\n' as i8, b';' as i8, 0, 0, 0, 0));
    _mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_shuffle_epi8(t, x), x)) as u32
}
/// The first n bytes; table: FIRST[32..].
#[inline(always)]
unsafe fn keep(x: __m256i, table: *const u8, n: u32) -> __m256i {
    let mut z = (n as isize).wrapping_neg();
    hold!(z); // else a subtraction that needs one more register
    _mm256_and_si256(x, load(table.offset(z)))
}
#[inline(always)]
unsafe fn first(x: __m256i, n: u32) -> __m256i {
    keep(x, FIRST.0.as_ptr().add(32), n)
}
/// The first 16 bytes of four names, folded into eight each.
#[inline(always)]
unsafe fn fold(a: __m256i, c: __m256i, b: __m256i, d: __m256i) -> __m256i {
    let x = _mm256_inserti128_si256(a, _mm256_castsi256_si128(b), 1);
    let y = _mm256_inserti128_si256(c, _mm256_castsi256_si128(d), 1);
    _mm256_xor_si256(_mm256_unpacklo_epi64(x, y), _mm256_unpackhi_epi64(x, y))
}
#[inline(always)]
unsafe fn quads(a: *const u8, c: *const u8, b: *const u8, d: *const u8) -> __m256i {
    let x = _mm_loadh_pd(_mm_load_sd(a as *const f64), c as *const f64);
    let y = _mm_loadh_pd(_mm_load_sd(b as *const f64), d as *const f64);
    _mm256_castpd_si256(_mm256_insertf128_pd(_mm256_castpd128_pd256(x), y, 1))
}
/// The eight bytes before the '\n' of four rows, given the starts of the next rows: a c b d.
#[inline(always)]
unsafe fn ends_of(a: *const u8, b: *const u8, c: *const u8, d: *const u8) -> __m256i {
    let two = |a: *const u8, b: *const u8| {
        let before = |p: *const u8| _mm_loadu_si128(p.sub(17) as *const __m128i);
        _mm256_inserti128_si256(_mm256_castsi128_si256(before(a)), before(b), 1)
    };
    _mm256_unpackhi_epi64(two(a, b), two(c, d))
}
#[inline(always)]
unsafe fn dwords<const I: i32>(a: __m256i, b: __m256i) -> __m256i {
    _mm256_castps_si256(_mm256_shuffle_ps::<I>(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b)))
}
#[inline(always)]
unsafe fn word(p: *const u8) -> u64 {
    (p as *const u64).read_unaligned()
}
/// What the hash of a name is made of,
#[inline(always)]
unsafe fn folded(k: __m256i) -> u32 {
    let q = _mm256_castsi256_si128(k);
    let w = (_mm_cvtsi128_si64(q) ^ _mm_extract_epi64::<1>(q)) as u64;
    w as u32 ^ ((w >> 32) as u32) << 5
}
/// and its group, from the hash.
#[inline(always)]
fn group(x: u32) -> usize {
    (x ^ x >> 15) as usize & (GROUPS - 1)
}
/// Another place for a key whose first 16 bytes many names share: from all of its bytes.
fn elsewhere(k: __m256i) -> u32 {
    let words: [u64; 4] = unsafe { std::mem::transmute(k) };
    let mut h = 0;
    for w in words {
        h = (h ^ w).wrapping_mul(K);
        h ^= h >> 32;
    }
    h as u32
}
/// Another place for a long name whose first 16 and last 8 bytes many names share: from all of its bytes.
#[cold]
#[inline(never)]
fn elsewhere_long(name: [__m256i; 4]) -> usize {
    let words: [u64; 16] = unsafe { std::mem::transmute(name) };
    let mut h = 0;
    for w in words {
        h = (h ^ w).wrapping_mul(K);
        h ^= h >> 32;
    }
    h as usize & (LONGS - 1)
}
/// Where lane i stands in the vectors: 0 2 4 6 1 3 5 7.
const fn at(i: usize) -> usize {
    (i & 1) * 4 + (i >> 1)
}

/// The start of the row that ends before p.
#[inline(always)]
unsafe fn row_before(p: *const u8) -> *const u8 {
    let mut p = p.sub(1);
    loop {
        let m = _mm256_movemask_epi8(_mm256_cmpeq_epi8(load(p.sub(32)), _mm256_set1_epi8(b'\n' as i8))) as u32;
        if m != 0 {
            return p.sub(m.leading_zeros() as usize);
        }
        p = p.sub(32);
    }
}
/// The start of the row that is n rows after the one at p.
unsafe fn skip(mut p: *const u8, mut n: u32) -> *const u8 {
    while n > 0 {
        let mut m = _mm256_movemask_epi8(_mm256_cmpeq_epi8(load(p), _mm256_set1_epi8(b'\n' as i8))) as u32;
        let here = m.count_ones();
        if here >= n {
            for _ in 1..n {
                m &= m - 1;
            }
            return p.add(_tzcnt_u32(m) as usize + 1);
        }
        n -= here;
        p = p.add(32);
    }
    p
}
/// The factor that puts the fewest of these names in the slot of another.
unsafe fn best_factor(names: &[Slot], bits: u32) -> u32 {
    let mut taken = vec![0u8; 1 << bits];
    let (mut best, mut least, mut f) = (MUL, u32::MAX, MUL);
    for _ in 0..100 {
        taken.fill(0);
        let mut clashes = 0;
        for s in names {
            let t = &mut taken[(folded(load(&s.key)).wrapping_mul(f) >> (32 - bits)) as usize];
            clashes += (*t > 0) as u32;
            *t = 1;
        }
        if clashes < least {
            (least, best) = (clashes, f);
        }
        if least == 0 {
            break;
        }
        f = f.wrapping_mul(0x915F_77F5) | 1;
    }
    best
}
/// For each group of names, how far to move its slots so that no two names share one: first the large groups, while there is room.
unsafe fn best_moves(names: &[Slot], bits: u32, f: u32, moves: &mut [u32; GROUPS]) {
    let hash = |s: &Slot| folded(load(&s.key)).wrapping_mul(f);
    let mut start = vec![0usize; GROUPS + 2];
    for s in names {
        start[group(hash(s)) + 2] += 1;
    }
    let largest = *start.iter().max().unwrap();
    for g in 2..GROUPS + 2 {
        start[g] += start[g - 1];
    }
    let mut at = vec![0u32; names.len()];
    for s in names {
        let x = hash(s);
        let place = &mut start[group(x) + 1];
        at[*place] = x >> (32 - bits);
        *place += 1;
    }
    let mut taken = vec![false; 1 << bits];
    let largest = largest.min(32);
    for size in (1..=largest).rev() {
        for g in 0..GROUPS {
            let slots = &at[start[g]..start[g + 1]];
            if slots.len().min(32) != size {
                continue;
            }
            let (mut best, mut least, mut m) = (0, u32::MAX, 0);
            for _ in 0..256 {
                let clashes = slots.iter().map(|&a| taken[(a ^ m) as usize] as u32).sum();
                if clashes < least {
                    (least, best) = (clashes, m);
                }
                if least == 0 {
                    break;
                }
                m = (m + 0x2F35) & ((1 << bits) - 1);
            }
            for &a in slots {
                taken[(a ^ best) as usize] = true;
            }
            moves[g] = best << 6;
        }
    }
}
impl Table {
    unsafe fn new() -> Table {
        let slots = size_of::<Slot>() << LARGE;
        let n = slots + size_of::<Long>() * LONGS;
        let base = reserve(n, 0);
        madvise(base, n, HUGEPAGE);
        Table {
            base,
            long: base.add(slots) as *mut Long,
            longs: 0,
            bits: SMALL,
            factor: MUL,
            moved: false,
            clashes: 0,
            patience: PATIENCE,
            wait: CALM,
            waits: CALM,
            wide: false,
            used: Vec::with_capacity(MAX_NAMES),
            totals: Vec::with_capacity(MAX_NAMES),
            p: [base; 8],
            end: [base; 8],
            moves: Moves([0; GROUPS]),
        }
    }
    unsafe fn slot(&self, at: u32) -> *mut Slot {
        self.base.add(at as usize) as *mut Slot
    }

    /// The offset of the slot of this key; a new key gets one.
    #[inline(never)]
    unsafe fn find(&mut self, k: __m256i) -> u32 {
        let mask = ((1u32 << self.bits) - 1) << 6;
        let mut tries = 1;
        let x = folded(k).wrapping_mul(self.factor);
        let mut h = x >> (26 - self.bits) & mask;
        if self.moved {
            h ^= self.moves.0[group(x)];
        }
        loop {
            let s = self.slot(h);
            let key = _mm256_load_si256((*s).key.as_ptr() as *const __m256i);
            if same(key, k) {
                return h;
            }
            if _mm256_testz_si256(key, key) != 0 {
                assert!(self.used.len() < MAX_NAMES, "too many names");
                _mm256_store_si256((*s).key.as_mut_ptr() as *mut __m256i, k);
                (*s).acc = EMPTY;
                self.wide |= (*s).key[31] == 0 && (*s).key[26] != 0;
                self.used.push(h);
                self.totals.push(Total { n: 0, sum: 0, min: 9999, max: -9999 });
                return h;
            }
            h = if tries == 8 { elsewhere(k) } else { h + 64 } & mask;
            tries += 1;
        }
    }
    /// Gives the names known by now places without clashes: a name that isn't where its hash says costs far more than another.
    #[cold]
    #[inline(never)]
    unsafe fn arrange(&mut self) {
        self.flush(); // `moved` changes the form of the sums, which are empty now
        let old: Vec<Slot> = self.used.iter().map(|&h| self.slot(h).replace(std::mem::zeroed())).collect();
        let totals = std::mem::take(&mut self.totals);
        self.bits = if old.len() > MANY { LARGE } else { SMALL };
        self.moved = old.len() > FEW;
        if self.moved {
            self.factor = MUL;
            best_moves(&old, self.bits, self.factor, &mut self.moves.0);
        } else {
            self.factor = best_factor(&old, self.bits);
        }
        self.used.clear();
        for s in &old {
            self.find(load(&s.key));
        }
        self.totals = totals;
        self.totals.reserve(MAX_NAMES - self.totals.len());
    }
    #[cold]
    #[inline(never)]
    unsafe fn new_long(&mut self, i: usize, p: *const u8, n: usize) {
        self.longs += 1;
        assert!(self.longs < LONGS / 2, "too many names");
        p.copy_to_nonoverlapping((*self.long.add(i)).name.as_mut_ptr(), n);
    }
    /// A row of more than 32 bytes, its first in r. Returns the key that stands in for its name and the offset of its last byte.
    #[inline(always)]
    unsafe fn long_row(&mut self, p: *const u8, r: __m256i) -> (__m256i, u32) {
        let (b, c, d) = (load(p.add(32)), load(p.add(64)), load(p.add(96)));
        let lo = ends(r) as u64 | (ends(b) as u64) << 32;
        let hi = ends(c) as u64 | (ends(d) as u64) << 32;
        let n = (_tzcnt_u64(lo) + (_tzcnt_u64(hi) & ((lo == 0) as u64).wrapping_neg())) as usize;
        let e = n as u32 + 3 + (_tzcnt_u32(!(word(p.add(n + 1)) as u32) & 0x1010_1000) >> 3);
        let m = FIRST128.0.as_ptr().add(128 - n);
        let r = _mm256_and_si256(r, load(m));
        let b = _mm256_and_si256(b, load(m.add(32)));
        let c = _mm256_and_si256(c, load(m.add(64)));
        let d = _mm256_and_si256(d, load(m.add(96)));
        let hash = ((word(p).wrapping_mul(K) ^ word(p.add(8))).wrapping_mul(K) ^ word(p.add(n - 8))).wrapping_mul(K);
        let mut i = (hash >> (64 - LONG_BITS)) as usize;
        let mut tries = 1;
        loop {
            let q = (*self.long.add(i)).name.as_ptr();
            // The second half of the entry is looked at only for a name that has one, which spares a cache miss: else an entry that is the same so far has ended, too.
            let mut rest = select_unpredictable(n < 64, FIRST128.0.as_ptr().add(128), q.add(64));
            hold!(rest);
            let x = _mm256_or_si256(_mm256_xor_si256(load(q), r), _mm256_xor_si256(load(q.add(32)), b));
            let y = _mm256_or_si256(_mm256_xor_si256(load(rest), c), _mm256_xor_si256(load(rest.add(32)), d));
            let x = _mm256_or_si256(x, y);
            if _mm256_testz_si256(x, x) == 0 {
                cold_path();
                if word(q) != 0 {
                    i = if tries == 8 { elsewhere_long([r, b, c, d]) } else { (i + 1) & (LONGS - 1) };
                    tries += 1;
                    continue;
                }
                self.new_long(i, p, n);
            }
            // made here and not kept in the entry, so that nothing has to wait for it
            let low = _mm_insert_epi32::<2>(_mm_cvtsi64_si128(hash as i64), i as i32);
            return (_mm256_inserti128_si256(_mm256_castsi128_si256(low), _mm_insert_epi8::<15>(_mm_setzero_si128(), 1), 1), e);
        }
    }
    #[inline(never)]
    unsafe fn key_at(&mut self, p: *const u8) -> (__m256i, u32) {
        let r = load(p);
        let m = ends(r);
        let e = m & m.wrapping_sub(1);
        if e == 0 { self.long_row(p, r) } else { (first(r, _tzcnt_u32(m)), _tzcnt_u32(e)) }
    }
    /// One row, without the vectors. Returns the start of the next.
    #[inline(never)]
    unsafe fn one_row(&mut self, p: *const u8) -> *const u8 {
        let (k, e) = self.key_at(p);
        let h = self.find(k);
        let c = |i: usize| *p.add(e as usize - i) as i32;
        let mut v = (c(3) - 48) * 10 + c(1) - 48;
        let mut negative = c(4) == b'-' as i32;
        if !negative && c(4) != b';' as i32 {
            v += (c(4) - 48) * 100;
            negative = c(5) == b'-' as i32;
        }
        let t = if negative { -v } else { v };
        let (x, neg) = (BIAS + t, if self.moved { -BIAS - t } else { BIAS - t });
        let a = &mut (*self.slot(h)).acc[0];
        a.sum += if self.moved { x as u64 | 1 << SUM_BITS } else { (x as u64) << 32 | neg as u64 };
        a.min = a.min.min(x);
        a.neg = a.neg.min(neg);
        p.add(e as usize + 1)
    }
    /// Some name of the round is not where its hash says. The rows are `back` rows before p.
    #[inline(never)]
    unsafe fn lookup(&mut self, mut p: [*const u8; 8], back: u32, off: *mut u32) {
        for p in &mut p {
            for _ in 0..back {
                *p = row_before(*p);
            }
        }
        self.clashes += 1;
        let (mut todo, mut k) = (0u32, [_mm256_setzero_si256(); 8]);
        let mut long = 0u32;
        for i in 0..8 {
            let r = load(p[i]);
            let m = ends(r);
            long |= ((m & m.wrapping_sub(1) == 0) as u32) << i;
            k[i] = first(r, _tzcnt_u32(m));
            todo |= (!same(k[i], load((*self.slot(*off.add(at(i)))).key.as_ptr())) as u32) << i;
        }
        todo |= long;
        while todo != 0 {
            let i = todo.trailing_zeros() as usize;
            if long >> i & 1 != 0 {
                k[i] = self.key_at(p[i]).0;
            }
            *off.add(at(i)) = self.find(k[i]);
            todo &= todo - 1;
        }
    }

    /// Rounds of eight rows, one per lane; every lane has at least ROW * rounds bytes left. The quick loop returns how many were done.
    /// QUICK: without a branch for long rows. With a name of up to 26 bytes the end of the row is among the first 33, so if it isn't among the 32 it is
    /// the next. A longer name leads anywhere, but is in no slot while `wide` isn't set; on a name that isn't in its slot the quick loop ends.
    #[inline(never)]
    unsafe fn run<const FETCH: bool, const MOVED: bool, const QUICK: bool>(&mut self, todo: i32) -> i32 {
        let mut rounds = todo;
        #[repr(align(32))]
        struct Offsets([u32; 8]);
        let base = self.base;
        let mut off = Offsets([0; 8]);
        let off = off.0.as_mut_ptr();
        let mut groups = Offsets([0; 8]);
        let groups = groups.0.as_mut_ptr();
        let moves = self.moves.0.as_ptr();
        let factor = _mm256_set1_epi32(self.factor as i32);
        let [mut p0, mut p1, mut p2, mut p3, mut p4, mut p5, mut p6, mut p7] = self.p;
        let shift = _mm256_set1_epi32(26 - self.bits as i32);
        let mask = _mm256_set1_epi32((((1u32 << self.bits) - 1) << 6) as i32);
        let table = FIRST.0.as_ptr().add(32); // with relocation-model=static its address is a constant and takes no register

        // Find the ends of the name and of the row of a lane, keep the name, go to the next row.
        macro_rules! split {
            ($p:ident) => {{
                if FETCH {
                    _mm_prefetch::<_MM_HINT_T0>($p.wrapping_add(AHEAD) as *const i8);
                }
                let r = load($p);
                let m = ends(r);
                let m2 = m & m.wrapping_sub(1);
                if !QUICK && m2 == 0 {
                    cold_path();
                    let (k, e) = self.long_row($p, r);
                    rounds -= (e >> 5) as i32;
                    $p = $p.add(e as usize + 1);
                    hold!($p);
                    k
                } else {
                    let mut k = keep(r, table, _tzcnt_u32(m));
                    if QUICK {
                        hold_here!(ymm_reg k);
                    }
                    $p = $p.add(_tzcnt_u32(m2) as usize + 1);
                    if QUICK { hold_here!(reg $p) } else { hold!($p) }
                    k
                }
            }};
        }
        macro_rules! differs {
            ($k:ident, $i:expr) => {
                _mm256_xor_si256($k, _mm256_load_si256(base.add(read_volatile(off.add(at($i))) as usize) as *const __m256i))
            };
        }
        macro_rules! add2 { // to two accumulators at once
            ($v:expr, $a:expr, $b:expr) => {{
                let v = $v;
                let a = base.add(read_volatile(off.add(at($a))) as usize + 32) as *mut __m128i;
                let b = base.add(read_volatile(off.add(at($b))) as usize + 48) as *mut __m128i;
                let old = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_load_si128(a)), _mm_load_si128(b), 1);
                let mut new = _mm256_blend_epi32(_mm256_add_epi64(old, v), _mm256_min_epi32(old, v), 0xcc);
                hold_vector!(new); // else it is done in halves
                _mm_store_si128(a, _mm256_castsi256_si128(new));
                _mm_store_si128(b, _mm256_extracti128_si256(new, 1));
            }};
        }
        macro_rules! add {
            ($x:ident) => {{
                if MOVED {
                    let one = _mm256_set1_epi32(1 << (SUM_BITS - 32));
                    let neg = _mm256_sub_epi32(_mm256_setzero_si256(), $x);
                    let (s1, s2) = (_mm256_unpacklo_epi32($x, one), _mm256_unpackhi_epi32($x, one));
                    let (m1, m2) = (_mm256_unpacklo_epi32($x, neg), _mm256_unpackhi_epi32($x, neg));
                    add2!(_mm256_unpacklo_epi64(s1, m1), 0, 1);
                    add2!(_mm256_unpackhi_epi64(s1, m1), 2, 3);
                    add2!(_mm256_unpacklo_epi64(s2, m2), 4, 5);
                    add2!(_mm256_unpackhi_epi64(s2, m2), 6, 7);
                } else {
                    let neg = _mm256_sub_epi32(_mm256_set1_epi32(BIAS), $x);
                    let x = _mm256_add_epi32($x, _mm256_set1_epi32(BIAS));
                    let mut low = _mm256_unpacklo_epi32(x, neg);
                    hold_vector!(low); // else the compiler runs out of registers
                    add2!(_mm256_shuffle_epi32::<0x41>(low), 0, 1);
                    add2!(_mm256_shuffle_epi32::<0xeb>(low), 2, 3);
                    let high = _mm256_unpackhi_epi32(x, neg);
                    add2!(_mm256_shuffle_epi32::<0x41>(high), 4, 5);
                    add2!(_mm256_shuffle_epi32::<0xeb>(high), 6, 7);
                }
            }};
        }

        let mut k0 = split!(p0);
        let mut k1 = split!(p1);
        let mut k2 = split!(p2);
        let mut k3 = split!(p3);
        let mut k4 = split!(p4);
        let mut k5 = split!(p5);
        let mut k6 = split!(p6);
        let mut k7 = split!(p7);
        let mut x;
        let mut d;
        loop {
            // the hash of the names, as the offsets of their slots
            let (a, b) = (fold(k0, k2, k1, k3), fold(k4, k6, k5, k7));
            let h = _mm256_xor_si256(dwords::<0x88>(a, b), _mm256_slli_epi32(dwords::<0xdd>(a, b), 5));
            let h = _mm256_mullo_epi32(h, factor);
            write_volatile(off as *mut __m256i, _mm256_and_si256(_mm256_srlv_epi32(h, shift), mask));
            if MOVED {
                let g = _mm256_xor_si256(h, _mm256_srli_epi32::<15>(h)); // as in group()
                write_volatile(groups as *mut __m256i, _mm256_and_si256(g, _mm256_set1_epi32(GROUPS as i32 - 1)));
                macro_rules! shift {
                    ($($i:literal)*) => { $({
                        let mut o = *moves.add(read_volatile(groups.add($i)) as usize);
                        asm!("/* {0:e} */", inout(reg) o, options(pure, nomem, nostack, preserves_flags));
                        write_volatile(off.add($i), read_volatile(off.add($i)) ^ o);
                    })* };
                }
                shift!(0 1 2 3 4 5 6 7);
            }

            // The temperatures, from the eight bytes before the end of the row: lo = .. .. .. c0, hi = c1 c2 '.' c4.
            // c1 is a digit, or '-' (then c0 is ';'), or ';' (then c0 belongs to the name).
            let (a, b) = if MOVED {
                (quads(p0.sub(9), p2.sub(9), p1.sub(9), p3.sub(9)), quads(p4.sub(9), p6.sub(9), p5.sub(9), p7.sub(9)))
            } else {
                (ends_of(p0, p1, p2, p3), ends_of(p4, p5, p6, p7)) // better with the quick loop, worse with many names
            };
            let (lo, hi) = (dwords::<0x88>(a, b), dwords::<0xdd>(a, b));
            // the sign: c0 as it is, or ';' turned into '-', or a byte that no name ends with
            let t = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 0, (b'-' ^ b';') as i8, 0, 0));
            let s = _mm256_xor_si256(_mm256_shuffle_epi8(t, hi), _mm256_srli_epi32(lo, 24));
            let s = _mm256_cmpeq_epi32(s, _mm256_set1_epi32(b'-' as i32));
            let t = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0));
            let v = _mm256_maddubs_epi16(_mm256_shuffle_epi8(t, hi), _mm256_set1_epi32(0x0100_0a64));
            let v = _mm256_madd_epi16(v, _mm256_or_si256(s, _mm256_set1_epi16(1)));
            x = if MOVED { _mm256_add_epi32(v, _mm256_set1_epi32(BIAS)) } else { v };

            d = differs!(k0, 0);
            rounds -= 1;
            if QUICK {
                asm!("/* {0:e} */", inout(reg) rounds, options(pure, nomem, nostack, preserves_flags)); // else the rounds done are counted, too
            }
            if rounds <= 0 {
                break;
            }
            k0 = split!(p0);
            d = _mm256_or_si256(d, differs!(k1, 1));
            hold_vector!(d);
            k1 = split!(p1);
            d = _mm256_or_si256(d, differs!(k2, 2));
            hold_vector!(d);
            k2 = split!(p2);
            d = _mm256_or_si256(d, differs!(k3, 3));
            hold_vector!(d);
            k3 = split!(p3);
            d = _mm256_or_si256(d, differs!(k4, 4));
            hold_vector!(d);
            k4 = split!(p4);
            d = _mm256_or_si256(d, differs!(k5, 5));
            hold_vector!(d);
            k5 = split!(p5);
            d = _mm256_or_si256(d, differs!(k6, 6));
            hold_vector!(d);
            k6 = split!(p6);
            d = _mm256_or_si256(d, differs!(k7, 7));
            hold_vector!(d);
            k7 = split!(p7);
            if _mm256_testz_si256(d, d) == 0 {
                cold_path();
                if QUICK {
                    return todo - 1 - rounds;
                }
                self.lookup([p0, p1, p2, p3, p4, p5, p6, p7], 2, off);
            }
            add!(x);
        }
        d = _mm256_or_si256(_mm256_or_si256(d, differs!(k1, 1)), _mm256_or_si256(differs!(k2, 2), differs!(k3, 3)));
        d = _mm256_or_si256(_mm256_or_si256(d, differs!(k4, 4)), _mm256_or_si256(differs!(k5, 5), _mm256_or_si256(differs!(k6, 6), differs!(k7, 7))));
        if _mm256_testz_si256(d, d) == 0 {
            if QUICK {
                return todo - 1;
            }
            self.lookup([p0, p1, p2, p3, p4, p5, p6, p7], 1, off);
        }
        add!(x);
        self.p = [p0, p1, p2, p3, p4, p5, p6, p7];
        if QUICK { todo } else { 0 } // else one more value to keep
    }
    /// As many rounds as the lanes have bytes for, in the loop that suits.
    unsafe fn rounds<const FETCH: bool>(&mut self, least: isize) {
        if self.wait <= 0 && !self.wide && !self.moved {
            let rounds = (least / ROW).min(QUICK_ROUNDS as isize) as i32;
            let done = self.run::<FETCH, false, true>(rounds);
            if done < rounds { // the rows after those are for the other loop
                for p in &mut self.p {
                    *p = skip(*p, done as u32);
                }
                self.waits = self.waits.saturating_mul(2);
                self.wait = self.waits;
            }
            return;
        }
        let (rounds, clashes) = (least as i32 / 32, self.clashes);
        if self.moved { self.run::<FETCH, true, false>(rounds) } else { self.run::<FETCH, false, false>(rounds) };
        self.wait = if self.clashes == clashes { self.wait.saturating_sub(rounds) } else { self.waits };
    }

    /// All rows that start in from..to. There is a '\n' before `from`, and there are 256 bytes after `to`.
    #[inline(never)]
    unsafe fn scan(&mut self, fetch: bool, from: *const u8, to: *const u8) {
        let mut next = from;
        self.p = [to; 8];
        self.end = [to; 8];
        // the first row that starts at p or later, or `to`: the last row may lack its '\n'
        let row_after = |p: *const u8, to: *const u8| {
            let mut p = p.sub(1);
            while p < to && *p != b'\n' {
                p = p.add(1);
            }
            if p < to { p.add(1) } else { to }
        };
        let left = |t: &Table, i: usize| t.end[i] as isize - t.p[i] as isize;
        'all: loop {
            for i in 0..8 {
                while left(self, i) < ROW {
                    while self.p[i] < self.end[i] {
                        self.p[i] = self.one_row(self.p[i]);
                    }
                    if next < to {
                        self.p[i] = row_after(next, to);
                        next = if to as usize - next as usize > PIECE + PIECE / 2 { next.add(PIECE) } else { to };
                        self.end[i] = next;
                        continue;
                    }
                    // nothing new: take half of the longest lane
                    let j = (0..8).max_by_key(|&j| left(self, j)).unwrap();
                    if left(self, j) < 1024 {
                        break 'all;
                    }
                    let middle = row_after(self.p[j].offset(left(self, j) / 2), self.end[j]);
                    self.p[i] = middle;
                    self.end[i] = self.end[j];
                    self.end[j] = middle;
                }
            }
            let least = (0..8).map(|i| left(self, i)).min().unwrap();
            if fetch { self.rounds::<true>(least) } else { self.rounds::<false>(least) }
            if self.clashes > self.patience {
                self.arrange();
                self.clashes = 0;
                self.patience *= 2;
            }
        }
        for i in 0..8 {
            while self.p[i] < self.end[i] {
                self.p[i] = self.one_row(self.p[i]);
            }
        }
    }
    /// Moves the sums to the totals, before one can run over. With n rows and x the sum of their t + 1000, a sum is x * 2^32 + 2000 * n - x:
    /// divided by 2^32 - 1 that gives x, and 2000 * n as the rest, as long as both are smaller, for 2.1 million rows. That form takes fewer instructions,
    /// but with many names it costs more to come by here so often: a `moved` table has the count above the sum, good for a hundred million rows.
    unsafe fn flush(&mut self) {
        const D: u64 = u32::MAX as u64;
        for (t, &h) in self.totals.iter_mut().zip(&self.used) {
            for a in &mut (*(self.base.add(h as usize) as *mut Slot)).acc {
                if a.sum == 0 {
                    continue;
                }
                let (x, n) = if self.moved { (a.sum & ((1 << SUM_BITS) - 1), a.sum >> SUM_BITS) } else { (a.sum / D, a.sum % D / (2 * BIAS as u64)) };
                t.n += n;
                t.sum += x as i64 - n as i64 * BIAS as i64;
                t.min = t.min.min(a.min - BIAS);
                t.max = t.max.max(if self.moved { -BIAS } else { BIAS } - a.neg);
            }
            (*(self.base.add(h as usize) as *mut Slot)).acc = EMPTY;
        }
    }
    /// The names, which stay where they are, and their totals.
    unsafe fn results(&mut self) -> Vec<(&'static [u8], Total)> {
        self.flush();
        let name = |h: u32| {
            let key = &(*self.slot(h)).key;
            let all = if key[31] == 0 { &key[..] } else { &(&(*self.long.add(u32::from_le_bytes([key[8], key[9], key[10], key[11]]) as usize)).name)[..] };
            let n = all.iter().position(|&c| c == 0).unwrap();
            std::slice::from_raw_parts(all.as_ptr(), n)
        };
        self.used.iter().zip(&self.totals).map(|(&h, &t)| (name(h), t)).collect()
    }
}

struct Input {
    file: File,
    size: u64,
    huge_pages: bool,
    next: AtomicU64, // the unit to take
}
impl Input {
    /// Rows of the file that start in from..to, mapped at m, in place of the last ones. Not the whole file at once: the pages would pile up, and
    /// GitHub's machines slow a process with a large address space down.
    unsafe fn look(&self, t: &mut Table, fetch: bool, m: *mut u8, from: u64, to: u64) {
        let lead = if from == 0 { 0 } else if self.huge_pages { HUGE } else { 4096 };
        let end = self.size.min(to + 4096);
        let at = mmap(m.sub(lead as usize), (end - from + lead) as usize, READ, PRIVATE | FIXED, self.file.as_raw_fd(), (from - lead) as i64);
        assert!(at as isize != -1, "mmap");
        if end == self.size {
            // zeros after the end of the file, also where that is the end of a page
            let at = mmap(m.add((end - from).next_multiple_of(4096) as usize), 4096, READ, PRIVATE | FIXED | ANONYMOUS, -1, 0);
            assert!(at as isize != -1, "mmap");
        }
        t.scan(fetch, m, m.add((to - from) as usize));
    }
    /// Rows of the file that start in from..last, read into a buffer that fits the cache.
    unsafe fn copy(&self, t: &mut Table, b: *mut u8, mut from: u64, last: u64) {
        while from < last {
            let to = last.min(from + WINDOW);
            let lead = if from == 0 { 0 } else { 64 };
            let buffer = std::slice::from_raw_parts_mut(b.sub(lead), lead + (to - from) as usize + 256);
            let mut n = 0;
            loop {
                match self.file.read_at(&mut buffer[n..], from - lead as u64 + n as u64).expect("read") {
                    0 => break,
                    k => n += k,
                }
            }
            assert!(n >= lead + (to - from) as usize, "the file shrank");
            buffer[n..].fill(0);
            t.scan(false, b, b.add((to - from) as usize));
            from = to;
        }
    }
}
/// Takes units of the file until none is left.
unsafe fn work(input: &Input) -> Vec<(&'static [u8], Total)> {
    let mut t = Table::new();
    let m = reserve((UNIT + HUGE) as usize, HUGE);
    *m.sub(1) = b'\n';
    let b = reserve(2 * HUGE as usize, 0);
    madvise(b, 2 * HUGE as usize, HUGEPAGE);
    let b = b.add(4096);
    *b.sub(1) = b'\n';
    let mut best = [Duration::MAX; 2]; // shortest time for a unit, each way
    let mut done = 0;
    for tried in 0.. {
        let from = input.next.fetch_add(UNIT, Relaxed);
        if from >= input.size {
            break;
        }
        let to = input.size.min(from + UNIT);
        // Two ways: mapped with prefetching, or copied. On huge pages mapping always wins, there the other way is without prefetching.
        // The first unit fills the table and does not count, the next four are tried in turn. It starts with mapping: then each timed one also frees the last.
        let fetch = if tried < 5 { tried & 1 == 0 } else { best[1] < best[0] };
        let start = if tried < 5 { Some(Instant::now()) } else { None };
        if fetch || input.huge_pages {
            input.look(&mut t, fetch, m, from, to);
        } else {
            input.copy(&mut t, b, from, to);
        }
        if let Some(start) = start.filter(|_| tried > 0) {
            best[fetch as usize] = best[fetch as usize].min(start.elapsed());
        }
        done += UNIT;
        if done >= if t.moved { FLUSH_MOVED } else { FLUSH } {
            t.flush();
            done = 0;
        }
    }
    t.results()
}

/// By UTF-16 units, as Java orders strings: what UTF-8 starts with 0xF0 and more comes before 0xEE and 0xEF.
fn java_order(a: &[u8], b: &[u8]) -> std::cmp::Ordering {
    let rank = |c: &u8| if matches!(*c, 0xEE | 0xEF) { *c as u32 + 0x20 } else { *c as u32 };
    a.iter().map(rank).cmp(b.iter().map(rank))
}

/// With one digit after the point.
fn tenths(out: &mut Vec<u8>, v: i32) {
    if v < 0 {
        out.push(b'-');
    }
    let v = v.unsigned_abs();
    if v > 999 {
        out.push(b'0' + (v / 1000) as u8);
    }
    if v > 99 {
        out.push(b'0' + (v / 100 % 10) as u8);
    }
    out.extend_from_slice(&[b'0' + (v / 10 % 10) as u8, b'.', b'0' + (v % 10) as u8]);
}

fn main() {
    let path = std::env::args_os().nth(1).expect("usage: rows FILE");
    let file = File::open(path).expect("open");
    let meta = file.metadata().expect("stat");
    let input = Input { file, size: meta.len(), huge_pages: meta.blksize() >= HUGE, next: AtomicU64::new(0) }; // so large a block is what a tmpfs with huge pages says
    let threads = std::thread::available_parallelism().map_or(1, |n| n.get());
    let mut all: Vec<(&[u8], Total)> = Vec::new();
    std::thread::scope(|s| {
        let others: Vec<_> = (1..threads).map(|_| s.spawn(|| unsafe { work(&input) })).collect();
        all = unsafe { work(&input) };
        for t in others {
            all.extend(t.join().unwrap());
        }
    });
    // The threads' names joined, through a table of their hashes, and then sorted: each name only once.
    let mut places = vec![0u32; (2 * all.len()).next_power_of_two().max(1024)]; // the number of a row, plus one
    let last = places.len() - 1;
    let mut rows: Vec<(&[u8], Total)> = Vec::with_capacity(all.len());
    for (name, t) in all {
        let mut h = name.iter().fold(name.len() as u32, |h, &c| (h ^ c as u32).wrapping_mul(MUL));
        h ^= h >> 15;
        loop {
            let place = &mut places[h as usize & last];
            if *place == 0 {
                rows.push((name, t));
                *place = rows.len() as u32;
                break;
            }
            let (other, a) = &mut rows[*place as usize - 1];
            if *other == name {
                *a = Total { n: a.n + t.n, sum: a.sum + t.sum, min: a.min.min(t.min), max: a.max.max(t.max) };
                break;
            }
            h = h.wrapping_add(1);
        }
    }
    rows.sort_unstable_by(|a, b| java_order(a.0, b.0));
    let mut out = Vec::with_capacity(rows.len() * 128 + 16);
    out.push(b'{');
    for (i, (name, t)) in rows.iter().enumerate() {
        out.extend_from_slice(if i > 0 { b", " } else { b"" });
        out.extend_from_slice(name);
        // half up, as the Java baseline and the winning entry; not (x + 0.5).floor(): that sum rounds 0.49999999999999994 up to 1
        let x = t.sum as f64 / 10.0 / t.n as f64 * 10.0;
        let mean = x.floor() as i32 + (x - x.floor() >= 0.5) as i32;
        for (sign, v) in [(b'=', t.min), (b'/', mean), (b'/', t.max)] {
            out.push(sign);
            tenths(&mut out, v);
        }
    }
    out.extend_from_slice(b"}\n");
    std::io::stdout().write_all(&out).expect("write");
    std::process::exit(0); // leaves the memory to the kernel
}
