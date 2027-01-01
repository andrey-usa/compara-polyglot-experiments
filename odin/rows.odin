// One Billion Row Challenge: lowest, mean and highest temperature of every station.
// usage: rows FILE        build: odin build rows.odin -file -o:speed -microarch:native -no-bounds-check -disable-assert -reloc-mode:static -extra-linker-flags:-no-pie
//                         (needs AVX2 and BMI)
// The input has to follow the rules of the challenge: a malformed row is not noticed and gives a wrong result.
//
// The design of c/rows.c. Eight cursors ("lanes") walk through eight pieces of the input, and every round takes one row from each: their names are
// hashed, their numbers read and their sums updated in one go, with AVX2. The stages of neighbouring rounds overlap, so that a value has arrived by
// the time it is needed. There are two ways to get at the file, and the program tries both and keeps the faster: copying it into a small buffer
// wins on AMD, mapping it on Intel.
package rows

import "base:intrinsics"
import "core:math"
import "core:os"
import "core:simd"
import "core:simd/x86"
import "core:slice"
import "core:strings"
import "core:sys/linux"
import "core:thread"
import "core:time"

V :: #simd[32]u8
D :: #simd[8]u32
I :: #simd[8]i32
Q :: #simd[4]u64
X :: #simd[2]u64
Bytes :: [^]u8

SMALL :: 17 // log2 of the slots at first,
LARGE :: 20 // and once there are more than
MANY :: 1500 // so many names: fewer clashes
LONG_BITS :: 14
LONGS :: 1 << LONG_BITS
MAX_NAMES :: 40000
UNIT :: 8 << 20 // what a thread takes from the file at a time,
WINDOW :: 1 << 20 // and what it copies of that at a time
HUGE :: 2 << 20
AHEAD :: 384 // how far to prefetch in a mapped file: the table's cache misses make the processor's own prefetching lose its way
PIECE :: 70000 // what a lane gets at a time; no power of two, or the lanes would compete for the same cache sets
SUM_BITS :: 36
BIAS :: 1000 // keeps the sums above zero
MUL :: 0x9E3779B1
K :: 0x9E3779B97F4A7C15

Acc :: struct {
	sum: u64, // count << 36 | sum of (t + 1000)
	min: i32, // lowest of t + 1000 and of -(t + 1000)
	neg: i32,
}
Slot :: struct #align (64) {
	key: [32]u8, // a name of up to 27 bytes, or the stand-in of a longer one
	acc: [2]Acc, // lanes 0, 2, 4, 6 use the first and 1, 3, 5, 7 the second, so two rows of one station can be added at once
}
Long :: struct {
	name: [128]u8,
	key:  [32]u8,
}
Total :: struct {
	n:        u64,
	sum:      i64,
	min, max: i32,
}
Table :: struct {
	base:   Bytes,
	long:   [^]Long,
	n:      u32,
	nlong:  u32,
	bits:   u32,
	used:   [^]u32,
	totals: [^]Total,
	old:    [^]Slot, // room for growing
	p, end: [8]Bytes,
}

@(rodata, align = 64)
FIRST := [64]u8{0 ..< 32 = 0xff, 32 ..< 64 = 0} // FIRST + 32 - n keeps the first n of 32 bytes
@(rodata, align = 64)
FIRST128 := [256]u8{0 ..< 128 = 0xff, 128 ..< 256 = 0}

// Has the value computed here, not where it is used: the compiler would let it wait in memory.
hold_int :: asm(x: int) -> (r: int) [x -> r, #volatile] {}
hold_bytes :: asm(x: Bytes) -> (r: Bytes) [x -> r, #volatile] {}
hold_vector :: asm(x: V) -> (r: V) [x -> r, #volatile] {}

fail :: proc "contextless" (why: string) -> ! {
	linux.write(2, transmute([]u8)why)
	linux.write(2, {'\n'})
	linux.exit_group(1)
}
mmap :: proc "contextless" (at: Bytes, n: int, prot: linux.Mem_Protection, flags: linux.Map_Flags, fd := linux.Fd(-1), offset := 0) -> Bytes {
	m, err := linux.mmap(uintptr(at), uint(n), prot, flags, fd, i64(offset))
	if err != nil do fail("mmap")
	return Bytes(m)
}
// Zeroed memory that starts at a multiple of 2 MB, `lead` bytes after the start of the mapping at least.
reserve :: proc "contextless" (n: int, lead := 0) -> Bytes {
	m := mmap(nil, n + lead + HUGE, {.READ, .WRITE}, {.PRIVATE, .ANONYMOUS})
	return m[-(int(uintptr(m)) + lead) & (HUGE - 1) + lead:]
}

load :: #force_inline proc "contextless" (p: Bytes) -> V {return intrinsics.unaligned_load((^V)(p))}
word :: #force_inline proc "contextless" (p: Bytes) -> u64 {return intrinsics.unaligned_load((^u64)(p))}
double :: #force_inline proc "contextless" (p: Bytes) -> f64 {return intrinsics.unaligned_load((^f64)(p))}
none :: #force_inline proc "contextless" (x: V) -> bool {return simd.reduce_or(transmute(Q)x) == 0}
@(enable_target_feature = "avx2,bmi")
pick :: #force_inline proc "contextless" (table, x: V) -> V {
	return transmute(V)x86._mm256_shuffle_epi8(transmute(x86.__m256i)table, transmute(x86.__m256i)x)
}
left :: #force_inline proc "contextless" (t: ^Table, i: int) -> int {return int(uintptr(t.end[i])) - int(uintptr(t.p[i]))}
before :: #force_inline proc "contextless" (a, b: Bytes) -> bool {return uintptr(a) < uintptr(b)}

// A bit for the ';' of the row and one for its end, if they are among these 32 bytes.
@(enable_target_feature = "avx2,bmi")
ends :: #force_inline proc "contextless" (x: V) -> u32 {
	T :: V{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '\n', ';', 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '\n', ';', 0, 0, 0, 0}
	return transmute(u32)simd.extract_msbs(simd.lanes_eq(pick(T, x), x))
}
// The first n bytes; table: FIRST + 32.
keep :: #force_inline proc "contextless" (x: V, table: Bytes, n: u32) -> V {
	return simd.bit_and(x, load(table[hold_int(-int(n)):])) // held, else a subtraction that needs one more register
}
first :: #force_inline proc "contextless" (x: V, n: u32) -> V {return keep(x, Bytes(&FIRST[32]), n)}
ctz :: #force_inline proc "contextless" (x: $T) -> T {return intrinsics.count_trailing_zeros(x)}
// The first 16 bytes of four names, folded into eight each.
fold :: #force_inline proc "contextless" (a, c, b, d: V) -> Q {
	x := simd.shuffle(transmute(Q)a, transmute(Q)b, 0, 1, 4, 5)
	y := simd.shuffle(transmute(Q)c, transmute(Q)d, 0, 1, 4, 5)
	return simd.bit_xor(simd.shuffle(x, y, 0, 4, 2, 6), simd.shuffle(x, y, 1, 5, 3, 7))
}
quads :: #force_inline proc "contextless" (a, c, b, d: Bytes) -> Q { // as floats: that takes one instruction less for two words
	x, y := #simd[2]f64{double(a), double(c)}, #simd[2]f64{double(b), double(d)}
	return transmute(Q)simd.shuffle(x, y, 0, 1, 2, 3)
}
// The lower and the upper halves of the eight words, in the order of AT.
lower :: #force_inline proc "contextless" (a, b: Q) -> D {return simd.shuffle(transmute(D)a, transmute(D)b, 0, 2, 8, 10, 4, 6, 12, 14)}
upper :: #force_inline proc "contextless" (a, b: Q) -> D {return simd.shuffle(transmute(D)a, transmute(D)b, 1, 3, 9, 11, 5, 7, 13, 15)}
// Where lane i stands in the vectors.
@(rodata)
AT := [8]int{0, 4, 1, 5, 2, 6, 3, 7}

// Another place for a name whose first bytes many names share: from all of its bytes.
@(cold)
elsewhere :: #force_no_inline proc "contextless" (words: []u64) -> u32 {
	h: u64
	for w in words {
		h = (h ~ w) * K
		h ~= h >> 32
	}
	return u32(h)
}
slot :: #force_inline proc "contextless" (t: ^Table, h: u32) -> ^Slot {return (^Slot)(t.base[h:])}

// The offset of the slot of this key; a new key gets one.
find :: #force_no_inline proc "contextless" (t: ^Table, k: V) -> u32 {
	q := transmute([4]u64)k
	w := q[0] ~ q[1]
	mask := (u32(1) << t.bits - 1) << 6
	h := ((u32(w) ~ u32(w >> 32) << 5) * MUL >> (26 - t.bits)) & mask
	for tries := 1;; tries += 1 {
		s := slot(t, h)
		key := transmute(V)s.key
		if none(simd.bit_xor(key, k)) do return h
		if none(key) {
			if t.n == MAX_NAMES do fail("too many names")
			s.key = transmute([32]u8)k
			s.acc = Acc{0, max(i32), max(i32)}
			t.used[t.n] = h
			t.totals[t.n] = {0, 0, 9999, -9999}
			t.n += 1
			return h
		}
		h = (tries == 8 ? elsewhere(q[:]) : h + 64) & mask
	}
}
grow :: #force_no_inline proc "contextless" (t: ^Table) {
	n := t.n
	for i in 0 ..< n {
		s := slot(t, t.used[i])
		t.old[i] = s^
		s^ = {}
	}
	t.bits = LARGE
	t.n = 0
	for i in 0 ..< n {
		total := t.totals[i] // find() sets it anew
		slot(t, find(t, transmute(V)t.old[i].key)).acc = t.old[i].acc
		t.totals[i] = total
	}
}
@(cold)
new_long :: #force_no_inline proc "contextless" (t: ^Table, i: u32, p: Bytes, n: int, hash: u64) {
	t.nlong += 1
	if t.nlong == LONGS do fail("too many names")
	s := &t.long[i]
	intrinsics.mem_copy_non_overlapping(&s.name, p, n)
	(^u64)(&s.key[0])^ = hash
	(^u32)(&s.key[8])^ = i
	s.key[31] = 1
}
// A row of more than 32 bytes, its first in r. Returns the key that stands in for its name and the offset of its last byte.
@(enable_target_feature = "avx2,bmi")
long_row :: #force_inline proc "contextless" (t: ^Table, p: Bytes, r: V) -> (V, int) {
	v := [4]V{r, load(p[32:]), load(p[64:]), load(p[96:])}
	lo := u64(ends(v[0])) | u64(ends(v[1])) << 32
	hi := u64(ends(v[2])) | u64(ends(v[3])) << 32
	n := int(ctz(lo) + ctz(hi) & -u64(lo == 0)) // ctz(0) is 64
	e := n + 3 + int(ctz(~u32(word(p[n + 1:])) & 0x10101000) >> 3)
	m := Bytes(&FIRST128[128])[-n:]
	#unroll for j in 0 ..< 4 do v[j] = simd.bit_and(v[j], load(m[32 * j:]))
	hash := ((word(p) * K ~ word(p[8:])) * K ~ word(p[n - 8:])) * K
	i := u32(hash >> (64 - LONG_BITS))
	for tries := 1;; tries += 1 {
		s := &t.long[i]
		x: V
		#unroll for j in 0 ..< 4 do x = simd.bit_or(x, simd.bit_xor(load(Bytes(&s.name)[32 * j:]), v[j]))
		if intrinsics.expect(!none(x), false) {
			if s.key[31] != 0 {
				w := transmute([16]u64)v
				i = (tries == 8 ? elsewhere(w[:]) : i + 1) & (LONGS - 1)
				continue
			}
			new_long(t, i, p, n, hash)
		}
		return load(Bytes(&s.key)), e
	}
}
@(enable_target_feature = "avx2,bmi")
key_at :: #force_no_inline proc "contextless" (t: ^Table, p: Bytes) -> (V, int) {
	r := load(p)
	m := ends(r)
	if m & (m - 1) == 0 do return long_row(t, p, r)
	return first(r, ctz(m)), int(ctz(m & (m - 1)))
}
// One row, without the vectors. Returns the start of the next.
@(enable_target_feature = "avx2,bmi")
one_row :: #force_no_inline proc "contextless" (t: ^Table, start: Bytes) -> Bytes {
	k, e := key_at(t, start)
	h := find(t, k)
	p := start[e:]
	v := (i32(p[-3]) - '0') * 10 + i32(p[-1]) - '0'
	negative := p[-4] == '-'
	if !negative && p[-4] != ';' {
		v += (i32(p[-4]) - '0') * 100
		negative = p[-5] == '-'
	}
	v = BIAS + (negative ? -v : v)
	a := &slot(t, h).acc[0]
	a.sum += u64(v) | 1 << SUM_BITS
	a.min = min(a.min, v)
	a.neg = min(a.neg, -v)
	return p[1:]
}
// The start of the row that ends before p.
row_before :: #force_inline proc "contextless" (end: Bytes) -> Bytes {
	for p := end[-1:];; p = p[-32:] {
		m := transmute(u32)simd.extract_msbs(simd.lanes_eq(load(p[-32:]), V('\n')))
		if m != 0 do return p[-int(intrinsics.count_leading_zeros(m)):]
	}
}
// Some name of the round is not where its hash says. The rows are `back` rows before p.
@(cold, enable_target_feature = "avx2,bmi")
lookup :: #force_no_inline proc "contextless" (t: ^Table, p: ^[8]Bytes, back: int, off: ^[8]u32) {
	q := p^
	k: [8]V
	todo, long: u32
	for &r in q do for _ in 0 ..< back do r = row_before(r)
	for i in 0 ..< 8 {
		r := load(q[i])
		m := ends(r)
		long |= u32(m & (m - 1) == 0) << u32(i)
		k[i] = first(r, ctz(m))
		todo |= u32(!none(simd.bit_xor(k[i], transmute(V)slot(t, off[AT[i]]).key))) << u32(i)
	}
	for todo |= long; todo != 0; todo &= todo - 1 {
		i := ctz(todo)
		if long >> i & 1 != 0 do k[i], _ = key_at(t, q[i])
		off[AT[i]] = find(t, k[i])
	}
}

// Finds the ends of the name and of the row of a lane, keeps the name, goes to the next row.
@(enable_target_feature = "avx2,bmi")
split :: #force_inline proc "contextless" (t: ^Table, $FETCH: bool, p: ^Bytes, table: Bytes, rounds: ^i32) -> (k: V) {
	when FETCH do intrinsics.prefetch_read_data(p^[AHEAD:], 3)
	r := load(p^)
	m := ends(r)
	e := int(ctz(m & (m - 1)))
	if intrinsics.expect(e == 32, false) {
		k, e = long_row(t, p^, r)
		rounds^ -= i32(e >> 5)
	} else {
		k = keep(r, table, ctz(m))
	}
	p^ = hold_bytes(p^[e + 1:])
	return
}
offset :: #force_inline proc "contextless" (off: ^[8]u32, i: int) -> int {
	return int(intrinsics.volatile_load(&off[(i & 1) * 4 + i >> 1]))
}
// The name of lane i against that of its slot.
differs :: #force_inline proc "contextless" (base: Bytes, off: ^[8]u32, k: V, i: int) -> V {
	return simd.bit_xor(k, (^V)(base[offset(off, i):])^)
}
// To two accumulators at once.
add2 :: #force_inline proc "contextless" (base: Bytes, off: ^[8]u32, v: Q, i: int) {
	a, b := (^X)(base[32 + offset(off, i):]), (^X)(base[48 + offset(off, i + 1):])
	old := simd.shuffle(a^, b^, 0, 1, 2, 3)
	low := transmute(Q)simd.min(transmute(#simd[8]i32)old, transmute(#simd[8]i32)v)
	new := transmute(Q)hold_vector(transmute(V)simd.shuffle(simd.add(old, v), low, 0, 5, 2, 7)) // held, else it is done in halves
	a^ = simd.shuffle(new, new, 0, 1)
	b^ = simd.shuffle(new, new, 2, 3)
}
add :: #force_inline proc "contextless" (base: Bytes, off: ^[8]u32, x: I) {
	one, neg := I(1 << (SUM_BITS - 32)), simd.sub(I(0), x)
	s1, s2 := transmute(Q)simd.shuffle(x, one, 0, 8, 1, 9, 4, 12, 5, 13), transmute(Q)simd.shuffle(x, one, 2, 10, 3, 11, 6, 14, 7, 15)
	m1, m2 := transmute(Q)simd.shuffle(x, neg, 0, 8, 1, 9, 4, 12, 5, 13), transmute(Q)simd.shuffle(x, neg, 2, 10, 3, 11, 6, 14, 7, 15)
	add2(base, off, simd.shuffle(s1, m1, 0, 4, 2, 6), 0)
	add2(base, off, simd.shuffle(s1, m1, 1, 5, 3, 7), 2)
	add2(base, off, simd.shuffle(s2, m2, 0, 4, 2, 6), 4)
	add2(base, off, simd.shuffle(s2, m2, 1, 5, 3, 7), 6)
}

// Rounds of eight rows, one per lane; every lane has at least 32 * rounds bytes left.
@(enable_target_feature = "avx2,bmi")
run :: #force_no_inline proc "contextless" (t: ^Table, $FETCH: bool, start: i32) {
	rounds := start
	base := t.base
	offsets: D // a vector, for its alignment
	off := (^[8]u32)(&offsets)
	shift, mask := D(26 - t.bits), D((u32(1) << t.bits - 1) << 6)
	table := Bytes(&FIRST[32]) // with -reloc-mode:static its address is a constant and takes no register
	p := t.p
	k: [8]V = ---
	x: I
	d: V
	#unroll for i in 0 ..< 8 do k[i] = split(t, FETCH, &p[i], table, &rounds)
	for {
		// the hash of the names, as the offsets of their slots
		n0, n1 := fold(k[0], k[2], k[1], k[3]), fold(k[4], k[6], k[5], k[7])
		h := simd.bit_xor(lower(n0, n1), simd.shl_masked(upper(n0, n1), D(5)))
		h = simd.bit_and(simd.shr_masked(simd.mul(h, D(MUL)), shift), mask)
		intrinsics.volatile_store(&offsets, h)

		// The temperatures, from the eight bytes before the end of the row: lo = .. .. .. c0, hi = c1 c2 '.' c4.
		// c1 is a digit, or '-' (then c0 is ';'), or ';' (then c0 belongs to the name).
		a, b := quads(p[0][-9:], p[2][-9:], p[1][-9:], p[3][-9:]), quads(p[4][-9:], p[6][-9:], p[5][-9:], p[7][-9:])
		lo, hi := lower(a, b), upper(a, b)
		// the sign: c0 as it is, or ';' turned into '-', or a byte that no name ends with
		S :: V{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0, '-' ~ ';', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0, '-' ~ ';', 0, 0}
		s := simd.lanes_eq(simd.bit_xor(transmute(D)pick(S, transmute(V)hi), simd.shr_masked(lo, D(24))), D('-'))
		N :: V{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0}
		v := x86._mm256_maddubs_epi16(transmute(x86.__m256i)pick(N, transmute(V)hi), transmute(x86.__m256i)D(0x01000a64))
		v = x86._mm256_madd_epi16(v, transmute(x86.__m256i)simd.bit_or(s, D(0x00010001)))
		x = simd.add(transmute(I)v, I(BIAS))

		d = differs(base, off, k[0], 0)
		rounds -= 1
		if rounds <= 0 do break
		#unroll for i in 0 ..< 7 {
			k[i] = split(t, FETCH, &p[i], table, &rounds)
			d = hold_vector(simd.bit_or(d, differs(base, off, k[i + 1], i + 1)))
		}
		k[7] = split(t, FETCH, &p[7], table, &rounds)
		if intrinsics.expect(!none(d), false) {
			q := p
			lookup(t, &q, 2, off)
		}
		add(base, off, x)
	}
	#unroll for i in 1 ..< 8 do d = simd.bit_or(d, differs(base, off, k[i], i))
	t.p = p
	if !none(d) do lookup(t, &t.p, 1, off)
	add(base, off, x)
}

// The first row that starts at p or later, or `to`: the last row may lack its '\n'.
row_after :: proc "contextless" (start, to: Bytes) -> Bytes {
	for p := start[-1:]; before(p, to); p = p[1:] do if p[0] == '\n' do return p[1:]
	return to
}
// All rows that start in from..to. There is a '\n' before `from`, and there are 256 bytes after `to`.
@(enable_target_feature = "avx2,bmi")
scan :: #force_no_inline proc "contextless" (t: ^Table, $FETCH: bool, from, to: Bytes) {
	next := from
	t.p, t.end = to, to
	all: for {
		for i in 0 ..< 8 {
			for left(t, i) < 32 { 	// no round takes more of a lane than that, except for long rows, which it counts
				for before(t.p[i], t.end[i]) do t.p[i] = one_row(t, t.p[i])
				if before(next, to) {
					t.p[i] = row_after(next, to)
					next = int(uintptr(to)) - int(uintptr(next)) > PIECE + PIECE / 2 ? next[PIECE:] : to
					t.end[i] = next
					continue
				}
				// nothing new: take half of the longest lane
				j := 0
				for l in 1 ..< 8 do if left(t, l) > left(t, j) do j = l
				if left(t, j) < 1024 do break all
				t.p[i] = row_after(t.p[j][left(t, j) / 2:], t.end[j])
				t.end[i] = t.end[j]
				t.end[j] = t.p[i]
			}
		}
		least := left(t, 0)
		for i in 1 ..< 8 do least = min(least, left(t, i))
		run(t, FETCH, i32(least / 32))
		if t.bits == SMALL && t.n > MANY do grow(t)
	}
	for i in 0 ..< 8 do for before(t.p[i], t.end[i]) do t.p[i] = one_row(t, t.p[i])
}
// Moves the sums to the totals, before a sum can run over.
flush :: proc "contextless" (t: ^Table) {
	for i in 0 ..< t.n {
		s := &t.totals[i]
		for &a in slot(t, t.used[i]).acc {
			n := i64(a.sum >> SUM_BITS)
			if n == 0 do continue
			s.n += u64(n)
			s.sum += i64(a.sum & (1 << SUM_BITS - 1)) - n * BIAS
			s.min = min(s.min, a.min - BIAS)
			s.max = max(s.max, -a.neg - BIAS)
			a.sum = 0
		}
	}
}

file: linux.Fd
size: int
huge_pages: bool
next_unit: int

// Takes units of the file until none is left.
work :: proc "contextless" (t: ^Table) {
	SLOTS :: size_of(Slot) << LARGE
	n := SLOTS + size_of(Long) * LONGS
	t.base = reserve(n)
	linux.madvise(t.base, uint(n), .HUGEPAGE)
	t.long = ([^]Long)(t.base[SLOTS:])
	t.bits = SMALL
	t.used = ([^]u32)(reserve(MAX_NAMES * size_of(u32)))
	t.totals = ([^]Total)(reserve(MAX_NAMES * size_of(Total)))
	t.old = ([^]Slot)(reserve(MAX_NAMES * size_of(Slot)))
	m := reserve(UNIT + HUGE, HUGE)
	m[-1] = '\n'
	b := reserve(2 * HUGE)
	linux.madvise(b, 2 * HUGE, .HUGEPAGE)
	b = b[4096:]
	b[-1] = '\n'
	best := [2]time.Duration{max(time.Duration), max(time.Duration)} // shortest time for a unit, each way
	tried, done := 0, 0
	for {
		from := intrinsics.atomic_add_explicit(&next_unit, UNIT, .Relaxed)
		if from >= size do break
		to := min(from + UNIT, size)
		// Two ways: mapped with prefetching, or copied. On huge pages mapping always wins, there the other way is without prefetching.
		// The first unit fills the table and does not count, the next four are tried in turn. It starts with mapping: then each timed one also frees the last.
		fetch := tried < 5 ? tried & 1 == 0 : best[1] < best[0]
		start := tried < 5 ? time.tick_now() : {}
		if fetch || huge_pages do look(t, fetch, m, from, to)
		else do copy_in(t, b, from, to)
		if tried < 5 {
			if tried > 0 do best[int(fetch)] = min(best[int(fetch)], time.tick_since(start))
			tried += 1
		}
		done += UNIT
		if done >= 128 << 20 {
			flush(t)
			done = 0
		}
	}
	flush(t)
}
// Rows of the file that start in from..to, mapped at m, in place of the last ones. Not the whole file at once: the pages would pile up, and GitHub's
// machines slow a process with a large address space down.
look :: proc "contextless" (t: ^Table, fetch: bool, m: Bytes, from, to: int) {
	lead := from == 0 ? 0 : huge_pages ? HUGE : 4096
	end := min(to + 4096, size)
	mmap(m[-lead:], end - from + lead, {.READ}, {.PRIVATE, .FIXED}, file, from - lead)
	// zeros after the end of the file, also where that is the end of a page
	if end == size do mmap(m[(end - from + 4095) & -4096:], 4096, {.READ}, {.PRIVATE, .FIXED, .ANONYMOUS})
	if fetch do scan(t, true, m, m[to - from:])
	else do scan(t, false, m, m[to - from:])
}
// Rows of the file that start in first..last, read into a buffer that fits the cache.
copy_in :: proc "contextless" (t: ^Table, b: Bytes, first, last: int) {
	for from := first; from < last; from += WINDOW {
		to := min(from + WINDOW, last)
		lead := from > 0 ? 64 : 0
		buffer := b[-lead:][:lead + to - from + 256]
		n := 0
		for n < len(buffer) {
			k, err := linux.pread(file, buffer[n:], i64(from - lead + n))
			if err != nil do fail("read")
			if k == 0 do break
			n += k
		}
		if n < lead + to - from do fail("the file shrank")
		intrinsics.mem_zero(raw_data(buffer[n:]), len(buffer) - n)
		scan(t, false, b, b[to - from:])
	}
}

Result :: struct {
	name: string,
	t:    Total,
}
// By UTF-16 units, as Java orders strings: what UTF-8 starts with 0xF0 and more comes before 0xEE and 0xEF.
java_order :: proc(a, b: Result) -> bool {
	rank :: proc(c: u8) -> int {return c == 0xEE || c == 0xEF ? int(c) + 0x20 : int(c)}
	for i in 0 ..< min(len(a.name), len(b.name)) do if a.name[i] != b.name[i] do return rank(a.name[i]) < rank(b.name[i])
	return len(a.name) < len(b.name)
}
// In tenths, half up, as the Java baseline and the winning entry; in steps, as they do it.
mean :: proc(t: Total) -> int {
	x := f64(t.sum) / 10.0 / f64(t.n) * 10.0
	f := math.floor(x) // not floor(x + 0.5): that sum rounds 0.49999999999999994 up to 1
	return int(f) + int(x - f >= 0.5)
}
put_tenths :: proc(out: ^strings.Builder, v: int) {
	if v < 0 do strings.write_byte(out, '-')
	strings.write_int(out, abs(v) / 10)
	strings.write_byte(out, '.')
	strings.write_int(out, abs(v) % 10)
}

main :: proc() {
	if len(os.args) != 2 do fail("usage: rows FILE")
	err: linux.Errno
	file, err = linux.open(strings.clone_to_cstring(os.args[1]), {})
	if err != nil do fail("cannot open the file")
	st: linux.Stat
	if linux.fstat(file, &st) != nil do fail("stat")
	size = int(st.size)
	huge_pages = st.blksize >= HUGE // what a tmpfs with huge pages says
	cpus: [128]u64 // the processors this process may use: evaluate.sh runs under numactl --physcpubind=0-7
	if _, e := linux.sched_getaffinity(0, size_of(cpus), &cpus); e != nil do fail("affinity")
	threads := 0
	for c in cpus do threads += int(intrinsics.count_ones(c))

	tables := make([]Table, threads)
	ids := make([]^thread.Thread, threads)
	for i in 1 ..< threads do ids[i] = thread.create_and_start_with_data(&tables[i], proc(t: rawptr) {work((^Table)(t))})
	work(&tables[0])
	for id in ids[1:] do thread.join(id)

	rows: [dynamic]Result
	for &t in tables do for i in 0 ..< t.n {
		key := &slot(&t, t.used[i]).key
		name := cstring(key[31] != 0 ? Bytes(&t.long[(^u32)(&key[8])^].name) : Bytes(key))
		append(&rows, Result{string(name), t.totals[i]})
	}
	slice.sort_by(rows[:], java_order)
	out := strings.builder_make(0, len(rows) * 140 + 16)
	strings.write_byte(&out, '{')
	for i := 0; i < len(rows); {
		name, t := rows[i].name, rows[i].t
		if i > 0 do strings.write_string(&out, ", ")
		for i += 1; i < len(rows) && rows[i].name == name; i += 1 {
			o := rows[i].t
			t = {t.n + o.n, t.sum + o.sum, min(t.min, o.min), max(t.max, o.max)}
		}
		strings.write_string(&out, name)
		strings.write_byte(&out, '=')
		put_tenths(&out, int(t.min))
		strings.write_byte(&out, '/')
		put_tenths(&out, mean(t))
		strings.write_byte(&out, '/')
		put_tenths(&out, int(t.max))
	}
	strings.write_string(&out, "}\n")
	for rest := out.buf[:]; len(rest) > 0; {
		n, e := linux.write(1, rest)
		if e != nil do fail("write")
		rest = rest[n:]
	}
	linux.exit_group(0) // leaves the memory to the kernel
}
