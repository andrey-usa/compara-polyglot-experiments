//! One Billion Row Challenge in Rust without `unsafe`, and without crates. Lowest, mean and highest temperature of every station.
//! usage: rows_safe FILE
//! build: RUSTC_BOOTSTRAP=1 rustc --edition 2021 -C opt-level=3 -C no-vectorize-slp -C target-cpu=native -C panic=abort -C codegen-units=1 rows_safe.rs
//!        (or a nightly rustc without RUSTC_BOOTSTRAP: `std::simd` is not stable yet; needs AVX2 and BMI to be fast)
//! Every row has to be a name of 1 to 100 bytes, ';', a number like 1.2, -1.2, 12.3 or -12.3, and a line end, which only the last row may lack.
//! Anything else ends the program with exit code 2. Whether names are valid UTF-8 is not checked. The file must not change while it is read.
//!
//! The design of rows.rs. Eight cursors ("lanes") walk through eight pieces of the input, and every round takes one row from each: their names
//! are hashed, their numbers read and checked and their sums updated in one go, with AVX2. The stages of neighbouring rounds overlap, so that a value
//! has arrived by the time it is needed. The file is copied to a buffer, a piece at a time: the standard library can't map files.
//!
//! How it stays fast without `unsafe`: every index in the main loop is masked with a constant, and the slices there are arrays of a constant length. So
//! the compiler drops the bounds checks, and what is left of them is one `and` for each place in the input or in the table.
#![forbid(unsafe_code)]
#![feature(portable_simd)]
use std::fs::File;
use std::hint::{black_box, select_unpredictable};
use std::io::{Error, ErrorKind, Write};
use std::os::unix::fs::FileExt;
use std::simd::{prelude::*, simd_swizzle, Select, ToBytes};
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering::Relaxed};

const CHECK: bool = true; // off only to measure what the checking costs
const SMALL: u32 = 15; // log2 of the slots,
const LARGE: u32 = 17; // and of more than
const MANY: usize = 11_000; // so many names
const FEW: usize = 600; // up to so many, a good factor for the hash is enough to keep them apart; more are moved in groups
const PATIENCE: u32 = 500; // so many rounds may have a name that isn't where its hash says before the table is arranged anew
const LONG_BITS: u32 = 16;
const LONGS: usize = 1 << LONG_BITS;
const MAX_NAMES: usize = 40000;
const PIECE: usize = 70000; // what a lane gets at a time; no power of two, or the lanes would compete for the same cache sets
const CALM: i32 = 256; // after so many rounds without a surprise the quick loop is tried,
const QUICK_ROUNDS: usize = 1024; // and it runs so many before its places in the file are kept
const ROW: usize = 33; // the most that a round takes of a lane, except for longer rows, which it counts
const FLUSH: usize = 2 * UNIT; // after so many bytes the sums are moved to the totals: at most 2.8 million rows, half of them in each sum
const FLUSH_MOVED: usize = 1 << 27; // the same for a table that is `moved`
const SUM_BITS: u32 = 36;
const BIAS: i32 = 1000; // keeps the sums above zero
const MUL: u32 = 0x9E37_79B1;
const K: u64 = 0x9E37_79B9_7F4A_7C15;
const NAME_MAX: usize = 100;

// Places in the input are distances p < SPAN from the 16th byte of the buffer, which goes on for at least TAIL bytes after SPAN.
// So the 16 bytes before a row can be read without another check.
const LEAD: usize = 16;
const SPAN: usize = 1 << 21;
const TAIL: usize = 512;
const PAGE: usize = 4096;
const WINDOW: usize = 1 << 20; // what a thread copies at a time. It begins PAGE into the buffer, and its last row ends before SPAN
const UNIT: usize = 1 << 23; // what a thread takes from the file at a time

// The table: first MASKS + (n ^ 31), which keeps the first n + 1 of 32 bytes, and MASKS128 + (n ^ 127) for the first n + 1 of 128.
// Then the slots: 32 bytes for a name of up to 27 bytes with its ';', or for the stand-in of a longer one, and two accumulators of 16.
// Lanes 0, 2, 4, 6 use the first and 1, 3, 5, 7 the second, so two rows of one station can be added at once.
// An accumulator: the sum of (t + 1000) << 32 | (1000 - t) in eight bytes, which gives the sum of t and the count, see `flush`; then the lowest of t + 1000
// and of 1000 - t in four each. If the table is `moved`: count << 36 | sum of (t + 1000), the lowest of t + 1000 and of -(t + 1000).
// The first slot is taken by what no name is: a row of 32 zeros is no name that is known.
const MASKS: usize = 0;
const MASKS128: usize = 64;
const MOVES: usize = 512; // if `moved`: what to xor to the offset of a slot, chosen by other bits of the hash, 4096 times four bytes
const IN_MOVES: usize = 4095 << 2;
const SLOTS: usize = 512 + 16384;
const IN_SLOTS: usize = ((1 << LARGE) - 1) << 6;
const TABLE_SIZE: usize = SLOTS + (64 << LARGE);
// A longer name: 128 bytes for it and its ';'. The last byte of its stand-in is a line end, which is in no name. After all of them, half an entry of zeros.
const LONG_SIZE: usize = 128;
const ZEROS: usize = LONGS * LONG_SIZE;

type Data = [u8; SPAN + TAIL];
type Table = [u8; TABLE_SIZE];
type Long = [u8; ZEROS + 64];

#[inline(always)]
fn load(d: &[u8], at: usize) -> u8x32 {
    u8x32::from_slice(&d[at..at + 32])
}
#[inline(always)]
fn store(v: u8x32, d: &mut [u8], at: usize) {
    v.copy_to_slice(&mut d[at..at + 32])
}
#[inline(always)]
fn word(d: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(d[at..at + 8].try_into().unwrap())
}
#[inline(always)]
fn word32(d: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(d[at..at + 4].try_into().unwrap())
}
/// An accumulator.
#[inline(always)]
fn pair(d: &[u8], at: usize) -> u64x2 {
    u64x2::from_ne_bytes(u8x16::from_slice(&d[at..at + 16]))
}
#[inline(always)]
fn store_pair(v: u64x2, d: &mut [u8], at: usize) {
    v.to_ne_bytes().copy_to_slice(&mut d[at..at + 16])
}
#[inline(always)]
fn none(v: u8x32) -> bool {
    v == u8x32::splat(0)
}
/// A bit for every ';' and every line end.
#[inline(always)]
fn marks(r: u8x32) -> u32 {
    (r.simd_eq(Simd::splat(b';')) | r.simd_eq(Simd::splat(b'\n'))).to_bitmask() as u32
}
#[inline(always)]
fn bits_of(r: u8x32, c: u8) -> u32 {
    r.simd_eq(Simd::splat(c)).to_bitmask() as u32
}
/// The same in an instruction less, but '*', '+', ':' and some control characters count, too. A name that is cut off there has no ';' and is in no slot.
#[inline(always)]
fn marks_or_others(r: u8x32) -> u32 {
    (r & Simd::splat(0xce)).simd_eq(Simd::splat(0x0a)).to_bitmask() as u32
}
/// The first n + 1 bytes, n < 32.
#[inline(always)]
fn first(tab: &Table, v: u8x32, n: u32) -> u8x32 {
    v & load(tab, MASKS + ((n ^ 31) & 63) as usize)
}

/// The first 16 bytes of four names, folded into eight each.
#[inline(always)]
fn fold(a: u8x32, c: u8x32, b: u8x32, d: u8x32) -> u64x4 {
    let x: u64x4 = simd_swizzle!(u64x4::from_ne_bytes(a), u64x4::from_ne_bytes(b), [0, 1, 4, 5]);
    let y: u64x4 = simd_swizzle!(u64x4::from_ne_bytes(c), u64x4::from_ne_bytes(d), [0, 1, 4, 5]);
    simd_swizzle!(x, y, [1, 4, 3, 6]) ^ simd_swizzle!(x, y, [0, 5, 2, 7])
}
/// The lower halves of eight words, in the order of `at`.
#[inline(always)]
fn lower(a: u32x8, b: u32x8) -> u32x8 {
    simd_swizzle!(a, b, [0, 2, 8, 10, 4, 6, 12, 14])
}
#[inline(always)]
fn upper(a: u32x8, b: u32x8) -> u32x8 {
    simd_swizzle!(a, b, [1, 3, 9, 11, 5, 7, 13, 15])
}
/// The last eight bytes of the rows before the places a, c, b, d. Read as floats: that takes one instruction less for two of them.
#[inline(always)]
fn quads(data: &Data, a: usize, c: usize, b: usize, d: usize) -> u32x8 {
    let f = |p: usize| f64::from_bits(word(data, p + LEAD - 8));
    u32x8::from_ne_bytes(f64x4::from_array([f(a), f(c), f(b), f(d)]).to_ne_bytes())
}
/// The same with other loads, for the places a, b, c, d.
#[inline(always)]
fn quads_of_16(data: &Data, a: usize, b: usize, c: usize, d: usize) -> u32x8 {
    let two = |a: usize, b: usize| simd_swizzle!(pair(data, a), pair(data, b), [0, 1, 2, 3]);
    u32x8::from_ne_bytes(simd_swizzle!(two(a, b), two(c, d), [1, 5, 3, 7]).to_ne_bytes())
}
/// Where the offset of lane i stands: 0 2 4 6 1 3 5 7.
#[inline(always)]
const fn at(i: usize) -> usize {
    (i & 1) * 4 + (i >> 1)
}
#[inline(always)]
fn slot(offset: u32) -> usize {
    (offset as usize & IN_SLOTS) + SLOTS
}

#[derive(Clone, Copy)]
struct Total {
    n: u64,
    sum: i64,
    min: i32,
    max: i32,
}
/// What belongs to a table apart from its slots.
struct Names {
    used: Vec<u32>, // by name: its slot
    totals: Vec<Total>,
    nlong: usize,
    bits: u32,
    mul: u32,       // the hash multiplies by this
    moved: bool,
    clashes: u32,  // rounds with a name that wasn't where its hash says, since the last arrangement,
    patience: u32, // and how many are put up with
    wait: i32,     // rounds to go without a surprise before the quick loop is tried again
    waits: i32,
    bad: bool,     // there was a malformed row
    full: bool,
    spare: u64, // written and never read
    p: [usize; 8],
    end: [usize; 8],
}
#[derive(Clone, Copy)]
struct Key {
    key: u8x32,
    e: usize, // the offset of the last byte of the row
}
#[derive(Clone, Copy)]
struct Step {
    key: u8x32,
    p: usize,
    rounds: i32,
}

/// Another place for a name whose first bytes many names share: from all of its bytes.
#[cold]
fn elsewhere(name: &[u8]) -> u32 {
    let h = name.chunks_exact(8).fold(0u64, |h, w| {
        let h = (h ^ u64::from_le_bytes(w.try_into().unwrap())).wrapping_mul(K);
        h ^ (h >> 32)
    });
    h as u32
}
/// Changes nothing, but the first access to a fresh page is now a write. If it were a read, the kernel would map its page of zeros there, and the
/// write that follows would cost a second fault, which also interrupts all other threads.
#[inline(always)]
fn touch(tab: &mut [u8], at: usize) {
    tab[at] |= black_box(0)
}
fn touch_all(tab: &mut [u8]) {
    (0..tab.len()).step_by(PAGE).for_each(|i| touch(tab, i))
}
/// What the hash of a name is made from: its first 16 bytes, folded.
#[inline(always)]
fn mix(k: u8x32) -> u32 {
    let q = u64x4::from_ne_bytes(k);
    let w = q[0] ^ q[1];
    w as u32 ^ ((w >> 32) as u32) << 5
}
#[inline(always)]
fn mask_of(bits: u32) -> u32 {
    ((1 << bits) - 1) << 6
}
/// Accumulators without a row.
fn clear(tab: &mut Table, s: usize) {
    store_pair(u64x2::from_array([0, 0x7fff_ffff_7fff_ffff]), tab, s + 32);
    store_pair(u64x2::from_array([0, 0x7fff_ffff_7fff_ffff]), tab, s + 48);
}
/// The offset of the slot of this key; a new key gets one.
#[inline(never)]
fn find(tab: &mut Table, t: &mut Names, k: u8x32) -> u32 {
    let mask = mask_of(t.bits);
    let x = mix(k).wrapping_mul(t.mul);
    let mut h = (x >> (26 - t.bits)) & mask;
    if t.moved {
        h ^= word32(tab, MOVES + ((x >> 3) as usize & IN_MOVES));
    }
    let mut tries = 1;
    loop {
        let s = slot(h);
        touch(tab, s + 63);
        let key = load(tab, s);
        if none(key ^ k) {
            return h;
        }
        if none(key) {
            if t.used.len() == MAX_NAMES {
                t.full = true;
                return h;
            }
            store(k, tab, s);
            clear(tab, s);
            t.used.push(h);
            t.totals.push(Total { n: 0, sum: 0, min: 9999, max: -9999 });
            return h;
        }
        h = (if tries == 8 { elsewhere(&k.to_array()) } else { h.wrapping_add(64) }) & mask;
        tries += 1;
    }
}
/// Gives the names known by now places without clashes: a name that isn't where its hash says costs far more than another.
#[cold]
#[inline(never)]
fn arrange(tab: &mut Table, t: &mut Names) {
    flush(tab, t); // `moved` changes the form of the sums, which are empty now
    let old: Vec<u8x32> = t.used.iter().map(|&h| load(tab, slot(h))).collect();
    let mixed: Vec<u32> = old.iter().map(|&k| mix(k)).collect();
    t.used.iter().for_each(|&h| store(u8x32::splat(0), tab, slot(h)));
    if old.len() > MANY && t.bits == SMALL {
        t.bits = LARGE;
        touch_all(&mut tab[SLOTS + (64 << SMALL)..]);
    }
    t.moved = old.len() > FEW;
    if t.moved {
        t.mul = MUL;
        spread(tab, &mixed, t.bits);
    } else {
        t.mul = best_factor(&mixed);
    }
    let totals = std::mem::take(&mut t.totals);
    t.used.clear();
    old.iter().for_each(|&k| _ = find(tab, t, k));
    t.totals = totals;
}
/// The factor for the hash that keeps most names apart in the small table, of a hundred.
fn best_factor(mixed: &[u32]) -> u32 {
    let mut taken = vec![0u8; 1 << SMALL];
    let (mut mul, mut best, mut least) = (MUL, MUL, usize::MAX);
    for trial in 1..101 {
        taken[0] = trial;
        let mut clashes = 0;
        for x in mixed {
            let was = std::mem::replace(&mut taken[(x.wrapping_mul(mul) >> (32 - SMALL)) as usize], trial);
            clashes += (was == trial) as usize;
        }
        if clashes < least {
            (least, best) = (clashes, mul);
        }
        if clashes == 0 {
            break;
        }
        mul = mul.wrapping_mul(0x915F_77F5) | 1;
    }
    best
}
/// Fills MOVES: the names that share an entry get a move that takes them all to free slots, the entries with the most names first.
fn spread(tab: &mut Table, mixed: &[u32], bits: u32) {
    let mut entries = vec![Vec::new(); 4096];
    for x in mixed {
        let x = x.wrapping_mul(MUL);
        entries[(x >> 5) as usize & 4095].push(x >> (32 - bits));
    }
    let mut order: Vec<usize> = (0..4096).collect();
    order.sort_by_key(|&e| std::cmp::Reverse(entries[e].len()));
    let mut taken = vec![false; 1 << bits];
    taken[0] = true;
    for e in order {
        // if none fits, 0: then `find` goes on from there
        let by = (0..1 << 12).map(|i| (i * 0x2F35) & ((1 << bits) - 1)).find(|&by| fits(&entries[e], by, &mut taken)).unwrap_or(0);
        tab[MOVES + 4 * e..MOVES + 4 * e + 4].copy_from_slice(&(by << 6).to_le_bytes());
    }
}
/// Takes the slots, if all of them are free.
fn fits(names: &[u32], by: u32, taken: &mut [bool]) -> bool {
    for i in 0..names.len() {
        if std::mem::replace(&mut taken[(names[i] ^ by) as usize], true) {
            names[..i].iter().for_each(|n| taken[(n ^ by) as usize] = false);
            return false;
        }
    }
    true
}

/// The second half of the entry is looked at only for a name that has one, which spares a cache miss: a shorter one has its ';' in the first.
#[inline(always)]
fn differs128(long: &Long, s: usize, v: &[u8x32; 4], n: usize) -> u8x32 {
    let rest = select_unpredictable(n < 64, ZEROS, s + 64);
    (load(long, s) ^ v[0]) | (load(long, s + 32) ^ v[1]) | (load(long, rest) ^ v[2]) | (load(long, rest + 32) ^ v[3])
}
/// The first n + 1 of 128 bytes, n <= 128.
#[inline(always)]
fn first128(tab: &Table, v: &[u8x32; 4], n: usize) -> [u8x32; 4] {
    let m = MASKS128 + ((n ^ 127) & 255);
    [v[0] & load(tab, m), v[1] & load(tab, m + 32), v[2] & load(tab, m + 64), v[3] & load(tab, m + 96)]
}
/// The entry of a longer name that is not where its hash says. A new name gets one.
#[cold]
fn find_long(long: &mut Long, t: &mut Names, v: &[u8x32; 4], n: usize, hash: u64) -> usize {
    let mut i = (hash >> (64 - LONG_BITS)) as usize;
    if n > NAME_MAX || n == 0 || v.iter().any(|v| bits_of(*v, b'\n') != 0) {
        t.bad = true;
        return i;
    }
    if t.nlong == 0 {
        touch_all(long);
    }
    let mut tries = 1;
    loop {
        let s = i * LONG_SIZE;
        if none(differs128(long, s, v, n)) {
            return i;
        }
        if (0..4).all(|j| none(load(long, s + 32 * j))) {
            if t.nlong == LONGS / 2 {
                t.full = true;
                return i;
            }
            t.nlong += 1;
            (0..4).for_each(|j| store(v[j], long, s + 32 * j));
            return i;
        }
        i = if tries == 8 { v.iter().fold(0, |h, v| h * 31 + elsewhere(&v.to_array()) as usize) } else { i + 1 } & (LONGS - 1);
        tries += 1;
    }
}
/// Whether the eight bytes after a ';' begin with a number and a line end.
#[inline(always)]
fn value_ok(w: u64) -> bool {
    let u = if w as u8 == b'-' { w >> 8 } else { w };
    // "0d.d\n" or "dd.d\n" against "00.0\n"
    let x = (if u & 0x1000 == 0 { u << 8 | 0x30 } else { u }) ^ 0x0a_302e_3030;
    (x & 0xff_f0ff_f0f0) | (((x & 0x0f00_0f0f) + 0x0600_0606) & 0x1000_1010) == 0
}
/// A row with a name that the slots have no room for, or that is malformed, its first 32 bytes in r0; with the key that stands in for its name.
#[inline(always)]
fn long_row(data: &Data, tab: &Table, long: &mut Long, t: &mut Names, p: usize, r0: u8x32) -> Key {
    let p = (p & (SPAN - 1)) + LEAD;
    let r = [r0, load(data, p + 32), load(data, p + 64), load(data, p + 96)];
    let lo = bits_of(r[0], b';') as u64 | (bits_of(r[1], b';') as u64) << 32;
    let hi = bits_of(r[2], b';') as u64 | (bits_of(r[3], b';') as u64) << 32;
    let n = if lo != 0 { lo.trailing_zeros() } else { 64 + hi.trailing_zeros() } as usize;
    let w = word(data, p + n + 1);
    let e = n + 3 + ((!w & 0x1010_1000).trailing_zeros() >> 3) as usize;
    // 128: there may be no ';' at all. Such a name would be the same as an entry that is free
    if CHECK && (n == 128 || !value_ok(w)) {
        t.bad = true;
    }
    let v = first128(tab, &r, n);
    // the last word is the end of the name
    let hash = ((word(data, p).wrapping_mul(K) ^ word(data, p + 8)).wrapping_mul(K) ^ word(data, p + n - 8)).wrapping_mul(K);
    let mut i = (hash >> (64 - LONG_BITS)) as usize;
    if !none(differs128(long, i * LONG_SIZE, &v, n)) {
        i = find_long(long, t, &v, n, hash);
    }
    // the stand-in is made here and not kept in the entry, so that nothing has to wait for it
    Key { key: u64x4::from_array([hash, i as u64, 0, (b'\n' as u64) << 56]).to_ne_bytes(), e }
}
/// The key of the row at p and the offset of its end, with every check.
#[inline(never)]
fn key_at(data: &Data, tab: &Table, long: &mut Long, t: &mut Names, p: usize) -> Key {
    let r = load(data, p + LEAD);
    let n = bits_of(r, b';').trailing_zeros();
    let e = bits_of(r, b'\n').trailing_zeros();
    if e == 32 {
        return long_row(data, tab, long, t, p, r);
    }
    if n == 0 || n > e || !value_ok(word(data, p + LEAD + n as usize + 1)) {
        t.bad = true;
        return Key { key: first(tab, r, 0), e: e as usize };
    }
    Key { key: first(tab, r, n), e: e as usize }
}
/// One row, without the vectors. Returns the start of the next.
#[inline(never)]
fn one_row(data: &Data, tab: &mut Table, long: &mut Long, t: &mut Names, p: usize) -> usize {
    let row = key_at(data, tab, long, t, p);
    let h = find(tab, t, row.key);
    let w = word(data, p + row.e + 1 + LEAD - 8).to_le_bytes(); // the last eight bytes of the row
    let digit = |i: usize| w[i] as i32 - 48;
    let mut v = digit(6) + digit(4) * 10;
    let mut negative = w[3] == b'-';
    if w[3] != b'-' && w[3] != b';' {
        v += digit(3) * 100;
        negative = w[2] == b'-';
    }
    v = if negative { -v } else { v };
    let (x, neg) = (BIAS + v, if t.moved { -BIAS - v } else { BIAS - v });
    let a = slot(h) + 32;
    let old = pair(tab, a);
    let low = (old[1] as i32).min(x) as u32;
    let high = ((old[1] >> 32) as i32).min(neg) as u32;
    let sum = if t.moved { x as u64 | 1 << SUM_BITS } else { (x as u64) << 32 | neg as u64 };
    store_pair(u64x2::from_array([old[0] + sum, low as u64 | (high as u64) << 32]), tab, a);
    p + row.e + 1
}
/// The start of the row that ends before p.
fn row_before(data: &Data, p: usize) -> usize {
    let end = (p + LEAD).saturating_sub(1);
    let start = data[..end].iter().rposition(|&c| c == b'\n').map_or(0, |i| i + 1);
    start.saturating_sub(LEAD)
}
/// Some name of the round is not where its hash says, or a row is malformed. The rows are `back` rows before p.
#[cold]
fn lookup(data: &Data, tab: &mut Table, long: &mut Long, t: &mut Names, offs: &mut [u32; 16], p: [usize; 8], back: u32, wrong: u8x32) {
    if !none(wrong) {
        t.bad = true;
    }
    t.clashes += 1;
    let q = p.map(|p| (0..back).fold(p, |r, _| row_before(data, r)));
    // all of them first, so that the processor loads the slots side by side
    let mut todo = 0u32;
    for i in 0..8 {
        let r = load(data, q[i] + LEAD);
        let m = marks(r);
        let key = first(tab, r, m.trailing_zeros() & 31);
        let bad = m & m.wrapping_sub(1) == 0 || !none(key ^ load(tab, slot(offs[at(i)])));
        todo |= (bad as u32) << i;
    }
    while todo != 0 {
        let i = todo.trailing_zeros() as usize;
        todo &= todo - 1;
        let row = key_at(data, tab, long, t, q[i]);
        offs[at(i)] = find(tab, t, row.key);
    }
}

/// Tells the compiler that the way here is rare, so that it keeps this code out of the main loop.
#[cold]
#[inline(never)]
fn rarely(x: i32) -> i32 {
    black_box(x)
}
/// Finds the ends of the name and of the row of a lane, keeps the name, goes to the next row.
#[inline(always)]
fn split(data: &Data, tab: &Table, long: &mut Long, t: &mut Names, p: usize, rounds: i32, d: u8x32, quick: bool) -> Step {
    let r = load(data, p + LEAD);
    let m = if quick { marks_or_others(r) } else { marks(r) };
    let m2 = m & m.wrapping_sub(1);
    if !quick && m2 == 0 {
        // `spare` and black_box: otherwise the compiler puts off what the last lanes have begun, and does it here and in the main path
        t.spare = u64x4::from_ne_bytes(d)[0];
        let row = long_row(data, tab, long, t, p, r);
        return Step { key: row.key, p: black_box(p + row.e + 1) & (SPAN - 1), rounds: rarely(rounds) - (row.e >> 5) as i32 };
    }
    Step { key: first(tab, r, m.trailing_zeros()), p: (p + m2.trailing_zeros() as usize + 1) & (SPAN - 1), rounds }
}
/// The offset of the slot of lane i. An atomic, so that the compiler reads it from memory, and does not take it out of a vector.
#[inline(always)]
fn slot_of(offs: &[AtomicU32], i: usize) -> usize {
    slot(offs[at(i)].load(Relaxed))
}
/// To two accumulators at once. s has zeros where low has numbers, and low the highest ones where s has a sum: then one minimum does for both.
#[inline(always)]
fn add2(tab: &mut Table, offs: &[AtomicU32], s: u64x4, low: u64x4, i: usize) {
    let (a, b) = (slot_of(offs, i) + 32, slot_of(offs, i + 1) + 48);
    let old: u64x4 = simd_swizzle!(pair(tab, a), pair(tab, b), [0, 1, 2, 3]);
    let new = i32x8::from_ne_bytes((old + s).to_ne_bytes()).simd_min(i32x8::from_ne_bytes(low.to_ne_bytes()));
    let new = u64x4::from_ne_bytes(new.to_ne_bytes());
    store_pair(simd_swizzle!(new, [0, 1]), tab, a);
    store_pair(simd_swizzle!(new, [2, 3]), tab, b);
}
/// The same for a table that is not `moved`: v is both, and the minimum is blended in.
#[inline(always)]
fn add2_few(tab: &mut Table, offs: &[AtomicU32], v: i32x8, i: usize) {
    let (a, b) = (slot_of(offs, i) + 32, slot_of(offs, i + 1) + 48);
    let old: u64x4 = simd_swizzle!(pair(tab, a), pair(tab, b), [0, 1, 2, 3]);
    let sum = old + u64x4::from_ne_bytes(v.to_ne_bytes());
    let low = u64x4::from_ne_bytes(i32x8::from_ne_bytes(old.to_ne_bytes()).simd_min(v).to_ne_bytes());
    let new = simd_swizzle!(sum, low, [0, 5, 2, 7]);
    store_pair(simd_swizzle!(new, [0, 1]), tab, a);
    store_pair(simd_swizzle!(new, [2, 3]), tab, b);
}
#[inline(always)]
fn add(tab: &mut Table, offs: &[AtomicU32], v: i32x8, moved: bool) {
    let q = |v: i32x8| u64x4::from_ne_bytes(v.to_ne_bytes());
    if !moved {
        let (x, neg) = (v, i32x8::splat(2 * BIAS) - v);
        let low = simd_swizzle!(x, neg, [0, 8, 1, 9, 4, 12, 5, 13]);
        add2_few(tab, offs, simd_swizzle!(low, [1, 0, 0, 1, 5, 4, 4, 5]), 0);
        add2_few(tab, offs, simd_swizzle!(low, [3, 2, 2, 3, 7, 6, 6, 7]), 2);
        let high = simd_swizzle!(x, neg, [2, 10, 3, 11, 6, 14, 7, 15]);
        add2_few(tab, offs, simd_swizzle!(high, [1, 0, 0, 1, 5, 4, 4, 5]), 4);
        add2_few(tab, offs, simd_swizzle!(high, [3, 2, 2, 3, 7, 6, 6, 7]), 6);
        return;
    }
    let n = -v;
    let one = i32x8::splat(1 << (SUM_BITS - 32));
    let (s1, s2) = (q(simd_swizzle!(v, one, [0, 8, 1, 9, 4, 12, 5, 13])), q(simd_swizzle!(v, one, [2, 10, 3, 11, 6, 14, 7, 15])));
    let (m1, m2) = (q(simd_swizzle!(v, n, [0, 8, 1, 9, 4, 12, 5, 13])), q(simd_swizzle!(v, n, [2, 10, 3, 11, 6, 14, 7, 15])));
    let (zero, most) = (u64x4::splat(0), u64x4::splat(0x7fff_ffff_7fff_ffff));
    add2(tab, offs, simd_swizzle!(s1, zero, [0, 4, 2, 6]), simd_swizzle!(m1, most, [4, 0, 6, 2]), 0);
    add2(tab, offs, simd_swizzle!(s1, zero, [1, 4, 3, 6]), simd_swizzle!(m1, most, [4, 1, 6, 3]), 2);
    add2(tab, offs, simd_swizzle!(s2, zero, [0, 4, 2, 6]), simd_swizzle!(m2, most, [4, 0, 6, 2]), 4);
    add2(tab, offs, simd_swizzle!(s2, zero, [1, 4, 3, 6]), simd_swizzle!(m2, most, [4, 1, 6, 3]), 6);
}
/// The name of lane i against that of its slot.
#[inline(always)]
fn differs(tab: &Table, offs: &[AtomicU32], k: u8x32, i: usize) -> u8x32 {
    k ^ load(tab, slot_of(offs, i))
}
/// Products of the halves of eight numbers, added.
#[inline(always)]
fn madd(a: i16x16, b: i16x16) -> i32x8 {
    let p: Simd<i32, 16> = a.cast::<i32>() * b.cast::<i32>();
    simd_swizzle!(p, [0, 2, 4, 6, 8, 10, 12, 14]) + simd_swizzle!(p, [1, 3, 5, 7, 9, 11, 13, 15])
}
/// The temperatures + BIAS, from the last eight bytes of the rows: hi = c2 '.' c4 '\n', and lo = .. .. c0 c1, where c1 is a digit, or '-'
/// (then c0 is ';'), or ';' (then c0 belongs to the name). The second is zero if all eight are numbers after a ';'.
#[inline(always)]
fn numbers(lo: u32x8, hi: u32x8) -> (i32x8, u8x32) {
    let n = u32x8::splat;
    let words = |v: u32x8| i16x16::from_ne_bytes(v.to_ne_bytes());
    let digits = hi ^ n(0x0a30_2e30); // digits become 0 to 9, '.' and '\n' become 0
    let c1 = lo ^ n(0x3000_0000);
    let two = c1.simd_le(n(0x09ff_ffff)); // c1 is a digit
    let before = two.select(lo << n(8), lo) >> n(16); // the two bytes before the digits
    let minus = before.simd_eq(n(0x2d3b)); // ';' '-'
    // bytes: c1 c2 0 c4. In 16 bits c1 * 2561 is (c1 * 10 + c2) * 256 + c1; then madd, and c1 leaves with the shift
    let all = digits << n(8) | two.select(c1 >> n(24), n(0));
    let pairs = words(all) * words(n(0x0001_0a01));
    let weights = minus.select(n(0xffff_fff6), n(0x0001_000a)); // 10 and 1, or -10 and -1
    let v = (madd(pairs, words(weights)) + i32x8::splat(BIAS * 256 + 128)) >> i32x8::splat(8);
    let mut wrong = u8x32::splat(0);
    if CHECK {
        let plus = before >> n(8) ^ n(b';' as u32);
        wrong = digits.to_ne_bytes().saturating_sub(n(0x0009_0009).to_ne_bytes()) | minus.select(n(0), plus).to_ne_bytes();
    }
    (v, wrong)
}

/// The way out of the quick loop. That it takes all this, for nothing, keeps the compiler from putting off the work on the next rows past it.
#[cold]
#[inline(never)]
fn surprise(t: &mut Names, steps: [Step; 8], offs: &[u32; 16]) {
    t.spare = black_box(steps)[0].p as u64 + black_box(offs)[0] as u64;
}
/// Rounds of eight rows, one per lane; every lane has at least ROW * rounds bytes left.
/// quick: without a branch for long rows, and it ends at a row that is malformed or whose name isn't in its slot. Returns how many rounds are left. With a
/// name of up to 26 bytes the end of the row is among the first 33, so if it isn't among the 32 it is the next. For a longer name the check fails.
#[inline(always)]
fn rounds_of_eight(data: &Data, tab: &mut Table, long: &mut Long, t: &mut Names, start: i32, moved: bool, quick: bool) -> i32 {
    let (shift, mask, mul) = (u32x8::splat((26 - t.bits) & 31), u32x8::splat(mask_of(t.bits)), u32x8::splat(t.mul));
    let mut offs = [0u32; 16];
    let zero = u8x32::splat(0);
    let mut s0 = split(data, tab, long, t, t.p[0] & (SPAN - 1), start, zero, quick);
    let mut s1 = split(data, tab, long, t, t.p[1] & (SPAN - 1), s0.rounds, zero, quick);
    let mut s2 = split(data, tab, long, t, t.p[2] & (SPAN - 1), s1.rounds, zero, quick);
    let mut s3 = split(data, tab, long, t, t.p[3] & (SPAN - 1), s2.rounds, zero, quick);
    let mut s4 = split(data, tab, long, t, t.p[4] & (SPAN - 1), s3.rounds, zero, quick);
    let mut s5 = split(data, tab, long, t, t.p[5] & (SPAN - 1), s4.rounds, zero, quick);
    let mut s6 = split(data, tab, long, t, t.p[6] & (SPAN - 1), s5.rounds, zero, quick);
    let mut s7 = split(data, tab, long, t, t.p[7] & (SPAN - 1), s6.rounds, zero, quick);
    let mut rounds = s7.rounds;
    loop {
        // the hash of the names, as the offsets of their slots
        let n0 = u32x8::from_ne_bytes(fold(s0.key, s2.key, s1.key, s3.key).to_ne_bytes());
        let n1 = u32x8::from_ne_bytes(fold(s4.key, s6.key, s5.key, s7.key).to_ne_bytes());
        let h = (lower(n0, n1) ^ upper(n0, n1) << u32x8::splat(5)) * mul;
        offs[..8].copy_from_slice(&((h >> shift) & mask).to_array());
        if moved {
            offs[8..].copy_from_slice(&(h >> u32x8::splat(3)).to_array());
            let o = AtomicU32::from_mut_slice(&mut offs);
            for i in 0..8 {
                let by = word32(tab, MOVES + (o[8 + i].load(Relaxed) as usize & IN_MOVES));
                o[i].store(o[i].load(Relaxed) ^ by, Relaxed);
            }
        }

        let (a, b) = if moved {
            (quads(data, s0.p, s2.p, s1.p, s3.p), quads(data, s4.p, s6.p, s5.p, s7.p))
        } else {
            (quads_of_16(data, s0.p, s1.p, s2.p, s3.p), quads_of_16(data, s4.p, s5.p, s6.p, s7.p))
        };
        let (x, wrong) = numbers(lower(a, b), upper(a, b));

        rounds -= 1;
        if rounds <= 0 {
            let o = AtomicU32::from_mut_slice(&mut offs);
            let d = differs(tab, o, s0.key, 0) | differs(tab, o, s1.key, 1) | differs(tab, o, s2.key, 2) | differs(tab, o, s3.key, 3);
            let d = d | differs(tab, o, s4.key, 4) | differs(tab, o, s5.key, 5) | differs(tab, o, s6.key, 6) | differs(tab, o, s7.key, 7) | wrong;
            let p = [s0.p, s1.p, s2.p, s3.p, s4.p, s5.p, s6.p, s7.p];
            if !none(d) {
                if quick {
                    return 1;
                }
                lookup(data, tab, long, t, &mut offs, p, 1, wrong);
            }
            add(tab, AtomicU32::from_mut_slice(&mut offs), x, moved);
            t.p = p;
            return 0;
        }
        let o = AtomicU32::from_mut_slice(&mut offs);
        let d = wrong | differs(tab, o, s0.key, 0);
        s0 = split(data, tab, long, t, s0.p, rounds, d, quick);
        let d = d | differs(tab, o, s1.key, 1);
        s1 = split(data, tab, long, t, s1.p, s0.rounds, d, quick);
        let d = d | differs(tab, o, s2.key, 2);
        s2 = split(data, tab, long, t, s2.p, s1.rounds, d, quick);
        let d = d | differs(tab, o, s3.key, 3);
        s3 = split(data, tab, long, t, s3.p, s2.rounds, d, quick);
        let d = d | differs(tab, o, s4.key, 4);
        s4 = split(data, tab, long, t, s4.p, s3.rounds, d, quick);
        let d = d | differs(tab, o, s5.key, 5);
        s5 = split(data, tab, long, t, s5.p, s4.rounds, d, quick);
        let d = d | differs(tab, o, s6.key, 6);
        s6 = split(data, tab, long, t, s6.p, s5.rounds, d, quick);
        let d = d | differs(tab, o, s7.key, 7);
        s7 = split(data, tab, long, t, s7.p, s6.rounds, d, quick);
        rounds = s7.rounds;
        if !none(d) {
            if quick {
                surprise(t, [s0, s1, s2, s3, s4, s5, s6, s7], &offs);
                return rounds + 1;
            }
            lookup(data, tab, long, t, &mut offs, [s0.p, s1.p, s2.p, s3.p, s4.p, s5.p, s6.p, s7.p], 2, wrong);
        }
        add(tab, AtomicU32::from_mut_slice(&mut offs), x, moved);
    }
}
#[inline(never)]
fn run(data: &Data, tab: &mut Table, long: &mut Long, t: &mut Names, rounds: i32) {
    if t.moved {
        rounds_of_eight(data, tab, long, t, rounds, true, false);
    } else {
        rounds_of_eight(data, tab, long, t, rounds, false, false);
    }
}
#[inline(never)]
fn run_quick(data: &Data, tab: &mut Table, long: &mut Long, t: &mut Names, rounds: i32) -> i32 {
    rounds_of_eight(data, tab, long, t, rounds, false, true)
}
/// The start of the row that is n rows after the one at p.
fn skip(data: &Data, mut p: usize, mut n: u32) -> usize {
    while n > 0 {
        let mut m = bits_of(load(data, p + LEAD), b'\n');
        let here = m.count_ones();
        if here >= n {
            (1..n).for_each(|_| m &= m - 1);
            return p + m.trailing_zeros() as usize + 1;
        }
        n -= here;
        p += 32;
    }
    p
}
/// The first row that starts at p or later, or `to`.
fn row_after(data: &Data, p: usize, to: usize) -> usize {
    (p..to).find(|&p| data[p + LEAD - 1] == b'\n').unwrap_or(to)
}
/// All rows that start in from..to. There is a '\n' before `from`, and the last row ends before SPAN.
#[inline(never)]
fn scan(data: &Data, tab: &mut Table, long: &mut Long, t: &mut Names, from: usize, to: usize) {
    let mut next = from;
    let mut more = true;
    t.p = [to; 8];
    t.end = [to; 8];
    while more && !t.bad && !t.full {
        for i in 0..8 {
            // no round takes more than ROW bytes of a lane, except for long rows, which it counts
            while more && t.p[i] + ROW > t.end[i] {
                while t.p[i] < t.end[i] && !t.bad {
                    t.p[i] = one_row(data, tab, long, t, t.p[i]);
                }
                if t.bad {
                    return;
                }
                if next < to {
                    t.p[i] = row_after(data, next, to);
                    next = if to - next > PIECE + PIECE / 2 { next + PIECE } else { to };
                    t.end[i] = next;
                    continue;
                }
                // nothing new: take half of the longest lane
                let (longest, j) = (0..8).map(|l| (t.end[l].saturating_sub(t.p[l]), l)).max().unwrap();
                if longest < 1024 {
                    more = false;
                } else {
                    t.p[i] = row_after(data, t.p[j] + longest / 2, t.end[j]);
                    t.end[i] = t.end[j];
                    t.end[j] = t.p[i];
                    if t.p[i] == t.end[i] {
                        // no row begins within 512 bytes
                        t.bad = true;
                        return;
                    }
                }
            }
        }
        if more {
            let least = (0..8).map(|i| t.end[i] - t.p[i]).min().unwrap();
            if t.wait <= 0 && !t.moved {
                let rounds = (least / ROW).min(QUICK_ROUNDS) as i32;
                let left = run_quick(data, tab, long, t, rounds);
                if left > 0 {
                    // the rows after those are for the other loop
                    t.p = t.p.map(|p| skip(data, p, (rounds - left) as u32));
                    t.waits = t.waits.saturating_mul(2);
                    t.wait = t.waits;
                }
                continue;
            }
            let (rounds, clashes) = ((least / 32) as i32, t.clashes);
            run(data, tab, long, t, rounds);
            t.wait = if t.clashes == clashes { t.wait.saturating_sub(rounds) } else { t.waits };
            if t.clashes > t.patience && !t.full {
                arrange(tab, t);
                t.clashes = 0;
                t.patience *= 2;
            }
        }
    }
    for i in 0..8 {
        while t.p[i] < t.end[i] && !t.bad && !t.full {
            t.p[i] = one_row(data, tab, long, t, t.p[i]);
        }
    }
}
/// Moves the sums to the totals, before one can run over. With n rows and x the sum of their t + 1000, a sum is x * 2^32 + 2000 * n - x:
/// divided by 2^32 - 1 that gives x, and 2000 * n as the rest, as long as both are smaller, for 2.1 million rows. That form takes fewer instructions,
/// but with many names it costs more to come by here so often: a `moved` table has the count above the sum, good for a hundred million rows.
fn flush(tab: &mut Table, t: &mut Names) {
    const D: u64 = u32::MAX as u64;
    for (&h, total) in t.used.iter().zip(&mut t.totals) {
        for j in [32, 48] {
            let a = pair(tab, slot(h) + j);
            if a[0] == 0 {
                continue;
            }
            let (x, n) = if t.moved { (a[0] & ((1 << SUM_BITS) - 1), a[0] >> SUM_BITS) } else { (a[0] / D, a[0] % D / (2 * BIAS as u64)) };
            total.n += n;
            total.sum += x as i64 - n as i64 * BIAS as i64;
            total.min = total.min.min(a[1] as i32 - BIAS);
            total.max = total.max.max(if t.moved { -BIAS } else { BIAS } - (a[1] >> 32) as i32);
        }
        clear(tab, slot(h));
    }
}

struct Input {
    file: File,
    size: usize,
    next: AtomicU64,
}
/// The names, one after another, with the end of each, and its total.
type Found = (Vec<u8>, Vec<(usize, Total)>);

fn malformed(text: &str) -> Error {
    Error::new(ErrorKind::InvalidData, text)
}
/// Takes units of the file until none is left, and returns the names that it found, with their totals.
fn work(input: &Input) -> Result<Found, Error> {
    // large zeroed blocks cost nothing until they are touched
    let mut table = vec![0u8; TABLE_SIZE + 64];
    let start = table.as_ptr().align_offset(64); // the slots in cache lines
    let tab: &mut Table = (&mut table[start..start + TABLE_SIZE]).try_into().unwrap();
    let mut long = vec![0u8; ZEROS + 64];
    let long: &mut Long = (&mut long[..]).try_into().unwrap();
    let mut buffer = vec![0u8; PAGE + SPAN + TAIL];
    let start = buffer.as_ptr().align_offset(PAGE); // the same place in a page as in the file
    let buffer: &mut Data = (&mut buffer[start..start + SPAN + TAIL]).try_into().unwrap();
    touch_all(&mut tab[..SLOTS + (64 << SMALL)]);
    tab[MASKS..MASKS + 32].fill(0xff);
    tab[MASKS128..MASKS128 + 128].fill(0xff);
    tab[SLOTS..SLOTS + 32].fill(0xff);
    let mut t = Names {
        used: Vec::new(),
        totals: Vec::new(),
        nlong: 0,
        bits: SMALL,
        mul: MUL,
        moved: false,
        clashes: 0,
        patience: PATIENCE,
        wait: CALM,
        waits: CALM,
        bad: false,
        full: false,
        spare: 0,
        p: [0; 8],
        end: [0; 8],
    };
    let mut done = 0;
    loop {
        let from = input.next.fetch_add(UNIT as u64, Relaxed) as usize;
        if from >= input.size {
            break;
        }
        let last = (from + UNIT).min(input.size);
        for from in (from..last).step_by(WINDOW) {
            let to = (from + WINDOW).min(last);
            // the rows that start in from..to, and what is before and after
            let lead = if from > 0 { 64 } else { 0 };
            let want = lead + to - from + 256;
            let mut n = 0;
            while n < want {
                match input.file.read_at(&mut buffer[PAGE - lead + n..PAGE - lead + want], (from - lead + n) as u64) {
                    Ok(0) => break,
                    Ok(k) => n += k,
                    Err(e) if e.kind() == ErrorKind::Interrupted => {}
                    Err(e) => return Err(e),
                }
            }
            if n < lead + to - from {
                return Err(ErrorKind::UnexpectedEof.into()); // the file shrank
            }
            if from == 0 {
                buffer[PAGE - 1] = b'\n';
            }
            if n < want {
                // the end of the file: if the last row lacks its line end, it gets one
                let rest = &mut buffer[PAGE - lead + n - 1..PAGE - lead + want];
                let lacks = rest[0] != b'\n';
                rest[1..].fill(0);
                if lacks {
                    rest[1] = b'\n';
                }
            }
            scan(buffer, tab, long, &mut t, PAGE - LEAD, PAGE - LEAD + to - from);
            if t.bad {
                return Err(malformed("malformed row"));
            }
            if t.full {
                return Err(malformed("too many names"));
            }
        }
        done += UNIT;
        if done >= if t.moved { FLUSH_MOVED } else { FLUSH } {
            flush(tab, &mut t);
            done = 0;
        }
    }
    flush(tab, &mut t);
    let mut found: Found = (Vec::with_capacity(t.used.len() * 16), Vec::with_capacity(t.used.len()));
    for (&h, &total) in t.used.iter().zip(&t.totals) {
        let s = slot(h);
        let name = if tab[s + 31] != 0 { &long[word(tab, s + 8) as usize * LONG_SIZE..][..128] } else { &tab[s..s + 32] };
        found.0.extend_from_slice(&name[..name.iter().position(|&c| c == b';').unwrap()]);
        found.1.push((found.0.len(), total));
    }
    Ok(found)
}

/// By UTF-16 units, as Java orders strings: what UTF-8 starts with 0xF0 and more comes before 0xEE and 0xEF.
fn java_order(a: &[u8], b: &[u8]) -> std::cmp::Ordering {
    let rank = |c: &u8| if *c == 0xEE || *c == 0xEF { *c as u32 + 0x20 } else { *c as u32 };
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
fn solve(path: &std::ffi::OsStr) -> Result<(), Error> {
    let file = File::open(path)?;
    let size = file.metadata()?.len() as usize;
    let input = Input { file, size, next: AtomicU64::new(0) };
    // as many threads as processors this process may use, but not more than there are units
    let threads = THREADS.map_or_else(|| std::thread::available_parallelism().map_or(1, |n| n.get()), |name| std::env::var(name).unwrap().parse().unwrap());
    let threads = threads.min(size / UNIT + 1);
    let mut all = Vec::new();
    std::thread::scope(|s| {
        let others: Vec<_> = (1..threads).map(|_| s.spawn(|| work(&input))).collect();
        let own = work(&input);
        for found in others.into_iter().map(|t| t.join().unwrap()).chain([own]) {
            all.push(found?);
        }
        Ok::<(), Error>(())
    })?;
    // The threads' names joined, through a table of their hashes, and then sorted: each name only once.
    let most: usize = all.iter().map(|f| f.1.len()).sum();
    let mut places = vec![0u32; (2 * most).next_power_of_two().max(1024)]; // the number of a row, plus one
    let last = places.len() - 1;
    let mut rows: Vec<(&[u8], Total)> = Vec::with_capacity(most);
    for (names, totals) in &all {
        let mut start = 0;
        for &(end, t) in totals {
            let name = &names[start..end];
            start = end;
            let h = name.iter().fold(name.len() as u32, |h, &c| (h ^ c as u32).wrapping_mul(MUL));
            let mut h = (h ^ h >> 15) as usize;
            loop {
                let place = &mut places[h & last];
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
                h += 1;
            }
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
    std::io::stdout().write_all(&out)
}
const THREADS: Option<&str> = option_env!("THREADS_FROM"); // for tests: a build that takes the number of threads from this variable

fn main() {
    let Some(path) = std::env::args_os().nth(1) else {
        eprintln!("usage: rows_safe FILE");
        std::process::exit(1)
    };
    if let Err(e) = solve(&path) {
        eprintln!("{}: {e}", path.to_string_lossy());
        std::process::exit(if e.kind() == ErrorKind::InvalidData { 2 } else { 1 })
    }
}
