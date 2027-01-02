//! One Billion Row Challenge: lowest, mean and highest temperature of every station.
//! usage: rows FILE        build: zig build-exe -O ReleaseFast -mcpu=native -fllvm rows.zig   (Zig 0.17.1; needs AVX2 and BMI)
//! The input has to follow the rules of the challenge: a malformed row is not noticed and gives a wrong result.
//!
//! The design of c/rows.c. Eight cursors ("lanes") walk through eight pieces of the input, and every round takes one row from each: their names are
//! hashed, their numbers read and their sums updated in one go, with AVX2. The stages of neighbouring rounds overlap, so that a value has arrived by
//! the time it is needed. There are two ways to get at the file, and the program tries both and keeps the faster: copying it into a small buffer
//! wins on AMD, mapping it on Intel. No libc: system calls only.
const std = @import("std");
const linux = std.os.linux;

const V = @Vector(32, u8);
const D = @Vector(8, u32);
const I = @Vector(8, i32);
const Q = @Vector(4, u64);
const H = @Vector(16, i16);
const Row32 = [*]const u8;
// Zig has no names for these; they are the instructions vpshufb, vpmaddubsw and vpmaddwd.
extern fn @"llvm.x86.avx2.pshuf.b"(V, V) V;
extern fn @"llvm.x86.avx2.pmadd.ub.sw"(V, @Vector(32, i8)) H;
extern fn @"llvm.x86.avx2.pmadd.wd"(H, H) I;
const pick = @"llvm.x86.avx2.pshuf.b";

const small = 15; // log2 of the slots,
const large = 17; // and of more than
const many = 11000; // so many names
const few = 600; // up to so many, a good factor for the hash is enough to keep them apart
const groups = 4096; // and more are moved in so many groups
const some_patience = 500; // so many rounds may have a name that isn't where its hash says before the table is arranged anew
const long_bits = 16;
const longs = 1 << long_bits;
const max_names = 40000;
const unit = 8 << 20; // what a thread takes from the file at a time,
const window = 1 << 20; // and what it copies of that at a time
const huge = 2 << 20;
const ahead = 384; // how far to prefetch in a mapped file: the table's cache misses make the processor's own prefetching lose its way
const piece = 70000; // what a lane gets at a time; no power of two, or the lanes would compete for the same cache sets
const calm = 256; // after so many rounds without a surprise the quick loop is tried,
const quick_rounds = 1024; // and it runs so many before its places in the file are kept
const row_max = 33; // the most that a round takes of a lane, except for longer rows, which it counts
const flush_after = 2 * unit; // after so many bytes the sums are moved to the totals: at most 2.8 million rows, half of them in each sum
const flush_moved_after = 128 << 20; // the same for a table that is `moved`
const sum_bits = 36;
const bias = 1000; // keeps the sums above zero
const mul: u32 = 0x9E3779B1; // the first factor
const K: u64 = 0x9E3779B97F4A7C15;

const Acc = extern struct {
    sum: u64, // of (t + 1000) << 32 | (1000 - t), which gives the sum of t and the count: see flush. In a `moved` table: count << 36 | sum of (t + 1000)
    min: i32, // lowest of t + 1000 and of 1000 - t; in a `moved` table of -(t + 1000)
    neg: i32,
};
const empty: [2]Acc = @splat(.{ .sum = 0, .min = std.math.maxInt(i32), .neg = std.math.maxInt(i32) });
const Slot = extern struct {
    key: [32]u8, // a name of up to 27 bytes, or the stand-in of a longer one
    acc: [2]Acc, // lanes 0, 2, 4, 6 use the first and 1, 3, 5, 7 the second, so two rows of one station can be added at once
};
const Long = extern struct { name: [128]u8 align(128) }; // with zeros after its end; all zeros: a free entry
const Total = struct { n: u64, sum: i64, min: i32, max: i32 };

const first32: [64]u8 align(64) = @as([32]u8, @splat(0xff)) ++ @as([32]u8, @splat(0)); // first32 + 32 - n keeps the first n of 32 bytes
const first128: [256]u8 align(64) = @as([128]u8, @splat(0xff)) ++ @as([128]u8, @splat(0));

/// Has the value computed here, not where it is used: the compiler would let it wait in memory.
inline fn hold(x: anytype) @TypeOf(x) {
    return asm volatile (""
        : [r] "=r" (-> @TypeOf(x)),
        : [i] "0" (x),
    );
}
inline fn holdVector(x: V) V {
    return asm volatile (""
        : [r] "=x" (-> V),
        : [i] "0" (x),
    );
}

fn fail(why: []const u8) noreturn {
    @branchHint(.cold);
    _ = linux.syscall3(.write, 2, @intFromPtr(why.ptr), why.len);
    _ = linux.syscall3(.write, 2, @intFromPtr("\n"), 1);
    linux.exit_group(1);
}
fn check(r: usize, why: []const u8) usize {
    if (@as(isize, @bitCast(r)) < 0) fail(why);
    return r;
}
const prot_read = 1;
const map_private = 2;
const map_fixed = 16;
const map_anonymous = 32;
const no_file: usize = @bitCast(@as(isize, -1));
fn mmap(where: usize, n: usize, prot: usize, flags: usize, fd: usize, offset: usize) usize {
    return check(linux.syscall6(.mmap, where, n, prot, flags, fd, offset), "mmap");
}
/// Zeroed memory that starts at a multiple of 2 MB, `lead` bytes after the start of the mapping at least.
fn reserve(n: usize, lead: usize) [*]u8 {
    const m = mmap(0, n + lead + huge, prot_read | 2, map_private | map_anonymous, no_file, 0);
    return @ptrFromInt((m + lead + huge - 1) & ~@as(usize, huge - 1));
}
fn hugePages(p: [*]u8, n: usize) void {
    _ = linux.syscall3(.madvise, @intFromPtr(p), n, 14);
}

inline fn load(p: Row32) V {
    return @as(*align(1) const V, @ptrCast(p)).*;
}
inline fn word(p: Row32) u64 {
    return @as(*align(1) const u64, @ptrCast(p)).*;
}
inline fn none(x: V) bool {
    return @reduce(.Or, @as(Q, @bitCast(x))) == 0;
}
inline fn twice(comptime x: [16]u8) V {
    return x ++ x;
}
/// A bit for the ';' of the row and one for its end, if they are among these 32 bytes.
inline fn ends(x: V) u32 {
    return @bitCast(pick(comptime twice(.{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '\n', ';', 0, 0, 0, 0 }), x) == x);
}
/// The first n bytes; table: first32 + 32.
inline fn keep(x: V, table: Row32, n: u32) V {
    return x & load(table + hold(0 -% @as(usize, n))); // held, else a subtraction that needs one more register
}
inline fn first(x: V, n: u32) V {
    return keep(x, @as(Row32, &first32) + 32, n);
}
/// The first 16 bytes of four names, folded into eight each.
inline fn fold(a: V, c: V, b: V, d: V) Q {
    const x = @shuffle(u64, @as(Q, @bitCast(a)), @as(Q, @bitCast(b)), [4]i32{ 0, 1, ~@as(i32, 0), ~@as(i32, 1) });
    const y = @shuffle(u64, @as(Q, @bitCast(c)), @as(Q, @bitCast(d)), [4]i32{ 0, 1, ~@as(i32, 0), ~@as(i32, 1) });
    return @shuffle(u64, x, y, [4]i32{ 0, ~@as(i32, 0), 2, ~@as(i32, 2) }) ^ @shuffle(u64, x, y, [4]i32{ 1, ~@as(i32, 1), 3, ~@as(i32, 3) });
}
/// Four words, read as floats: that takes one instruction less for two of them.
inline fn quads(a: Row32, c: Row32, b: Row32, d: Row32) Q {
    const x = @Vector(2, f64){ @bitCast(word(a)), @bitCast(word(c)) };
    const y = @Vector(2, f64){ @bitCast(word(b)), @bitCast(word(d)) };
    return @bitCast(std.simd.join(x, y));
}
/// The eight bytes before the '\n' of four rows, given the starts of the next rows: a c b d.
inline fn endsOf(a: Row32, b: Row32, c: Row32, d: Row32) Q {
    const P = *align(1) const @Vector(2, u64);
    const x = std.simd.join(@as(P, @ptrCast(a - 17)).*, @as(P, @ptrCast(b - 17)).*);
    const y = std.simd.join(@as(P, @ptrCast(c - 17)).*, @as(P, @ptrCast(d - 17)).*);
    return @shuffle(u64, x, y, [4]i32{ 1, ~@as(i32, 1), 3, ~@as(i32, 3) });
}
/// The lower (0) or upper (1) halves of the eight words, in the order of `at`.
inline fn halves(a: Q, b: Q, comptime i: i32) D {
    return @shuffle(u32, @as(D, @bitCast(a)), @as(D, @bitCast(b)), [8]i32{ i, 2 + i, ~i, ~(2 + i), 4 + i, 6 + i, ~(4 + i), ~(6 + i) });
}
/// Where lane i stands in the vectors: 0 2 4 6 1 3 5 7.
inline fn at(i: usize) usize {
    return (i & 1) * 4 + (i >> 1);
}
/// Another place for a name whose first bytes many names share: from all of its bytes.
noinline fn elsewhere(comptime n: usize, words: [n]u64) u32 {
    @branchHint(.cold);
    var h: u64 = 0;
    for (words) |w| {
        h = (h ^ w) *% K;
        h ^= h >> 32;
    }
    return @truncate(h);
}
/// What the hash of a name is made of,
inline fn folded(k: V) u32 {
    const q: Q = @bitCast(k);
    const w = q[0] ^ q[1];
    return @as(u32, @truncate(w)) ^ @as(u32, @truncate(w >> 32)) << 5;
}
/// and its group, from the hash.
inline fn group(x: u32) u32 {
    return (x ^ x >> 15) & (groups - 1);
}
/// The factor that puts the fewest of these names in the slot of another.
fn bestFactor(names: []const Slot, bits: u5) u32 {
    const taken = reserve(@as(usize, 1) << bits, 0)[0 .. @as(usize, 1) << bits];
    var best = mul;
    var least: u32 = std.math.maxInt(u32);
    var f = mul;
    for (0..100) |_| {
        var clashes: u32 = 0;
        @memset(taken, 0);
        for (names) |*s| {
            const t = &taken[folded(s.key) *% f >> @intCast(32 - @as(u32, bits))];
            clashes += t.*;
            t.* = 1;
        }
        if (clashes < least) {
            least = clashes;
            best = f;
        }
        if (least == 0) break;
        f = f *% 0x915F77F5 | 1;
    }
    return best;
}
/// For each group of names, how far to move its slots so that no two names share one: first the large groups, while there is room.
fn bestMoves(names: []const Slot, bits: u5, f: u32, moves: *[groups]u32) void {
    const slots = @as(usize, 1) << bits;
    const taken = reserve(slots, 0)[0..slots];
    const where: [*]u32 = @ptrCast(@alignCast(reserve(4 * names.len, 0)));
    var start: [groups + 2]u32 = @splat(0);
    for (names) |*s| start[group(folded(s.key) *% f) + 2] += 1;
    var largest: u32 = 0;
    for (2..groups + 2) |g| {
        largest = @max(largest, start[g]);
        start[g] += start[g - 1];
    }
    for (names) |*s| {
        const x = folded(s.key) *% f;
        const place = &start[group(x) + 1];
        where[place.*] = x >> @intCast(32 - @as(u32, bits));
        place.* += 1;
    }
    var n = @min(largest, 32);
    while (n > 0) : (n -= 1) for (moves, 0..) |*move, g| {
        const own = where[start[g]..start[g + 1]];
        if (@min(own.len, 32) != n) continue;
        var best: u32 = 0;
        var least: u32 = std.math.maxInt(u32);
        var m: u32 = 0;
        for (0..256) |_| {
            var clashes: u32 = 0;
            for (own) |a| clashes += taken[a ^ m];
            if (clashes < least) {
                least = clashes;
                best = m;
            }
            if (least == 0) break;
            m = (m + 0x2F35) & @as(u32, @intCast(slots - 1));
        }
        for (own) |a| taken[a ^ best] = 1;
        move.* = best << 6;
    };
}
/// The start of the row that is n rows after the one at p.
fn skip(start: Row32, rows: u32) Row32 {
    var p = start;
    var n = rows;
    while (n > 0) : (p += 32) {
        var m: u32 = @bitCast(load(p) == @as(V, @splat('\n')));
        const here = @popCount(m);
        if (here >= n) {
            for (1..n) |_| m &= m - 1;
            return p + @ctz(m) + 1;
        }
        n -= here;
    }
    return p;
}
/// The start of the row that ends before p.
inline fn rowBefore(end: Row32) Row32 {
    var p = end - 1;
    while (true) : (p -= 32) {
        const m: u32 = @bitCast(load(p - 32) == @as(V, @splat('\n')));
        if (m != 0) return p - @clz(m);
    }
}

const Table = struct {
    base: [*]u8,
    long: [*]Long,
    n: u32 = 0,
    nlong: u32 = 0,
    bits: u5 = small,
    factor: u32 = mul,
    moved: bool = false,
    clashes: u32 = 0, // rounds with a name that wasn't where its hash says, since the last arrangement,
    patience: u32 = some_patience, // and how many are put up with
    wait: i32 = calm, // rounds to go without a surprise before the quick loop is tried again
    waits: i32 = calm,
    wide: bool = false, // a name of 27 bytes is known, for which it can't be used
    used: [*]u32,
    totals: [*]Total,
    moves: [groups]u32 align(64) = undefined, // what is added to the slots of each group of names (by exclusive or), if `moved`
    p: [8]Row32 = undefined,
    end: [8]Row32 = undefined,

    fn init() Table {
        const slots = @sizeOf(Slot) << large;
        const bytes = slots + @sizeOf(Long) * longs;
        const base = reserve(bytes, 0);
        hugePages(base, bytes);
        const lists = mmap(0, max_names * (@sizeOf(Total) + @sizeOf(u32)), prot_read | 2, map_private | map_anonymous, no_file, 0);
        return .{
            .base = base,
            .long = @ptrCast(@alignCast(base + slots)),
            .totals = @ptrFromInt(lists),
            .used = @ptrFromInt(lists + max_names * @sizeOf(Total)),
        };
    }
    inline fn slot(t: *const Table, h: usize) *Slot {
        return @ptrCast(@alignCast(t.base + h));
    }

    /// The offset of the slot of this key; a new key gets one.
    noinline fn find(t: *Table, k: V) u32 {
        const mask = ((@as(u32, 1) << t.bits) - 1) << 6;
        const x = folded(k) *% t.factor;
        var h = x >> (26 - t.bits) & mask;
        if (t.moved) h ^= t.moves[group(x)];
        var tries: u32 = 1;
        while (true) : (tries += 1) {
            const s = t.slot(h);
            const key: V = s.key;
            if (none(key ^ k)) return h;
            if (none(key)) {
                if (t.n == max_names) fail("too many names");
                s.key = k;
                s.acc = empty;
                if (s.key[31] == 0 and s.key[26] != 0) t.wide = true;
                t.used[t.n] = h;
                t.totals[t.n] = .{ .n = 0, .sum = 0, .min = 9999, .max = -9999 };
                t.n += 1;
                return h;
            }
            h = (if (tries == 8) elsewhere(4, @bitCast(k)) else h + 64) & mask;
        }
    }
    /// Gives the names known by now places without clashes: a name that isn't where its hash says costs far more than another.
    noinline fn arrange(t: *Table) void {
        @branchHint(.cold);
        t.flush(); // `moved` changes the form of the sums, which are empty now
        const n = t.n;
        const old: [*]Slot = @ptrCast(@alignCast(reserve(n * @sizeOf(Slot), 0)));
        const totals: [*]Total = @ptrCast(@alignCast(reserve(n * @sizeOf(Total), 0)));
        @memcpy(totals[0..n], t.totals[0..n]);
        for (t.used[0..n], old) |h, *s| {
            s.* = t.slot(h).*;
            t.slot(h).* = std.mem.zeroes(Slot);
        }
        t.bits = if (n > many) large else small;
        t.moved = n > few;
        t.factor = if (t.moved) mul else bestFactor(old[0..n], t.bits);
        if (t.moved) bestMoves(old[0..n], t.bits, t.factor, &t.moves);
        t.n = 0;
        for (old[0..n]) |*s| _ = t.find(s.key);
        @memcpy(t.totals[0..n], totals[0..n]);
    }
    /// What the entry at i and a longer name of n bytes differ in.
    inline fn differsLong(t: *Table, i: usize, n: usize, v: [4]V) V {
        const q: Row32 = &t.long[i].name;
        // The second half of the entry is looked at only for a name that has one, which spares a cache miss: else an entry that is the same so far has ended, too.
        // By a mask, or the compiler makes a branch of it, which would be hard to foresee.
        const zeros = @intFromPtr(&first128) + 128;
        const rest: Row32 = @ptrFromInt(zeros +% ((@intFromPtr(q) + 64 -% zeros) & hold(@as(usize, 0) -% @intFromBool(n >= 64))));
        return (load(q) ^ v[0]) | (load(q + 32) ^ v[1]) | (load(rest) ^ v[2]) | (load(rest + 32) ^ v[3]);
    }
    /// The entry of a longer name that is not at `first_place`, where its hash says. A new name gets one.
    noinline fn findLong(t: *Table, p: Row32, n: usize, first_place: usize) usize {
        @branchHint(.cold);
        var i = first_place;
        var v: [4]V = undefined;
        const m = @as(Row32, &first128) + 128 - n;
        for (0..4) |k| v[k] = load(p + 32 * k) & load(m + 32 * k);
        var tries: u32 = 1;
        while (!none(t.differsLong(i, n, v))) : (tries += 1) {
            if (word(&t.long[i].name) == 0) {
                t.nlong += 1;
                if (t.nlong == longs / 2) fail("too many names");
                @memcpy(t.long[i].name[0..n], p[0..n]);
                break;
            }
            i = (if (tries == 8) elsewhere(16, @bitCast(v)) else i + 1) & (longs - 1);
        }
        return i;
    }
    /// A row of more than 32 bytes, its first in r0. Returns the key that stands in for its name; e becomes the offset of its last byte.
    inline fn longRow(t: *Table, p: Row32, r0: V, e: *usize) V {
        var v = [4]V{ r0, load(p + 32), load(p + 64), load(p + 96) };
        const lo = ends(v[0]) | @as(u64, ends(v[1])) << 32;
        const hi = ends(v[2]) | @as(u64, ends(v[3])) << 32;
        const n = @as(usize, @ctz(lo)) + (@ctz(hi) & 0 -% @as(usize, @intFromBool(lo == 0))); // @ctz(0) is 64
        e.* = n + 3 + (@ctz(~@as(u32, @truncate(word(p + n + 1))) & 0x10101000) >> 3);
        const m = @as(Row32, &first128) + 128 - n;
        inline for (0..4) |i| v[i] &= load(m + 32 * i);
        const hash = ((word(p) *% K ^ word(p + 8)) *% K ^ word(p + n - 8)) *% K;
        var i: usize = hash >> (64 - long_bits);
        if (!none(t.differsLong(i, n, v))) i = t.findLong(p, n, i);
        // made here and not kept in the entry, so that nothing has to wait for it
        return @bitCast(Q{ hash, i, 0, 1 << 56 });
    }
    noinline fn keyAt(t: *Table, p: Row32, e: *usize) V {
        const r = load(p);
        const m = ends(r);
        e.* = @ctz(m & (m -% 1));
        return if (e.* == 32) t.longRow(p, r, e) else first(r, @ctz(m));
    }
    /// One row, without the vectors. Returns the start of the next.
    noinline fn oneRow(t: *Table, start: Row32) Row32 {
        var e: usize = undefined;
        const h = t.find(t.keyAt(start, &e));
        const p = start + e;
        const c = [6]i32{ 0, (p - 1)[0], 0, (p - 3)[0], (p - 4)[0], (p - 5)[0] };
        var v = (c[3] - '0') * 10 + c[1] - '0';
        var negative = c[4] == '-';
        if (!negative and c[4] != ';') {
            v += (c[4] - '0') * 100;
            negative = c[5] == '-';
        }
        if (negative) v = -v;
        const x = bias + v;
        const neg = if (t.moved) -x else bias - v;
        const a = &t.slot(h).acc[0];
        a.sum += if (t.moved) @as(u64, @intCast(x)) | 1 << sum_bits else @as(u64, @intCast(x)) << 32 | @as(u64, @intCast(neg));
        a.min = @min(a.min, x);
        a.neg = @min(a.neg, neg);
        return p + 1;
    }
    /// Some name of the round is not where its hash says. The rows are `back` rows before p.
    noinline fn lookup(t: *Table, p: *const [8]Row32, back: u32, off: *volatile [8]u32) void {
        @branchHint(.cold);
        t.clashes += 1;
        var q = p.*;
        for (&q) |*r| for (0..back) |_| {
            r.* = rowBefore(r.*);
        };
        var todo: u32 = 0;
        var long: u32 = 0;
        var k: [8]V = undefined;
        for (0..8) |i| {
            const r = load(q[i]);
            const m = ends(r);
            long |= @as(u32, @intFromBool(m & (m -% 1) == 0)) << @intCast(i);
            k[i] = first(r, @ctz(m));
            todo |= @as(u32, @intFromBool(!none(k[i] ^ @as(V, t.slot(off[at(i)]).key)))) << @intCast(i);
        }
        todo |= long;
        while (todo != 0) : (todo &= todo - 1) {
            const i: usize = @ctz(todo);
            var e: usize = undefined;
            off[at(i)] = t.find(if (long >> @intCast(i) & 1 != 0) t.keyAt(q[i], &e) else k[i]);
        }
    }

    /// Finds the ends of the name and of the row of a lane, keeps the name, goes to the next row.
    inline fn split(t: *Table, comptime fetch: bool, comptime quick: bool, p: *Row32, table: Row32, rounds: *i32) V {
        if (fetch) @prefetch(p.* + ahead, .{ .rw = .read, .locality = 3, .cache = .data });
        const r = load(p.*);
        const m = ends(r);
        const last: usize = @ctz(m & (m -% 1));
        var k: V = undefined;
        if (!quick and last == 32) {
            @branchHint(.unlikely);
            var e: usize = undefined;
            k = t.longRow(p.*, r, &e);
            rounds.* -= @intCast(e >> 5);
            p.* = hold(p.* + e + 1);
        } else {
            k = keep(r, table, @ctz(m));
            if (quick) k = holdVector(k); // else it is put off, past the way out
            p.* = hold(p.* + last + 1);
        }
        return k;
    }
    /// The name of lane i against that of its slot.
    inline fn differs(base: [*]u8, off: *volatile [8]u32, k: V, comptime i: usize) V {
        return k ^ @as(*const V, @ptrCast(@alignCast(base + off[comptime at(i)]))).*;
    }
    inline fn add2(base: [*]u8, off: *volatile [8]u32, v: Q, comptime i: usize) void { // to two accumulators at once
        const a: *@Vector(2, u64) = @ptrCast(@alignCast(base + 32 + @as(usize, off[comptime at(i)])));
        const b: *@Vector(2, u64) = @ptrCast(@alignCast(base + 48 + @as(usize, off[comptime at(i + 1)])));
        const old: Q = std.simd.join(a.*, b.*);
        const low: I = @min(@as(I, @bitCast(old)), @as(I, @bitCast(v)));
        // held, else it is done in halves
        const new: Q = @bitCast(holdVector(@bitCast(@shuffle(u64, old +% v, @as(Q, @bitCast(low)), [4]i32{ 0, ~@as(i32, 1), 2, ~@as(i32, 3) }))));
        a.* = @shuffle(u64, new, undefined, [2]i32{ 0, 1 });
        b.* = @shuffle(u64, new, undefined, [2]i32{ 2, 3 });
    }
    /// The temperatures, in the form of a table that is `moved` or not.
    inline fn add(base: [*]u8, off: *volatile [8]u32, t: I, comptime moved: bool) void {
        const x = t +% @as(I, @splat(bias));
        if (!moved) {
            const neg = @as(I, @splat(bias)) -% t;
            // held, else the compiler runs out of registers
            const low: I = @bitCast(holdVector(@bitCast(@shuffle(i32, x, neg, [8]i32{ 0, ~@as(i32, 0), 1, ~@as(i32, 1), 4, ~@as(i32, 4), 5, ~@as(i32, 5) }))));
            add2(base, off, @bitCast(@shuffle(i32, low, undefined, [8]i32{ 1, 0, 0, 1, 5, 4, 4, 5 })), 0);
            add2(base, off, @bitCast(@shuffle(i32, low, undefined, [8]i32{ 3, 2, 2, 3, 7, 6, 6, 7 })), 2);
            const high = @shuffle(i32, x, neg, [8]i32{ 2, ~@as(i32, 2), 3, ~@as(i32, 3), 6, ~@as(i32, 6), 7, ~@as(i32, 7) });
            add2(base, off, @bitCast(@shuffle(i32, high, undefined, [8]i32{ 1, 0, 0, 1, 5, 4, 4, 5 })), 4);
            add2(base, off, @bitCast(@shuffle(i32, high, undefined, [8]i32{ 3, 2, 2, 3, 7, 6, 6, 7 })), 6);
            return;
        }
        const one: I = @splat(1 << (sum_bits - 32));
        const neg = @as(I, @splat(0)) -% x;
        const lower = [8]i32{ 0, ~@as(i32, 0), 1, ~@as(i32, 1), 4, ~@as(i32, 4), 5, ~@as(i32, 5) };
        const upper = [8]i32{ 2, ~@as(i32, 2), 3, ~@as(i32, 3), 6, ~@as(i32, 6), 7, ~@as(i32, 7) };
        const left = [4]i32{ 0, ~@as(i32, 0), 2, ~@as(i32, 2) };
        const right = [4]i32{ 1, ~@as(i32, 1), 3, ~@as(i32, 3) };
        const s1: Q = @bitCast(@shuffle(i32, x, one, lower));
        const s2: Q = @bitCast(@shuffle(i32, x, one, upper));
        const m1: Q = @bitCast(@shuffle(i32, x, neg, lower));
        const m2: Q = @bitCast(@shuffle(i32, x, neg, upper));
        add2(base, off, @shuffle(u64, s1, m1, left), 0);
        add2(base, off, @shuffle(u64, s1, m1, right), 2);
        add2(base, off, @shuffle(u64, s2, m2, left), 4);
        add2(base, off, @shuffle(u64, s2, m2, right), 6);
    }

    /// Rounds of eight rows, one per lane; every lane has at least row_max * rounds bytes left. The quick loop returns how many are left.
    /// quick: without a branch for long rows. With a name of up to 26 bytes the end of the row is among the first 33, so if it isn't among the 32 it is
    /// the next. A longer name leads anywhere, but is in no slot while `wide` isn't set; on a name that isn't in its slot the quick loop ends.
    noinline fn run(t: *Table, comptime fetch: bool, comptime moved: bool, comptime quick: bool, start: i32) i32 {
        var rounds = start;
        const base = t.base;
        var offsets: [8]u32 align(32) = undefined;
        const off: *volatile [8]u32 = &offsets;
        const factor: D = @splat(t.factor);
        const shift: @Vector(8, u5) = @splat(@intCast(26 - @as(u32, t.bits)));
        const mask: D = @splat(((@as(u32, 1) << t.bits) - 1) << 6);
        const table = @as(Row32, &first32) + 32; // its address is a constant and takes no register
        var p = t.p;
        var k: [8]V = undefined;
        var x: I = undefined;
        var d: V = undefined;
        inline for (0..8) |i| k[i] = t.split(fetch, quick, &p[i], table, &rounds);
        while (true) {
            // the hash of the names, as the offsets of their slots
            const n0 = fold(k[0], k[2], k[1], k[3]);
            const n1 = fold(k[4], k[6], k[5], k[7]);
            const h = (halves(n0, n1, 0) ^ (halves(n0, n1, 1) << @splat(5))) *% factor;
            @as(*volatile D, @ptrCast(@alignCast(off))).* = h >> shift & mask;
            if (moved) {
                var of_group: [8]u32 align(32) = undefined;
                const g: *volatile [8]u32 = &of_group;
                @as(*volatile D, @ptrCast(@alignCast(g))).* = (h ^ h >> @splat(15)) & @as(D, @splat(groups - 1)); // as in group()
                inline for (0..8) |i| off[i] = hold(@as([*]const u32, &t.moves)[g[i]]) ^ off[i];
            }

            // The temperatures, from the eight bytes before the end of the row: lo = .. .. .. c0, hi = c1 c2 '.' c4.
            // c1 is a digit, or '-' (then c0 is ';'), or ';' (then c0 belongs to the name).
            // endsOf is better with the quick loop, and worse with many names.
            const a = if (moved) quads(p[0] - 9, p[2] - 9, p[1] - 9, p[3] - 9) else endsOf(p[0], p[1], p[2], p[3]);
            const b = if (moved) quads(p[4] - 9, p[6] - 9, p[5] - 9, p[7] - 9) else endsOf(p[4], p[5], p[6], p[7]);
            const lo = halves(a, b, 0);
            const hi = halves(a, b, 1);
            // the sign: c0 as it is, or ';' turned into '-', or a byte that no name ends with
            const sign = @as(D, @bitCast(pick(comptime twice(.{ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0, '-' ^ ';', 0, 0 }), @bitCast(hi)))) ^ (lo >> @splat(24));
            const s = @select(i32, sign == @as(D, @splat('-')), @as(I, @splat(-1)), @as(I, @splat(0)));
            const digits = pick(comptime twice(.{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0 }), @bitCast(hi));
            const pairs = @"llvm.x86.avx2.pmadd.ub.sw"(digits, comptime @bitCast(@as(D, @splat(0x01000a64))));
            x = @"llvm.x86.avx2.pmadd.wd"(pairs, @bitCast(s | @as(I, @splat(0x00010001))));

            d = differs(base, off, k[0], 0);
            rounds -= 1;
            if (rounds <= 0) break;
            inline for (0..7) |i| {
                k[i] = t.split(fetch, quick, &p[i], table, &rounds);
                d = holdVector(d | differs(base, off, k[i + 1], i + 1));
            }
            k[7] = t.split(fetch, quick, &p[7], table, &rounds);
            if (!none(d)) {
                @branchHint(.unlikely);
                if (quick) return rounds + 1;
                const q = p;
                t.lookup(&q, 2, off);
            }
            add(base, off, x, moved);
        }
        inline for (1..8) |i| d |= differs(base, off, k[i], i);
        if (quick and !none(d)) return 1;
        t.p = p;
        if (!none(d)) t.lookup(&t.p, 1, off);
        add(base, off, x, moved);
        return 0;
    }
    /// As many rounds as the lanes have bytes for, in the loop that suits.
    fn runs(t: *Table, comptime fetch: bool, least: u32) void {
        if (t.wait <= 0 and !t.wide and !t.moved) {
            const rounds = @min(least / row_max, quick_rounds);
            const left = t.run(fetch, false, true, rounds);
            if (left > 0) { // those are for the other loop
                for (&t.p) |*p| p.* = skip(p.*, @intCast(rounds - left));
                t.waits *|= 2;
                t.wait = t.waits;
            }
            return;
        }
        const rounds: i32 = @intCast(least / 32);
        const clashes = t.clashes;
        _ = if (t.moved) t.run(fetch, true, false, rounds) else t.run(fetch, false, false, rounds);
        t.wait = if (t.clashes == clashes) t.wait -| rounds else t.waits;
    }

    inline fn remaining(t: *const Table, i: usize) isize {
        return @as(isize, @bitCast(@intFromPtr(t.end[i]))) - @as(isize, @bitCast(@intFromPtr(t.p[i])));
    }
    /// The first row that starts at p or later, or `to`: the last row may lack its '\n'.
    fn rowAfter(start: Row32, to: Row32) Row32 {
        var p = start - 1;
        while (@intFromPtr(p) < @intFromPtr(to)) : (p += 1) if (p[0] == '\n') return p + 1;
        return to;
    }
    /// All rows that start in from..to. There is a '\n' before `from`, and there are 256 bytes after `to`.
    noinline fn scan(t: *Table, comptime fetch: bool, from: Row32, to: Row32) void {
        const stop = @intFromPtr(to);
        var next = from;
        t.p = @splat(to);
        t.end = @splat(to);
        all: while (true) {
            var least: isize = std.math.maxInt(isize);
            for (0..8) |i| {
                while (t.remaining(i) < row_max) { // no round takes more of a lane than that, except for long rows, which it counts
                    while (@intFromPtr(t.p[i]) < @intFromPtr(t.end[i])) t.p[i] = t.oneRow(t.p[i]);
                    if (@intFromPtr(next) < stop) {
                        t.p[i] = rowAfter(next, to);
                        next = if (stop - @intFromPtr(next) > piece + piece / 2) next + piece else to;
                        t.end[i] = next;
                        continue;
                    }
                    // nothing new: take half of the longest lane
                    var j: usize = 0;
                    for (1..8) |l| if (t.remaining(l) > t.remaining(j)) {
                        j = l;
                    };
                    if (t.remaining(j) < 1024) break :all;
                    t.p[i] = rowAfter(t.p[j] + @as(usize, @intCast(t.remaining(j))) / 2, t.end[j]);
                    t.end[i] = t.end[j];
                    t.end[j] = t.p[i];
                }
            }
            for (0..8) |i| least = @min(least, t.remaining(i));
            t.runs(fetch, @intCast(least));
            if (t.clashes > t.patience) {
                t.arrange();
                t.clashes = 0;
                t.patience *= 2;
            }
        }
        for (0..8) |i| while (@intFromPtr(t.p[i]) < @intFromPtr(t.end[i])) {
            t.p[i] = t.oneRow(t.p[i]);
        };
    }
    /// Moves the sums to the totals, before one can run over. With n rows and x the sum of their t + 1000, a sum is x * 2^32 + 2000 * n - x:
    /// divided by 2^32 - 1 that gives x, and 2000 * n as the rest, as long as both are smaller, for 2.1 million rows. That form takes fewer instructions,
    /// but with many names it costs more to come by here so often: a `moved` table has the count above the sum, good for a hundred million rows.
    fn flush(t: *Table) void {
        const one: u64 = std.math.maxInt(u32);
        for (t.used[0..t.n], t.totals[0..t.n]) |h, *s| {
            for (&t.slot(h).acc) |*a| {
                if (a.sum == 0) continue;
                const x = if (t.moved) a.sum & ((1 << sum_bits) - 1) else a.sum / one;
                const n = if (t.moved) a.sum >> sum_bits else a.sum % one / (2 * bias);
                s.n += n;
                s.sum += @as(i64, @intCast(x)) - @as(i64, @intCast(n * bias));
                s.min = @min(s.min, a.min - bias);
                s.max = @max(s.max, @as(i32, if (t.moved) -bias else bias) - a.neg);
            }
            t.slot(h).acc = empty;
        }
    }
    fn name(t: *const Table, i: usize) []const u8 {
        const key = &t.slot(t.used[i]).key;
        const all: [*:0]const u8 = if (key[31] != 0) @ptrCast(&t.long[@as(u32, @bitCast(key[8..12].*))].name) else @ptrCast(key);
        return std.mem.span(all);
    }
};

var file: usize = 0;
var size: usize = 0;
var huge_pages = false;
var next_unit: usize = 0;

fn now() i64 {
    var t: [2]i64 = undefined;
    _ = linux.syscall2(.clock_gettime, 1, @intFromPtr(&t));
    return t[0] * 1_000_000_000 + t[1];
}
/// Takes units of the file until none is left.
fn work(out: *Table) void {
    var t = Table.init();
    const m = reserve(unit + huge, huge);
    (m - 1)[0] = '\n';
    var b = reserve(2 * huge, 0);
    hugePages(b, 2 * huge);
    b += 4096;
    (b - 1)[0] = '\n';
    var best = [2]i64{ std.math.maxInt(i64), std.math.maxInt(i64) }; // shortest time for a unit, each way
    var tried: u32 = 0;
    var done: usize = 0;
    while (true) {
        const from = @atomicRmw(usize, &next_unit, .Add, unit, .monotonic);
        if (from >= size) break;
        const to = @min(from + unit, size);
        // Two ways: mapped with prefetching, or copied. On huge pages mapping always wins, there the other way is without prefetching.
        // The first unit fills the table and does not count, the next four are tried in turn. It starts with mapping: then each timed one also frees the last.
        const fetch = if (tried < 5) tried & 1 == 0 else best[1] < best[0];
        const start = if (tried < 5) now() else 0;
        if (fetch or huge_pages) look(&t, fetch, m, from, to) else copy(&t, b, from, to);
        if (tried < 5) {
            const time = &best[@intFromBool(fetch)];
            if (tried > 0) time.* = @min(time.*, now() - start);
            tried += 1;
        }
        done += unit;
        if (done >= @as(usize, if (t.moved) flush_moved_after else flush_after)) {
            t.flush();
            done = 0;
        }
    }
    t.flush();
    out.* = t;
}
/// Rows of the file that start in from..to, mapped at m, in place of the last ones. Not the whole file at once: the pages would pile up, and GitHub's
/// machines slow a process with a large address space down.
fn look(t: *Table, fetch: bool, m: [*]u8, from: usize, to: usize) void {
    const lead: usize = if (from == 0) 0 else if (huge_pages) huge else 4096;
    const end = @min(to + 4096, size);
    _ = mmap(@intFromPtr(m) - lead, end - from + lead, prot_read, map_private | map_fixed, file, from - lead);
    // zeros after the end of the file, also where that is the end of a page
    if (end == size) _ = mmap(@intFromPtr(m) + std.mem.alignForward(usize, end - from, 4096), 4096, prot_read, map_private | map_fixed | map_anonymous, no_file, 0);
    if (fetch) t.scan(true, m, m + (to - from)) else t.scan(false, m, m + (to - from));
}
/// Rows of the file that start in first..last, read into a buffer that fits the cache.
fn copy(t: *Table, b: [*]u8, start: usize, last: usize) void {
    var from = start;
    while (from < last) : (from += window) {
        const to = @min(from + window, last);
        const lead: usize = if (from != 0) 64 else 0;
        const buffer = (b - lead)[0 .. lead + to - from + 256];
        var n: usize = 0;
        while (n < buffer.len) {
            const k = check(linux.syscall4(.pread64, file, @intFromPtr(buffer.ptr) + n, buffer.len - n, from - lead + n), "read");
            if (k == 0) break;
            n += k;
        }
        if (n < lead + to - from) fail("the file shrank");
        @memset(buffer[n..], 0);
        t.scan(false, b, b + (to - from));
    }
}

const Result = struct { name: []const u8, t: Total };
/// Adds a name of a thread to the rows, which `places` finds by a hash: the number of a row, plus one.
fn join(rows: [*]Result, n: *u32, places: []u32, new: Result) void {
    var h: u32 = @intCast(new.name.len);
    for (new.name) |c| h = (h ^ c) *% mul;
    h ^= h >> 15;
    while (true) : (h +%= 1) {
        const place = &places[h & (places.len - 1)];
        if (place.* == 0) {
            rows[n.*] = new;
            n.* += 1;
            place.* = n.*;
            return;
        }
        const a = &rows[place.* - 1];
        if (!std.mem.eql(u8, a.name, new.name)) continue;
        a.t = .{ .n = a.t.n + new.t.n, .sum = a.t.sum + new.t.sum, .min = @min(a.t.min, new.t.min), .max = @max(a.t.max, new.t.max) };
        return;
    }
}
/// By UTF-16 units, as Java orders strings: what UTF-8 starts with 0xF0 and more comes before 0xEE and 0xEF.
fn javaOrder(_: void, a: Result, b: Result) bool {
    const n = @min(a.name.len, b.name.len);
    for (a.name[0..n], b.name[0..n]) |x, y| if (x != y) return rank(x) < rank(y);
    return a.name.len < b.name.len;
}
fn rank(c: u8) u32 {
    return if (c == 0xEE or c == 0xEF) @as(u32, c) + 0x20 else c;
}
/// In tenths, half up, as the Java baseline and the winning entry; in steps, as they do it.
fn mean(t: Total) i32 {
    const x = @as(f64, @floatFromInt(t.sum)) / 10.0 / @as(f64, @floatFromInt(t.n)) * 10.0;
    const f = @floor(x); // not floor(x + 0.5): that sum rounds 0.49999999999999994 up to 1
    return @as(i32, @trunc(f)) + @intFromBool(x - f >= 0.5);
}
fn put(w: *[*]u8, s: []const u8) void {
    @memcpy(w.*[0..s.len], s);
    w.* += s.len;
}
fn tenths(w: *[*]u8, v: i32) void {
    if (v < 0) put(w, "-");
    const u = @abs(v);
    if (u >= 1000) put(w, &.{@intCast('0' + u / 1000)});
    if (u >= 100) put(w, &.{@intCast('0' + u / 100 % 10)});
    put(w, &.{ @intCast('0' + u / 10 % 10), '.', @intCast('0' + u % 10) });
}

pub fn main(init: std.process.Init.Minimal) void {
    var args = init.args.iterate();
    _ = args.next();
    const path = args.next() orelse fail("usage: rows FILE");
    file = check(linux.syscall3(.open, @intFromPtr(path.ptr), 0, 0), "cannot open the file");
    var st: [18]u64 = undefined; // struct stat: st_size and st_blksize are its 7th and 8th word
    _ = check(linux.syscall2(.fstat, file, @intFromPtr(&st)), "stat");
    size = st[6];
    huge_pages = st[7] >= huge; // what a tmpfs with huge pages says
    var cpus: [128]u64 = @splat(0); // the processors this process may use: evaluate.sh runs under numactl --physcpubind=0-7
    _ = check(linux.syscall3(.sched_getaffinity, 0, @sizeOf(@TypeOf(cpus)), @intFromPtr(&cpus)), "affinity");
    var count: usize = 0;
    for (cpus) |c| count += @popCount(c);

    const tables: [*]Table = @ptrCast(@alignCast(reserve(count * @sizeOf(Table), 0)));
    const threads: [*]std.Thread = @ptrCast(@alignCast(reserve(count * @sizeOf(std.Thread), 0)));
    for (1..count) |i| threads[i] = std.Thread.spawn(.{ .stack_size = 1 << 20 }, work, .{&tables[i]}) catch fail("thread");
    work(&tables[0]);
    for (threads[1..count]) |t| t.join();

    // the threads' names joined, and then sorted: each name only once
    var most: usize = 512;
    for (tables[0..count]) |*t| most += t.n;
    const rows: [*]Result = @ptrCast(@alignCast(reserve(most * @sizeOf(Result), 0)));
    const room = std.math.ceilPowerOfTwo(usize, 2 * most) catch unreachable;
    const places = @as([*]u32, @ptrCast(@alignCast(reserve(4 * room, 0))))[0..room];
    var n: u32 = 0;
    for (tables[0..count]) |*t| for (0..t.n) |i| join(rows, &n, places, .{ .name = t.name(i), .t = t.totals[i] });
    std.mem.sortUnstable(Result, rows[0..n], {}, javaOrder);
    const out = reserve(n * 140 + 16, 0);
    var w = out;
    put(&w, "{");
    for (rows[0..n], 0..) |*row, i| {
        const t = &row.t;
        if (i > 0) put(&w, ", ");
        put(&w, row.name);
        put(&w, "=");
        tenths(&w, t.min);
        put(&w, "/");
        tenths(&w, mean(t.*));
        put(&w, "/");
        tenths(&w, t.max);
    }
    put(&w, "}\n");
    var q = out;
    while (@intFromPtr(q) < @intFromPtr(w)) q += check(linux.syscall3(.write, 1, @intFromPtr(q), @intFromPtr(w) - @intFromPtr(q)), "write");
    linux.exit_group(0); // leaves the memory to the kernel
}
