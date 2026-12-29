// Loop rewrites (python loop_to_setmem, loop_to_setmem_from_storage,
// propagate_storage_in_loops, replace_while_var; asm loops.s), each sound by
// construction:
//
//  - loop_to_setmem: WHILE(cond, {SETMEM(RANGE(p, 32), v), CONTINUE(id, S)},
//    id, S0) whose induction is proven (trips, the last value of every
//    variable), p made of the loop's variables and what the loop doesn't
//    change, moving by D = +-32 every iteration: the iterations write [p0,
//    p0 + 32 trips) (D = 32) or [p_end + 32, p0 + 32) (D = -32), p0 = p at
//    the start, p_end = p after the last iteration - the variables' last
//    values (evaluated where the loop starts), then one SETMEM; the proofs
//    under the path's facts (loops_to_setmems carries them: `require len <=
//    2^32`...) and, for the counter's wrap, lot 4's memory model:
//      v = 0                    SETMEM(range, 0)
//      v = MEM(RANGE(q, 32)), q moving by D too: SETMEM(range, MEM(range of
//          q)), a copy - one SETMEM reads all of its source before it writes,
//          the loop reads each word before the iterations after it write:
//          the same when the loop never reads what it wrote before - its
//          source not behind its destination (D = 32: q0 >= p0, or the two
//          apart), proven; else only `dubious` (python's "we should check
//          for overwrites here, but skipping for now"). A copy in words of L
//          bytes whose two buffers are apart for their L bytes alone (a
//          string packed right behind another: the last word read past L
//          bytes is in the destination) is the copy of L bytes where the next
//          line writes over what the last word left past them (tail_covered)
//      v = CALLDATALOAD(q), q moving by D: SETMEM(range, CALLDATA_BYTES(...))
//      (r12) the same of W bytes at each turn, W below 32: D = W or -W, the
//          source a MEM or the calldata's bytes of W bytes too (a copy byte
//          by byte: nothing in the above is of a word's)
//      v = STORAGE(256, 0, q), q moving by D / 32: SETMEM(range,
//          STORAGE_RANGE(q_lo, trips)), the words of the slots from q_lo on
//          (python's loop_to_setmem_from_storage; the loop's only write is
//          the SETMEM: each iteration reads the storage as it was)
//      (r12) v = one of these words read as a value - its low bits (an
//          address, a uintN), those sign-extended, its high bits, whether it
//          isn't 0 -: SETMEM(range, WORDS(kind, bits, the words)), each word
//          of the range so read (mem::words). A read of the last m < 32
//          bytes of a word of memory is one of its low bits, where the
//          lowest of the words doesn't start below 0
//    An address (or the bound) may read memory that only the loop's own
//    write could change (the free memory pointer: mem[64] + 32 + idx; while
//    idx < mem[128]) when that write over all the iterations misses it. In
//    loops_to_setmems (given a function's whole trace) the body may also
//    start with a SETVAR of the SETMEM's value to a name the function never
//    reads (kept by lot 7 for msize), dropped. loops_to_setmems also
//    unrolls a loop that runs its body once or never (run_through,
//    unroll.cpp: the tail of a copy of 20 bytes in words...; a few times where
//    RewriteOptions::unroll asks), a loop whose body
//    never jumps back to it as its start values and `if cond: body`
//    (never_loops: no CONTINUE left, no BREAK), or a few times when
//    its body only copies elements of memory the lines before it wrote
//    (run_few: a few constants copied element by element, a cleanup mask
//    on each; the lines before it: its trace's so far, those before the
//    IFs it is in, and the dispatcher's - RewriteOptions::entry_lines,
//    whose floors (mem[64] = 128) the walk starts from, as cleanup_mems
//    and cleanup_vars do), and drops a loop
//    whose body only moves its variables (a copy whose writes were dead)
//    when its induction proves it ends: its variables' last values set. A
//    copy in words of L bytes is cut to L where the next line writes 32
//    bytes or more at its end (solc's cleanup word; cut_tail). And it makes a loop
//    whose one write is a STORE of a word one STORE_RANGE (to_store: the
//    words of memory, the calldata, the storage, or zeroes, set in
//    consecutive slots).
//  - propagate_storage_in_loops: a loop variable v starting at h + k (h a
//    SHA3 term the loop doesn't change: a storage array's start) as v' = v -
//    h: its start k, every read of it in the loop v' + h, every write of it
//    there (its CONTINUEs', its setvars) e - h; after the loop v = v' + h set
//    back (lot 7 drops it when nothing reads it). Exact whatever the steps,
//    made only where they're additive (python's condition: v + d, a
//    pointer's step; a hash's step moved reads sha3(v' + h) - h).
//  - rename_var: every occurrence of a name.
#include "loops/loops.hpp"

#include <algorithm>
#include <bit>
#include <memory_resource>
#include <unordered_map>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/entail.hpp"
#include "algebra/facts.hpp"
#include "simplify/floor.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/linear.hpp"
#include "algebra/masks.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "loops/internal.hpp"
#include "mem/memory.hpp"
#include "mem/why.hpp"
#include "simplify/effects.hpp"

namespace pan::loops {

using namespace detail;

namespace {

Value small(i64 x) { return Value::small(x); }

}  // namespace

namespace {

// what a line writes but variables, as the content flags of the facts it
// may make wrong
u8 changed_flags(const simplify::EffectSummary& s) {
    u8 f = 0;
    // (a write of memory changes msize too; a read of memory - a SETVAR of
    // a MEM - changes msize only: the facts that read memory stay)
    if (s.writes & simplify::S_MEM) f |= F_MEM | F_MSIZE;
    else if (s.writes & simplify::S_MSIZE) f |= F_MSIZE;
    if (s.writes & simplify::S_STORAGE) f |= F_STORAGE;
    if (s.writes & (simplify::S_TRANSIENT | simplify::S_ACCOUNT | simplify::S_CALLRES)) f |= F_STATE;
    return f;
}

// the facts but those that read one of the names (a LIST)
alg::Facts forget_names(const alg::Facts& facts, Value names) {
    if (!names.is_list() || names.size() == 0) return facts;
    const std::span<const Value> ns = names.args();
    // (by what the expression's summary says it reads, where it names them)
    const auto reads = [&](Value v) {
        if (v.nil()) return false;
        const simplify::EffectSummary& s = simplify::summary(v);
        if (!(s.reads & simplify::S_VARS)) return false;
        if ((s.reads_any & simplify::S_VARS) || s.var_reads.nil()) return reads_any(v, ns);
        const std::span<const Value> read = s.var_reads.args();
        return std::any_of(ns.begin(), ns.end(), [&](Value n) { return std::find(read.begin(), read.end(), n) != read.end(); });
    };
    // (a condition's c is its negation)
    return facts.kept_if([&](const alg::Fact& f) { return !(reads(f.a) || reads(f.b) || (f.kind != alg::FactKind::Cond && reads(f.c))); });
}

// the facts that still hold after the line: those reading what it changes
// dropped (the variables it sets by name when it says which)
alg::Facts forget(const alg::Facts& facts, Value line) {
    if (facts.empty()) return facts;
    const simplify::EffectSummary& s = simplify::summary(line);
    const u8 f = changed_flags(s);
    alg::Facts r = f ? facts.forget_flags(f) : facts;
    if (s.writes & simplify::S_VARS) {
        if ((s.writes_any & simplify::S_VARS) || s.var_writes.nil())
            r = r.forget_flags(F_VAR);
        else
            r = forget_names(r, s.var_writes);
    }
    return r;
}

// the facts but those of the variables the line sets
alg::Facts forget_vars(const alg::Facts& facts, Value line) {
    const simplify::EffectSummary& s = simplify::summary(line);
    if (facts.empty() || !(s.writes & simplify::S_VARS)) return facts;
    if ((s.writes_any & simplify::S_VARS) || s.var_writes.nil()) return facts.forget_flags(F_VAR);
    return forget_names(facts, s.var_writes);
}

}  // namespace

alg::Facts detail::forget_line(const alg::Facts& facts, Value line) { return forget(facts, line); }

namespace {

// The range a loop writes over all its iterations (made of the values where
// it starts) misses every memory range x reads, each made of what the loop
// doesn't change (not its variables, not what's in memory): then no
// iteration's write changes what x reads - by induction, each reads it as
// it was where the loop starts.
bool misses(Value dst, Value x, std::span<const Value> ns, const alg::Facts* facts) {
    const simplify::EffectSummary& e = simplify::summary(x);
    if (!(e.reads & simplify::S_MEM)) return true;
    if ((e.reads_any & simplify::S_MEM) || e.mem_reads.nil()) return false;
    for (Value r : e.mem_reads.args()) {
        if (reads_any(r, ns) || (simplify::summary(r).reads & simplify::S_MEM)) return false;
        if (mem::overlaps(dst, r, facts) != Tri::False) return false;
    }
    return true;
}

// the names no line of the function reads (its trace's summary)
struct Unread {
    bool known = false;
    Value reads;  // LIST of the names read anywhere, NIL for none
    bool has(Value n) const {
        if (!known || !n.is_name()) return false;
        if (reads.nil()) return true;
        for (Value x : reads.args())
            if (x == n) return false;
        return true;
    }
};

// a word's 32 bytes written as they are: SIZED(32, x) is x
Value word_value(Value x) { return x.is(Op::SIZED, 2) && x[0] == small(32) ? x[1] : x; }

// loop_to_setmem where the path's facts hold (they bound what the proofs
// read: lengths checked against 2^32...); the trip count's wrap proven
// under lot 4's memory model too (Top::Memory: a counter that moves the
// address of a write every iteration never wraps in a run that pays for its
// memory). The variables' last values, evaluated where the loop starts, are
// set first, then the SETMEM (made of the values there too). The body: the
// SETMEM and the CONTINUE - or before them a SETVAR of the SETMEM's value to
// a name the function reads nowhere (kept for msize: the SETMEM reads the
// same bytes), dropped.
//
// copy (when not null): for a loop counting bytes up from 0 in steps of 32
// while below L, the address moving with the counter, what it wrote: from
// p_lo, ceil32(L) bytes of `value` where its first L bytes are `exact` -
// what the walk may cut to L bytes when the next line covers the rest
// (cut_tail).
struct WordCopy {
    Value p_lo, len, exact;  // NIL exact: none
    Value finals;            // (the loop's variables as it ends: a LIST of SETVARs)
    // (r12) only the first L bytes are known to be the source's as the loop
    // found it: source and destination are apart for L bytes, the rounded
    // ones may not be - what is past L is whatever the last word read
    bool tail = false;
};
// (mem/why.hpp) the loop kept, and what for: the bytes [p, p + n) it writes,
// from q on, where the proof got to them
struct Stays {
    const char* why = nullptr;
    Value dst, src;
};
thread_local Stays tl_stays;
Value stays(Value w, const char* why, Value p = {}, Value n = {}, Value q = {}) {
    if (mem::why_on())
        tl_stays = Stays{why, p.nil() ? Value() : mem::make_range(p, n), q.nil() ? Value() : mem::make_range(q, n)};
    return w;
}

// ---- (r12) where a copy that counts places ends ----
//
// `while p + L + 32 > idx + 32`, idx from p + 32 on, steps (max(E, S) - S) / 32
// times: from S = p + 64, where its first write is, to E = p + L + 32 - none
// where the sum E wraps below S. What tells that it doesn't:
//  - a line before the loop wrote memory at p, or past it: its gas was paid,
//    p is below 2^64 (as the line that writes a buffer's length at its start);
//  - a word of the contract's state read whole (an array's length) is below
//    2^64 where it makes a place of memory: the memory model's assumption
//    (alg::Top::Memory) - not made where the contract is decompiled with
//    --exact-memory (Top::MemoryState);
//  - two tests of the path: p is at most a sum that is at most 2^64 - 1, as
//    each allocation checks (alg::small_by_tests).
// The rest is what the path's facts and the ranges say of any word (Top::Word).

bool paid_in_arms(Value x, Value l, const Lines& before);
// a line before the loop surely wrote memory (or a variable set there read it)
// at x, or at a sum of x and others, none of them negative, that doesn't wrap:
// x is no more than the place - and nothing since changes what that is made of
// (r12) - or wrote x bytes, or as many as such a sum: a length past 2^64 - 1 is
// one no gas pays for
bool paid(Value x, const Lines* before, const alg::Facts& facts) {
    auto within = [&](Value p) {
        if (p == x) return true;
        const alg::Linear l = alg::linear(p);
        bool in = false;
        for (usize i = 0; i < l.terms.size(); ++i) {
            if (l.coeff_int(i).sign() < 0) return false;
            in = in || l.terms[i].term == x;
        }
        return in && l.constant_int().sign() >= 0 && alg::int_range(l, alg::Top::Word, &facts).is_word();
    };
    // (how many bytes it wrote as the facts say now, where nothing since changes that:
    // a call's answer copied, its size tested after)
    SmallVec<Value, 32> since;
    auto same_since = [&](Value p) {
        for (Value l : since)
            if (simplify::affects(l, p)) return false;
        return true;
    };
    auto placed = [&](Value range) {
        if (!range.is(Op::RANGE, 2)) return false;
        const Value n = range[1];
        const bool some = alg::range(n).lo.sign() > 0 ||
                          (alg::range(n, alg::Top::Word, &facts).lo.sign() > 0 && (n.is_int() || same_since(n)));
        if (some && within(range[0]) && same_since(range[0])) return true;
        return !n.is_int() && within(n) && same_since(n);
    };
    for (const Lines* b = before; b; b = b->up)
        for (usize j = b->own.size(); j-- > 0;) {
            // (the line too: a write that may change the word its place is read from)
            const Value l = b->own[j];
            since.push_back(l);
            if (l.is(Op::SETMEM, 2) && placed(l[0])) return true;
            if (simplify::affects(l, x)) return x.is_name() && paid_in_arms(x, l, Lines{b->up, b->own.first(j)});
            if (l.is(Op::SETVAR, 2) && l[1].has_flags(F_MEM))
                if (const simplify::EffectSummary& s = simplify::summary(l[1]); !s.mem_reads.nil())
                    for (Value r : s.mem_reads.args())
                        if (placed(r)) return true;
        }
    return false;
}
// (r12) l, an if past which the variable x is read, leaves it a word below 2^64
// in each arm that goes on: a number, or what the arm's own lines paid for -
// `_22 = 32 * n` past the write of that many bytes, 0 in the other: the length of
// what two paths return.
bool paid_in_arms(Value x, Value l, const Lines& before) {
    if (!l.is(Op::IF, 3) && !l.is(Op::MERGED_IF, 3)) return false;
    check_stack();
    static const EvmInt small64 = (EvmInt(1) << 64) - 1;
    const auto small = [&](Value v, const Lines& lines) {
        return alg::range(v).hi <= small64 || paid(v, &lines, alg::Facts{});
    };
    for (const u32 k : {1u, 2u}) {
        const Value arm = l[k];
        if (!arm.is_list()) return false;
        if (simplify::ends(arm)) continue;
        u32 i = arm.size();
        while (i > 0 && !simplify::affects(arm[i - 1], x)) --i;
        const Lines here{&before, arm.args().first(i > 0 ? i - 1 : 0)};
        // (not set there: what it was before the if)
        if (i == 0 ? !small(x, before)
                   : arm[i - 1].is(Op::SETVAR, 2) && arm[i - 1][0] == x ? reads_name(arm[i - 1][1], x) || !small(arm[i - 1][1], here)
                                                                       : !paid_in_arms(x, arm[i - 1], here))
            return false;
    }
    return true;
}
// the facts with those bounds, for the words a and b are made of
alg::Facts place_facts(const alg::Facts& facts, Value a, Value b, const Lines* before) {
    const EvmInt small64 = (EvmInt(1) << 64) - 1;
    const Value top = small64.value();
    alg::Facts r = facts;
    SmallVec<Value, 8> seen;
    for (const Value side : {a, b}) {
        const alg::Linear l = alg::linear(side);
        for (const alg::LinTerm& t : l.terms) {
            const Value x = t.term;
            if (std::find(seen.begin(), seen.end(), x) != seen.end()) continue;
            seen.push_back(x);
            if (alg::range(x, alg::Top::Word, &r).hi <= small64) continue;
            const bool state = alg::range(x, alg::Top::Memory, &r).hi <= small64 && !(alg::range(x, alg::Top::MemoryState, &r).hi <= small64);
            if ((state && !alg::exact_memory()) || paid(x, before, r) || alg::small_by_tests(x, r)) r = r.with_cond(alg::cmp(Op::LE, x, top));
        }
    }
    return r;
}
// the induction of a loop that moves a place of memory, its trips counted with
// those bounds too (facts made to point to places, where they say more)
std::optional<Induction> placed_induction(Value w, const alg::Facts*& facts, alg::Facts& places, const Lines* before, Value* finals,
                                          Value* bound) {
    auto ind = induction_at(w, alg::Top::Memory, facts, finals, bound);
    // (trips not known: a counter that may wrap, for all the facts say - a place
    // past a pointer two paths set, `_84 + 64 + 32 * n`, that the line which read
    // mem[_84] bounds)
    if (!ind || !facts || (!ind->trips.nil() && ind->trips.is_int())) return ind;
    places = place_facts(*facts, ind->bound, alg::add(ind->start, ind->offset), before);
    if (places.identity() == facts->identity()) return ind;
    facts = &places;
    return induction_at(w, alg::Top::Memory, facts, finals, bound);
}

bool has_max(Value e) {
    if (!e.is_expr()) return false;
    if (e.is(Op::MAX)) return true;
    check_stack();
    for (Value a : e.args())
        if (has_max(a)) return true;
    return false;
}
// (r12) [a, a + n) ends where b is, or before it, by the tests of the path read as
// inequalities of integers (algebra/entail.hpp), what the two places share taken
// for a place's: the array a decoder copies out of the bytes a call returned lies
// within them, `p + o + 32 * n + 32 <= p + return_data.size`, and the copy goes
// past the buffer, to `p + ceil32(return_data.size) + 32`.
bool ends_before(Value a, Value n, Value b, const alg::Facts& facts) {
    SmallVec<Value, 8> shared;
    const alg::Linear lb = alg::linear(b);
    for (const alg::LinTerm& t : alg::linear(a).terms)
        if (lb.coeff_of(t.term) == t.coeff) shared.push_back(alg::mul(t.coeff, t.term));
    if (shared.empty()) return false;
    return alg::follows_le(alg::add(a, n), b, alg::add(shared.span()), facts);
}

// (the counter: bytes from 0 in steps of 32 while below the bound)
bool counts_bytes(const Induction& ind, bool up) {
    return up && ind.start == small(0) && ind.step == small(32) && ind.offset == small(0) && ind.cmp == Cmp::Lt;
}
// wider (r12): a word may be read whole where the loop reads its first bytes
// (nothing reads msize)
// before (r12): the lines before it (place_facts)
Value to_setmem(Value w, const RewriteOptions& opts, const alg::Facts* facts, const Unread* unread,
                WordCopy* copy = nullptr, bool wider = false, const Lines* before = nullptr) {
    if (copy) *copy = WordCopy{};
    if (!w.is(Op::WHILE, 4)) return w;
    const Value body = w[1], sv = w[3];
    if (!body.is_list() || !sv.is_list()) return w;
    Value sm, cont;
    if (body.size() == 2) {
        sm = body[0];
        cont = body[1];
    } else if (body.size() == 3 && unread && body[0].is(Op::SETVAR, 2) && unread->has(body[0][0])) {
        sm = body[1];
        cont = body[2];
        if (!sm.is(Op::SETMEM, 2) || word_value(body[0][1]) != word_value(sm[1])) return w;
    } else {
        return w;
    }
    if (!sm.is(Op::SETMEM, 2) || !cont.is(Op::CONTINUE, 2) || cont[0] != w[2]) return w;
    const Value r = sm[0];
    // (r12: as many bytes at each turn, a word's or fewer: a copy byte by
    // byte, `out[i] = data[i + 80]`)
    if (!r.is(Op::RANGE, 2) || !r[1].is_small() || r[1].small_val() < 1 || r[1].small_val() > 32) return w;
    const i64 width = r[1].small_val();
    const bool words = width == 32;
    Value written = word_value(sm[1]);
    if (!words && written.is(Op::SIZED, 2) && written[0] == r[1] && (written[1] == small(0) || mem::is_bytes(written[1]))) written = written[1];
    Value finals, bound;
    alg::Facts places;
    const auto ind = placed_induction(w, facts, places, before, &finals, &bound);
    if (!ind) return stays(w, "no counter stepping by a constant");
    if (ind->trips.nil()) return stays(w, "the counter may wrap");
    if (finals.nil()) return stays(w, "a variable's last value isn't known");
    SmallVec<Value, 8> names;
    setvar_names(sv, names);
    const std::span<const Value> ns(names.data(), names.size());
    // every variable's last value, made of the values where the loop starts
    if (finals.size() != names.size()) return stays(w, "a variable's last value isn't known");
    for (Value e : finals.args())
        if (reads_any(e[1], ns)) return stays(w, "a start reads a variable of the loop");
    bool ok = false;
    const simplify::EffectSummary others = but_vars(simplify::summary(w), ns, ok);
    if (!ok) return stays(w, "names set anywhere");
    // (an address may read memory only the loop's SETMEM - its only write -
    // could change, the free memory pointer...: checked once the range it
    // writes over all the iterations is known)
    simplify::EffectSummary others_nw = others;
    others_nw.writes &= ~simplify::S_MEM;
    others_nw.writes_any &= ~simplify::S_MEM;
    others_nw.mem_writes = Value();
    SmallVec<Value, 2> deferred;
    if (!bound.nil()) deferred.push_back(bound);
    auto moves = [&](Value x) -> std::optional<Value> {
        if (auto d = move_of(x, ns, cont[1], others)) return d;
        auto d = move_of(x, ns, cont[1], others_nw);
        if (d) deferred.push_back(x);
        return d;
    };
    const Value p = r[0];
    const auto dp = moves(p);
    if (!dp || !(*dp == small(width) || *dp == small(-width))) return stays(w, "its place doesn't step by what it writes");
    const bool up = *dp == small(width);
    const Value len = alg::mul(small(width), ind->trips);
    // the lowest address written, as the loop starts
    auto low = [&](Value addr) {
        const Value first = at(addr, ns, sv);
        if (up) return first;
        return alg::add(at(addr, ns, finals), small(width));
    };
    const Value p_lo = low(p);
    // (r12) the word copied, and how each is read as a value, the outermost
    // first
    SmallVec<mem::CleanWord, 3> reads;
    Value v = written;
    while (words && reads.size() < 3 && v != small(0)) {
        if (v.is(Op::DATA) && v.size() == 2) {
            // zero bytes and those of a word of memory (the call's data, its
            // return data): the last bytes of a word as a number, or its first
            // ones where they are
            auto zeroes = [](Value x) { return x.is(Op::SIZED, 2) && x[1] == small(0) && x[0].is_small() ? x[0].small_val() : i64(0); };
            auto part = [](Value x) {
                const Value n = x.is(Op::MEM, 1) && x[0].is(Op::RANGE, 2) ? x[0][1]
                                : x.is(Op::CALLDATA_BYTES, 2)             ? x[1]
                                : x.is(Op::RETURNDATA_BYTES, 3)           ? x[2]
                                                                          : Value();
                return !n.nil() && n.is_small() ? n.small_val() : i64(-1);
            };
            if (const i64 m = part(v[1]); m > 0 && zeroes(v[0]) + m == 32) {
                const Value x = v[1];
                if (x.is(Op::MEM, 1)) {
                    v = x;
                    continue;
                }
                // (a place in the call's data isn't paid for: that it doesn't
                // wrap, by the path)
                const Value a = x.is(Op::CALLDATA_BYTES, 2) ? x[0] : x[1];
                const auto da = moves(a);
                if (!da || *da != *dp || alg::range(low(a), alg::Top::Word, facts).lo < EvmInt(32 - m)) break;
                const Value at = alg::add(small(m - 32), a);
                v = x.is(Op::CALLDATA_BYTES, 2) ? mk(Op::CALLDATALOAD, at) : mk(Op::RETURNDATA_BYTES, x[0], at, small(32));
                reads.push_back(mem::CleanWord{mem::WordKind::Low, 8 * m, v});
            } else if (const i64 k = part(v[0]); wider && k > 0 && zeroes(v[1]) + k == 32) {
                const Value x = v[0];
                v = x.is(Op::MEM, 1)              ? mk(Op::MEM, mem::make_range(x[0][0], small(32)))
                    : x.is(Op::CALLDATA_BYTES, 2) ? mk(Op::CALLDATALOAD, x[0])
                                                  : mk(Op::RETURNDATA_BYTES, x[0], x[1], small(32));
                reads.push_back(mem::CleanWord{mem::WordKind::High, 8 * k, v});
            }
            break;
        }
        if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][1].is_small() && v[0][1] != small(32)) {
            // the bytes [a, a + m), m < 32: the low bytes of the word that
            // ends with them - at every iteration one that doesn't start below
            // 0 when the lowest doesn't (each is a place of memory read: they
            // step up from it without a wrap)
            const i64 m = v[0][1].small_val();
            const Value a = v[0][0];
            const auto da = moves(a);
            if (m < 1 || m > 31 || !da || *da != *dp) break;
            if (alg::range(low(a), alg::Top::Memory, facts).lo < EvmInt(32 - m)) break;
            const Value word = mk(Op::MEM, mem::make_range(alg::add(small(m - 32), a), small(32)));
            reads.push_back(mem::CleanWord{mem::WordKind::Low, 8 * m, word});
            v = word;
            break;
        }
        const auto c = mem::as_clean_word(v, facts, wider);
        if (!c) break;
        reads.push_back(*c);
        v = c->word;
    }
    Value value;
    bool rounded = false;  // (the copy: right for the bytes counted, not for the whole words)
    bool wordwise = false;  // (the copy: its words read one after the other)
    if (v == small(0)) {
        value = small(0);
    } else if (words && v.is_small() && v.small_val() > 0 && reads.empty()) {
        // (r12) the same number in each word: a new array's pointers to an
        // empty one
        value = mem::words(mem::WordKind::Same, v.small_val(), mem::sized(len, small(0)));
    } else if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][1] == small(width)) {
        const Value q = v[0][0];
        const auto dq = moves(q);
        if (!dq || *dq != *dp) return stays(w, "its source doesn't step with it", p_lo, len);
        const Value q_lo = low(q);
        if (!opts.dubious) {
            // the loop never reads a word it wrote: the source not behind the
            // destination in the copy's direction, or apart
            const Value dst = mem::make_range(p_lo, len), src = mem::make_range(q_lo, len);
            const bool apart = mem::overlaps(dst, src, facts) == Tri::False;
            const bool ahead = up ? alg::le(p_lo, q_lo, alg::Top::Memory, facts) == Tri::True
                                  : alg::le(q_lo, p_lo, alg::Top::Memory, facts) == Tri::True;
            if (!apart && !ahead && !(facts && (ends_before(q_lo, len, p_lo, *facts) || ends_before(p_lo, len, q_lo, *facts)))) {
                // (iteration k reads the source's bytes [32 k, 32 k + 32), the
                // ones before it wrote [0, 32 k) of the destination: where that
                // starts at or past the source's first L bytes, none of those
                // is written before it is read)
                const bool bytes = words && copy && reads.empty() && counts_bytes(*ind, up);
                rounded = bytes && mem::overlaps(mem::make_range(p_lo, ind->bound), mem::make_range(q_lo, ind->bound), facts) == Tri::False;
                // (else, in the final text, the copy as the loop makes it: a
                // word read once those before it are written - where its
                // length is one, not the larger of an end and its start)
                wordwise = words && !rounded && opts.in_words && !has_max(len);
                if (!rounded && !wordwise) return stays(w, "source and destination may overlap", p_lo, bytes ? ind->bound : len, q_lo);
            }
        }
        value = mk(Op::MEM, mem::make_range(q_lo, len));
    } else if ((words && v.is(Op::CALLDATALOAD, 1)) || (v.is(Op::CALLDATA_BYTES, 2) && v[1] == small(width))) {
        const Value q = v[0];
        const auto dq = moves(q);
        if (!dq || *dq != *dp) return stays(w, "its source doesn't step with it", p_lo, len);
        value = mk(Op::CALLDATA_BYTES, low(q), len);
    } else if (v.is(Op::RETURNDATA_BYTES, 3) && v[2] == small(width)) {
        const Value q = v[1];
        const auto dq = moves(q);
        if (!dq || *dq != *dp) return stays(w, "its source doesn't step with it", p_lo, len);
        value = mk(Op::RETURNDATA_BYTES, v[0], low(q), len);
    } else if (words && v.is(Op::STORAGE, 3) && v[0] == small(256) && v[1] == small(0) && !v[2].is(Op::LENGTH) &&
               !v[2].is(Op::LOC)) {
        // a word of the storage whose slot moves by one as the address by 32:
        // the words of consecutive slots (the loop writes memory only: every
        // iteration reads the storage as it was where the loop starts)
        const Value q = v[2];
        const auto dq = moves(q);
        if (!dq || *dq != (up ? small(1) : small(-1))) return stays(w, "its source doesn't step with it", p_lo, len);
        value = mk(Op::STORAGE_RANGE, up ? at(q, ns, sv) : alg::add(at(q, ns, finals), small(1)), ind->trips);
    } else {
        return stays(w, "its value is no word copied", p_lo, len);
    }
    for (usize k = reads.size(); k-- > 0;) value = mem::words(reads[k].kind, reads[k].bits, value);
    if (wordwise) value = mk(Op::WORDWISE, value, p_lo, small(up ? 1 : -1));
    // what the addresses and the bound read that the SETMEM could change:
    // missed by every iteration's write (by induction over them: each reads
    // it as it was)
    const Value dst = mem::make_range(p_lo, len);
    for (Value x : deferred)
        if (!misses(dst, x, ns, facts)) return stays(w, "it may write what its places or its bound read", p_lo, len);
    Value set = mk(Op::SETMEM, dst, value);
    // (the SETMEM runs after the variables are set: none read in it)
    if (reads_any(set, ns)) return stays(w, "a start reads a variable of the loop");
    cx().pcs.inherit(set, sm);
    SmallVec<Value, 8> lines;
    for (Value e : finals.args()) lines.push_back(e);
    lines.push_back(set);
    if (copy && words && reads.empty() && counts_bytes(*ind, up)) {
        // (a counter of bytes from 0 while below L: trips ceil(L / 32), the
        // range ceil32(L) bytes from p_lo, fewer than 32 of them past L; its
        // bytes [p_lo, p_lo + L): the same source cut there)
        const Value L = ind->bound;
        Value exact;
        if (value == small(0))
            exact = small(0);
        else if (value.is(Op::MEM, 1))
            exact = mk(Op::MEM, mem::make_range(value[0][0], L));
        else if (wordwise)
            // (the last word's bytes past L are the next line's, whatever it read)
            exact = mk(Op::WORDWISE, mk(Op::MEM, mem::make_range(value[0][0][0], L)), p_lo, small(1));
        else if (value.is(Op::CALLDATA_BYTES, 2))
            exact = mk(Op::CALLDATA_BYTES, value[0], L);
        if (!exact.nil() && !reads_any(exact, ns) && !reads_any(L, ns)) *copy = WordCopy{p_lo, L, exact, finals, rounded};
    }
    if (rounded && (copy->exact.nil() || !copy->tail)) return stays(w, "a start reads a variable of the loop");
    return mk_trace(lines.span());
}

// The storage a copy loop of the storage reads (STORAGE(256, 0, r), r moving
// by one as the destination's slot q) before it writes it, by the backward
// distance d of the slots read from the slots written (up: q0 - r0; down: r0
// - q0, the first iteration's): iteration k reads the slot an earlier
// iteration j wrote when d = k - j, in [1, trips - 1] (mod 2^256). None does
// when d is 0 (each reads its slot, then writes it), when d >= trips, or when
// d is a multiple of a power of two m (every coefficient of its linear form
// and its constant: so is its word) with trips <= m (a struct of m slots
// moved within an array of them).
bool reads_before_written(Value q0, Value r0, Value trips, bool up, const alg::Facts* facts) {
    const Value d = up ? alg::sub(q0, r0) : alg::sub(r0, q0);
    if (d == small(0)) return true;
    if (alg::le(trips, d, alg::Top::Word, facts) == Tri::True) return true;
    const alg::Linear l = alg::linear(d);
    // the trailing zero bits of an int's word (256 for 0)
    auto zeros = [](Value c) -> u32 {
        const Word256 x = Word256::from_value(c);
        for (u32 i = 0; i < 4; ++i)
            if (x.limb[i]) return 64 * i + u32(std::countr_zero(x.limb[i]));
        return 256;
    };
    u32 tz = zeros(l.constant);
    for (const alg::LinTerm& t : l.terms) {
        // (a field moved left by k bits: a multiple of 2^k - 8 x & 24 is a
        // mask of x's bits moved left by 3)
        u32 k = 0;
        if (const auto m = alg::as_mask(t.term); m && m->concrete() && m->ishl() > 0 && m->ishl() < 256)
            k = u32(m->ishl());
        tz = std::min(tz, std::min<u32>(256, zeros(t.coeff) + k));
    }
    if (tz == 0 || tz > 62) return false;
    return alg::le(trips, Value::small(i64(1) << tz), alg::Top::Word, facts) == Tri::True;
}

// A copy loop of the storage: the loop's one write a STORE of a word,
//   WHILE(cond, {STORE(256, 0, q, v), CONTINUE(id, S)}, id, S0),
// its induction proven (trips, every variable's last value), q moving by D =
// +-1 every iteration: the variables' last values, then STORE_RANGE(q_lo,
// trips, value) - the slots [q_lo, q_lo + trips) set to the words of value,
// all read first - where
//   v = 0                      value 0
//   v = MEM(RANGE(p, 32)), p moving by 32 D: MEM(RANGE(p_lo, 32 trips))
//   v = CALLDATALOAD(p), p moving by 32 D:  CALLDATA_BYTES(p_lo, 32 trips)
//   v = STORAGE(256, 0, r), r moving by D:  STORAGE_RANGE(r_lo, trips), when
//       no iteration reads a slot an earlier one wrote (reads_before_written)
// The loop writes the storage only: the memory, the calldata it reads and
// its addresses' memory are as they were (what reads the storage - an
// address, the bound - doesn't move, nor bound, then: no rewrite). With a
// memory read moving, the counter's wrap is decided under lot 4's memory
// model (each iteration reads memory there: a run that pays for it has it
// below 2^64); else on words. The body may start with a SETVAR of the
// value to a name the function never reads, as in to_setmem.
// before: the lines before the loop (place_facts)
Value to_store(Value w, const alg::Facts* facts, const Unread* unread, const Lines* before = nullptr) {
    if (!w.is(Op::WHILE, 4)) return w;
    const Value body = w[1], sv = w[3];
    if (!body.is_list() || !sv.is_list()) return w;
    Value st, cont;
    if (body.size() == 2) {
        st = body[0];
        cont = body[1];
    } else if (body.size() == 3 && unread && body[0].is(Op::SETVAR, 2) && unread->has(body[0][0])) {
        st = body[1];
        cont = body[2];
        if (!st.is(Op::STORE, 4) || word_value(body[0][1]) != word_value(st[3])) return w;
    } else {
        return w;
    }
    if (!st.is(Op::STORE, 4) || st[0] != small(256) || st[1] != small(0) || !cont.is(Op::CONTINUE, 2) ||
        cont[0] != w[2])
        return w;
    const Value q = st[2], v = word_value(st[3]);
    if (q.is(Op::LENGTH) || q.is(Op::LOC)) return w;
    const bool from_memory = v.is(Op::MEM, 1);
    Value finals;
    alg::Facts places;
    const auto ind = from_memory ? placed_induction(w, facts, places, before, &finals, nullptr)
                                 : induction_at(w, alg::Top::Word, facts, &finals, nullptr);
    if (!ind || ind->trips.nil() || finals.nil()) return w;
    SmallVec<Value, 8> names;
    setvar_names(sv, names);
    const std::span<const Value> ns(names.data(), names.size());
    if (finals.size() != names.size()) return w;
    for (Value e : finals.args())
        if (reads_any(e[1], ns)) return w;
    bool ok = false;
    const simplify::EffectSummary others = but_vars(simplify::summary(w), ns, ok);
    if (!ok) return w;
    auto moves = [&](Value x) { return move_of(x, ns, cont[1], others); };
    const auto dq = moves(q);
    if (!dq || !(*dq == small(1) || *dq == small(-1))) return w;
    const bool up = *dq == small(1);
    const Value n = ind->trips;
    // an address where the loop starts: its first iteration's (up), else
    // past its last iteration's
    auto low = [&](Value addr, i64 step) {
        if (up) return at(addr, ns, sv);
        return alg::add(at(addr, ns, finals), small(step));
    };
    Value value;
    if (v == small(0)) {
        value = small(0);
    } else if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][1] == small(32)) {
        const auto dp = moves(v[0][0]);
        if (!dp || *dp != (up ? small(32) : small(-32))) return w;
        value = mk(Op::MEM, mem::make_range(low(v[0][0], 32), alg::mul(small(32), n)));
    } else if (v.is(Op::CALLDATALOAD, 1)) {
        const auto dp = moves(v[0]);
        if (!dp || *dp != (up ? small(32) : small(-32))) return w;
        value = mk(Op::CALLDATA_BYTES, low(v[0], 32), alg::mul(small(32), n));
    } else if (v.is(Op::STORAGE, 3) && v[0] == small(256) && v[1] == small(0) && !v[2].is(Op::LENGTH) &&
               !v[2].is(Op::LOC)) {
        const Value r = v[2];
        const auto dr = moves(r);
        if (!dr || *dr != *dq) return w;
        if (!reads_before_written(at(q, ns, sv), at(r, ns, sv), n, up, facts)) return w;
        value = mk(Op::STORAGE_RANGE, low(r, 1), n);
    } else {
        return w;
    }
    Value set = mk(Op::STORE_RANGE, low(q, 1), n, value);
    // (the line runs after the variables are set: none read in it)
    if (reads_any(set, ns)) return w;
    cx().pcs.inherit(set, st);
    SmallVec<Value, 8> lines;
    for (Value e : finals.args()) lines.push_back(e);
    lines.push_back(set);
    return mk_trace(lines.span());
}

// A copy in words of L bytes (WordCopy: ceil32(L) bytes written from p_lo)
// followed by a write over [p_lo + L, p_lo + L + n), n >= 32, whose value
// reads no memory: the bytes past L the copy writes, fewer than 32, are
// written again by that line before anything reads them - the copy cut to
// L bytes is the same (what MCOPY's copy of L bytes prints). Not where the
// trace reads msize (the source read ceil32(L) bytes far may grow it more)
// or may return to a caller who does (LEAVE, an internal call).
// The write may also be the first line of an IF right after the copy whose
// condition, read with the loop's variables as it ends (c.finals), is
// decided true (`if idx > 11` once the counter ends at 32: the cleanup of a
// copy of 11 bytes) and reads neither memory nor msize: the branch runs, and
// nothing between reads the bytes. Whether a later round has already made
// that IF its branch - its condition decided where the copy is still a loop
// - or not, the copy is cut the same: which copies of a few known bytes show
// as those bytes (a string) doesn't depend on which facts a round knew first.
// (r12) Or a condition that isn't decided but fails only where the copy has
// no byte past L - `if idx > L`, the counter as it ends ceil32(L): where it
// fails, ceil32(L) <= L (proven from its failing), the words copied are L
// bytes; where it holds, the branch's first line writes over the rest.
// (loose: the last case too - not for a copy known to be the source's whole
// words, whose rest is known without that branch: a string's zeroes)
bool tail_covered(const WordCopy& c, Value next, const alg::Facts* facts, bool loose) {
    if (c.exact.nil()) return false;
    if (next.is(Op::IF, 3) || next.is(Op::MERGED_IF, 3)) {
        const Value cond = next[0];
        if (cond.has_flags(F_MEM) || cond.has_flags(F_MSIZE) || !c.finals.is_list()) return false;
        SmallVec<Value, 8> names;
        setvar_names(c.finals, names);
        const Value end = at(cond, std::span<const Value>(names.data(), names.size()), c.finals);
        Value on;
        if ((end.is_int() && end != small(0)) || (facts && facts->is_known(end) == Tri::True)) {
            on = next[1];
        } else if (loose) {
            for (u32 side = 1; side <= 2 && on.nil(); ++side) {
                if (!next[side].is_list() || next[side].size() == 0) continue;
                const alg::Facts fails = alg::Facts().with(end, side == 2);
                const Value rounded = alg::mask(251, 5, 0, alg::add(small(31), c.len));
                if (alg::le(rounded, c.len, alg::Top::Word, &fails) == Tri::True) on = next[side];
            }
        }
        if (!on.is_list() || on.size() == 0) return false;
        next = on[0];
    }
    if (!next.is(Op::SETMEM, 2)) return false;
    const Value r = next[0];
    if (!r.is(Op::RANGE, 2) || !r[1].is_int() || EvmInt(r[1]) < EvmInt(32)) return false;
    if (next[1].has_flags(F_MEM) || next[1].has_flags(F_MSIZE)) return false;
    return r[0] == alg::add(c.p_lo, c.len);
}
Value cut_tail(Value set, const WordCopy& c, Value next, const alg::Facts* facts) {
    if (!set.is(Op::SETMEM, 2) || !tail_covered(c, next, facts, c.tail || c.exact.is(Op::WORDWISE))) return set;
    Value cut = mk(Op::SETMEM, mem::make_range(c.p_lo, c.len), c.exact);
    cx().pcs.inherit(cut, set);
    return cut;
}

}  // namespace

bool detail::one_by_one(Value setvars, SmallVec<Value, 8>& out) {
    out.clear();
    if (!setvars.is_list()) return false;
    SmallVec<Value, 8> pending;
    for (Value x : setvars.args()) {
        if (!x.is(Op::SETVAR, 2)) return false;
        for (Value y : pending)
            if (y[0] == x[0]) return false;
        pending.push_back(x);
    }
    while (!pending.empty()) {
        bool found = false;
        for (usize j = 0; j < pending.size() && !found; ++j) {
            bool read = false;
            for (usize i = 0; i < pending.size() && !read; ++i)
                read = i != j && reads_name(pending[i][1], pending[j][0]);
            if (read) continue;
            out.push_back(pending[j]);
            for (usize k = j; k + 1 < pending.size(); ++k) pending[k] = pending[k + 1];
            pending.pop_back();
            found = true;
        }
        if (!found) return false;
    }
    return true;
}

namespace {

// A loop whose body never jumps back to it - no CONTINUE (GOTO) of it left,
// every path halting, leaving for an enclosing loop or falling off the body
// (c00782's `while s < 1` once its only element read the zero address: each
// iteration reverts) - runs its body once or never, whatever its induction:
// its start values set, then `if cond: body` (exec/machine.cpp's while_line:
// the condition tested once, a body that ends leaves the loop, a jump to an
// enclosing loop goes on to it the same from an if). A BREAK of it - the rest
// of the body skipped - keeps the loop. The lines replacing the loop, false
// when it isn't one.
bool never_loops(Value w, SmallVec<Value, 32>& out) {
    out.clear();
    if (!w.is(Op::WHILE, 4)) return false;
    const Value body = w[1], sv = w[3];
    if (!body.is_list() || !sv.is_list()) return false;
    const LoopSummary& s = summary(w);
    if (s.continues != 0 || s.breaks_id) return false;
    // (the start values set all at once: one by one, none reading a name of
    // them, each name once - run_once's)
    SmallVec<Value, 8> names;
    setvar_names(sv, names);
    const std::span<const Value> ns(names.data(), names.size());
    for (Value x : sv.args())
        if (!x.is(Op::SETVAR, 2) || reads_any(x[1], ns)) return false;
    for (usize i = 0; i < names.size(); ++i)
        for (usize j = 0; j < i; ++j)
            if (names[i] == names[j]) return false;
    for (Value x : sv.args()) {
        cx().pcs.inherit(x, w);
        out.push_back(x);
    }
    const Value r = mk(Op::IF, w[0], body, mk_trace(std::span<const Value>()));
    cx().pcs.inherit(r, w);
    out.push_back(r);
    return true;
}

// a write of a whole word of memory, a copy the copy rewrites make one line
// of (to_setmem's, to_store's) - left to them, a later round's facts may
// prove it (a loop of a few iterations unrolled would never be one line
// again)
bool copied_word(Value x) {
    Value v;
    if (x.is(Op::SETMEM, 2) && x[0].is(Op::RANGE, 2) && x[0][1] == small(32))
        v = word_value(x[1]);
    else if (x.is(Op::STORE, 4) && x[0] == small(256) && x[1] == small(0))
        v = word_value(x[3]);
    else
        return false;
    return v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][1] == small(32);
}

// v, a write's value, is an element read from memory: a read of memory as
// it is, or masked to its low bytes (an address's cleanup), zeroes before it
// (r12: or a few bytes of the calldata, which the memory pass read in its
// place)
bool copied_element(Value v) {
    for (;;) {
        if (v.is(Op::SIZED, 2)) {
            v = v[1];
        } else if (v.is(Op::MASK_SHL, 4) && v[1] == small(0) && v[2] == small(0)) {
            v = v[3];
        } else if (v.is(Op::DATA) && v.size() == 2 && v[0].is(Op::SIZED, 2) && v[0][1] == small(0)) {
            v = v[1];
        } else {
            break;
        }
    }
    return (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2)) || (v.is(Op::CALLDATA_BYTES, 2) && v[1].is_small() && v[1].small_val() < 32);
}

// (r12) v, what a write of fewer than 32 bytes stores, is bytes of the calldata or of
// what a call returned: an element of a copy the memory pass read there
bool given_element(Value v) {
    while (v.is(Op::SIZED, 2) || v.is(Op::MASK_SHL, 4)) v = v[v.is(Op::SIZED) ? 1 : 3];
    return v.is(Op::CALLDATA_BYTES, 2) || v.is(Op::CALLDATALOAD, 1) || v.is(Op::RETURNDATA_BYTES, 3);
}

// every read of memory in e (a line) known in st: none at a place that reads
// memory itself, each read made of known bytes only
bool reads_known(Value e, const mem::MemState& st) {
    if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return true;
    if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2)) {
        if (e[0].has_flags(F_MEM)) return false;
        const auto r = st.read(e[0]);
        return r && !r->has_flags(F_MEM);
    }
    for (Value a : e.args())
        if (!reads_known(a, st)) return false;
    return true;
}

// The most iterations a loop of a few is unrolled to, and the most lines its
// writes make once unrolled (the body's lines times the trips).
constexpr i64 kMaxUnrolledTrips = 8;
constexpr usize kMaxUnrolledLines = 8;

// A loop the induction proves runs its body a few times (trips from 2 to
// kMaxUnrolledTrips, a number for every value of what its start and bound
// are made of) whose body only copies elements of memory - SETMEMs and
// STOREs of a word or bytes read from memory, masked to their low bytes or
// not (copied_element; not a word the copy rewrites make one line of:
// copied_word), then the CONTINUE that ends it, no other way out -: its
// start values set (none reading a variable of the loop), then, once per
// iteration, the body and the CONTINUE's SETVARs (in an order that sets them
// all at once) - what run_once does for one. Exact: the same statements in
// the same order (r12: or bytes of fewer than a word of the calldata, of what
// a call returned: what the memory pass read there of a copy of it).
// Its condition, which the loop evaluates before each
// iteration and once more, must change nothing, fail never and read no
// memory (a read past msize grows it): the induction decided every one of
// them. Unrolled only where it reads what the lines before it wrote (before:
// those lines, the walk's; each iteration's reads made of known bytes): a
// few constants written one by one and copied element by element, a cleanup
// mask on each (c00826's literal arrays, c00626's call arguments), are then
// the writes of those constants - an element read from memory nothing knows
// stays in its loop. The lines replacing the loop, false when it isn't one.
bool run_few(Value w, const alg::Facts* facts, const Lines& before, SmallVec<Value, 32>& out) {
    out.clear();
    if (!w.is(Op::WHILE, 4)) return false;
    const Value body = w[1], id = w[2], sv = w[3];
    if (!body.is_list() || !sv.is_list() || body.size() < 2) return false;
    if (!simplify::summary(w[0]).pure() || w[0].has_flags(F_MEM) || w[0].has_flags(F_MSIZE)) return false;
    const usize lines = body.size() - 1;
    for (usize i = 0; i < lines; ++i) {
        const Value x = body[i];
        if (x.is(Op::SETMEM, 2)) {
            const bool narrow = x[0].is(Op::RANGE, 2) && x[0][1].is_small() && x[0][1].small_val() < 32;
            if (!copied_element(x[1]) && !(narrow && given_element(x[1]))) return false;
        } else if (x.is(Op::STORE, 4)) {
            if (!copied_element(x[3])) return false;
        } else {
            return false;
        }
        if (copied_word(x)) return false;
    }
    const Value last = body[lines];
    if (!last.is(Op::CONTINUE, 2) || last[0] != id) return false;
    const auto ind = induction_at(w, alg::Top::Word, facts, nullptr);
    if (!ind || !ind->trips.is_small()) return false;
    const i64 trips = ind->trips.small_val();
    if (trips < 2 || trips > kMaxUnrolledTrips || usize(trips) * lines > kMaxUnrolledLines) return false;
    SmallVec<Value, 8> names;
    setvar_names(sv, names);
    const std::span<const Value> ns(names.data(), names.size());
    for (Value x : sv.args())
        if (!x.is(Op::SETVAR, 2) || reads_any(x[1], ns)) return false;
    for (usize i = 0; i < names.size(); ++i)
        for (usize j = 0; j < i; ++j)
            if (names[i] == names[j]) return false;
    if (summary(w).breaks || summary(w).continues_outer) return false;
    SmallVec<Value, 8> next;
    if (!one_by_one(last[1], next)) return false;
    // (its reads, iteration by iteration: the variables' values each starts
    // with, the writes before it and the iterations' own)
    {
        mem::MemState st = written_before(before, facts);
        Value cur = sv;
        for (i64 k = 0; k < trips; ++k) {
            for (usize i = 0; i < lines; ++i) {
                const Value l = at(body[i], ns, cur);
                if (!reads_known(l, st)) return false;
                if (l.is(Op::SETMEM, 2)) st.write(l[0], l[1]);
            }
            SmallVec<Value, 8> items;
            for (Value x : cur.args()) {
                const Value e = setvar_of(last[1], x[0]);
                items.push_back(e.nil() ? x : mk(Op::SETVAR, x[0], at(e, ns, cur)));
            }
            cur = mk_like(sv, items.span());
        }
    }
    for (Value x : sv.args()) {
        cx().pcs.inherit(x, w);
        out.push_back(x);
    }
    for (i64 k = 0; k < trips; ++k) {
        for (usize i = 0; i < lines; ++i) out.push_back(body[i]);
        for (Value x : next) {
            cx().pcs.inherit(x, last);
            out.push_back(x);
        }
    }
    return true;
}

// A loop whose body only moves its variables (its CONTINUE alone: a copy
// whose writes were dead, the counting left of it) whose induction proves
// that it ends and where its variables end - the trips for every value of
// what its start and bound are made of (the counter can't wrap on its way
// to the bound, under the path's facts; Top::Word: the loop touches no
// memory, the memory model's bounds say nothing of it) and every
// variable's value once it's left (finals, evaluated where it starts, none
// reading a variable of the loop: one by one is all at once) - is those
// values set. Its condition, run at every iteration, must not fail nor
// change anything, nor - where the trace may read msize (no_msize false: a
// read past msize grows it) - read memory. Without the trips the loop stays: a bound past
// 2^256 - step may make the counter wrap and the loop never end (a run that
// fails for gas, not one that goes on). The lines replacing the loop, false
// when it isn't one.
bool drop_counting(Value w, const alg::Facts* facts, SmallVec<Value, 32>& out, bool no_msize) {
    out.clear();
    if (!w.is(Op::WHILE, 4)) return false;
    const Value body = w[1], id = w[2], sv = w[3];
    if (!body.is_list() || body.size() != 1 || !sv.is_list()) return false;
    const Value cont = body[0];
    if (!cont.is(Op::CONTINUE, 2) || cont[0] != id) return false;
    if (!simplify::summary(w[0]).pure() || w[0].has_flags(F_MSIZE) || (w[0].has_flags(F_MEM) && !no_msize)) return false;
    Value finals;
    const auto ind = induction_at(w, alg::Top::Word, facts, &finals);
    if (!ind || ind->trips.nil() || finals.nil()) return false;
    SmallVec<Value, 8> names;
    setvar_names(sv, names);
    const std::span<const Value> ns(names.data(), names.size());
    if (finals.size() != names.size()) return false;
    for (Value e : finals.args())
        if (reads_any(e[1], ns)) return false;
    for (Value e : finals.args()) {
        cx().pcs.inherit(e, w);
        out.push_back(e);
    }
    return true;
}

// loops_to_setmems' walk: the path's facts carried (an IF's condition in its
// branches, after it what the branch that goes on knows; what a line writes
// forgotten after it, what a loop writes in it and after it)
// (r12) A loop tested where its lines end, `while True: ...; if s + 1 < n: s = s +
// 1, continue` and left otherwise, whose test holds where it starts too, as the
// loop with that test at its head - `while s < n: ...; s = s + 1` -; NIL when it
// isn't one. An iteration but the first runs where the test held for the values it
// was given, the first by the path's facts: the same iterations, each test asked at
// the same moment. But the variables: left at its end, the loop keeps the ones its last
// iteration had; at its head, they have moved once more (moved: each set to what it
// was, `s - 1`). The lines of the body that this test decides - `assert s < n` -
// go. facts: those that hold at each of its heads.
Value tested_first(Value w, const alg::Facts& entry, const alg::Facts& facts, Value& moved) {
    const Value body = w[1], id = w[2], starts = w[3];
    if (!body.is_list() || body.size() < 2 || !starts.is_list() || alg::eval_bool(w[0], nullptr) != Tri::True) return Value();
    const Value end = body[body.size() - 1];
    if (!end.is(Op::IF, 3)) return Value();
    Value next, test;
    for (u32 s = 1; s < 3; ++s)
        if (end[s].size() == 1 && end[s][0].is(Op::CONTINUE, 2) && end[s][0][0] == id && end[3 - s].size() == 0) {
            next = end[s][0][1];
            test = s == 1 ? alg::to_bool(end[0]) : alg::iszero(end[0]);
        }
    if (next.nil() || !next.is_list()) return Value();
    for (u32 i = 0; i + 1 < body.size(); ++i)
        if (has_jump_to(body[i], id)) return Value();
    SmallVec<Value, 4> names, before;
    for (Value x : next.args()) {
        const std::optional<Value> d = x.is(Op::SETVAR, 2) ? alg::const_diff(x[1], x[0]) : std::nullopt;
        if (!d) return Value();
        names.push_back(x[0]);
        before.push_back(mk(Op::SETVAR, x[0], alg::sub(x[0], *d)));
    }
    moved = mk_list(before.span());
    const Value head = at(test, names.span(), moved);
    if (alg::eval_bool(at(head, names.span(), starts), &entry) != Tri::True) return Value();
    SmallVec<Value, 8> lines;
    bool same = true;  // (nothing yet that the test reads may have changed)
    const alg::Facts in = facts.with(head, true);
    for (u32 i = 0; i + 1 < body.size(); ++i) {
        const Value l = body[i];
        const Tri t = same && l.is(Op::IF, 3) ? alg::eval_bool(l[0], &in) : Tri::None;
        if (t != Tri::None) {
            const Value on = l[t == Tri::True ? 1u : 2u];
            for (Value x : on.args()) lines.push_back(x);
        } else {
            lines.push_back(l);
        }
        same = same && !simplify::affects(l, head);
    }
    lines.push_back(mk(Op::CONTINUE, id, next));
    cx().pcs.inherit(lines.back(), end);
    const Value r = mk(Op::WHILE, head, mk_trace(lines.span()), id, starts);
    cx().pcs.inherit(r, w);
    return r;
}

class SetmemWalk {
public:
    // cut: copies in words may be cut where the next line covers their
    // tail (cut_tail: the trace reads no msize)
    // dual: the walk carries the facts a second time, with the floors of the
    // dispatcher's lines (the entry's) - for the decisions of run_few only: the
    // floors a join keeps of them are weaker where a branch has none of its
    // own (a constant, where the branches' bound them by a pointer), which
    // the copies' proofs (to_setmem) read
    SetmemWalk(const RewriteOptions& o, const Unread& u, Value whole, bool cut, bool dual)
        : opts_(o), unread_(u), whole_(whole), names_(whole), cut_(cut), dual_(dual) {}

    Value trace(Value t, alg::Facts facts, alg::Facts ef = alg::Facts{}, const Lines* up = nullptr) {
        if (!t.is_list() || !t.has_flags(F_LOOPCTL)) return t;
        check_stack();
        // (what is known is asked for by the loops: up to the last line with one)
        u32 last = t.size();
        while (last > 0 && !with_loop(t[last - 1])) --last;
        SmallVec<Value, 32> out;
        bool changed = false;
        Subst next;  // (in_words: values the loop before left, read by this line alone)
        for (u32 i = 0; i < t.size(); ++i) {
            Value l = t[i];
            poll();
            if (!l.is_expr()) {
                out.push_back(l);
                continue;
            }
            if (!next.empty() && !l.is(Op::WHILE)) {
                const Value r = next(l);
                next = Subst();
                cx().pcs.inherit(r, l);
                l = r;
            }
            switch (l.op()) {
                case Op::IF:
                case Op::MERGED_IF: {
                    const Value c = l[0];
                    // (r12: what it says of the words of memory variables
                    // hold, said of the variables: held_)
                    const Value cn = by_names(c);
                    auto with = [&](const alg::Facts& f, bool holds) {
                        const alg::Facts g = f.with(c, holds);
                        return cn == c ? g : g.with(cn, holds);
                    };
                    const SmallVec<Held, 8> held0 = held_;
                    const Lines here{up, std::span<const Value>(out.data(), out.size())};
                    const Value tt =
                        l[1].has_flags(F_LOOPCTL) ? trace(l[1], with(facts, true), dual_ ? with(ef, true) : ef, &here) : l[1];
                    held_ = held0;
                    const Value ee =
                        l[2].has_flags(F_LOOPCTL) ? trace(l[2], with(facts, false), dual_ ? with(ef, false) : ef, &here) : l[2];
                    held_ = held0;
                    Value r = mk_like(l, std::span<const Value>({c, tt, ee}));
                    cx().pcs.inherit(r, l);
                    changed |= r != l;
                    out.push_back(r);
                    if (i + 1 >= last) break;
                    // (the condition known after it, then what its branches
                    // write forgotten - the condition too if it reads that;
                    // the floors through its branches, simplify/floor.hpp)
                    const alg::Facts floors = simplify::floor_walk(facts, r);
                    const alg::Facts efloors = dual_ ? simplify::floor_walk(ef, r) : alg::Facts{};
                    const bool t_ends = simplify::ends(tt), e_ends = simplify::ends(ee);
                    if (t_ends != e_ends) {
                        facts = with(facts, e_ends);
                        if (dual_) ef = with(ef, e_ends);
                    }
                    facts = after(facts, r, floors);
                    if (dual_) ef = after(ef, r, efloors);
                    hold(l);
                    break;
                }
                case Op::WHILE: {
                    // (at its head, for every iteration: the floors none of
                    // its iterations changes, decided with the facts that
                    // hold in every iteration)
                    const alg::Facts kept = forget(facts.without_floors(), l);
                    const alg::Facts base = simplify::floors_from(kept, facts);
                    const alg::Facts head = simplify::floors_from(kept, simplify::floor_loop(base, l));
                    // (the decisions about its lines: with the floors of the
                    // variables its body sets too)
                    const alg::Facts in = simplify::floors_from(kept, simplify::floor_loop_inside(base, l));
                    alg::Facts ehead, ein;
                    if (dual_) {
                        const alg::Facts ekept = forget(ef.without_floors(), l);
                        const alg::Facts ebase = simplify::floors_from(ekept, ef);
                        ehead = simplify::floors_from(ekept, simplify::floor_loop(ebase, l));
                        ein = simplify::floors_from(ekept, simplify::floor_loop_inside(ebase, l));
                    }
                    // (what holds in every iteration, and past them)
                    hold(l);
                    const SmallVec<Held, 8> held0 = held_;
                    Value b = trace(l[1], head.with(l[0], true), dual_ ? ehead.with(l[0], true) : ehead);
                    held_ = held0;
                    Value x = b == l[1] ? l : mk(Op::WHILE, l[0], b, l[2], l[3]);
                    if (x != l) cx().pcs.inherit(x, l);
                    WordCopy copy;
                    if (mem::why_on()) tl_stays = Stays{};
                    const Lines here{up, std::span<const Value>(out.data(), out.size())};
                    // (r12: what it writes and reads over all its iterations is
                    // made of the values where it starts - bound, trips, first
                    // and last places -: decided with all that holds there, not
                    // what holds at every head: `if mem[992] > 10: revert`, the
                    // copy of mem[992] words from 1024 to 1504 - the write that
                    // may be over the bound for the loop's summary is not, once
                    // its range is known. But what is known of its own
                    // variables: a word as the body reads it is of any turn)
                    const alg::Facts at_start = forget_vars(facts, l);
                    Value r = x;
                    // (in_words: the loop as it is, or with its test's end written
                    // out, the shorter; else with its starts written out too)
                    Value moved;
                    if (const Value y = tested_first(x, facts, in, moved); !y.nil())
                        if (const Value q = to_setmem(y, opts_, &in, &unread_, nullptr, cut_, &here); q.is_list()) {
                            // (past the loop the variables are those of its last iteration)
                            SmallVec<Value, 8> ls;
                            for (Value s : q.args()) {
                                Value z = s;
                                for (Value m : moved.args())
                                    if (s.is(Op::SETVAR, 2) && s[0] == m[0]) z = mk(Op::SETVAR, s[0], alg::add(s[1], alg::sub(m[1], m[0])));
                                if (z != s) cx().pcs.inherit(z, s);
                                ls.push_back(z);
                            }
                            r = mk_trace(ls.span());
                        }
                    for (u32 tries = 0; tries < (opts_.in_words ? 3u : 1u) && !(tries == 2 && r.is_list()); ++tries) {
                        const Value y = tries ? written_out(x, here, tries == 2) : x;
                        if (tries && y == x) continue;
                        WordCopy c;
                        Value q = to_setmem(y, opts_, &at_start, &unread_, cut_ ? &c : nullptr, cut_, &here);
                        if (c.tail && !(i + 1 < t.size() && tail_covered(c, t[i + 1], &head, true))) {
                            q = opts_.in_words ? to_setmem(y, opts_, &at_start, &unread_, nullptr, cut_, &here)
                                               : stays(y, "apart but for the last word's rest, which nothing covers", c.p_lo, c.len, c.exact[0][0]);
                            c = WordCopy{};
                        }
                        if (!q.is_list()) q = to_store(y, &at_start, &unread_, &here);
                        // (a length that is still the larger of an end and its start: the loop says it better)
                        if (opts_.in_words && q.is_list() && q.size() > 0 && has_max(q[q.size() - 1]) && !has_max(x)) continue;
                        if (q.is_list() && (!r.is_list() || parts_of(q) < parts_of(r))) {
                            r = q;
                            copy = c;
                        }
                    }
                    if (!r.is_list() && packed_shape(x))
                        if (const Value y = packed_elements(x, l, in, here, out); !y.nil()) {
                            r = y;
                            copy = WordCopy{};
                        }
                    if (r.is_list() && opts_.in_words && !out.empty() && copy.exact.nil())
                        if (const Value both = with_neighbour(out.back(), r[r.size() - 1]); !both.nil()) {
                            cx().pcs.inherit(both, r[r.size() - 1]);
                            SmallVec<Value, 8> ls(r.args().subspan(0, r.size() - 1));
                            ls.push_back(both);
                            r = mk_trace(ls.span());
                            out.pop_back();
                        }
                    if (r.is_list()) {
                        for (u32 k = 0; k < r.size(); ++k) {
                            if (opts_.in_words && r[k].is(Op::SETVAR, 2) && !left(r[k], l, i + 1 < t.size() ? t[i + 1] : Value(), next)) continue;
                            const Value y = k + 1 == r.size() && i + 1 < t.size() ? cut_tail(r[k], copy, t[i + 1], &head) : r[k];
                            out.push_back(opts_.in_words ? held(y, std::span<const Value>(out.data(), out.size())) : y);
                        }
                        changed = true;
                    } else if (opts_.in_words) {
                        changed |= r != l;
                        out.push_back(r);
                    } else if (const Value two = apart(x, &in); !two.nil()) {
                        // (r12: its checks, then the copy)
                        for (Value y : two.args()) out.push_back(y);
                        changed = true;
                    } else if (run_through(x, &in, names_, opts_.unroll, once_) || run_few(x, dual_ ? &ein : &in, Lines{up, std::span<const Value>(out.data(), out.size())}, once_) ||
                               drop_counting(x, &in, once_, cut_)) {
                        for (Value y : once_) out.push_back(y);
                        changed = true;
                    } else {
                        changed |= r != l;
                        out.push_back(r);
                        if (mem::why_on() && tl_stays.why) mem::why_loop(tl_stays.why, tl_stays.dst, tl_stays.src, x);
                    }
                    facts = simplify::floor_exit(head, x);
                    if (dual_) ef = simplify::floor_exit(ehead, x);
                    break;
                }
                default:
                    out.push_back(l);
                    if (i + 1 >= last) break;
                    // (the floors moved by floor.hpp, decided with the facts
                    // before the line - a variable it sets gets its floor -;
                    // the other facts forgotten as the line changes them)
                    facts = after(facts, l, simplify::floor_transfer(facts, l));
                    if (dual_) ef = after(ef, l, simplify::floor_transfer(ef, l));
                    // (r12) the bytes written, and the place they start at, are
                    // below 2^64, whatever they are made of - a run past the
                    // line paid for the memory up to there -: the trips of a
                    // copy placed by it (`while s < p + 32 * n + 32`, s from p +
                    // 32 on, past a write at p)
                    {
                        SmallVec<Value, 2> ran;
                        if (l.is(Op::SETMEM, 2)) simplify::access_bounds(l, facts, ran);
                        if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][0].is_name() && l[0][1].is_small() &&
                            l[0][1].small_val() > 0 && ran.empty())
                            ran.push_back(mk(Op::LE, l[0][0], (EvmInt::pow2(64) - EvmInt(1)).value()));
                        for (Value c : ran) {
                            facts = facts.with(c, true);
                            if (dual_) ef = ef.with(c, true);
                        }
                    }
                    hold(l);
                    break;
            }
        }
        return changed ? mk_trace(out.span()) : t;
    }

private:
    // (r12) The variables set to a word of memory that still holds it: a test
    // of the word reads it (the variables' values are put where they are read)
    // - `_8 = mem[p]`, `if mem[p] > 2^64 - 1: revert` -, the loop that copies
    // _8 words, past the write of the length of the array it makes, the
    // variable: the test is one of the variable too.
    struct Held {
        Value read, name;
    };
    static constexpr usize kMaxHeld = 16;
    SmallVec<Held, 8> held_;
    // past the line l: those it changes gone, the one it sets
    void hold(Value l) {
        const simplify::EffectSummary& s = simplify::summary(l);
        usize n = 0;
        for (usize k = 0; k < held_.size(); ++k)
            if (!simplify::changes(s, simplify::summary(held_[k].read)) && !simplify::changes(s, simplify::summary(held_[k].name)))
                held_[n++] = held_[k];
        while (held_.size() > n) held_.pop_back();
        if (!l.is(Op::SETVAR, 2) || n >= kMaxHeld) return;
        const Value name = l[0], read = l[1];
        if (name.is_name() && read.is(Op::MEM, 1) && !read.has_flags(F_MSIZE) && !reads_any(read, {&name, 1}))
            held_.push_back(Held{read, name});
    }
    // e with the words they hold as those variables
    Value by_names(Value e) const {
        if (held_.empty()) return e;
        SmallVec<Value, 8> from, to;
        for (const Held& h : held_) {
            from.push_back(h.read);
            to.push_back(h.name);
        }
        return read_as(e, from.span(), to.span());
    }
    static bool with_loop(Value l) {
        return l.is(Op::WHILE) || ((l.is(Op::IF) || l.is(Op::MERGED_IF)) && l.has_flags(F_LOOPCTL));
    }
    // the facts that hold after the line, the floors given
    static alg::Facts after(const alg::Facts& facts, Value line, const alg::Facts& floors) {
        return simplify::floors_from(forget(facts.without_floors(), line), floors);
    }
    // (r12) {the loop w without the elements it copies, the last values of the
    // variables it no longer needs, the copy in one line} (checked_copies.cpp);
    // NIL when it isn't such a loop
    Value apart(Value w, const alg::Facts* facts) const {
        const auto c = checked_copy(w);
        if (!c) return Value();
        const Value lines = to_setmem(c->copy, opts_, facts, &unread_);
        if (!lines.is_list() || lines.size() == 0) return Value();
        const Value set = lines[lines.size() - 1];
        if (!set.is(Op::SETMEM, 2) || !reads_apart(c->checks, set[0], facts)) return Value();
        SmallVec<Value, 8> after;
        SmallVec<Value, 8> out{without_idle(c->checks, lines.args().first(lines.size() - 1), after)};
        for (Value x : after) out.push_back(x);
        out.push_back(set);
        return mk_list(out.span());
    }
    // a copy word by word, set, with the word the line before it copied - the
    // first one before a copy from the first on, the last one before a copy from
    // the last -: one such copy. NIL: another line
    static Value with_neighbour(Value line, Value set) {
        if (!set.is(Op::SETMEM, 2) || !set[1].is(Op::WORDWISE, 3) || !set[1][0].is(Op::MEM, 1) || !line.is(Op::SETMEM, 2) ||
            !line[0].is(Op::RANGE, 2) || line[0][1] != small(32))
            return Value();
        const Value word = word_value(line[1]);
        if (!word.is(Op::MEM, 1) || !word[0].is(Op::RANGE, 2) || word[0][1] != small(32)) return Value();
        const Value d = set[0][0], n = set[0][1], q = set[1][0][0][0], way = set[1][2], all = alg::add(n, small(32));
        const bool first = way == small(1);
        if (line[0][0] != (first ? alg::add(small(-32), d) : alg::add(d, n)) || word[0][0] != (first ? alg::add(small(-32), q) : alg::add(q, n)))
            return Value();
        const Value to = first ? line[0][0] : d, from = first ? word[0][0] : q;
        return mk(Op::SETMEM, mem::make_range(to, all), mk(Op::WORDWISE, mk(Op::MEM, mem::make_range(from, all)), to, way));
    }
    // a packed array's elements copied by the loop x (l as the trace has it), as
    // lines; the first one's line, just before it, taken with them. NIL: not that
    Value packed_elements(Value x, Value l, const alg::Facts& in, const Lines& before, SmallVec<Value, 32>& out) {
        alg::Facts places;
        const alg::Facts* f = &in;
        Value finals, bound;
        const auto ind = placed_induction(x, f, places, &before, &finals, &bound);
        if (!ind || !bound.nil()) return Value();
        auto read_after = [&](Value n) {
            if (!live_) live_.emplace(whole_);
            return live_->after(l, n);
        };
        bool first = false;
        const Value set = packed_copy(x, *ind, out.empty() ? Value() : out.back(), read_after, first);
        if (set.nil() || has_max(set)) return Value();
        SmallVec<Value, 2> lines;
        if (read_after(ind->var)) {
            const Value last = mk(Op::SETVAR, ind->var, ind->last);
            cx().pcs.inherit(last, l);
            lines.push_back(last);
        }
        lines.push_back(set);
        if (first) out.pop_back();
        return mk_trace(lines.span());
    }
    // the value the loop l leaves in a variable (set) stays a line: something
    // reads it, and not the line after the loop alone (then it is read there as
    // that value: in sub)
    bool left(Value set, Value l, Value after, Subst& sub) {
        const Value name = set[0];
        if (!live_) live_.emplace(whole_);
        if (!live_->after(l, name)) return false;
        if (after.nil() || after.has_flags(F_LOOPCTL) || !after.is_expr() || !reads_name(after, name) || sets_name(after, name) ||
            set[1].has_flags(F_MEM | F_MSIZE) || simplify::affects(after, set[1]) || live_->later(l, name))
            return true;
        sub.add(name, set[1]);
        return false;
    }
    // about how much the lines print: the nodes they are made of, up to 4096
    static u32 parts_of(Value v) {
        u32 n = 0;
        count_parts(v, n);
        return n;
    }
    static void count_parts(Value v, u32& n) {
        if (++n >= 4096 || !(v.is_expr() || v.is_list())) return;
        check_stack();
        for (Value a : v.children()) {
            if (n >= 4096) return;
            count_parts(a, n);
        }
    }
    // the loop with the sums its test reads by name - the name a long line's sum
    // got once every pass had run: `_88 = _9 + 32 * _30`, `while idx < _88 + 288` -
    // written out, what its trips are made of (starts: in its variables' starts
    // too, and those the sums read)
    static Value written_out(Value w, const Lines& before, bool starts) {
        for (int depth = 0; depth < (starts ? 3 : 1); ++depth) {
            SmallVec<Value, 8> names;
            for (Value part : {w[0], starts ? w[3] : w[0]})
                if (const simplify::EffectSummary& s = simplify::summary(part); !s.var_reads.nil())
                    for (Value n : s.var_reads.args())
                        if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);
            // (not a sum that reads a variable of the loop: what it was before it)
            SmallVec<Value, 8> own;
            setvar_names(w[3], own);
            Subst subst;
            for (Value n : names)
                if (const Value v = sum_of(n, before); !v.nil() && !reads_any(v, own.span())) subst.add(n, v);
            if (subst.empty()) break;
            const Value c = subst(w[0]), sv = starts ? subst(w[3]) : w[3];
            if (c == w[0] && sv == w[3]) break;
            const Value r = mk(Op::WHILE, c, w[1], w[2], sv);
            cx().pcs.inherit(r, w);
            w = r;
        }
        return w;
    }
    // the sum a line before set the name to, made of what no line since changes;
    // NIL: none
    static Value sum_of(Value name, const Lines& before) {
        SmallVec<Value, 32> since;
        for (const Lines* b = &before; b; b = b->up)
            for (usize j = b->own.size(); j-- > 0;) {
                const Value l = b->own[j];
                if (sets_name(l, name)) {
                    if (!l.is(Op::SETVAR, 2) || !(l[1].is(Op::ADD) || l[1].is(Op::MUL)) || l[1].has_flags(F_MEM | F_MSIZE) || reads_name(l[1], name)) return Value();
                    for (Value x : since)
                        if (simplify::affects(x, l[1])) return Value();
                    return l[1];
                }
                since.push_back(l);
            }
        return Value();
    }
    // the line with the words of memory it reads that a variable set before it
    // still holds - in the lines of its list, none of them changing the word or
    // the variable since - read as that variable
    static Value held(Value line, std::span<const Value> lines) {
        if (!line.has_flags(F_MEM) || !line.is(Op::SETMEM, 2) || !line[0].is(Op::RANGE, 2)) return line;
        SmallVec<Value, 4> from, to;
        for (usize k = lines.size(), n = 0; k-- > 0 && n < kHeldLines; ++n) {
            const Value b = lines[k];
            if (!b.is(Op::SETVAR, 2) || !b[1].is(Op::MEM, 1) || !b[1][0].is(Op::RANGE, 2) || b[1][0][1] != small(32) || reads_name(b[1], b[0])) continue;
            bool holds = true;
            for (usize i = k + 1; i < lines.size() && holds; ++i) holds = !simplify::affects(lines[i], b[1]) && !sets_name(lines[i], b[0]);
            if (!holds) continue;
            from.push_back(b[1]);
            to.push_back(b[0]);
        }
        if (from.empty()) return line;
        const Value r = read_as(line, from.span(), to.span());
        if (r != line) cx().pcs.inherit(r, line);
        return r;
    }
    static Value read_as(Value e, std::span<const Value> from, std::span<const Value> to) {
        for (usize k = 0; k < from.size(); ++k)
            if (e == from[k]) return to[k];
        if (!e.is_expr() || !e.has_flags(F_MEM)) return e;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            args.push_back(read_as(a, from, to));
            changed |= args.back() != a;
        }
        return !changed ? e : alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like(e, args.span());
    }
    static constexpr usize kHeldLines = 32;

    const RewriteOptions& opts_;
    const Unread& unread_;
    const Value whole_;
    CopyNames names_;
    std::optional<Live> live_;  // (in_words: made where a loop goes)
    const bool cut_;
    const bool dual_;
    SmallVec<Value, 32> once_;
};

}  // namespace

Value loop_to_setmem(Value w, const RewriteOptions& opts, const alg::Facts* facts) {
    return to_setmem(w, opts, facts, nullptr);
}

Value trips_under(Value w, const alg::Facts* facts) {
    if (!w.is(Op::WHILE, 4) || !w[1].is_list() || !w[3].is_list()) return Value();
    Value bound;
    const auto ind = induction_at(w, alg::Top::Memory, facts, nullptr, &bound);
    return ind && bound.nil() ? ind->trips : Value();
}

std::optional<Induction> induction_reading(Value w, const alg::Facts* facts, Value& bound) {
    return induction_at(w, alg::Top::Word, facts, nullptr, &bound);
}

std::optional<WordCopyLoop> word_copy(Value w, const alg::Facts* facts) {
    if (!w.is(Op::WHILE, 4) || !w[1].is_list() || w[1].size() != 2) return std::nullopt;
    // (the overlap left to the caller: to_setmem's `dubious`)
    RewriteOptions opts;
    opts.dubious = true;
    WordCopy c;
    if (to_setmem(w, opts, facts, nullptr, &c) == w) return std::nullopt;
    if (c.exact.nil() || !c.exact.is(Op::MEM, 1) || !c.exact[0].is(Op::RANGE, 2)) return std::nullopt;
    return WordCopyLoop{c.exact[0][0], c.p_lo, c.len};
}

namespace {

// the trace with its loops that never jump back made ifs (never_loops),
// wherever they are: such a loop has no loop control left (F_LOOPCTL, the
// mark the walks below go by), so every line list is walked (lines only,
// each list once: memo)
Value unlooped(Value t, std::unordered_map<u64, Value>& memo) {
    if (!t.is_list()) return t;
    if (const auto it = memo.find(t.raw()); it != memo.end()) return it->second;
    check_stack();
    SmallVec<Value, 64> out;
    SmallVec<Value, 32> once;
    bool changed = false;
    for (Value l : t.args()) {
        poll();
        if (l.is(Op::IF, 3)) {
            const Value a = unlooped(l[1], memo), b = unlooped(l[2], memo);
            if (a == l[1] && b == l[2]) {
                out.push_back(l);
                continue;
            }
            const Value r = mk(Op::IF, l[0], a, b);
            cx().pcs.inherit(r, l);
            out.push_back(r);
            changed = true;
            continue;
        }
        if (l.is(Op::WHILE, 4)) {
            const Value b = unlooped(l[1], memo);
            Value w = l;
            if (b != l[1]) {
                w = mk(Op::WHILE, l[0], b, l[2], l[3]);
                cx().pcs.inherit(w, l);
                changed = true;
            }
            if (!has_jump_to(w[1], w[2]) && never_loops(w, once)) {
                for (Value y : once) out.push_back(y);
                changed = true;
                continue;
            }
            out.push_back(w);
            continue;
        }
        out.push_back(l);
    }
    const Value r = changed ? mk_trace(out.span()) : t;
    memo.emplace(t.raw(), r);
    return r;
}

Value unlooped(Value t) {
    std::unordered_map<u64, Value> memo;
    return unlooped(t, memo);
}

}  // namespace

Value loops_to_setmems(Value trace, const RewriteOptions& opts) {
    if (!opts.in_words) trace = powers(unlooped(trace));
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    // (the trace: a function's - the names it reads)
    Unread unread;
    const simplify::EffectSummary& all = simplify::summary(trace);
    unread.known = !(all.reads_any & simplify::S_VARS);
    unread.reads = all.var_reads;
    // (msize read: by the trace, or by a caller it may return to)
    const bool msize = trace.has_flags(F_MSIZE) || (all.reads & simplify::S_MSIZE) ||
                       (all.control & (simplify::C_LEAVES | simplify::C_CALLS_OUT));
    const simplify::FloorScope scope(trace);
    const alg::WithoutTurns turns;  // (r12: a loop's lines at two of its turns are compared here)
    // (the dispatcher's lines before the trace: their floors - mem[64] = 128 -
    // and their writes, what the trace's first loops read)
    if (!opts.entry_lines.is_list()) {
        SetmemWalk walk(opts, unread, trace, !msize, false);
        return walk.trace(trace, opts.called ? simplify::called_floors(*opts.called) : alg::Facts{});
    }
    const alg::Facts entry_floors = simplify::floor_walk(alg::Facts{}, opts.entry_lines);
    SetmemWalk walk(opts, unread, trace, !msize, entry_floors.any_floor());
    const Lines entry{nullptr, opts.entry_lines.args()};
    return walk.trace(trace, alg::Facts{}, entry_floors, &entry);
}

// ---- propagate_storage_in_loops ------------------------------------------------------------------

namespace {

// the SHA3 term of a start value (a storage array's start: python
// storage_sha3), NIL when none
Value sha3_term(Value s) {
    if (s.is(Op::SHA3)) return s;
    if (!s.is(Op::ADD)) return Value();
    alg::Linear l = alg::linear(s);
    for (const alg::LinTerm& t : l.terms)
        if (t.term.is(Op::SHA3) && t.coeff == small(1)) return t.term;
    return Value();
}

// the loop's lines with v read as v + h and set as e - h (e read so too):
// the body, the condition; not the WHILE's own setvars (the values before
// the loop)
class Shift {
public:
    Shift(Value v, Value h) : v_(v), h_(h) { reads_.add(v, alg::add(v, h)); }

    Value expr(Value e) { return reads_(e); }

    // a LIST of SETVARs (a CONTINUE's, a nested WHILE's): v's set as e - h
    Value setvars(Value sv) {
        if (!sv.is_list()) return sv;
        SmallVec<Value, 8> items;
        bool changed = false;
        for (Value x : sv.args()) {
            Value y = x;
            if (x.is(Op::SETVAR, 2)) {
                Value e = reads_(x[1]);
                if (x[0] == v_) e = alg::sub(e, h_);
                if (e != x[1]) y = mk(Op::SETVAR, x[0], e);
            }
            changed |= y != x;
            items.push_back(y);
        }
        return changed ? mk_like(sv, items.span()) : sv;
    }

    Value trace(Value t) {
        if (!t.is_list()) return t;
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        for (Value l : t.args()) {
            poll();
            Value r = line(l);
            changed |= r != l;
            out.push_back(r);
        }
        return changed ? mk_trace(out.span()) : t;
    }

private:
    Value line(Value l) {
        if (!l.is_expr()) return l;
        Value r = l;
        switch (l.op()) {
            case Op::SETVAR: {
                Value e = reads_(l[1]);
                if (l[0] == v_) e = alg::sub(e, h_);
                r = e == l[1] ? l : mk(Op::SETVAR, l[0], e);
                break;
            }
            case Op::IF:
            case Op::MERGED_IF:
                r = mk_like(l, std::span<const Value>({reads_(l[0]), trace(l[1]), trace(l[2])}));
                break;
            case Op::WHILE: r = mk(Op::WHILE, reads_(l[0]), trace(l[1]), l[2], setvars(l[3])); break;
            case Op::CONTINUE:
            case Op::GOTO:
            case Op::LABEL: r = mk(l.op(), l[0], setvars(l[1])); break;
            default: r = reads_(l); break;  // (no other line sets v: checked)
        }
        if (r != l) cx().pcs.inherit(r, l);
        return r;
    }

    Value v_, h_;
    Subst reads_;
};

// e is v plus what doesn't read v (v + d: a pointer's step)
bool additive(Value e, Value v) {
    if (e == v) return true;
    const alg::Linear l = alg::linear(e);
    bool once = false;
    for (const alg::LinTerm& t : l.terms) {
        if (t.term == v && t.coeff == small(1)) {
            once = true;
            continue;
        }
        if (reads_name(t.term, v)) return false;
    }
    return once;
}

// every value the loop `id` gives v in body (its CONTINUEs' setvars, any
// depth; SETVARs of v) is v + d
bool steps_additive(Value body, Value id, Value v) {
    SmallVec<Value, 64> todo{body};
    MemoSet<Value> seen;
    while (!todo.empty()) {
        poll();
        const Value x = todo.back();
        todo.pop_back();
        if (!(x.is_expr() || x.is_list()) || !seen.add(x)) continue;
        if (x.is(Op::SETVAR, 2)) {
            if (x[0] == v && !additive(x[1], v)) return false;
            continue;
        }
        if ((x.is(Op::CONTINUE, 2) || x.is(Op::GOTO, 2)) && x[0] == id) {
            const Value e = setvar_of(x[1], v);
            if (!e.nil() && !additive(e, v)) return false;
            continue;
        }
        if (x.is_list() || has(x.op(), LINE))
            for (Value a : x.children()) todo.push_back(a);
    }
    return true;
}

// (r12) What the variables set before a loop still hold of the slots of the
// storage - a slot, a word one is hashed from. A loop that fills an array of the
// storage may change, for all its lines tell, the word the array's start is
// hashed from - `proposals[proposalCount].targets`, the count read again -, and
// that start would be another at every iteration. Read as the variables set to
// it, `sha3(_90)`, it is the same word before the loop, and one no line of the
// loop changes.
class HeldSlots {
public:
    // past the line l: what it changes gone, what it sets
    void past(Value l) {
        drop(l);
        if (!l.is(Op::SETVAR, 2) || !l[0].is_name(NameKind::TMP) || held_.size() >= kMaxHeld) return;
        const Value name = l[0], v = l[1];
        if (!v.has_flags(F_STORAGE) || !(v.is(Op::STORAGE, 3) || !sha3_term(v).nil()) || reads_name(v, name)) return;
        held_.push_back(Held{v, name});
    }
    void drop(Value l) {
        if (held_.empty()) return;
        const simplify::EffectSummary& s = simplify::summary(l);
        usize n = 0;
        for (const Held& h : held_)
            if (!simplify::changes(s, simplify::summary(h.value)) && !simplify::changes(s, simplify::summary(h.name))) held_[n++] = h;
        while (held_.size() > n) held_.pop_back();
    }
    // e, those of its words that they hold as these variables
    Value read_through(Value e) const {
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        for (const Held& h : held_)
            if (e == h.value) return h.name;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            args.push_back(read_through(a));
            changed |= args.back() != a;
        }
        return !changed ? e : alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like(e, args.span());
    }

private:
    struct Held {
        Value value, name;
    };
    static constexpr usize kMaxHeld = 16;
    SmallVec<Held, 4> held_;
};

// the loop with its variables starting at a storage array's start moved;
// the lines replacing it (the WHILE, then v set back), or {w}
void propagate_one(Value w, const HeldSlots& held, SmallVec<Value, 4>& out) {
    out.clear();
    out.push_back(w);
    const Value sv = w[3];
    if (!sv.is_list()) return;
    SmallVec<Value, 8> names, starts;
    setvar_names(sv, names);
    setvar_values(sv, starts);
    // (a CONTINUE of a loop around it would skip v set back after it)
    if (summary(w).continues_outer) return;
    for (usize i = 0; i < names.size(); ++i) {
        const Value cur = out[0];
        const Value v = names[i];
        const Value start = sha3_term(setvar_of(cur[3], v));
        if (start.nil()) continue;
        // h the same in every iteration and after the loop
        Value h = start;
        if (simplify::changes(simplify::summary(cur), simplify::summary(h))) {
            h = held.read_through(start);
            if (h == start || simplify::changes(simplify::summary(cur), simplify::summary(h))) continue;
        }
        // v set only by SETVARs and setvars (not a precompile's or an internal call's result)
        bool other = false;
        {
            SmallVec<Value, 64> todo{cur[1]};
            MemoSet<Value> seen;
            while (!todo.empty() && !other) {
                poll();
                Value x = todo.back();
                todo.pop_back();
                if (!(x.is_expr() || x.is_list()) || !seen.add(x)) continue;
                if (x.is(Op::PRECOMPILED, 4) && x[1] == v) other = true;
                if (x.is(Op::INTERNAL, 3) && reads_name(x[2], v)) other = true;
                if (x.is_list() || has(x.op(), LINE))
                    for (Value a : x.children()) todo.push_back(a);
            }
        }
        if (other) continue;
        // (python's condition: v stepping by additions only - moved, a step
        // e(v) would read e(v' + h) - h: a hash loop's `s = sha3(s + h0) -
        // h0`, c00004's, c00256's, which reads as nothing)
        if (!steps_additive(cur[1], cur[2], v)) continue;
        Shift sh(v, h);
        // the start: e - h; the others' starts as they are (before the loop)
        SmallVec<Value, 8> items;
        const Value cur_sv = cur[3];
        for (Value x : cur_sv.args())
            items.push_back(x.is(Op::SETVAR, 2) && x[0] == v ? mk(Op::SETVAR, v, alg::sub(x[1], start)) : x);
        Value nw = mk(Op::WHILE, sh.expr(cur[0]), sh.trace(cur[1]), cur[2], mk_like(cur_sv, items.span()));
        cx().pcs.inherit(nw, w);
        out[0] = nw;
        Value back = mk(Op::SETVAR, v, alg::add(v, h));
        cx().pcs.inherit(back, w);
        out.push_back(back);
    }
}

// (held: what the variables hold where the list starts)
Value propagate_slots(Value trace, HeldSlots held) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    check_stack();
    SmallVec<Value, 32> out;
    bool changed = false;
    SmallVec<Value, 4> repl;
    for (Value l : trace.args()) {
        poll();
        if (!l.is_expr() || !l.has_flags(F_LOOPCTL)) {
            out.push_back(l);
            held.past(l);
            continue;
        }
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                Value t = propagate_slots(l[1], held), e = propagate_slots(l[2], held);
                Value r = mk_like(l, std::span<const Value>({l[0], t, e}));
                cx().pcs.inherit(r, l);
                changed |= r != l;
                out.push_back(r);
                break;
            }
            case Op::WHILE: {
                HeldSlots inside = held;
                inside.drop(l);
                Value b = propagate_slots(l[1], inside);
                Value x = b == l[1] ? l : mk(Op::WHILE, l[0], b, l[2], l[3]);
                if (x != l) cx().pcs.inherit(x, l);
                propagate_one(x, held, repl);
                changed |= repl.size() != 1 || repl[0] != l;
                for (Value y : repl) out.push_back(y);
                break;
            }
            default: out.push_back(l); break;
        }
        held.drop(l);
    }
    return changed ? mk_trace(out.span()) : trace;
}

}  // namespace

Value propagate_storage_in_loops(Value trace) { return propagate_slots(trace, HeldSlots{}); }

Value rename_var(Value trace, Value from, Value to) {
    if (from == to) return trace;
    Renamer r;
    r.add(from, to);
    return r(trace);
}

}  // namespace pan::loops
