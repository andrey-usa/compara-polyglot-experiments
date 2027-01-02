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

SMALL :: 15 // log2 of the slots,
LARGE :: 17 // and of more than
MANY :: 11000 // so many names
FEW :: 600 // up to so many, a good factor for the hash is enough to keep them apart
GROUPS :: 4096 // and more are moved in so many groups
PATIENCE :: 500 // so many rounds may have a name that isn't where its hash says before the table is arranged anew
LONG_BITS :: 16
LONGS :: 1 << LONG_BITS
MAX_NAMES :: 40000
UNIT :: 8 << 20 // what a thread takes from the file at a time,
WINDOW :: 1 << 20 // and what it copies of that at a time
HUGE :: 2 << 20
AHEAD :: 384 // how far to prefetch in a mapped file: the table's cache misses make the processor's own prefetching lose its way
PIECE :: 70000 // what a lane gets at a time; no power of two, or the lanes would compete for the same cache sets
CALM :: 256 // after so many rounds without a surprise the quick loop is tried,
QUICK_ROUNDS :: 1024 // and it runs so many before its places in the file are kept
ROW :: 33 // the most that a round takes of a lane, except for longer rows, which it counts
FLUSH :: 2 * UNIT // after so many bytes the sums are moved to the totals: at most 2.8 million rows, half of them in each sum
FLUSH_MOVED :: 128 << 20 // the same for a table that is `moved`
SUM_BITS :: 36
BIAS :: 1000 // keeps the sums above zero
MUL :: 0x9E3779B1 // the first factor
K :: 0x9E3779B97F4A7C15

Acc :: struct {
	sum: u64, // of (t + 1000) << 32 | (1000 - t), which gives the sum of t and the count: see flush. In a `moved` table: count << 36 | sum of (t + 1000)
	min: i32, // lowest of t + 1000 and of 1000 - t; in a `moved` table of -(t + 1000)
	neg: i32,
}
EMPTY :: Acc{0, max(i32), max(i32)}
Slot :: struct #align (64) {
	key: [32]u8, // a name of up to 27 bytes, or the stand-in of a longer one
	acc: [2]Acc, // lanes 0, 2, 4, 6 use the first and 1, 3, 5, 7 the second, so two rows of one station can be added at once
}
Long :: struct #align (128) {
	name: [128]u8, // with zeros after its end; all zeros: a free entry
}
Total :: struct {
	n:        u64,
	sum:      i64,
	min, max: i32,
}
Table :: struct {
	base:     Bytes,
	long:     [^]Long,
	n:        u32,
	nlong:    u32,
	bits:     u32,
	factor:   u32,
	moved:    bool,
	wide:     bool, // a name of 27 bytes is known, for which the quick loop can't be used
	clashes:  u32, // rounds with a name that wasn't where its hash says, since the last arrangement,
	patience: u32, // and how many are put up with
	wait:     i32, // rounds to go without a surprise before the quick loop is tried again
	waits:    i32,
	used:     [^]u32,
	totals:   [^]Total,
	moves:    [GROUPS]u32, // what is added to the slots of each group of names (by exclusive or), if `moved`
	p, end:   [8]Bytes,
}

@(rodata, align = 64)
FIRST := [64]u8{0 ..< 32 = 0xff, 32 ..< 64 = 0} // FIRST + 32 - n keeps the first n of 32 bytes
@(rodata, align = 64)
FIRST128 := [256]u8{0 ..< 128 = 0xff, 128 ..< 256 = 0}

// Has the value computed here, not where it is used: the compiler would let it wait in memory.
hold_int :: asm(x: int) -> (r: int) [x -> r, #volatile] {}
hold_u32 :: asm(x: u32) -> (r: u32) [x -> r, #volatile] {}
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
// The eight bytes before the '\n' of four rows, given the starts of the next rows: a c b d.
ends_of :: #force_inline proc "contextless" (a, b, c, d: Bytes) -> Q {
	two :: #force_inline proc "contextless" (a, b: Bytes) -> Q {
		return simd.shuffle(intrinsics.unaligned_load((^X)(a[-17:])), intrinsics.unaligned_load((^X)(b[-17:])), 0, 1, 2, 3)
	}
	return simd.shuffle(two(a, b), two(c, d), 1, 5, 3, 7)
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

// What the hash of a name is made of,
folded :: #force_inline proc "contextless" (k: V) -> u32 {
	q := transmute([4]u64)k
	w := q[0] ~ q[1]
	return u32(w) ~ u32(w >> 32) << 5
}
// and its group, from the hash.
group :: #force_inline proc "contextless" (x: u32) -> u32 {return (x ~ x >> 15) & (GROUPS - 1)}

// The offset of the slot of this key; a new key gets one.
find :: #force_no_inline proc "contextless" (t: ^Table, k: V) -> u32 {
	mask := (u32(1) << t.bits - 1) << 6
	x := folded(k) * t.factor
	h := x >> (26 - t.bits) & mask
	if t.moved do h ~= t.moves[group(x)]
	for tries := 1;; tries += 1 {
		s := slot(t, h)
		key := transmute(V)s.key
		if none(simd.bit_xor(key, k)) do return h
		if none(key) {
			if t.n == MAX_NAMES do fail("too many names")
			s.key = transmute([32]u8)k
			s.acc = EMPTY
			if s.key[31] == 0 && s.key[26] != 0 do t.wide = true
			t.used[t.n] = h
			t.totals[t.n] = {0, 0, 9999, -9999}
			t.n += 1
			return h
		}
		q := transmute([4]u64)k
		h = (tries == 8 ? elsewhere(q[:]) : h + 64) & mask
	}
}
// The factor that puts the fewest of these names in the slot of another.
best_factor :: proc "contextless" (names: []Slot, bits: u32) -> u32 {
	taken := reserve(1 << bits)
	best, least, f := u32(MUL), max(u32), u32(MUL)
	for _ in 0 ..< 100 {
		clashes: u32
		intrinsics.mem_zero(taken, 1 << bits)
		for &s in names {
			h := folded(transmute(V)s.key) * f >> (32 - bits)
			clashes += u32(taken[h])
			taken[h] = 1
		}
		if clashes < least do least, best = clashes, f
		if least == 0 do break
		f = f * 0x915F77F5 | 1
	}
	return best
}
// For each group of names, how far to move its slots so that no two names share one: first the large groups, while there is room.
best_moves :: proc "contextless" (names: []Slot, bits, f: u32, moves: ^[GROUPS]u32) {
	taken := reserve(1 << bits)
	places := ([^]u32)(reserve(len(names) * 4))
	start: [GROUPS + 2]u32
	largest: u32
	for &s in names do start[group(folded(transmute(V)s.key) * f) + 2] += 1
	for g in 2 ..< GROUPS + 2 {
		largest = max(largest, start[g])
		start[g] += start[g - 1]
	}
	for &s in names {
		x := folded(transmute(V)s.key) * f
		next := &start[group(x) + 1]
		places[next^] = x >> (32 - bits)
		next^ += 1
	}
	for n := min(largest, 32); n > 0; n -= 1 {
		for g in 0 ..< GROUPS {
			own := places[start[g]:start[g + 1]]
			if min(u32(len(own)), 32) != n do continue
			best, least, m := u32(0), max(u32), u32(0)
			for _ in 0 ..< 256 {
				clashes: u32
				for a in own do clashes += u32(taken[a ~ m])
				if clashes < least do least, best = clashes, m
				if least == 0 do break
				m = (m + 0x2F35) & (u32(1) << bits - 1)
			}
			for a in own do taken[a ~ best] = 1
			moves[g] = best << 6
		}
	}
}
// Gives the names known by now places without clashes: a name that isn't where its hash says costs far more than another.
@(cold)
arrange :: #force_no_inline proc "contextless" (t: ^Table) {
	flush(t) // `moved` changes the form of the sums, which are empty now
	n := int(t.n)
	old := ([^]Slot)(reserve(n * size_of(Slot)))
	totals := ([^]Total)(reserve(n * size_of(Total)))
	intrinsics.mem_copy_non_overlapping(totals, t.totals, n * size_of(Total))
	for i in 0 ..< n {
		s := slot(t, t.used[i])
		old[i] = s^
		s^ = {}
	}
	t.bits = n > MANY ? LARGE : SMALL
	t.moved = n > FEW
	t.factor = t.moved ? MUL : best_factor(old[:n], t.bits)
	if t.moved do best_moves(old[:n], t.bits, t.factor, &t.moves)
	t.n = 0
	for i in 0 ..< n do find(t, transmute(V)old[i].key)
	intrinsics.mem_copy_non_overlapping(t.totals, totals, n * size_of(Total))
}
@(cold)
new_long :: #force_no_inline proc "contextless" (t: ^Table, i: u32, p: Bytes, n: int) {
	t.nlong += 1
	if t.nlong == LONGS / 2 do fail("too many names")
	intrinsics.mem_copy_non_overlapping(&t.long[i].name, p, n)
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
		q := Bytes(&t.long[i].name)
		// The second half of the entry is looked at only for a name that has one, which spares a cache miss: else an entry that is the same so far has ended, too.
		rest := hold_bytes(n < 64 ? Bytes(&FIRST128[128]) : q[64:])
		x := simd.bit_or(simd.bit_xor(load(q), v[0]), simd.bit_xor(load(q[32:]), v[1]))
		y := simd.bit_or(simd.bit_xor(load(rest), v[2]), simd.bit_xor(load(rest[32:]), v[3]))
		if intrinsics.expect(!none(simd.bit_or(x, y)), false) {
			if word(q) != 0 {
				w := transmute([16]u64)v
				i = (tries == 8 ? elsewhere(w[:]) : i + 1) & (LONGS - 1)
				continue
			}
			new_long(t, i, p, n)
		}
		// made here and not kept in the entry, so that nothing has to wait for it
		return transmute(V)Q{hash, u64(i), 0, 1 << 56}, e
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
	if negative do v = -v
	x, neg := BIAS + v, t.moved ? -BIAS - v : BIAS - v
	a := &slot(t, h).acc[0]
	a.sum += t.moved ? u64(x) | 1 << SUM_BITS : u64(x) << 32 | u64(neg)
	a.min = min(a.min, x)
	a.neg = min(a.neg, neg)
	return p[1:]
}
// The start of the row that ends before p.
row_before :: #force_inline proc "contextless" (end: Bytes) -> Bytes {
	for p := end[-1:];; p = p[-32:] {
		m := transmute(u32)simd.extract_msbs(simd.lanes_eq(load(p[-32:]), V('\n')))
		if m != 0 do return p[-int(intrinsics.count_leading_zeros(m)):]
	}
}
// The start of the row that is n rows after the one at p.
skip :: proc "contextless" (start: Bytes, rows: i32) -> Bytes {
	p, n := start, rows
	for ; n > 0; p = p[32:] {
		m := transmute(u32)simd.extract_msbs(simd.lanes_eq(load(p), V('\n')))
		here := i32(intrinsics.count_ones(m))
		if here >= n {
			for _ in 1 ..< n do m &= m - 1
			return p[ctz(m) + 1:]
		}
		n -= here
	}
	return p
}
// Some name of the round is not where its hash says. The rows are `back` rows before p.
@(cold, enable_target_feature = "avx2,bmi")
lookup :: #force_no_inline proc "contextless" (t: ^Table, p: ^[8]Bytes, back: int, off: ^[8]u32) {
	t.clashes += 1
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
split :: #force_inline proc "contextless" (t: ^Table, $FETCH, $QUICK: bool, p: ^Bytes, table: Bytes, rounds: ^i32) -> (k: V) {
	when FETCH do intrinsics.prefetch_read_data(p^[AHEAD:], 3)
	r := load(p^)
	m := ends(r)
	e := int(ctz(m & (m - 1)))
	when QUICK {
		k = hold_vector(keep(r, table, ctz(m))) // held, else it is put off, past the way out
	} else {
		if intrinsics.expect(e == 32, false) {
			k, e = long_row(t, p^, r)
			rounds^ -= i32(e >> 5)
		} else {
			k = keep(r, table, ctz(m))
		}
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
// The temperatures, in the form of a table that is MOVED or not.
add :: #force_inline proc "contextless" (base: Bytes, off: ^[8]u32, v: I, $MOVED: bool) {
	x := simd.add(v, I(BIAS))
	when !MOVED {
		neg := simd.sub(I(BIAS), v)
		// held, else the compiler runs out of registers
		low := transmute(I)hold_vector(transmute(V)simd.shuffle(x, neg, 0, 8, 1, 9, 4, 12, 5, 13))
		add2(base, off, transmute(Q)simd.shuffle(low, low, 1, 0, 0, 1, 5, 4, 4, 5), 0)
		add2(base, off, transmute(Q)simd.shuffle(low, low, 3, 2, 2, 3, 7, 6, 6, 7), 2)
		high := simd.shuffle(x, neg, 2, 10, 3, 11, 6, 14, 7, 15)
		add2(base, off, transmute(Q)simd.shuffle(high, high, 1, 0, 0, 1, 5, 4, 4, 5), 4)
		add2(base, off, transmute(Q)simd.shuffle(high, high, 3, 2, 2, 3, 7, 6, 6, 7), 6)
	} else {
		one, neg := I(1 << (SUM_BITS - 32)), simd.sub(I(0), x)
		s1, s2 := transmute(Q)simd.shuffle(x, one, 0, 8, 1, 9, 4, 12, 5, 13), transmute(Q)simd.shuffle(x, one, 2, 10, 3, 11, 6, 14, 7, 15)
		m1, m2 := transmute(Q)simd.shuffle(x, neg, 0, 8, 1, 9, 4, 12, 5, 13), transmute(Q)simd.shuffle(x, neg, 2, 10, 3, 11, 6, 14, 7, 15)
		add2(base, off, simd.shuffle(s1, m1, 0, 4, 2, 6), 0)
		add2(base, off, simd.shuffle(s1, m1, 1, 5, 3, 7), 2)
		add2(base, off, simd.shuffle(s2, m2, 0, 4, 2, 6), 4)
		add2(base, off, simd.shuffle(s2, m2, 1, 5, 3, 7), 6)
	}
}

// Rounds of eight rows, one per lane; every lane has at least ROW * rounds bytes left. The quick loop returns how many are left.
// QUICK: without a branch for long rows. With a name of up to 26 bytes the end of the row is among the first 33, so if it isn't among the 32 it is
// the next. A longer name leads anywhere, but is in no slot while `wide` isn't set; on a name that isn't in its slot the quick loop ends.
@(enable_target_feature = "avx2,bmi")
run :: #force_no_inline proc "contextless" (t: ^Table, $FETCH, $MOVED, $QUICK: bool, start: i32) -> i32 {
	rounds := start
	base := t.base
	offsets: D // a vector, for its alignment
	off := (^[8]u32)(&offsets)
	factor := D(t.factor)
	shift, mask := D(26 - t.bits), D((u32(1) << t.bits - 1) << 6)
	table := Bytes(&FIRST[32]) // with -reloc-mode:static its address is a constant and takes no register
	p := t.p
	k: [8]V = ---
	x: I
	d: V
	#unroll for i in 0 ..< 8 do k[i] = split(t, FETCH, QUICK, &p[i], table, &rounds)
	for {
		// the hash of the names, as the offsets of their slots
		n0, n1 := fold(k[0], k[2], k[1], k[3]), fold(k[4], k[6], k[5], k[7])
		h := simd.bit_xor(lower(n0, n1), simd.shl_masked(upper(n0, n1), D(5)))
		h = simd.mul(h, factor)
		intrinsics.volatile_store(&offsets, simd.bit_and(simd.shr_masked(h, shift), mask))
		when MOVED {
			of_group: D
			g := (^[8]u32)(&of_group)
			intrinsics.volatile_store(&of_group, simd.bit_and(simd.bit_xor(h, simd.shr_masked(h, D(15))), D(GROUPS - 1))) // as in group()
			#unroll for i in 0 ..< 8 {
				move := hold_u32(([^]u32)(&t.moves)[intrinsics.volatile_load(&g[i])])
				intrinsics.volatile_store(&off[i], intrinsics.volatile_load(&off[i]) ~ move)
			}
		}

		// The temperatures, from the eight bytes before the end of the row: lo = .. .. .. c0, hi = c1 c2 '.' c4.
		// c1 is a digit, or '-' (then c0 is ';'), or ';' (then c0 belongs to the name).
		// ends_of is better with the quick loop, and worse with many names.
		when MOVED {
			a, b := quads(p[0][-9:], p[2][-9:], p[1][-9:], p[3][-9:]), quads(p[4][-9:], p[6][-9:], p[5][-9:], p[7][-9:])
		} else {
			a, b := ends_of(p[0], p[1], p[2], p[3]), ends_of(p[4], p[5], p[6], p[7])
		}
		lo, hi := lower(a, b), upper(a, b)
		// the sign: c0 as it is, or ';' turned into '-', or a byte that no name ends with
		S :: V{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0, '-' ~ ';', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0, '-' ~ ';', 0, 0}
		s := simd.lanes_eq(simd.bit_xor(transmute(D)pick(S, transmute(V)hi), simd.shr_masked(lo, D(24))), D('-'))
		N :: V{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0}
		v := x86._mm256_maddubs_epi16(transmute(x86.__m256i)pick(N, transmute(V)hi), transmute(x86.__m256i)D(0x01000a64))
		v = x86._mm256_madd_epi16(v, transmute(x86.__m256i)simd.bit_or(s, D(0x00010001)))
		x = transmute(I)v

		d = differs(base, off, k[0], 0)
		rounds -= 1
		if rounds <= 0 do break
		#unroll for i in 0 ..< 7 {
			k[i] = split(t, FETCH, QUICK, &p[i], table, &rounds)
			d = hold_vector(simd.bit_or(d, differs(base, off, k[i + 1], i + 1)))
		}
		k[7] = split(t, FETCH, QUICK, &p[7], table, &rounds)
		if intrinsics.expect(!none(d), false) {
			when QUICK do return rounds + 1
			q := p
			lookup(t, &q, 2, off)
		}
		add(base, off, x, MOVED)
	}
	#unroll for i in 1 ..< 8 do d = simd.bit_or(d, differs(base, off, k[i], i))
	when QUICK do if !none(d) do return 1
	t.p = p
	if !none(d) do lookup(t, &t.p, 1, off)
	add(base, off, x, MOVED)
	return 0
}
// As many rounds as the lanes have bytes for, in the loop that suits.
@(enable_target_feature = "avx2,bmi")
runs :: proc "contextless" (t: ^Table, $FETCH: bool, least: int) {
	if t.wait <= 0 && !t.wide && !t.moved {
		rounds := i32(min(least / ROW, QUICK_ROUNDS))
		if rest := run(t, FETCH, false, true, rounds); rest > 0 { 	// those are for the other loop
			for &p in t.p do p = skip(p, rounds - rest)
			t.waits = min(t.waits, max(i32) / 2) * 2
			t.wait = t.waits
		}
		return
	}
	rounds, clashes := i32(least / 32), t.clashes
	if t.moved do run(t, FETCH, true, false, rounds)
	else do run(t, FETCH, false, false, rounds)
	t.wait = t.clashes == clashes ? max(t.wait - rounds, 0) : t.waits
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
			for left(t, i) < ROW { 	// no round takes more of a lane than that, except for long rows, which it counts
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
		runs(t, FETCH, least)
		if t.clashes > t.patience {
			arrange(t)
			t.clashes = 0
			t.patience *= 2
		}
	}
	for i in 0 ..< 8 do for before(t.p[i], t.end[i]) do t.p[i] = one_row(t, t.p[i])
}
// Moves the sums to the totals, before one can run over. With n rows and x the sum of their t + 1000, a sum is x * 2^32 + 2000 * n - x:
// divided by 2^32 - 1 that gives x, and 2000 * n as the rest, as long as both are smaller, for 2.1 million rows. That form takes fewer instructions,
// but with many names it costs more to come by here so often: a `moved` table has the count above the sum, good for a hundred million rows.
flush :: proc "contextless" (t: ^Table) {
	ONE :: u64(max(u32))
	for i in 0 ..< t.n {
		s := &t.totals[i]
		for &a in slot(t, t.used[i]).acc {
			if a.sum == 0 do continue
			x, n := a.sum / ONE, a.sum % ONE / (2 * BIAS)
			if t.moved do x, n = a.sum & (1 << SUM_BITS - 1), a.sum >> SUM_BITS
			s.n += n
			s.sum += i64(x) - i64(n) * BIAS
			s.min = min(s.min, a.min - BIAS)
			s.max = max(s.max, (t.moved ? -BIAS : BIAS) - a.neg)
			a = EMPTY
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
	t.bits, t.factor, t.patience = SMALL, MUL, PATIENCE
	t.wait, t.waits = CALM, CALM
	t.used = ([^]u32)(reserve(MAX_NAMES * size_of(u32)))
	t.totals = ([^]Total)(reserve(MAX_NAMES * size_of(Total)))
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
		if done >= (t.moved ? FLUSH_MOVED : FLUSH) {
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
// Adds a name of a thread to the rows, which `places` finds by a hash: the number of a row, plus one.
join :: proc(rows: ^[dynamic]Result, places: []u32, new: Result) {
	h := u32(len(new.name))
	for i in 0 ..< len(new.name) do h = (h ~ u32(new.name[i])) * MUL
	for h ~= h >> 15;; h += 1 {
		place := &places[h & u32(len(places) - 1)]
		if place^ == 0 {
			append(rows, new)
			place^ = u32(len(rows))
			return
		}
		a := &rows[place^ - 1]
		if a.name == new.name {
			a.t = {a.t.n + new.t.n, a.t.sum + new.t.sum, min(a.t.min, new.t.min), max(a.t.max, new.t.max)}
			return
		}
	}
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

	// the threads' names joined, and then sorted: each name only once
	most := 512
	for &t in tables do most += int(t.n)
	rows := make([dynamic]Result, 0, most)
	places := make([]u32, math.next_power_of_two(2 * most))
	for &t in tables do for i in 0 ..< t.n {
		key := &slot(&t, t.used[i]).key
		name := cstring(key[31] != 0 ? Bytes(&t.long[(^u32)(&key[8])^].name) : Bytes(key))
		join(&rows, places, {string(name), t.totals[i]})
	}
	slice.sort_by(rows[:], java_order)
	out := strings.builder_make(0, len(rows) * 140 + 16)
	strings.write_byte(&out, '{')
	for &row, i in rows {
		name, t := row.name, row.t
		if i > 0 do strings.write_string(&out, ", ")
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
