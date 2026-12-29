// Two writes side by side that copy bytes side by side are one copy (round 12,
// T15; DESIGN.md "Loops and whiles"):
//
//   mem[p] = stor[h]; mem[p + 32 len 32 * n - 32] = stor[h + 1 len n - 1]
//     ->  mem[p len 32 * n] = stor[h len n]
//   mem[p len floor32(n)] = mem[q len floor32(n)]
//   mem[p + floor32(n) len n % 32] = mem[q + floor32(n) len n % 32]
//     ->  mem[p len n] = mem[q len n]
//
// - what a loop leaves of a copy whose first element, or whose last partial
// word, the code writes apart from it. One of the two at least is as long as
// something says (two writes of a few constant bytes are two values: a struct's
// members, two arguments - but for a word cut in two, `mem[q len 28]` then `mem[q + 28
// len 4]`, that an encoder's copy leaves where a selector's four bytes stand
// before it: cut_word), and what they write is one piece of bytes once put
// together (mem::concat): a range of memory, of the call's data, the words of
// consecutive slots, zeroes.
//
// And a copy made of whole words from one of its ends, then of the word at the
// other end, read before them (so that a copy over its own source is right):
//
//   w = mem[q]
//   mem[p + n - floor32(n - 1) len floor32(n - 1)] = mem[q + n - floor32(n - 1) len floor32(n - 1)]
//   mem[p] = w
//     ->  mem[p len n] = mem[q len n]                              (n at least 32)
//   if p != q: mem[p len n] = mem[q len n]
//     ->  mem[p len n] = mem[q len n]                              (p's bytes written before)
//
// And one as long as its own if says, in the way of the first element before it:
//
//   if n: mem[p] = stor[h]; if n > 1: mem[p + 32 len 32 * n - 32] = stor[h + 1 len n - 1]
//     ->  if n: mem[p len 32 * n] = stor[h len n]
//
// A write over all the bytes of the one before it, that nothing has read: it alone.
//
// Exact: the second write reads nothing the first changes (its place, its
// value: apart()), so both can be read before either is written; the variables set
// between them read nothing it writes and set nothing it reads; the two ranges
// put together are the bytes both wrote.
#include "core/off66.hpp"  // TEMP66
#include "loops/loops.hpp"

#include <optional>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "loops/internal.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"

namespace pan::loops {

namespace {

// (the variables set between the two, at most)
constexpr usize kMaxBetween = 8;

bool ranged(Value l) { return l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2); }

// the parts a length is the sum of
usize parts(Value n) {
    const alg::Linear l = alg::linear(n);
    return l.terms.size() + (l.constant_int().sign() != 0 ? 1 : 0);
}
// a + Y where n is a + floor32(Y) and m what floor32 leaves of Y, Y % 32: the
// length of the two together (a: 0, or the whole words a constant puts out of
// it - `floor32(X - 544)` is `floor32(X) - 544`); NIL: they aren't that
Value whole_of(Value n, Value m) {
    auto field = [](Value v, i64 off) {
        return v.is(Op::MASK_SHL, 4) && v[0].is_small() && v[1] == Value::small(off) && v[2] == Value::small(0);
    };
    if (!field(m, 0) || m[0] != Value::small(5)) return Value();
    for (const alg::LinTerm& t : alg::linear(n).terms) {
        if (t.coeff != Value::small(1) || !field(t.term, 5)) continue;
        // (Y and what m reads differ by whole words: the same low bits; of a Y
        // of fewer bits, floor32 is those from the fifth on)
        const std::optional<Value> d = alg::const_diff(t.term[3], m[3]);
        if (d && alg::low_zero_bits(*d) >= 5)
            return alg::add(alg::sub(n, t.term), alg::mask(t.term[0].small_val() + 5, 0, 0, t.term[3]));
    }
    return Value();
}
// v is part or holds it
bool holds(Value v, Value part, MemoSet<Value>& seen) {
    if (v == part) return true;
    if (!v.is_expr() || !seen.add(v)) return false;
    check_stack();
    for (Value a : v.args())
        if (holds(a, part, seen)) return true;
    return false;
}
// a word that says how long what is written after it is: a string's length and
// its bytes, an array's and its elements - two things, side by side
bool counts(Value word, Value length) {
    if (word.is(Op::SIZED, 2)) word = word[1];
    if (word.is(Op::CALLDATA_BYTES, 2)) word = mk(Op::CALLDATALOAD, word[0]);
    if (word.is(Op::STORAGE_RANGE, 2)) word = mk(Op::STORAGE, Value::small(256), Value::small(0), word[0]);
    MemoSet<Value> seen;
    return !word.is_int() && !length.is_int() && holds(length, word, seen);
}

// n bytes copied from somewhere, from `at` on: from memory, the call's data,
// what a call returned
struct Source {
    Op op;
    Value call, at, n;
};
std::optional<Source> source(Value v) {
    if (v.is(Op::SIZED, 2) && v[0] == Value::small(32)) v = v[1];
    if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2)) return Source{Op::MEM, Value(), v[0][0], v[0][1]};
    if (v.is(Op::CALLDATALOAD, 1)) return Source{Op::CALLDATA_BYTES, Value(), v[0], Value::small(32)};
    if (v.is(Op::CALLDATA_BYTES, 2)) return Source{Op::CALLDATA_BYTES, Value(), v[0], v[1]};
    if (v.is(Op::RETURNDATA_BYTES, 3)) return Source{Op::RETURNDATA_BYTES, v[0], v[1], v[2]};
    return std::nullopt;
}
Value bytes_of(const Source& s) {
    if (s.op == Op::MEM) return mk(Op::MEM, mem::make_range(s.at, s.n));
    return s.op == Op::CALLDATA_BYTES ? mk(Op::CALLDATA_BYTES, s.at, s.n) : mk(Op::RETURNDATA_BYTES, s.call, s.at, s.n);
}
// a's last bytes and b's are those of a word of one source, cut within it: the
// two together whole words
bool cut_word(Value a, Value b) {
    const Value x = mem::sized(a[0][1], a[1]);
    const auto p = source(x.is(Op::DATA) ? x[x.size() - 1] : x), q = source(mem::sized(b[0][1], b[1]));
    if (!p || !q || p->op != q->op || p->call != q->call || !p->n.is_small() || !q->n.is_small()) return false;
    const i64 n = p->n.small_val(), m = q->n.small_val();
    return n > 0 && m > 0 && n % 32 != 0 && (n + m) % 32 == 0 && q->at == alg::add(p->at, p->n);
}

// the two as one write of [a's start, b's end); NIL: they aren't
Value joined(Value a, Value b) {
    const Value n = a[0][1], m = b[0][1];
    if (b[0][0] != alg::add(a[0][0], n)) return Value();
    if (counts(a[1], m) || counts(b[1], n)) return Value();
    const Value x_all = whole_of(n, m), both = x_all.nil() ? alg::add(n, m) : x_all, zero = Value::small(0);
    const Value x = mem::sized(n, a[1]), y = mem::sized(m, b[1]);
    Value v;
    if (x.is(Op::SIZED, 2) && y.is(Op::SIZED, 2) && x[1] == zero && y[1] == zero) {
        // (zeroes written side by side may be two things - an array's elements,
        // then the length of the next one: one where one length is what the
        // other lacks, `32` and `32 * n - 32`)
        if (x_all.nil() && parts(both) + 1 >= parts(n) + parts(m)) return Value();
        v = mem::sized(both, zero);
    } else {
        // (a word of the call's data as its bytes)
        auto bytes = [](Value e) {
            return e.is(Op::SIZED, 2) && e[0] == Value::small(32) && e[1].is(Op::CALLDATALOAD, 1) ? mk(Op::CALLDATA_BYTES, e[1][0], e[0]) : e;
        };
        const Value two[2] = {bytes(x), bytes(y)};
        v = mem::concat(two);
        // (what stood before the bytes cut within a word stays before them)
        const bool whole = v.is(Op::DATA) && x.is(Op::DATA) && v.size() == x.size() && cut_word(a, b);
        if ((v.is(Op::DATA) && !whole) || v.is_bytes()) return Value();
        // (as long as the two, written so)
        if (!x_all.nil() && v.is(Op::MEM, 1)) v = mk(Op::MEM, mem::make_range(v[0][0], both));
        if (!x_all.nil() && v.is(Op::CALLDATA_BYTES, 2)) v = mk(Op::CALLDATA_BYTES, v[0], both);
    }
    return mk(Op::SETMEM, mem::make_range(a[0][0], both), v);
}
// d is c + Y % 32 for some Y, c an int: Y - floor32(Y) + c as it is written. c
std::optional<i64> past_words(Value d) {
    for (const alg::LinTerm& t : alg::linear(d).terms) {
        const Value f = t.term;
        if (t.coeff != Value::small(-1) || !f.is(Op::MASK_SHL, 4) || f[0] != Value::small(251) || f[1] != Value::small(5) || f[2] != Value::small(0))
            continue;
        const std::optional<Value> c = alg::const_diff(alg::add(d, f), f[3]);
        if (c && c->is_small()) return c->small_val();
    }
    return std::nullopt;
}
// a, a copy as long as something says, then b, a word written: what both_ends is for
bool end_word(Value a, Value b) { return b[0][1] == Value::small(32) && !a[0][1].is_int() && source(a[1]).has_value(); }
// The whole words of a copy (a) from one of its ends, then (b) the word at the
// other end, `word` its bytes, read before a: the n bytes between the two ends,
// where a leaves c + Y % 32 of them, c 0 or 1 - never more than the word, that
// ends in a's range or right before it. at_least: whether the path says that n is
// 32 or more (the word doesn't pass a's end). NIL: not that
template <class F>
Value both_ends(Value a, Value b, Value word, F&& at_least) {
    const auto x = source(a[1]), y = source(word);
    if (!x || !y || x->op != y->op || x->call != y->call || x->n != a[0][1] || y->n != b[0][1]) return Value();
    const Value pa = a[0][0], pb = b[0][0], na = a[0][1];
    if (alg::sub(x->at, pa) != alg::sub(y->at, pb)) return Value();
    // (the first word: b starts the copy; the last one: b ends it)
    for (const bool first : {true, false}) {
        const Value n = first ? alg::add(alg::sub(pa, pb), na) : alg::add(alg::sub(pb, pa), b[0][1]);
        const std::optional<i64> c = past_words(alg::sub(n, na));
        if (!c || *c < 0 || *c > 1 || !at_least(n)) continue;
        const Source& from = first ? *y : *x;
        return mk(Op::SETMEM, mem::make_range(first ? pb : pa, n), bytes_of(Source{from.op, from.call, from.at, n}));
    }
    return Value();
}
// the second write reads nothing the first changes: its place, its value - or
// they are the whole words of a copy of X bytes and the rest, the first apart
// from all of its source (`mem[p len X] = mem[p - X len X]`, a word rounded
// away in the rest's place)
bool apart(Value a, Value b) {
    if (!simplify::affects(a, b[0]) && !simplify::affects(a, b[1])) return true;
    const Value x = whole_of(a[0][1], b[0][1]);
    if (x.nil() || simplify::affects(a, b[0]) || !a[1].is(Op::MEM, 1) || !b[1].is(Op::MEM, 1) || a[1][0][1] != a[0][1] || b[1][0][1] != b[0][1] ||
        b[1][0][0] != alg::add(a[1][0][0], a[0][1]) || b[1][0].has_flags(F_MEM))
        return false;
    return mem::overlaps(a[0], mem::make_range(a[1][0][0], x)) == Tri::False;
}

// where a list of lines stands: the branch of an if (its condition, whether it
// holds there) or the body of a loop (its line), in the list `lines` so far
struct Above {
    const Above* up;
    Value cond;
    bool holds;
    Value loop;
    const SmallVec<Value, 32>* lines;
};
constexpr usize kMaxAbove = 48, kMaxSince = 1024;

// what the ifs around a line know there, lines the ones before it in its list:
// the conditions that nothing since them may have changed
alg::Facts known_above(const SmallVec<Value, 32>& lines, const Above* up) {
    alg::Facts facts;
    SmallVec<Value, 32> since;
    auto pass = [&](const SmallVec<Value, 32>& ls) {
        for (Value x : ls) since.push_back(x);
        return since.size() <= kMaxSince;
    };
    if (!pass(lines)) return facts;
    usize depth = 0;
    for (const Above* a = up; a && ++depth <= kMaxAbove; a = a->up) {
        if (a->loop.nil()) {
            bool same = true;
            for (Value x : since) same = same && !simplify::affects(x, a->cond);
            if (same) facts = facts.with(a->cond, a->holds);
        } else {
            // (what an earlier iteration did)
            since.push_back(a->loop);
        }
        if (!pass(*a->lines)) break;
    }
    return facts;
}
// what the variable v is where line `end` runs, set by a line not far before it;
// NIL: not known, or changed since
Value held(Value v, const SmallVec<Value, 32>& lines, usize end) {
    for (usize i = end; i-- > 0 && end - i <= kMaxBetween;) {
        if (lines[i].is(Op::SETVAR, 2) && lines[i][0] == v) {
            for (usize j = i; j < end; ++j)
                if (simplify::affects(lines[j], lines[i][1])) return Value();
            return lines[i][1];
        }
        if (simplify::affects(lines[i], v)) return Value();
    }
    return Value();
}
// a line before wrote the bytes of the range (their gas was paid), the same
// range since
bool written(Value range, const SmallVec<Value, 32>& lines, const Above* up) {
    usize seen = 0;
    auto in = [&](const SmallVec<Value, 32>& ls) -> std::optional<bool> {
        for (usize i = ls.size(); i-- > 0;) {
            if (ls[i].is(Op::SETMEM, 2) && ls[i][0] == range && !simplify::affects(ls[i], range)) return true;
            if (++seen > kMaxSince || simplify::affects(ls[i], range)) return false;
        }
        return std::nullopt;
    };
    if (const auto r = in(lines)) return *r;
    for (const Above* a = up; a && !a->lines->empty(); a = a->up) {
        if (!a->loop.nil() && simplify::affects(a->loop, range)) return false;
        if (const auto r = in(*a->lines)) return *r;
    }
    return false;
}
// `if p != q: mem[p len n] = mem[q len n]`: the copy, that writes where p is q the
// bytes that are there
Value copied_anyway(Value l, const SmallVec<Value, 32>& lines, const Above* up) {
    const bool then = l[1].is_list() && l[1].size() == 1;
    const Value arm = then ? l[1] : l[2], none = then ? l[2] : l[1];
    if (!arm.is_list() || arm.size() != 1 || !none.is_list() || none.size() != 0 || !ranged(arm[0])) return Value();
    const Value set = arm[0];
    if (!set[1].is(Op::MEM, 1) || !set[1][0].is(Op::RANGE, 2) || set[1][0][1] != set[0][1]) return Value();
    // (where the arm doesn't run, the two are equal)
    Value c = l[0];
    bool equal = !then;
    while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
        equal ^= c.is(Op::ISZERO, 1);
        c = c[0];
    }
    if (!equal || !c.is(Op::EQ, 2)) return Value();
    const Value d = alg::sub(c[0], c[1]), way = alg::sub(set[0][0], set[1][0][0]);
    if (d != way && alg::sub(c[1], c[0]) != way) return Value();
    return written(set[0], lines, up) ? set : Value();
}
// `if x > y: mem[p len k * (x - y)] = v`, k * (x - y) no word that wraps by the tests
// above it: where the if doesn't run, x is y and the write is of no byte. The write,
// whatever the if says; NIL: not that. (Lengths that the storage holds are below 2^64
// by the memory model's premise, as the trips of its loop were counted.)
Value empty_else(Value l, const SmallVec<Value, 32>& lines, const Above* up) {
    const bool then = l[1].is_list() && l[1].size() == 1;
    const Value arm = then ? l[1] : l[2], none = then ? l[2] : l[1];
    if (!arm.is_list() || arm.size() != 1 || !none.is_list() || none.size() != 0) return Value();
    const Value set = arm[0], n = ranged(set) ? set[0][1] : set.is(Op::STORE_RANGE, 3) ? set[1] : Value();
    if (n.nil() || n.is_int()) return Value();
    Value c = l[0];
    bool holds = then;
    while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
        holds ^= c.is(Op::ISZERO, 1);
        c = c[0];
    }
    // (the arm runs where x > y)
    Value x, y;
    if (c.is(holds ? Op::GT : Op::LE, 2)) x = c[0], y = c[1];
    if (c.is(holds ? Op::LT : Op::GE, 2)) x = c[1], y = c[0];
    if (x.nil()) return Value();
    const Value d = alg::sub(x, y);
    if (n != d && n != alg::mul(Value::small(32), d)) return Value();
    // (where it doesn't, n is 0 or - 32 * (y - x), and that is 2^255 or more)
    const alg::Facts facts = known_above(lines, up);
    const alg::Top top = alg::memory_top();
    if (alg::range(y, top, &facts).hi > EvmInt::pow2(128) || alg::range(n, top, &facts).hi >= EvmInt::pow2(255)) return Value();
    return set;
}
// a, a write, then l over the same bytes, all of them, before anything reads one: the
// lines between, from out[k] on, set variables - a buffer cleared, then filled. Not a
// word at a constant place, a variable of the code's own: the memory pass follows what
// it holds, the free pointer moved in two steps among them.
// (no_msize: nothing reads how far memory was read for a's value)
bool overwritten(Value a, Value l, const SmallVec<Value, 32>& out, usize k, bool no_msize) {
    if (!ranged(a) || a[0] != l[0] || (a[0][0].is_int() && a[0][1].is_int()) || (!no_msize && a[1].has_flags(F_MEM)) || simplify::affects(a, l[0]) || simplify::affects(a, l[1])) return false;
    for (usize i = k; i < out.size(); ++i)
        if (simplify::affects(out[i], l[0]) || simplify::affects(a, out[i][1])) return false;
    return true;
}
// a word merged with another by a mask of bytes, maybe
bool may_merge(Value v) {
    if (v.is(Op::SIZED, 2)) v = v[1];
    return v.is(Op::OR, 2) && v[0].is(Op::AND, 2) && v[1].is(Op::AND, 2) && v.has_flags(F_MEM);
}

// partial: a last partial word written through a mask is one of the two too (its
// length bounded by the path: `if n < 32` - here, before the memory pass reads what
// was there, `mem[p]`, as the pieces it is made of, c00061)
Value lists(Value t, bool partial, const Above* up = nullptr) {
    if (!t.is_list() || !(t.has_flags(F_WRITES) || t.has_flags(F_MEM))) return t;
    check_stack();
    SmallVec<Value, 32> out;
    bool changed = false;
    for (Value l : t.args()) {
        poll();
        if (l.is_expr() && (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3))) {
            const Above then{up, l[0], true, Value(), &out}, other{up, l[0], false, Value(), &out};
            Value r = mk_like(l, std::span<const Value>({l[0], lists(l[1], partial, &then), lists(l[2], partial, &other)}));
            // (partial: nothing reads msize)
            if (const Value x = partial && !off66('g') ? copied_anyway(r, out, up) : Value(); !x.nil()) r = x;  // TEMP66
            const Value free = off66('i') ? Value() : empty_else(r, out, up);  // TEMP66
            if (free.nil()) {
                if (r != l) cx().pcs.inherit(r, l);
                changed |= r != l;
                out.push_back(r);
                continue;
            }
            cx().pcs.inherit(free, l);
            l = free;
            changed = true;
        }
        if (l.is(Op::WHILE, 4)) {
            const Above body{up, Value(), false, l, &out};
            const Value r = mk(Op::WHILE, l[0], lists(l[1], partial, &body), l[2], l[3]);
            if (r != l) cx().pcs.inherit(r, l);
            changed |= r != l;
            out.push_back(r);
            continue;
        }
        if (partial && ranged(l) && may_merge(l[1])) {
            Value z = partial_word(l);
            if (z.nil() && up) {
                const alg::Facts facts = known_above(out, up);
                if (!facts.empty()) z = partial_word(l, &facts);
            }
            if (!z.nil()) {
                cx().pcs.inherit(z, l);
                l = z;
                changed = true;
            }
        }
        if (ranged(l)) {
            // the write before it, past variables set
            usize k = out.size();
            while (k > 0 && out.size() - k < kMaxBetween && out[k - 1].is(Op::SETVAR, 2)) --k;
            if (k > 0 && overwritten(out[k - 1], l, out, k, partial) && !off66('o')) {  // TEMP66
                for (usize i = k; i < out.size(); ++i) out[i - 1] = out[i];
                out.pop_back();
                out.push_back(l);
                changed = true;
                continue;
            }
            if (k > 0 && ranged(out[k - 1]) &&
                (!(out[k - 1][0][1].is_int() && l[0][1].is_int()) || cut_word(out[k - 1], l) || cut_word(l, out[k - 1]))) {
                const Value a = out[k - 1];
                bool ok = apart(a, l);
                for (usize i = k; i < out.size() && ok; ++i)
                    ok = !simplify::affects(out[i], l[0]) && !simplify::affects(out[i], l[1]) && !simplify::affects(l, out[i][1]);
                Value both;
                if (ok) {
                    both = joined(a, l);
                    if (both.nil() && !simplify::affects(l, a[0]) && !simplify::affects(l, a[1])) both = joined(l, a);
                }
                if (both.nil() && end_word(a, l) && !off66('e')) {  // TEMP66
                    // (its word a variable's, read before the copy; or read in
                    // place, where the path says that the copy doesn't write it)
                    const Value set = l[1].is(Op::SIZED, 2) && l[1][0] == Value::small(32) ? l[1][1] : l[1];
                    const Value word = set.is_name() ? held(set, out, k - 1) : set;
                    std::optional<alg::Facts> facts;
                    auto path = [&]() -> const alg::Facts* {
                        if (!facts) facts = known_above(out, up);
                        return &*facts;
                    };
                    bool same = !simplify::affects(a, l[0]) && (set.is_name() || !simplify::affects(a, set) ||
                                                                (set.is(Op::MEM, 1) && !set[0].has_flags(F_MEM) && mem::overlaps(a[0], set[0], path()) == Tri::False));
                    for (usize i = k; i < out.size() && same; ++i)
                        same = !simplify::affects(out[i], l[0]) && !simplify::affects(out[i], l[1]) && !simplify::affects(l, out[i][1]);
                    if (same)
                        both = both_ends(a, l, word, [&](Value n) { return alg::le(Value::small(32), n, alg::Top::Word, path()) == Tri::True; });
                }
                if (!both.nil()) {
                    cx().pcs.inherit(both, a);
                    out[k - 1] = both;
                    changed = true;
                    continue;
                }
            }
        }
        out.push_back(l);
    }
    return changed ? mk_trace(out.span()) : t;
}

}  // namespace

Value joined_copies(Value trace, bool partial) { return lists(trace, partial); }

// (r12) The last word of a copy that ends within one, as an older encoder
// writes it: the first bytes of the source's word, the others those of the word
// that was there,
//
//   mem[p] = mem[q] & ~(256**k - 1) | mem[p] & 256**k - 1
//
// - the same write as that of the 32 - k bytes alone, `mem[p len 32 - k] =
// mem[q len 32 - k]`, what is after them left as it is. k at most 32 by its
// range (under the path's facts: `if n < 32`). NIL: not such a write.
Value partial_word(Value l, const alg::Facts* facts) {
    if (!l[0].is(Op::RANGE, 2) || l[0][1] != Value::small(32)) return Value();
    Value v = l[1];
    if (v.is(Op::SIZED, 2) && v[0] == Value::small(32)) v = v[1];
    if (!v.is(Op::OR, 2)) return Value();
    for (u32 s = 0; s < 2; ++s) {
        const Value from = v[s], kept = v[1 - s];
        if (!from.is(Op::AND, 2) || !kept.is(Op::AND, 2)) continue;
        for (u32 i = 0; i < 2; ++i) {
            const Value x = from[1 - i];
            if (!from[i].is(Op::NOT, 1)) continue;
            const Value m = from[i][0];
            const bool same = (kept[0] == m && kept[1].is(Op::MEM, 1) && kept[1][0] == l[0]) ||
                              (kept[1] == m && kept[0].is(Op::MEM, 1) && kept[0][0] == l[0]);
            if (!same || !(m.is(Op::ADD, 2) && m[0] == Value::small(-1) && m[1].is(Op::EXP, 2) && m[1][0] == Value::small(256))) continue;
            const Value k = m[1][1];
            const alg::Range r = alg::range(k, alg::Top::Word, facts);
            if (r.lo.sign() < 0 || r.hi > EvmInt(32)) continue;
            const Value n = alg::sub(Value::small(32), k);
            Value bytes;
            if (x.is(Op::MEM, 1) && x[0].is(Op::RANGE, 2) && x[0][1] == Value::small(32)) bytes = mk(Op::MEM, mem::make_range(x[0][0], n));
            else if (x.is(Op::CALLDATALOAD, 1)) bytes = mk(Op::CALLDATA_BYTES, x[0], n);
            else continue;
            return mk(Op::SETMEM, mem::make_range(l[0][0], n), bytes);
        }
    }
    return Value();
}

}  // namespace pan::loops
