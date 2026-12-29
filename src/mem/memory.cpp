// The memory model (lot 4): see memory.hpp.
//
// Positions are compared as integers by lot 3's word comparisons under
// alg::Top::Memory: the end of a range, start + len, is the integer it is
// as a word for any range an execution that doesn't run out of gas
// accesses (its bytes are below 2^64), and a range of no bytes meets
// nothing - so every decision below is about the bytes of non-empty ranges.
#include "mem/memory.hpp"

#include <gmp.h>

#include <algorithm>
#include <bit>
#include <numeric>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "algebra/masks.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/evmint.hpp"
#include "core/intops.hpp"
#include "core/memo.hpp"
#include "exec/machine.hpp"

namespace pan::mem {

namespace {

using alg::Facts;
using alg::Top;

// constant byte strings made here at most this long (the asm's)
constexpr usize kMaxConstBytes = usize{1} << 24;

Value small(i64 x) { return Value::small(x); }
const Value kZero = Value::small(0);

// a small int >= 0
std::optional<i64> nat(Value v) noexcept {
    if (v.is_small() && v.small_val() >= 0) return v.small_val();
    return std::nullopt;
}

// ---- comparisons of positions (addresses, sizes, offsets in bytes) -----------------

// the decisions without facts, memoized per pair of positions (the same pairs
// come back at every round of the simplifier's memory cleanups); forgotten
// with the context's caches - set_variables and the free memory pointer flag
// clear them, as the decisions read the variables' ranges
struct PosMemo final : ModuleState {
    Memo<Key2, Tri> le, lt;
    // (r12) the decisions with facts, conditions among them: per pair and
    // list of facts (its identity: the cells are hash-consed) - the rounds,
    // a loop's probes, an arm's shadow walk ask the same ones again (9 in 10
    // on the contracts that take longest). At most kMaxKnown each: forgotten
    // past it, asked again
    static constexpr usize kMaxKnown = usize(1) << 19;
    Memo<Key3, Tri> le_known, lt_known;
    // (r12) where a range starts, as a base (NIL: none, a number) and a constant
    // past it, whatever the base is (a buffer's pieces: apart_buffers)
    struct Start {
        Value base;
        i64 off = 0;
    };
    Memo<Value, Start> starts;
    // (r12) the places, their bases; what keeps two bases unordered
    // (alg::loose_terms), a LIST for each reading: of the terms up and of those
    // down, each as what it is made of (parts_of); NIL: nothing does
    Memo<Value, Place> places;
    // (r12) a range's ends as places, and its length where that is a number
    // from 0 to 2^40 (-1: it isn't)
    struct Ends {
        Place start, end;
        i64 len = -1;
    };
    Memo<Value, Ends> ends;
    // (r12) how far the bases of two places are apart (alg::apart), by the two, the
    // lower raw word first; a base with the floors of a list in place, by it and
    // the list's identity: at most kMaxFloored, forgotten past it
    static constexpr usize kMaxFloored = usize(1) << 15;
    Memo<Key2, alg::Apart> apart;
    Memo<Key2, Place> floored;
    Memo<Key2, Value> loose;
    Memo<Value, Value> parts;
    Memo<Key2, Known> known;  // (known_of, by the conditions' identity)
    Memo<Key2, Facts> told;   // (r12: told_floored, by the facts')
    void clear_caches() override {
        le.clear();
        lt.clear();
        le_known.clear();
        lt_known.clear();
        starts.clear();
        places.clear();
        ends.clear();
        apart.clear();
        floored.clear();
        loose.clear();
        parts.clear();
        known.clear();
        told.clear();
    }
};
PosMemo::Start start_of(Value start) {
    if (start.is_small()) return {Value(), start.small_val()};
    if (!start.is(Op::ADD) || !start[0].is_small()) return {start, 0};
    PosMemo& m = cx().state<PosMemo>();
    if (const PosMemo::Start* p = m.starts.find(start)) return *p;
    const PosMemo::Start p{alg::sub(start, start[0]), start[0].small_val()};
    cx().state<PosMemo>().starts.put(start, p);
    return p;
}

// what decide() answers for the pair under facts f, remembered in memo
template <class F>
Tri known_decision(Memo<Key3, Tri> PosMemo::*memo, Value a, Value b, const Facts& f, F&& decide) {
    Memo<Key3, Tri>& m = cx().state<PosMemo>().*memo;
    const Key3 k{a.raw(), b.raw(), f.identity()};
    if (a.nil()) return decide();
    if (const Tri* t = m.find(k)) return *t;
    const Tri t = decide();
    if (m.size() >= PosMemo::kMaxKnown) m.clear();
    m.put(k, t);
    return t;
}

}  // namespace

Place place(Value v) {
    static constexpr i64 kMost = i64(1) << 40;
    if (v.nil()) return Place{};
    if (v.is_small()) return v.small_val() >= 0 && v.small_val() <= kMost ? Place{v, kZero, v.small_val()} : Place{v, Value(), 0};
    Memo<Value, Place>& places = cx().state<PosMemo>().places;
    if (const Place* p = places.find(v)) return *p;
    Place p{v, v, 0};
    if (v.is(Op::ADD) && v.size() >= 2 && v[0].is_int()) {
        const bool counts = v[0].is_small() && v[0].small_val() >= 0 && v[0].small_val() <= kMost;
        p.base = counts ? alg::sub(v, v[0]) : Value();
        p.at = counts ? v[0].small_val() : 0;
    }
    if (!p.base.nil() && !alg::steady(p.base, alg::memory_top())) p.base = Value();
    cx().state<PosMemo>().places.put(v, p);
    return p;
}

namespace {

// the variables, the leaves and the reads v is made of - what is made of
// numbers alone and is none itself with them, the bytes from 0 on that a call
// returned -, in order: a LIST
Value parts_of(Value v) {
    Memo<Value, Value>& known = cx().state<PosMemo>().parts;
    if (const Value* l = known.find(v)) return *l;
    MemoSet<Value> seen;
    SmallVec<Value, 16> out, todo{v};
    while (!todo.empty()) {
        const Value x = todo.back();
        todo.pop_back();
        if (x.is_name() || x.is_leaf()) {
            if (seen.add(x)) out.push_back(x);
            continue;
        }
        if (!(x.is_expr() || x.is_list()) || !seen.add(x)) continue;
        const bool numbers = x.is_expr() && std::ranges::all_of(x.args(), [](Value a) { return a.is_int(); });
        if (numbers || x.is(Op::MEM) || x.is(Op::CALLDATALOAD) || x.is(Op::STORAGE)) out.push_back(x);
        for (Value a : x.args()) todo.push_back(a);
    }
    std::sort(out.begin(), out.end(), [](Value a, Value b) { return a.raw() < b.raw(); });
    const Value l = mk_list(out.span());
    cx().state<PosMemo>().parts.put(v, l);
    return l;
}

bool among(Value v, Value sorted) {
    const std::span<const Value> l = sorted.args();
    return std::binary_search(l.begin(), l.end(), v, [](Value a, Value b) { return a.raw() < b.raw(); });
}

// what keeps the bases a and b unordered (PosMemo::loose)
Value loose_of(Value a, Value b) {
    const bool turned = b.raw() < a.raw();
    if (turned) std::swap(a, b);  // (the same terms, up for down)
    Memo<Key2, Value>& known = cx().state<PosMemo>().loose;
    if (const Value* l = known.find(key2(a, b))) return *l;
    SmallVec<Value, 4> all;
    for (const alg::LooseTerms& t : alg::loose_terms(a, b, alg::memory_top())) {
        SmallVec<Value, 4> up, down;
        for (Value x : t.up) up.push_back(parts_of(x));
        for (Value x : t.down) down.push_back(parts_of(x));
        all.push_back(mk_list({mk_list(up.span()), mk_list(down.span())}));
    }
    const Value l = all.empty() ? Value() : mk_list(all.span());
    cx().state<PosMemo>().loose.put(key2(a, b), l);
    return l;
}

}  // namespace

Known known_of(const Facts& facts) {
    const Facts f = facts.without_floors();
    if (f.empty()) return Known{};
    const Key2 key{f.identity(), 0};
    if (const Known* k = cx().state<PosMemo>().known.find(key)) return *k;
    static const EvmInt far = EvmInt::pow2(62);
    SmallVec<Value, 16> capped, sides, sums;
    f.each_bound([&](Value x, Value, Value hi) {
        const bool low = EvmInt(hi) < far;
        if (!low && !x.is(Op::ADD) && !x.is(Op::MUL)) return;
        const Value parts = parts_of(x);
        if (low)
            for (Value p : parts.args()) capped.push_back(p);
        else if (parts.size())
            sums.push_back(parts);
    });
    const auto compared = [&](auto& self, Value c) -> void {
        while (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1)) c = c[0];
        if (c.is(Op::AND)) {
            for (Value a : c.args()) self(self, a);
        } else if (c.is_expr() && c.size() == 2 && !c[0].is_int() && !c[1].is_int()) {
            sides.push_back(c[0]);
            sides.push_back(c[1]);
            // (r12: and the places made of both: `idx < n`, the element idx of an
            // array and what is past its n words)
            sums.push_back(parts_of(mk_list({c[0], c[1]})));
        }
    };
    f.each_newest_first([&](const alg::Fact& x) {
        if (x.kind == alg::FactKind::Cond) compared(compared, x.a);
        return true;
    });
    const auto sorted = [](SmallVec<Value, 16>& v) {
        std::sort(v.begin(), v.end(), [](Value a, Value b) { return a.raw() < b.raw(); });
        SmallVec<Value, 16> once;
        for (Value x : v)
            if (once.empty() || once.back() != x) once.push_back(x);
        return mk_list(once.span());
    };
    const Known k{sorted(capped), sorted(sides), sorted(sums)};
    cx().state<PosMemo>().known.put(key, k);
    return k;
}

bool unordered(const Place& a, const Place& b, std::span<const Known> known) {
    if (a.base.nil() || b.base.nil() || a.base == b.base) return false;
    const Value loose = loose_of(a.base, b.base);
    if (loose.nil()) return false;
    for (const Known& k : known)
        if (!k.sides.nil() && (among(a.v, k.sides) || among(b.v, k.sides))) return false;
    // (the sums made of parts of these two)
    SmallVec<Value, 8> sums;
    for (const Known& k : known)
        if (!k.sums.nil() && k.sums.size()) {
            const Value pa = parts_of(a.v), pb = parts_of(b.v);
            for (Value s : k.sums.args())
                if (std::all_of(s.args().begin(), s.args().end(), [&](Value p) { return among(p, pa) || among(p, pb); })) sums.push_back(s);
        }
    // a term none of them bounds
    const auto free = [&](Value terms) {
        for (Value parts : terms.args()) {
            bool is = true;
            for (const Known& k : known)
                if (!k.capped.nil())
                    for (Value p : parts.args()) is = is && !among(p, k.capped);
            for (Value s : sums)
                for (Value p : parts.args()) is = is && !among(p, s);
            if (is) return true;
        }
        return false;
    };
    for (Value way : loose.args())
        if (!free(way[0]) || !free(way[1])) return false;
    return true;
}

namespace {

// (r12) b - a, two places with bases: at least lo, at most hi, by how far the bases
// are apart and the numbers of bytes past them (alg::Apart). The bases of a
// function's buffers are few, their places many: the ranges are asked once for
// two bases.
alg::Apart between(const Place& a, const Place& b) {
    const i64 d = b.at - a.at;
    if (a.base == b.base) return {d, d};
    const bool turned = b.base.raw() < a.base.raw();
    const Value x = turned ? b.base : a.base, y = turned ? a.base : b.base;
    alg::Apart r;
    if (const alg::Apart* known = cx().state<PosMemo>().apart.find(key2(x, y))) {
        r = *known;
    } else {
        r = alg::apart(x, y, alg::memory_top());
        cx().state<PosMemo>().apart.put(key2(x, y), r);
    }
    return turned ? alg::Apart{d - r.hi, d - r.lo} : alg::Apart{d + r.lo, d + r.hi};
}
// a <= b (strict: a < b), b - a what d says
Tri ordered(const alg::Apart& d, bool strict) {
    if (strict ? d.lo > 0 : d.lo >= 0) return Tri::True;
    return (strict ? d.hi <= 0 : d.hi < 0) ? Tri::False : Tri::None;
}
// p with the floors of f in place: those of its base, as many bytes past it (no
// base: it isn't steady with them)
Place floored_place(const Place& p, const Facts& f) {
    const Key2 key{p.base.raw(), Facts().with_floors_of(f).identity()};
    Place q;
    if (const Place* known = cx().state<PosMemo>().floored.find(key)) {
        q = *known;
    } else {
        const Value v = alg::floored(p.base, f);
        q = v == p.base ? Place{v, v, 0} : place(v);
        Memo<Key2, Place>& m = cx().state<PosMemo>().floored;
        if (m.size() >= PosMemo::kMaxFloored) m.clear();
        m.put(key, q);
    }
    return Place{Value(), q.base, q.at + p.at};
}

// without facts: by their bases, else memoized
Tri pos_free(Value a, Value b, bool strict) {
    if (a == b) return tri(!strict);
    if (auto x = nat(a))
        if (auto y = nat(b)) return tri(strict ? *x < *y : *x <= *y);
    if (a.nil()) return Tri::None;
    const Place pa = place(a), pb = place(b);
    if (!pa.base.nil() && !pb.base.nil()) return ordered(between(pa, pb), strict);
    Memo<Key2, Tri> PosMemo::*const memo = strict ? &PosMemo::lt : &PosMemo::le;
    if (const Tri* t = (cx().state<PosMemo>().*memo).find(key2(a, b))) return *t;
    Tri t = strict ? alg::lt(a, b, alg::memory_top(), nullptr) : alg::le(a, b, alg::memory_top(), nullptr);
    t = t == Tri::Cannot ? Tri::None : t;
    (cx().state<PosMemo>().*memo).put(key2(a, b), t);
    return t;
}
Tri pos_le_free(Value a, Value b) { return pos_free(a, b, false); }

// (r12) A test with the floors of f in place of what it compares.
Value test_floored(Value c, const Facts& f) {
    if (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1)) {
        const Value x = test_floored(c[0], f);
        return x == c[0] ? c : mk(c.op(), x);
    }
    if (!c.is_expr() || (!c.is(Op::AND) && c.size() != 2)) return c;
    switch (c.op()) {
        case Op::AND: {
            SmallVec<Value, 4> args;
            bool changed = false;
            for (Value a : c.args()) {
                args.push_back(test_floored(a, f));
                changed |= args.back() != a;
            }
            return changed ? mk(Op::AND, args.span()) : c;
        }
        case Op::LT: case Op::GT: case Op::LE: case Op::GE:
        case Op::SLT: case Op::SGT: case Op::SLE: case Op::SGE: {
            const Value a = alg::floored(c[0], f), b = alg::floored(c[1], f);
            return a == c[0] && b == c[1] ? c : mk(c.op(), a, b);
        }
        default: return c;
    }
}

// (r12) The conditions of f, and each with its floors in place: what bounds a
// pointer bounds what it is past - `_10 <= 2^64 - 1`, _10 at least _5 +
// ceil32(n) -, for the pair said so. One list for the floors of what they read:
// another's changes nothing of it.
Facts told_floored(const Facts& f) {
    Memo<Key2, Facts>& known = cx().state<PosMemo>().told;
    const Key2 key{f.identity(), 0};
    if (const Facts* r = known.find(key)) return *r;
    Facts r = f.without_floors();
    SmallVec<alg::Fact, 32> v;
    r.to_vector(v);
    for (const alg::Fact& x : v) {
        if (x.kind != alg::FactKind::Cond) continue;
        const Value c = test_floored(x.a, f);
        if (c != x.a) r = r.with_cond(c);
    }
    cx().state<PosMemo>().told.put(key, r);
    return r;
}

// (r12) a <= b (True), b < a (False) by what the pointers of the function are
// at least by one another (alg::least_le): no path says it
Tri pos_near(Value a, Value b, bool strict) {
    if (alg::least_le(a, b, strict)) return Tri::True;
    return alg::least_le(b, a, !strict) ? Tri::False : Tri::None;
}
// - and what the facts given leave open: by what their words are at least
// whatever the path, or, where the path says more of the side to be past the
// other - `mem[64]`, at least the pointer allocated last and its bytes -, by
// the pointers before that floor
Tri pos_least(Op op, Value a, Value b, const Facts& f) {
    if (const Tri t = alg::decide_by_least(op, a, b, f); t == Tri::True || t == Tri::False) return t;
    if (!f.any_floor()) return Tri::None;
    const bool strict = op == Op::LT;
    if (const Value fb = alg::floored(b, f); fb != b && alg::least_le(a, fb, strict)) return Tri::True;
    if (const Value fa = alg::floored(a, f); fa != a && alg::least_le(b, fa, !strict)) return Tri::False;
    return Tri::None;
}

// (what holds whatever the words are is decided without the facts first; the
// floors are read only where that leaves it open, as a substitution: the pair
// floored is decided without facts (docs/alloc-floor.md), then with the
// conditions - and by them alone those answers are remembered: a floor of
// something else changes neither, and a walk moves one at every line that sets
// a variable -, then the pair as it is. What holds without facts holds with them;
// r12: where facts are given, none among them included, the least values of the
// function before them and after them - by_path: what the path alone says,
// remembered whatever the least values are. ordered: the bases of the two, as they
// are and with the floors in place, were found to say nothing)
Tri word_decided(Op op, Value a, Value b, const Facts* f, bool asked = false) {
    const bool strict = op == Op::LT;
    if (!asked)
        if (const Tri t = pos_free(a, b, strict); t != Tri::None) return t;
    if (!f || a.nil()) return Tri::None;
    const Facts* const given = alg::least_values_on() ? f : nullptr;
    if (given)
        if (const Tri t = pos_near(a, b, strict); t != Tri::None) return t;
    const bool tests = !f->empty() && !f->floors_only();
    Value fa = a, fb = b;
    if (f->any_floor() && (!asked || tests)) {
        Tri t = Tri::None;
        const Place pa = place(a), pb = place(b);
        Place qa, qb;
        if (!pa.base.nil() && !pb.base.nil()) {
            qa = floored_place(pa, *f);
            qb = floored_place(pb, *f);
        }
        const bool based = !qa.base.nil() && !qb.base.nil();
        if (based && !asked) t = ordered(between(qa, qb), strict);
        if (t != Tri::None) return t;
        if (!based || (tests && (qa.base != pa.base || qb.base != pb.base))) {
            fa = alg::floored(a, *f);
            fb = alg::floored(b, *f);
            if (!based && (fa != a || fb != b))
                if (t = pos_free(fa, fb, strict); t != Tri::None) return t;
        }
    }
    if (tests) {
        const auto ask = [&](Value x, Value y, const Facts& conds) {
            return known_decision(strict ? &PosMemo::lt_known : &PosMemo::le_known, x, y, conds, [&] {
                const Known known[1] = {known_of(conds)};
                const Tri t = unordered(place(x), place(y), known) ? Tri::None : alg::decide_by_path(op, x, y, conds);
                return t == Tri::Cannot ? Tri::None : t;
            });
        };
        if (fa != a || fb != b)
            if (const Tri t = ask(fa, fb, told_floored(*f)); t != Tri::None) return t;
        if (const Tri t = ask(a, b, f->without_floors()); t != Tri::None) return t;
    }
    return given ? pos_least(op, a, b, *given) : Tri::None;
}
Tri word_le(Value a, Value b, const Facts* f) { return word_decided(Op::LE, a, b, f); }
// (r12) Two places a number apart are in the order the number says, whatever
// they are made of. The algebra leaves `p + n + 32` and `p + n + 36` open where n
// is a word the contract is given and no line tests, or `floor32(codesize - 14)`:
// the sums may wrap around 2^256 between the two. But the places compared are
// where bytes start and end that a line which runs writes or reads: memory
// costs the square of its size, so both are below 2^64, and what they are apart
// is the number. (Bytes that are none may be anywhere, a wrapped place too:
// nothing the comparison decides is said of a byte then.) Not for a word that is
// only a value - the pointer a fact's bytes end below: word_le.
Tri by_distance(Value a, Value b, bool strict) {
    if (a.nil() || b.nil() || a.is_int() || b.is_int()) return Tri::None;
    const std::optional<Value> d = alg::const_diff(b, a);
    if (!d || !d->is_small()) return Tri::None;
    const i64 n = d->small_val();
    if (n > (i64(1) << 61) || n < -(i64(1) << 61)) return Tri::None;
    return tri(strict ? n > 0 : n >= 0);
}
// (asked: word_decided's - two places with bases: none a number apart is left)
Tri pos_le(Value a, Value b, const Facts* f, bool asked = false) {
    const Tri t = word_decided(Op::LE, a, b, f, asked);
    return t == Tri::None && !asked ? by_distance(a, b, false) : t;
}
Tri pos_lt(Value a, Value b, const Facts* f) {
    const Tri t = word_decided(Op::LT, a, b, f);
    return t == Tri::None ? by_distance(a, b, true) : t;
}
// len is 0 (True), > 0 (False)
Tri is_empty(Value len, const Facts* f) {
    if (auto n = nat(len)) return tri(*n == 0);
    return alg::tri_not(pos_lt(kZero, len, f));
}
// n, a number of bytes, is 0: the difference asked as a test writes it, `not
// ceil32(x) > x` for ceil32(x) - x
bool none_of(Value n, const Facts* f) {
    const alg::Linear l = alg::linear(n);
    SmallVec<Value, 8> more, less;
    const auto part = [&](Value k, Value term) {
        const bool up = int_sign(k) >= 0;
        const Value m = up ? k : int_neg(k);
        (up ? more : less).push_back(term.nil() ? m : m == small(1) ? term : alg::mul(m, term));
    };
    part(l.constant, Value());
    for (const alg::LinTerm& t : l.terms) part(t.coeff, t.term);
    return pos_le(alg::add(more.span()), alg::add(less.span()), f) == Tri::True;
}
bool same_int(Value a, Value b) noexcept {
    if (a == b) return true;
    return a.is_int() && b.is_int() && int_cmp(a, b) == 0;
}

// a + b / a - b of positions: the algebra's sums (ints folded)
Value padd(Value a, Value b) {
    if (auto x = nat(a))
        if (auto y = nat(b))
            if (*x <= (i64(1) << 61) && *y <= (i64(1) << 61)) return small(*x + *y);
    return alg::add(a, b);
}
Value psub(Value a, Value b) {
    if (auto x = nat(a))
        if (auto y = nat(b))
            if (*x >= *y) return small(*x - *y);
    return alg::sub(a, b);
}

// the larger / smaller of a and b when decided
std::optional<Value> pos_max(Value a, Value b, const Facts* f) {
    if (pos_le(a, b, f) == Tri::True) return b;
    if (pos_le(b, a, f) == Tri::True) return a;
    return std::nullopt;
}
std::optional<Value> pos_min(Value a, Value b, const Facts* f) {
    if (pos_le(a, b, f) == Tri::True) return a;
    if (pos_le(b, a, f) == Tri::True) return b;
    return std::nullopt;
}

// q + lo doesn't wrap around 2^256, whatever q and lo are (q an offset of a
// zero-padded source: calldata, code, return data - not memory, whose ranges
// an execution reads are below 2^64)
bool offset_ok(Value q, Value lo, const Facts* f) {
    if (lo == kZero) return true;
    alg::Range rq = alg::range(q, Top::Memory, f);
    alg::Range rl = alg::range(lo, Top::Memory, f);
    return rq.hi + rl.hi <= word_max();
}

// ---- constants -------------------------------------------------------------------

// the bytes of an int as written: an int of 256 bits at most, its 32 bytes;
// more, its minimal big-endian bytes (a long constant)
void int_bytes(Value v, std::vector<u8>& out) {
    if (v.is_big()) {
        EvmInt e(v);
        if (e.sign() > 0 && e.bit_length() > 256) {
            mpz_class z = e.to_mpz();
            usize n = (mpz_sizeinbase(z.get_mpz_t(), 2) + 7) / 8;
            if (n > kMaxConstBytes) throw MemoryLimit();
            usize start = out.size();
            out.resize(start + n, 0);
            usize written = 0;
            mpz_export(out.data() + start, &written, 1, 1, 1, 0, z.get_mpz_t());
            if (written < n) {
                std::copy_backward(out.begin() + isize(start), out.begin() + isize(start + written), out.end());
                std::fill(out.begin() + isize(start), out.begin() + isize(start + n - written), 0);
            }
            return;
        }
    }
    u8 w[32];
    alg::word_of(v).to_be(w);
    out.insert(out.end(), w, w + 32);
}

// an int of more than 256 bits (positive): a BIGINT node of more than 256
// bits of limbs (normalized: no leading zero limb)
bool is_long_const(Value v) noexcept {
    return v.is_big() && v.node()->op == 0 && u64(v.size()) * 8 * sizeof(mp_limb_t) > 256;
}

// src resized to n bytes: zeroes before it, or its last n bytes
void append_resized(std::vector<u8>& out, std::span<const u8> src, u64 n) {
    if (src.size() >= n) {
        out.insert(out.end(), src.end() - isize(n), src.end());
    } else {
        out.insert(out.end(), n - src.size(), u8(0));
        out.insert(out.end(), src.begin(), src.end());
    }
}

// the bytes of a constant bytes expression (a BYTES node, SIZED(n, int), a
// DATA of them, a long constant); false when it isn't one
bool const_bytes(Value b, std::vector<u8>& out) {
    check_stack();
    if (b.is_bytes()) {
        if (out.size() + b.size() > kMaxConstBytes) throw MemoryLimit();
        out.insert(out.end(), b.bytes().begin(), b.bytes().end());
        return true;
    }
    if (is_long_const(b)) {
        int_bytes(b, out);
        return true;
    }
    if (b.is(Op::SIZED, 2)) {
        auto n = nat(b[0]);
        if (!n || u64(*n) > kMaxConstBytes || out.size() + u64(*n) > kMaxConstBytes) {
            if (n && (b[1].is_int() || b[1].is_bytes())) throw MemoryLimit();
            return false;
        }
        std::vector<u8> src;
        if (b[1].is_int()) {
            int_bytes(b[1], src);
        } else if (!const_bytes(b[1], src)) {
            return false;
        }
        append_resized(out, src, u64(*n));
        return true;
    }
    if (b.is(Op::DATA)) {
        for (Value e : b.args())
            if (!const_bytes(e, out)) return false;
        return true;
    }
    return false;
}

bool is_const_bytes(Value b) {
    check_stack();
    if (b.is_bytes() || is_long_const(b)) return true;
    if (b.is(Op::SIZED, 2)) return nat(b[0]).has_value() && (b[1].is_int() || is_const_bytes(b[1]));
    if (b.is(Op::DATA)) {
        for (Value e : b.args())
            if (!is_const_bytes(e)) return false;
        return true;
    }
    return false;
}

// bytes as an expression: 32 of them at most a SIZED int, more a BYTES node
Value bytes_value(std::span<const u8> bytes) {
    if (bytes.size() > kMaxConstBytes) throw MemoryLimit();
    if (bytes.size() <= 32) return mk(Op::SIZED, small(i64(bytes.size())), mk_int_be(bytes));
    return mk_bytes(bytes);
}

// ---- words written as bytes ----------------------------------------------------------

// the bytes [lo, hi) of the n bytes a word x is written as (n, lo, hi ints,
// 0 <= lo <= hi <= n)
Value word_slice(Value x, i64 n, i64 lo, i64 hi) {
    if (lo >= hi) return mk(Op::DATA, std::span<const Value>{});
    if (n > 32) {
        // zeroes, then the 32 bytes of the word
        const i64 z = n - 32;
        SmallVec<Value, 2> parts;
        if (lo < z) parts.push_back(mk(Op::SIZED, small(std::min(hi, z) - lo), kZero));
        if (hi > z) parts.push_back(word_slice(x, 32, std::max(lo, z) - z, hi - z));
        return concat(parts.span());
    }
    const i64 k = hi - lo, off = 8 * (n - hi);
    if (off == 0 && k == n) return sized(small(n), x);
    return sized(small(k), alg::mask(8 * k, off, -off, x));
}

// what SIZED(k, v) is as bits of a word y: bits [off, off + 8k) of y
struct FieldView {
    Value y;
    i64 off;
};
std::optional<FieldView> field_view(Value b, i64* k_out) {
    if (!b.is(Op::SIZED, 2)) return std::nullopt;
    auto k = nat(b[0]);
    if (!k || *k == 0 || *k > 32) return std::nullopt;
    Value v = b[1];
    if (is_bytes(v) || v.is_int()) return std::nullopt;
    *k_out = *k;
    if (auto m = alg::as_mask(v); m && m->concrete()) {
        const i64 s = m->isize(), o = m->ioff(), h = m->ishl();
        if (h == -o && o >= 0 && (s >= 8 * *k || o + s >= 256)) return FieldView{m->x, o};
    }
    return FieldView{v, 0};
}

// ---- concatenation -----------------------------------------------------------------

// a part of no bytes for sure
bool no_bytes(Value p) {
    if (p.is_none()) return true;
    if (p.is(Op::DATA)) return p.size() == 0;
    if (!is_bytes(p)) return false;
    auto w = width_of(p);
    return w && *w == kZero;
}

// two constants next to each other as one, when they make 32 bytes at most
// (a SIZED int) or they are long already (BYTES nodes)
std::optional<Value> merge_constants(Value a, Value b) {
    // zeroes and zeroes, of any length
    if (a.is(Op::SIZED, 2) && b.is(Op::SIZED, 2) && a[1] == kZero && b[1] == kZero)
        return mk(Op::SIZED, padd(a[0], b[0]), kZero);
    if (!is_const_bytes(a) || !is_const_bytes(b)) return std::nullopt;
    auto wa = width_u64(a), wb = width_u64(b);
    if (!wa || !wb) return std::nullopt;
    const u64 total = *wa + *wb;
    if (total > 32 && !(a.is_bytes() && b.is_bytes())) return std::nullopt;
    if (total > kMaxConstBytes) throw MemoryLimit();
    std::vector<u8> bytes;
    if (!const_bytes(a, bytes) || !const_bytes(b, bytes)) return std::nullopt;
    return bytes_value(bytes);
}

// a word of the storage as 32 bytes: STORAGE_RANGE(slot, 1)'s
Value as_storage_words(Value e) {
    if (e.is(Op::SIZED, 2) && e[0] == small(32) && e[1].is(Op::STORAGE, 3) && e[1][0] == small(256) &&
        e[1][1] == small(0) && !e[1][2].is(Op::LENGTH) && !e[1][2].is(Op::LOC))
        return mk(Op::STORAGE_RANGE, e[1][2], small(1));
    return e;
}

// z zero bytes, then b: the last w bytes, z + w = 32, of a word of a source
// that reads zeroes past its end or fails before (return data, calldata,
// code) at a constant offset o + z (o >= 0): SIZED(32, the word at o masked
// to its low w bytes); nullopt when b isn't one. (Not memory: a mask of a
// memory word is the narrower read again, simplify_exps's.)
std::optional<Value> zeroes_and_low_bytes(i64 z, Value b, const Facts* f) {
    if (z <= 0 || z >= 32) return std::nullopt;
    const i64 w = 32 - z;
    switch (b.op()) {
        case Op::RETURNDATA_BYTES:
        case Op::CODE_BYTES:
        case Op::CALLDATA_BYTES: {
            const bool rd = b.is(Op::RETURNDATA_BYTES);
            if (b.size() != (rd ? 3u : 2u)) return std::nullopt;
            const Value off = b[rd ? 1 : 0], len = b[rd ? 2 : 1];
            if (!len.is_small() || len.small_val() != w) return std::nullopt;
            Value at;
            if (off.is_small()) {
                if (off.small_val() < z || off.small_val() > (i64(1) << 40)) return std::nullopt;
                at = small(off.small_val() - z);
            } else {
                // (r7) an offset of a word the contract is given, bounded (a
                // param's: `p + 48` with p below 2^64 checked, the small
                // words of the memory model, offset_ok's): at least z by its
                // range - the word read from z bytes before doesn't wrap
                // (`concat(Bytes(12, 0), call.data[p + 48 len 20])` is
                // address(cd[p + 36]))
                if (off.has_flags(F_MEM) || alg::range(off, alg::Top::Memory, f).lo < EvmInt(z)) return std::nullopt;
                at = alg::sub(off, small(z));
            }
            Value word;
            if (b.is(Op::CALLDATA_BYTES))
                word = mk(Op::CALLDATALOAD, at);
            else if (rd)
                word = mk(Op::RETURNDATA_BYTES, b[0], at, small(32));
            else
                word = mk(Op::CODE_BYTES, at, small(32));
            return mk(Op::SIZED, small(32), alg::mask(8 * w, 0, 0, word));
        }
        default:
            return std::nullopt;
    }
}

// v reads the word w
bool reads_word(Value v, Value w) {
    if (v == w) return true;
    if (!v.is_expr()) return false;
    check_stack();
    for (Value a : v.args())
        if (reads_word(a, w)) return true;
    return false;
}

// (r12) one source's words, then a number of its bytes that the last of them says,
// no fewer for the words before it: the length and the data of an encoding - a
// string returned, passed on -, two things (`Array(len=n, data=X[o + 32 len n])`,
// not `X[o len n + 32]`). last: that word (NIL: not known by its form); a length
// that a variable holds, or memory, may be it. Not bytes counted by something else -
// as many words as a slot says, the word before them one more of the array.
bool words_then_data(Value words, Value data, Value last) {
    const auto n = nat(words);
    if (!n || *n == 0 || *n % 32 || data.is_int()) return false;
    const Value c = alg::linear(data).constant;
    if (!c.is_small() || c.small_val() < 0) return false;
    return last.nil() || data.has_flags(F_VAR | F_MEM) || reads_word(data, last);
}

// (r12) n bytes of memory read as a number and cast to n bytes, `Bytes(4,
// uint32(mem[p len 4]))`: those bytes (the last of a word copied in two)
Value plain_bytes(Value p) {
    if (!p.is(Op::SIZED, 2) || !p[1].has_flags(F_MEM)) return p;
    const auto n = nat(p[0]);
    Value x = p[1];
    if (x.is(Op::MASK_SHL, 4) && x[1] == kZero && x[2] == kZero && n && x[0].is_small() && x[0].small_val() >= 8 * *n) x = x[3];
    return n && x.is(Op::MEM, 1) && is_range(x[0]) && x[0][1] == p[0] ? x : p;
}

// q is n bytes past p (r12: the lines of a loop written out make their places
// `40 + (1 + (1 + 0)) + x`, sums in sums, until the next pass)
bool next_place(Value p, Value n, Value q) { return q == padd(p, n) || (q.is(Op::ADD) && psub(q, p) == n); }

// a word as the 32 bytes it is where they come from: a storage word, a
// calldata word, a read of memory, else SIZED(32, w)
Value bytes_of_word(Value w) {
    if (w.is(Op::MEM, 1) && is_range(w[0]) && w[0][1] == small(32)) return w;
    if (w.is(Op::CALLDATALOAD, 1)) return mk(Op::CALLDATA_BYTES, w[0], small(32));
    return as_storage_words(mk(Op::SIZED, small(32), w));
}

std::optional<Value> merge2(Value a, Value b, const Facts* f);

// two parts of words each read the same (WORDS, or one word so read) whose
// words are next to each other: the words of both so read
std::optional<Value> merge_words(Value a, Value b, const Facts* f) {
    const Value m = a.is(Op::WORDS, 3) ? a : b;
    if (!m[0].is_small() || !m[1].is_small()) return std::nullopt;
    const auto kind = WordKind(m[0].small_val());
    const i64 bits = m[1].small_val();
    if (kind == WordKind::Packed) return std::nullopt;  // (the words after it aren't the next values')
    auto source = [&](Value e) -> std::optional<Value> {
        if (e.is(Op::WORDS, 3)) return e[0] == m[0] && e[1] == m[1] ? std::optional<Value>(e[2]) : std::nullopt;
        if (!e.is(Op::SIZED, 2) || e[0] != small(32) || is_bytes(e[1])) return std::nullopt;
        const auto c = as_clean_word(e[1], f);
        if (!c || c->kind != kind || c->bits != bits) return std::nullopt;
        return bytes_of_word(c->word);
    };
    const auto x = source(a), y = source(b);
    if (!x || !y) return std::nullopt;
    const auto both = merge2(*x, *y, f);
    if (!both) return std::nullopt;
    return words(kind, bits, *both);
}

// two parts next to each other as one, when they are
std::optional<Value> merge2(Value a, Value b, const Facts* f) {
    if (a.is(Op::WORDS, 3) || b.is(Op::WORDS, 3)) return merge_words(a, b, f);
    a = plain_bytes(a);
    b = plain_bytes(b);
    if (a.is(Op::STORAGE_RANGE) || b.is(Op::STORAGE_RANGE)) {
        // the words of consecutive slots (a word of the storage: one of them)
        const Value x = as_storage_words(a), y = as_storage_words(b);
        if (x.is(Op::STORAGE_RANGE, 2) && y.is(Op::STORAGE_RANGE, 2) && y[0] == alg::add(x[0], x[1]))
            return mk(Op::STORAGE_RANGE, x[0], alg::add(x[1], y[1]));
        return std::nullopt;
    }
    // zeroes, then the last w bytes of a word of return data, calldata or
    // code at a constant offset: that word's low w bytes on all 32 (an
    // address in a word, address(ext_call.return_data[0]) - not 12 zero
    // bytes and 20 of the word: the same number, the word read from where
    // its bytes start, which the zeroes' own bytes don't change)
    if (a.is(Op::SIZED, 2) && a[1] == kZero && a[0].is_small())
        if (auto m = zeroes_and_low_bytes(a[0].small_val(), b, f)) return *m;
    if (a.op() != b.op()) return merge_constants(a, b);
    switch (a.op()) {
        case Op::MEM:
            if (a.size() == 1 && b.size() == 1 && is_range(a[0]) && is_range(b[0]) &&
                next_place(a[0][0], a[0][1], b[0][0]))
                return mk(Op::MEM, make_range(a[0][0], padd(a[0][1], b[0][1])));
            return std::nullopt;
        case Op::CALLDATA_BYTES:
        case Op::CODE_BYTES:
            if (a.size() == 2 && b.size() == 2 && next_place(a[0], a[1], b[0]) && offset_ok(a[0], a[1], f) &&
                !words_then_data(a[1], b[1], a.is(Op::CALLDATA_BYTES) ? mk(Op::CALLDATALOAD, alg::sub(b[0], small(32))) : Value()))
                return mk(a.op(), a[0], padd(a[1], b[1]));
            return std::nullopt;
        case Op::RETURNDATA_BYTES:
            if (a.size() == 3 && b.size() == 3 && a[0] == b[0] && next_place(a[1], a[2], b[1]) && offset_ok(a[1], a[2], f) &&
                !words_then_data(a[2], b[2], mk(Op::RETURNDATA_BYTES, a[0], alg::sub(b[1], small(32)), small(32))))
                return mk(a.op(), a[0], a[1], padd(a[2], b[2]));
            return std::nullopt;
        case Op::EXTCODE_BYTES:
            if (a.size() == 2 && b.size() == 2 && a[0] == b[0] && is_range(a[1]) && is_range(b[1]) &&
                next_place(a[1][0], a[1][1], b[1][0]) && offset_ok(a[1][0], a[1][1], f))
                return mk(a.op(), a[0], make_range(a[1][0], padd(a[1][1], b[1][1])));
            return std::nullopt;
        case Op::SIZED: {
            i64 ka = 0, kb = 0;
            auto fa = field_view(a, &ka);
            auto fb = field_view(b, &kb);
            if (fa && fb && fa->y == fb->y && fa->off == fb->off + 8 * kb && ka + kb <= 32) {
                const i64 k = ka + kb, o = fb->off;
                if (o == 0 && k == 32) return sized(small(32), fa->y);
                return sized(small(k), alg::mask(8 * k, o, -o, fa->y));
            }
            // zeroes, then a number below 2^(8w) on w bytes: that number on
            // all of them (python data_elements: an address in a word)
            if (a[1] == kZero && b.size() == 2 && !is_bytes(b[1]) && !b[1].is_int()) {
                auto z = nat(a[0]), w = nat(b[0]);
                if (z && w && *z > 0 && *w > 0 && *z + *w <= 32 &&
                    std::min(alg::max_bits(b[1]), alg::range_bits(b[1])) <= u32(8 * *w))
                    return mk(Op::SIZED, small(*z + *w), b[1]);
            }
            return merge_constants(a, b);
        }
        default:
            return merge_constants(a, b);
    }
}

void append_part(SmallVec<Value, 8>& out, Value p, const Facts* f) {
    check_stack();
    if (p.is(Op::DATA)) {
        bool arr = false;
        for (Value e : p.args()) arr = arr || e.is(Op::ARR);
        if (!arr) {
            for (Value e : p.args()) append_part(out, e, f);
            return;
        }
    }
    if (no_bytes(p)) return;
    if (!out.empty())
        if (auto m = merge2(out.back(), p, f)) {
            out.pop_back();
            append_part(out, *m, f);
            return;
        }
    // (r12) a run of zeroes that ends with the zero bytes of a word, words of
    // zeroes before it: those, and the word - `0, address(x)`, not `Bytes(44,
    // 0), Bytes(20, address(x))`
    if (!out.empty() && out.back().is(Op::SIZED, 2) && out.back()[1] == kZero)
        if (const auto z = nat(out.back()[0]), w = width_u64(p) ? std::optional<i64>(i64(*width_u64(p))) : std::nullopt;
            z && w && *w > 0 && *w < 32 && *z > 32 && (*z + *w) % 32 == 0)
            if (auto m = merge2(sized(small(32 - *w), kZero), p, f)) {
                out.back() = sized(small(*z - (32 - *w)), kZero);
                append_part(out, *m, f);
                return;
            }
    out.push_back(p);
}

Value concat_f(std::span<const Value> parts, const Facts* f) {
    SmallVec<Value, 8> out;
    for (Value p : parts) {
        poll();
        append_part(out, p, f);
    }
    if (out.size() == 1) return out[0];
    return mk(Op::DATA, out.span());
}

// ---- slices ------------------------------------------------------------------------

std::optional<Value> slice_parts(std::span<const Value> parts, Value lo, Value hi, const Facts* f) {
    SmallVec<Value, 8> out;
    Value pos = kZero;
    for (Value e : parts) {
        poll();
        auto w = width_of(e);
        if (!w) return std::nullopt;
        Value end = padd(pos, *w);
        if (pos_le(end, lo, f) == Tri::True) {
            pos = end;
            continue;
        }
        if (pos_le(hi, pos, f) == Tri::True) break;
        auto a = pos_max(pos, lo, f);
        auto b = pos_min(end, hi, f);
        if (!a || !b) return std::nullopt;
        // (the part and [lo, hi) may still be disjoint when neither test above
        // was decided: a slice of a negative length - give up unless a <= b)
        if (pos_le(*a, *b, f) != Tri::True) return std::nullopt;
        auto piece = slice(e, psub(*a, pos), psub(*b, pos), f);
        if (!piece) return std::nullopt;
        out.push_back(*piece);
        pos = end;
    }
    if (pos_le(hi, pos, f) != Tri::True) return std::nullopt;
    return concat_f(out.span(), f);
}

// a source of bytes moved: its bytes [lo, hi)
std::optional<Value> slice_source(Value b, Value lo, Value hi, const Facts* f) {
    Value len = psub(hi, lo);
    switch (b.op()) {
        case Op::MEM:
            // (memory an execution reads is below 2^64: no wrap)
            return mk(Op::MEM, make_range(padd(b[0][0], lo), len));
        case Op::CALLDATA_BYTES:
        case Op::CODE_BYTES:
            if (!offset_ok(b[0], lo, f)) return std::nullopt;
            return mk(b.op(), padd(b[0], lo), len);
        case Op::RETURNDATA_BYTES:
            if (!offset_ok(b[1], lo, f)) return std::nullopt;
            return mk(b.op(), b[0], padd(b[1], lo), len);
        case Op::EXTCODE_BYTES:
            if (!offset_ok(b[1][0], lo, f)) return std::nullopt;
            return mk(b.op(), b[0], make_range(padd(b[1][0], lo), len));
        case Op::STORAGE_RANGE: {
            // whole words only (the slots are words: their bytes apart,
            // masks of them, aren't this source's)
            const auto ilo = nat(lo), ihi = nat(hi);
            if (!ilo || !ihi || *ilo % 32 || *ihi % 32 || *ilo > *ihi) return std::nullopt;
            return mk(Op::STORAGE_RANGE, alg::add(b[0], small(*ilo / 32)), small((*ihi - *ilo) / 32));
        }
        default:
            return std::nullopt;
    }
}

// a number of bytes that is a whole number of words, whatever it is made of
bool whole_words(Value n) {
    if (const auto k = nat(n)) return *k % 32 == 0;
    return !n.is_int() && alg::low_zero_bits(n) >= 5;
}

// ---- memory a value reads ---------------------------------------------------------

// e reads memory at a place `may` says yes of
template <class May>
bool reads_mem_where(Value e, May may) {
    if (!e.has_flags(F_MEM)) return false;
    MemoSet<Value> seen;
    SmallVec<Value, 32> todo{e};
    while (!todo.empty()) {
        poll();
        Value x = todo.back();
        todo.pop_back();
        if (!x.has_flags(F_MEM) || !x.is_node()) continue;
        if (!seen.add(x)) continue;
        if (x.is(Op::MEM, 1)) {
            if (!is_range(x[0]) || may(x[0])) return true;
            // its range may read memory too
        }
        for (Value a : x.children()) todo.push_back(a);
    }
    return false;
}

// e reads memory that may be in range (a MEM whose range may meet it)
bool reads_mem_in(Value e, Value range, const Facts* f) {
    return reads_mem_where(e, [&](Value at) { return overlaps(at, range, f) != Tri::False; });
}

// e mentions name (a Name immediate)
bool mentions(Value e, Value name) {
    if (e == name) return true;
    const u8 nf = name.flags();
    if (nf && !e.has_flags(nf)) return false;
    if (!e.is_node()) return false;
    MemoSet<Value> seen;
    SmallVec<Value, 32> todo{e};
    while (!todo.empty()) {
        poll();
        Value x = todo.back();
        todo.pop_back();
        if (x == name) return true;
        if (!x.is_node() || (nf && !x.has_flags(nf))) continue;
        if (!seen.add(x)) continue;
        for (Value a : x.children()) todo.push_back(a);
    }
    return false;
}

// ---- in an order where none reads what one before it wrote -------------------------

// python in_order: the writes, all at once (each value read before any of
// them writes), as one after the other: i before j when i reads what j
// writes; the original order otherwise; nullopt when there's a cycle
template <class ReadsWritten>
std::optional<SmallVec<Value, 4>> in_order(std::span<const Value> writes, ReadsWritten reads_written) {
    const usize n = writes.size();
    if (n > 64) return std::nullopt;
    std::vector<u64> after(n, 0);  // after[i]: the j that must come after i
    std::vector<u32> waiting(n, 0);
    for (usize i = 0; i < n; ++i)
        for (usize j = 0; j < n; ++j) {
            if (i == j) continue;
            poll();
            if (reads_written(writes[i], writes[j])) {
                after[i] |= u64(1) << j;
                ++waiting[j];
            }
        }
    SmallVec<Value, 4> res;
    std::vector<bool> done(n, false);
    while (res.size() < n) {
        usize i = 0;
        while (i < n && (done[i] || waiting[i])) ++i;
        if (i == n) return std::nullopt;
        done[i] = true;
        res.push_back(writes[i]);
        for (usize j = 0; j < n; ++j)
            if (after[i] >> j & 1) --waiting[j];
    }
    return res;
}

}  // namespace

// ---- bytes expressions and their widths ------------------------------------------

bool is_bytes(Value v) noexcept {
    if (v.is_none() || v.is_bytes()) return true;
    if (!v.is_expr()) return false;
    return info(v.op()).sort == Sort::Bytes;
}

namespace {

// the length of the string at the slot k, a read of the storage
Value string_length(Value k) {
    return mk(Op::STORAGE, small(256), kZero, mk(Op::LENGTH, k.is_int() ? mk(Op::LOC, k) : k));
}

}  // namespace

std::optional<Value> width_of(Value b) {
    check_stack();
    if (b.is_none()) return kZero;
    if (b.is_bytes()) return small(i64(b.size()));
    if (is_long_const(b)) return small(i64((EvmInt(b).bit_length() + 7) / 8));
    if (!b.is_expr()) return std::nullopt;
    switch (b.op()) {
        case Op::SIZED:
            if (b.size() == 2) return b[0];
            return std::nullopt;
        case Op::MEM:
            if (b.size() == 1 && is_range(b[0])) return b[0][1];
            return std::nullopt;
        case Op::CALLDATA_BYTES:
        case Op::CODE_BYTES:
            if (b.size() == 2) return b[1];
            return std::nullopt;
        case Op::RETURNDATA_BYTES:
            if (b.size() == 3) return b[2];
            return std::nullopt;
        case Op::EXTCODE_BYTES:
            if (b.size() == 2 && is_range(b[1])) return b[1][1];
            return std::nullopt;
        case Op::STORAGE_RANGE:
            if (b.size() == 2) return alg::mul(small(32), b[1]);
            return std::nullopt;
        case Op::WORDS:
            if (b.size() == 3) return width_of(b[2]);
            return std::nullopt;
        case Op::WORDWISE:
            if (b.size() == 3) return width_of(b[0]);
            return std::nullopt;
        case Op::SALL:
            // (r12: a string's by its slot: as many as its length says)
            if (b.size() == 1 && b[0].is(Op::SR, 1)) return string_length(b[0][0].is(Op::LOC, 1) ? b[0][0][0] : b[0][0]);
            return std::nullopt;
        case Op::DATA: {
            SmallVec<Value, 8> ws;
            i64 sum = 0;
            bool ints = true;
            for (Value e : b.args()) {
                auto w = width_of(e);
                if (!w) return std::nullopt;
                if (auto n = nat(*w); n && ints && sum <= (i64(1) << 61) - *n)
                    sum += *n;
                else
                    ints = false;
                ws.push_back(*w);
            }
            if (ints) return small(sum);
            return alg::add(ws.span());
        }
        default:
            return std::nullopt;
    }
}

std::optional<u64> width_u64(Value b) {
    auto w = width_of(b);
    if (!w) return std::nullopt;
    if (auto n = nat(*w)) return u64(*n);
    return std::nullopt;
}

Value sized(Value n, Value v) {
    check_stack();
    const auto nn = nat(n);
    if (is_bytes(v)) {
        auto w = width_of(v);
        if (w && same_int(*w, n)) return v;
        if (v.is(Op::SIZED, 2)) {
            const Value m = v[0], x = v[1];
            const auto mm = nat(m);
            if (nn && mm) {
                if (!is_bytes(x)) {
                    // x's low m bytes as n of them
                    if (*nn <= *mm || *mm >= 32) return sized(n, x);
                    return sized(n, alg::mask(8 * *mm, 0, 0, x));
                }
                if (*nn <= *mm) return sized(n, x);
                if (auto wx = width_u64(x); wx && *wx <= u64(*mm)) return sized(n, x);
            }
        }
        if (nn && w) {
            if (auto ww = nat(*w)) {
                // (zeroes before them, or their last n bytes)
                if (*ww > *nn) {
                    if (auto s = slice(v, small(*ww - *nn), *w)) return *s;
                } else {
                    const Value parts[] = {mk(Op::SIZED, small(*nn - *ww), kZero), v};
                    return concat(parts);
                }
            }
        }
        return mk(Op::SIZED, n, v);
    }
    // a constant: its low n bytes only (one node for the same bytes)
    if (nn && *nn <= 32 && v.is_int()) return mk(Op::SIZED, n, alg::mask(8 * *nn, 0, 0, alg::word_int(v)));
    return mk(Op::SIZED, n, v);
}

std::optional<Value> resize_bytes(Value b, Value n) {
    if (!is_bytes(b)) return std::nullopt;
    auto w = width_of(b);
    if (!w) return std::nullopt;
    if (same_int(*w, n)) return b;
    Value r = sized(n, b);
    if (r.is(Op::SIZED, 2) && is_bytes(r[1])) return std::nullopt;
    return r;
}

Value bare_element(Value elem) noexcept {
    if (!elem.is(Op::SIZED, 2) || !elem[0].is_small()) return elem;
    Value v = elem[1];
    if (is_bytes(v)) return elem;
    auto w = implicit_width(v);
    if (w && i64(*w) == elem[0].small_val()) return v;
    return elem;
}

Value keep_width(Value old_elem, Value new_elem) {
    if (new_elem == old_elem || is_bytes(new_elem)) return new_elem;
    auto w = width_of(old_elem);
    // (r12: a word for a word stands as the old one stood - the old one kept,
    // the text read a variable under a number no line sets any more)
    if (!w) return is_bytes(old_elem) ? old_elem : new_elem;
    return sized(*w, new_elem);
}

Value keep_widths(Value old_exp, Value new_exp) {
    if (new_exp == old_exp || !old_exp.is_expr() || !new_exp.is_expr() || old_exp.op() != new_exp.op() ||
        old_exp.size() != new_exp.size())
        return new_exp;
    SmallVec<Value, 8> args;
    for (Value a : new_exp.args()) args.push_back(a);
    bool changed = false;
    for (u8 i : byte_operands(new_exp)) {
        if (args[i] == old_exp[i]) continue;
        Value k = keep_width(old_exp[i], args[i]);
        changed |= k != args[i];
        args[i] = k;
    }
    if (new_exp.is(Op::SETMEM, 2) && is_range(new_exp[0]) && is_bytes(args[1]) && !args[1].is_none()) {
        const Value len = new_exp[0][1];
        auto w = width_of(args[1]);
        if (!(w && same_int(*w, len))) {
            Value k = sized(len, args[1]);
            changed |= k != args[1];
            args[1] = k;
        }
    }
    if (!changed) return new_exp;
    Value r = mk(new_exp.op(), args.span());
    cx().pcs.inherit(r, new_exp);
    return r;
}

std::optional<u32> implicit_width(Value word) noexcept {
    auto bytes_of = [](i64 bits) -> std::optional<u32> {
        if (bits <= 0 || bits > 256 || bits % 8) return std::nullopt;
        return u32(bits / 8);
    };
    if (word.is_int()) {
        // (an int past 2^256: its bytes - too long for a word element)
        if (is_long_const(word)) return std::nullopt;
        return 32u;
    }
    if (word.is_none() || word.is_bytes()) return std::nullopt;
    if (word.is_expr()) {
        switch (word.op()) {
            case Op::MASK_SHL:
                if (word.size() == 4 && word[0].is_small() && word[1].is_small() && word[2].is_small())
                    return bytes_of(word[0].small_val() + word[1].small_val() + word[2].small_val());
                return std::nullopt;
            case Op::STORAGE:
            case Op::ST:
                if (word.size() == 3 && word[0].is_small()) return bytes_of(word[0].small_val());
                return std::nullopt;
            default:
                if (info(word.op()).sort == Sort::Bytes) return std::nullopt;
                return 32u;
        }
    }
    return 32u;
}

Value concat(std::span<const Value> parts) { return concat_f(parts, nullptr); }

std::optional<Value> as_word(Value b) {
    check_stack();
    if (b.is_none()) return kZero;
    if (b.is_bytes()) {
        if (b.size() > 32) return std::nullopt;
        return mk_int_be(b.bytes());
    }
    if (!b.is_expr()) return std::nullopt;
    switch (b.op()) {
        case Op::SIZED: {
            if (b.size() != 2) return std::nullopt;
            auto n = nat(b[0]);
            if (!n) return std::nullopt;
            Value x = b[1];
            if (!is_bytes(x) && !is_long_const(x)) {
                if (*n >= 32) return x;
                return alg::mask(8 * *n, 0, 0, x);
            }
            if (*n > 32) return std::nullopt;
            if (is_long_const(x)) return alg::mask(8 * *n, 0, 0, x);
            auto wx = width_u64(x);
            if (!wx) return std::nullopt;
            if (*wx > u64(*n)) {
                auto s = slice(x, small(i64(*wx) - *n), small(i64(*wx)));
                if (!s) return std::nullopt;
                return as_word(*s);
            }
            return as_word(x);  // (zeroes before don't change the number)
        }
        case Op::DATA: {
            auto w = width_u64(b);
            if (!w || *w > 32) return std::nullopt;
            SmallVec<Value, 8> terms;
            i64 after = i64(*w);
            for (Value e : b.args()) {
                auto we = width_u64(e);
                if (!we) return std::nullopt;
                after -= i64(*we);
                if (*we == 0) continue;
                auto x = as_word(e);
                if (!x) return std::nullopt;
                terms.push_back(alg::mask(8 * i64(*we), 0, 8 * after, *x));
            }
            if (terms.empty()) return kZero;
            return alg::bor(terms.span());
        }
        case Op::MEM:
        case Op::CODE_BYTES:
        case Op::RETURNDATA_BYTES:
        case Op::EXTCODE_BYTES: {
            auto w = width_u64(b);
            if (!w || *w > 32) return std::nullopt;
            if (*w == 0) return kZero;
            return b;
        }
        case Op::STORAGE_RANGE:
            // (no word but 0 or 1 of them)
            if (b.size() != 2 || !b[1].is_small()) return std::nullopt;
            if (b[1].small_val() == 0) return kZero;
            if (b[1].small_val() == 1) return mk(Op::STORAGE, small(256), small(0), b[0]);
            return std::nullopt;
        case Op::WORDS: {
            if (b.size() != 3 || !b[0].is_small() || !b[1].is_small()) return std::nullopt;
            const auto w = width_u64(b);
            if (!w || *w > 32) return std::nullopt;
            const auto x = as_word(b[2]);
            if (!x) return std::nullopt;
            return *w == 0 ? kZero : clean_word(WordKind(b[0].small_val()), b[1].small_val(), *x);
        }
        case Op::CALLDATA_BYTES: {
            auto w = width_u64(b);
            if (!w || *w > 32) return std::nullopt;
            if (*w == 0) return kZero;
            Value word = mk(Op::CALLDATALOAD, b[0]);
            if (*w == 32) return word;
            const i64 off = 8 * (32 - i64(*w));
            return alg::mask(8 * i64(*w), off, -off, word);
        }
        default:
            return std::nullopt;
    }
}

u32 text_word(Value b, u32 least) noexcept {
    if (b.is(Op::SIZED, 2) && b[0] == small(32)) b = b[1];
    if (!b.is_big()) return 0;
    const EvmInt v(b);
    if (v.sign() < 0 || v.bit_length() > 256) return 0;
    u8 bytes[32];
    v.to_be32(bytes);
    u32 n = 0;
    while (n < 32 && bytes[n] >= 0x20 && bytes[n] <= 0x7e) ++n;
    for (u32 k = n; k < 32; ++k)
        if (bytes[k] != 0) return 0;
    return n >= least ? n : 0;
}

std::optional<Value> narrow_mem_mask(Value word) {
    auto m = alg::as_mask(word);
    if (!m || !m->concrete() || !m->x.is(Op::MEM, 1) || !is_range(m->x[0])) return std::nullopt;
    const auto n = nat(m->x[0][1]);
    const i64 s = m->isize(), o = m->ioff(), h = m->ishl();
    if (!n || *n > 32 || s <= 0 || o < 0 || s % 8 || o % 8 || o + s > 8 * *n) return std::nullopt;
    const i64 k = s / 8, j = o / 8;
    if (k == *n) return std::nullopt;  // (all of it)
    Value narrow = mk(Op::MEM, make_range(padd(m->x[0][0], small(*n - j - k)), small(k)));
    if (o + h == 0) return narrow;  // (its k bytes: below 2^s already)
    return alg::mask(s, 0, o + h, narrow);
}

std::optional<Value> slice(Value b, Value lo, Value hi, const Facts* f) {
    check_stack();
    auto w = width_of(b);
    if (lo == kZero && w && same_int(*w, hi)) return b;
    if (lo == hi) return mk(Op::DATA, std::span<const Value>{});
    const auto ilo = nat(lo), ihi = nat(hi);
    if (b.is_bytes() || is_long_const(b)) {
        if (!ilo || !ihi || *ilo > *ihi) return std::nullopt;
        std::vector<u8> bytes;
        if (!const_bytes(b, bytes) || u64(*ihi) > bytes.size()) return std::nullopt;
        return bytes_value(std::span<const u8>(bytes.data() + *ilo, usize(*ihi - *ilo)));
    }
    if (!b.is_expr()) return std::nullopt;
    switch (b.op()) {
        case Op::SIZED: {
            if (b.size() != 2) return std::nullopt;
            const Value n = b[0], x = b[1];
            if (!is_bytes(x) && !is_long_const(x)) {
                // zeroes are zeroes at any length: hi - lo of them, whatever lo and hi
                // (the caller's 0 <= lo <= hi <= n), symbolic bounds included
                if (x == kZero) return sized(alg::sub(hi, lo), kZero);
                auto nn = nat(n);
                if (!nn || !ilo || !ihi || *ilo > *ihi || *ihi > *nn) return std::nullopt;
                return word_slice(x, *nn, *ilo, *ihi);
            }
            auto wx = width_of(x);
            if (!wx) return std::nullopt;
            if (same_int(*wx, n)) return slice(x, lo, hi, f);
            auto nn = nat(n), nx = nat(*wx);
            if (!nn || !nx) return std::nullopt;
            if (*nx >= *nn) return slice(x, padd(lo, small(*nx - *nn)), padd(hi, small(*nx - *nn)), f);
            const Value parts[] = {mk(Op::SIZED, small(*nn - *nx), kZero), x};
            return slice_parts(parts, lo, hi, f);
        }
        case Op::DATA: {
            for (Value e : b.args())
                if (e.is(Op::ARR)) return std::nullopt;
            return slice_parts(b.args(), lo, hi, f);
        }
        case Op::MEM:
            if (b.size() != 1 || !is_range(b[0])) return std::nullopt;
            return slice_source(b, lo, hi, f);
        case Op::CALLDATA_BYTES:
        case Op::CODE_BYTES:
            if (b.size() != 2) return std::nullopt;
            return slice_source(b, lo, hi, f);
        case Op::RETURNDATA_BYTES:
            if (b.size() != 3) return std::nullopt;
            return slice_source(b, lo, hi, f);
        case Op::EXTCODE_BYTES:
            if (b.size() != 2 || !is_range(b[1])) return std::nullopt;
            return slice_source(b, lo, hi, f);
        case Op::STORAGE_RANGE:
            if (b.size() != 2) return std::nullopt;
            return slice_source(b, lo, hi, f);
        case Op::WORDS: {
            if (b.size() != 3 || !b[0].is_small() || !b[1].is_small()) return std::nullopt;
            const auto kind = WordKind(b[0].small_val());
            const i64 bits = b[1].small_val();
            // (packed values: the first ones, those of as many words)
            if (kind == WordKind::Packed && lo != kZero) return std::nullopt;
            if (whole_words(lo) && whole_words(hi)) {
                const auto s = slice(b[2], lo, hi, f);
                return s ? std::optional<Value>(words(kind, bits, *s)) : std::nullopt;
            }
            // (bytes within one word: that word's, once read)
            const auto len = nat(alg::sub(hi, lo));
            const Value at = alg::mask(251, 5, 0, lo);
            const auto from = nat(alg::sub(lo, at));
            if (!len || !from || *from + *len > 32) return std::nullopt;
            const auto s = slice(b[2], at, padd(at, small(32)), f);
            const auto w = s ? as_word(*s) : std::nullopt;
            if (!w) return std::nullopt;
            return slice(mk(Op::SIZED, small(32), clean_word(kind, bits, *w)), small(*from), small(*from + *len));
        }
        default:
            return std::nullopt;
    }
}

Value clean_word(WordKind kind, i64 bits, Value w) {
    switch (kind) {
        case WordKind::Low:
        case WordKind::Packed: return alg::mask(bits, 0, 0, w);  // (of one word: its first value)
        case WordKind::Signed: return alg::signextend(small(bits / 8 - 1), w);
        case WordKind::High: return alg::mask(bits, 256 - bits, 0, w);
        case WordKind::Truth: return alg::to_bool(w);
        case WordKind::Same: return small(bits);
    }
    return w;
}

std::optional<CleanWord> as_clean_word(Value v, const Facts* facts, bool wider) {
    auto whole_bytes = [](i64 bits) { return bits > 0 && bits < 256 && bits % 8 == 0; };
    // (another word: not a byte string of another width)
    auto word = [](Value x) { return !is_bytes(x) || width_u64(x) == std::optional<u64>(32); };
    if (v.is(Op::STORAGE, 3)) {
        if (!v[0].is_small() || v[1] != kZero || !whole_bytes(v[0].small_val()) || v[2].is(Op::LENGTH) || v[2].is(Op::LOC))
            return std::nullopt;
        return CleanWord{WordKind::Low, v[0].small_val(), mk(Op::STORAGE, small(256), kZero, v[2])};
    }
    if (v.is(Op::MEM, 1) && is_range(v[0])) {
        const auto m = nat(v[0][1]);
        if (!m || *m < 1 || *m >= 32) return std::nullopt;
        if (alg::range(v[0][0], Top::Memory, facts).lo < EvmInt(32 - *m)) return std::nullopt;
        return CleanWord{WordKind::Low, 8 * *m, mk(Op::MEM, make_range(alg::add(small(*m - 32), v[0][0]), small(32)))};
    }
    if (v.is(Op::BOOL, 1)) return word(v[0]) ? std::optional<CleanWord>(CleanWord{WordKind::Truth, 1, v[0]}) : std::nullopt;
    if (v.is(Op::SIGNEXTEND, 2)) {
        if (!v[0].is_small() || v[0].small_val() < 0 || v[0].small_val() > 30 || !word(v[1])) return std::nullopt;
        return CleanWord{WordKind::Signed, 8 * (v[0].small_val() + 1), v[1]};
    }
    const auto m = alg::as_mask(v);
    if (m && m->concrete() && m->ishl() == 0 && whole_bytes(m->isize()) && word(m->x)) {
        if (m->ioff() == 0) return CleanWord{WordKind::Low, m->isize(), m->x};
        if (m->ioff() + m->isize() == 256) return CleanWord{WordKind::High, m->isize(), m->x};
        return std::nullopt;
    }
    // k bytes of memory moved to the top of a word
    if (wider && v.is(Op::MUL, 2) && v[1].is(Op::MEM, 1) && is_range(v[1][0])) {
        const auto k = nat(v[1][0][1]);
        const auto by = alg::to_exp2(v[0]);
        if (k && by && *k > 0 && *k < 32 && i64(*by) == 256 - 8 * *k)
            return CleanWord{WordKind::High, 8 * *k, mk(Op::MEM, make_range(v[1][0][0], small(32)))};
    }
    return std::nullopt;
}

Value words(WordKind kind, i64 bits, Value b) {
    check_stack();
    const auto w = width_u64(b);
    if (w == std::optional<u64>(0)) return b;
    if (b.is(Op::SIZED, 2) && b[1] == kZero && kind != WordKind::Same) return b;
    // (a number in each word, whatever they were: as many as the bytes say)
    if (kind == WordKind::Same && !(b.is(Op::SIZED, 2) && b[1] == kZero))
        if (const auto n = width_of(b)) return words(kind, bits, mk(Op::SIZED, *n, kZero));
    if (w == std::optional<u64>(32))
        if (const auto x = as_word(b)) return mk(Op::SIZED, small(32), clean_word(kind, bits, *x));
    if (kind == WordKind::Packed) return mk(Op::WORDS, small(i64(kind)), small(bits), b);
    // (values of that many bits already)
    if (kind == WordKind::Low && b.is(Op::WORDS, 3) && b[0] == small(i64(WordKind::Packed)) && b[1].is_small() && b[1].small_val() <= bits) return b;
    if (b.is(Op::DATA)) {
        bool whole = true;
        for (Value e : b.args()) {
            const auto n = e.is(Op::ARR) ? std::nullopt : width_of(e);
            whole = whole && n && whole_words(*n);
        }
        if (whole) {
            SmallVec<Value, 16> parts;
            for (Value e : b.args()) parts.push_back(words(kind, bits, e));
            return concat(parts.span());
        }
    }
    if (b.is_bytes() && b.size() % 32 == 0 && kind != WordKind::Same) {
        // (a constant's: each word's value, as bytes again)
        std::vector<u8> out(b.bytes().begin(), b.bytes().end());
        bool ok = true;
        for (usize k = 0; k < out.size() && ok; k += 32) {
            const auto x = alg::eval_const(clean_word(kind, bits, mk_int_be(b.bytes().subspan(k, 32))));
            ok = x.has_value();
            if (ok) x->to_be(out.data() + k);
        }
        if (ok) return bytes_value(out);
    }
    if (b.is(Op::WORDS, 3) && b[0].is_small() && b[1].is_small() && WordKind(b[0].small_val()) == kind) {
        // (the same read twice; of fewer bits, those: sign-extended ones apart)
        const i64 n = b[1].small_val();
        if (n == bits) return b;
        if (kind != WordKind::Signed) return n < bits ? b : words(kind, bits, b[2]);
    }
    return mk(Op::WORDS, small(i64(kind)), small(bits), b);
}

std::span<const u8> byte_operands(Value v) noexcept {
    static constexpr u8 k0[] = {0}, k1[] = {1}, k2[] = {2}, k3[] = {3}, k34[] = {3, 4}, k45[] = {4, 5};
    static constexpr u8 kAll[] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                                  16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
    if (!v.is_expr()) return {};
    const u32 n = v.size();
    auto upto = [&](std::span<const u8> s) {
        usize k = 0;
        while (k < s.size() && s[k] < n) ++k;
        return s.first(k);
    };
    switch (v.op()) {
        case Op::SHA3:
        case Op::DATA:
            if (n <= 32) return std::span<const u8>(kAll, n);
            return {};
        case Op::ARR:
            if (n >= 1 && n <= 32) return std::span<const u8>(kAll + 1, n - 1);
            return {};
        case Op::RETURN:
        case Op::REVERT:
        case Op::LOG0:
        case Op::LOG1:
        case Op::LOG2:
        case Op::LOG3:
        case Op::LOG4:
            return upto(k0);
        case Op::CALL:
        case Op::CALLCODE:
            return upto(k45);
        case Op::DELEGATECALL:
        case Op::STATICCALL:
            return upto(k34);
        case Op::CREATE:
        case Op::CREATE2:
            return upto(k2);
        case Op::PRECOMPILED:
            return upto(k3);
        case Op::REQUIRE:
            return upto(k1);
        default:
            return {};
    }
}

// ---- ranges ------------------------------------------------------------------------

Value make_range(Value start, Value len) { return mk(Op::RANGE, start, len); }

Value range_end(Value r) { return padd(r[0], r[1]); }

namespace {

// (r12) b - a where the two starts of ranges are a constant apart, `p + 132`
// and `p + 144`: their bytes are compared as numbers counted from p, whatever p
// is - a sum the trace computes mod 2^256 too, of a length nothing checks: an
// access that runs is below 2^64, so of two that run one starts exactly that
// far from the other, and one that doesn't run touches nothing. (As sums, `p +
// 152 <= p + 164` is open: either may wrap.)
std::optional<i64> apart_by(Value a, Value b) {
    constexpr i64 kFar = i64(1) << 40;
    if (a.is_int() != b.is_int()) return std::nullopt;
    const auto d = alg::const_diff(b, a);
    if (!d || !d->is_small() || d->small_val() > kFar || d->small_val() < -kFar) return std::nullopt;
    return d->small_val();
}
// a length of a range, a constant that may be added to such a distance
std::optional<i64> near_len(Value n) {
    const auto l = nat(n);
    return l && *l <= (i64(1) << 40) ? l : std::nullopt;
}

// (r12) a range's ends as places
PosMemo::Ends ends_of(Value range) {
    if (const PosMemo::Ends* e = cx().state<PosMemo>().ends.find(range)) return *e;
    PosMemo::Ends e;
    e.start = place(range[0]);
    const auto n = near_len(range[1]);
    if (n) e.len = *n;
    e.end = n && !e.start.base.nil() ? Place{Value(), e.start.base, e.start.at + *n} : place(range_end(range));
    cx().state<PosMemo>().ends.put(range, e);
    return e;
}
bool based(const PosMemo::Ends& e) { return !e.start.base.nil() && !e.end.base.nil(); }
// with the floors of f in place
PosMemo::Ends floored_ends(const PosMemo::Ends& e, const Facts& f) {
    PosMemo::Ends r = e;
    r.start = floored_place(e.start, f);
    r.end = e.len >= 0 ? Place{Value(), r.start.base, r.start.at + e.len} : floored_place(e.end, f);
    return r;
}

// (r12) What the bases of the ends of two ranges say of them, and with the floors
// of f in place: decide(x, y), None where that leaves it open. *asked: that was all
// they say of these ends - each has a base.
template <class Decide>
Tri by_bases(Value r1, Value r2, const Facts* f, Decide&& decide, bool* asked) {
    const PosMemo::Ends x = ends_of(r1), y = ends_of(r2);
    if (!based(x) || !based(y)) return Tri::None;
    if (const Tri t = decide(x, y); t != Tri::None) return t;
    if (f && f->any_floor()) {
        const PosMemo::Ends fx = floored_ends(x, *f), fy = floored_ends(y, *f);
        if (!based(fx) || !based(fy)) return Tri::None;
        if (fx.start.base != x.start.base || fx.end.base != x.end.base || fy.start.base != y.start.base || fy.end.base != y.end.base)
            if (const Tri t = decide(fx, fy); t != Tri::None) return t;
    }
    *asked = true;
    return Tri::None;
}

}  // namespace

Tri overlaps(Value r1, Value r2, const Facts* f) {
    if (!is_range(r1) || !is_range(r2)) return Tri::None;
    const Value s1 = r1[0], n1 = r1[1], s2 = r2[0], n2 = r2[1];
    if (auto a = nat(s1), la = nat(n1), b = nat(s2), lb = nat(n2); a && la && b && lb) {
        if (*la == 0 || *lb == 0) return Tri::False;
        return tri(*a < *b + *lb && *b < *a + *la);
    }
    const auto la = near_len(n1), lb = near_len(n2);
    if ((la && *la == 0) || (lb && *lb == 0)) return Tri::False;
    bool asked = false;
    // (from the end of each to the start of the other: at least 0 one way, they
    // don't meet; below 0 both ways and none of them empty, they do)
    const Tri t = by_bases(
        r1, r2, f,
        [](const PosMemo::Ends& x, const PosMemo::Ends& y) {
            const alg::Apart d = between(x.start, y.start);
            const alg::Apart after = x.len >= 0 ? alg::Apart{d.lo - x.len, d.hi - x.len} : between(x.end, y.start);
            if (after.lo >= 0) return Tri::False;
            const alg::Apart before = y.len >= 0 ? alg::Apart{-d.hi - y.len, -d.lo - y.len} : between(y.end, x.start);
            if (before.lo >= 0) return Tri::False;
            return after.hi < 0 && before.hi < 0 && x.len > 0 && y.len > 0 ? Tri::True : Tri::None;
        },
        &asked);
    if (t != Tri::None) return t;
    if (asked && la && lb && (!f || (!alg::least_values_on() && (f->empty() || f->floors_only())))) return Tri::None;
    if (!asked && (la || lb))
        if (const auto d = apart_by(s1, s2)) {
            if ((la && *la <= *d) || (lb && *lb <= -*d)) return Tri::False;
            if (la && lb) return Tri::True;
        }
    const Tri e1 = is_empty(n1, f), e2 = is_empty(n2, f);
    if (e1 == Tri::True || e2 == Tri::True) return Tri::False;
    const Value end1 = padd(s1, n1), end2 = padd(s2, n2);
    // (r12: both orders without the facts first - remembered whatever the facts
    // are -; the facts, what a decision costs, only where neither is known so:
    // a write past a buffer was first asked of them whether it is before it)
    if (!asked && f && !f->empty() && (pos_le_free(end1, s2) == Tri::True || pos_le_free(end2, s1) == Tri::True)) return Tri::False;
    if (pos_le(end1, s2, f, asked) == Tri::True || pos_le(end2, s1, f, asked) == Tri::True) return Tri::False;
    if (e1 == Tri::False && e2 == Tri::False && pos_lt(s1, end2, f) == Tri::True && pos_lt(s2, end1, f) == Tri::True)
        return Tri::True;
    return Tri::None;
}

// (a floor is a value, no place a line's bytes are at: not by_distance)
Tri at_most(Value a, Value b, const Facts* f) { return word_le(a, b, f); }

Tri contains(Value outer, Value inner, const Facts* f) {
    if (!is_range(outer) || !is_range(inner)) return Tri::None;
    if (outer == inner) return Tri::True;
    const Value so = outer[0], no = outer[1], si = inner[0], ni = inner[1];
    if (auto a = nat(so), la = nat(no), b = nat(si), lb = nat(ni); a && la && b && lb) {
        if (*lb == 0) return Tri::True;
        return tri(*a <= *b && *b + *lb <= *a + *la);
    }
    const auto la = near_len(no), lb = near_len(ni);
    if (lb && *lb == 0) return Tri::True;
    bool asked = false;
    // (from the outer one's start to the inner one's, from the inner one's end to
    // the outer one's: at least 0 both, every byte is within; below 0 one of them
    // and the inner one not empty, one isn't)
    const Tri t = by_bases(
        outer, inner, f,
        [](const PosMemo::Ends& o, const PosMemo::Ends& i) {
            const alg::Apart d = between(o.start, i.start);
            const i64 more = o.len - i.len;
            const alg::Apart e = o.len >= 0 && i.len >= 0 ? alg::Apart{more - d.hi, more - d.lo} : between(i.end, o.end);
            if (d.lo >= 0 && e.lo >= 0) return Tri::True;
            return i.len > 0 && (d.hi < 0 || e.hi < 0) ? Tri::False : Tri::None;
        },
        &asked);
    if (t != Tri::None) return t;
    if (asked && la && lb && (!f || (!alg::least_values_on() && (f->empty() || f->floors_only())))) return Tri::None;
    const Tri ei = is_empty(ni, f);
    if (ei == Tri::True) return Tri::True;
    if (const auto d = apart_by(so, si)) {
        if (la && lb) return tri(*d >= 0 && *d + *lb <= *la);
        // (a length that isn't a constant: the lengths alone compared)
        if (*d >= 0 && pos_le(padd(small(*d), ni), no, f) == Tri::True) return Tri::True;
    }
    const Value eo = padd(so, no), ein = padd(si, ni);
    if (pos_le(so, si, f) == Tri::True && pos_le(ein, eo, f) == Tri::True) return Tri::True;
    if (ei == Tri::False) {
        if (is_empty(no, f) == Tri::True) return Tri::False;
        if (pos_lt(si, so, f) == Tri::True || pos_lt(eo, ein, f) == Tri::True) return Tri::False;
    }
    return Tri::None;
}

Tri overwrites(Value write, Value read, const Facts* f) {
    if (!is_range(write) || !is_range(read)) return Tri::None;
    if (is_empty(read[1], f) == Tri::True) return Tri::False;
    if (contains(write, read, f) == Tri::True) return Tri::True;
    if (overlaps(write, read, f) == Tri::False) return Tri::False;
    return Tri::None;
}

SmallVec<Value, 2> survivors(Value read, Value write, const Facts* f) {
    SmallVec<Value, 2> all{read};
    if (!is_range(read) || !is_range(write)) return all;
    if (is_empty(read[1], f) == Tri::True) return {};
    // (r12: two of constant lengths a constant apart, whatever they start from)
    if (const auto lr = near_len(read[1]), lw = near_len(write[1]); lr && lw)
        if (const auto d = apart_by(read[0], write[0])) {
            if (*lw == 0 || *d >= *lr || *d + *lw <= 0) return all;
            SmallVec<Value, 2> res;
            if (*d > 0) res.push_back(make_range(read[0], small(*d)));
            if (*d + *lw < *lr) res.push_back(make_range(range_end(write), small(*lr - *d - *lw)));
            return res;
        }
    // (neither of the two is known to start first: the write is known to
    // write neither all of the read nor one end of it - the answer below, at once)
    if (pos_le(write[0], read[0], f) != Tri::True && pos_lt(read[0], write[0], f) != Tri::True) return all;
    if (overlaps(write, read, f) == Tri::False) return all;
    if (contains(write, read, f) == Tri::True) return {};
    // the write writes bytes for sure, where it's decided
    if (is_empty(write[1], f) != Tri::False) return all;
    const Value sr = read[0], er = range_end(read), sw = write[0], ew = range_end(write);
    SmallVec<Value, 2> res;
    // before the write
    if (pos_le(sw, sr, f) != Tri::True) {
        if (pos_lt(sr, sw, f) != Tri::True || pos_le(sw, er, f) != Tri::True) return all;
        res.push_back(make_range(sr, psub(sw, sr)));
    }
    // after it
    if (pos_le(er, ew, f) != Tri::True) {
        if (pos_lt(ew, er, f) != Tri::True || pos_le(sr, ew, f) != Tri::True) return all;
        res.push_back(make_range(ew, psub(er, ew)));
    }
    return res;
}

// ---- reads from the writes before them -------------------------------------------

namespace {

// The parts of `piece` a write over `write` leaves as they were for sure
// (python splits_mem's: knowledge kept, a subset - survivors is the
// superset): the bytes before the write's start, and after its end when
// that end is known; each where its bounds are decided. (r12) Those before
// it may be none on some executions - the zeroes written past a string's
// bytes, `mem[p + n] = 0`, up to the next buffer at p + ceil32(n): ceil32(n)
// - n of them, 0 where n is a whole number of words - a piece of no bytes
// there, which says nothing.
SmallVec<Value, 2> untouched(Value piece, Value write, const Facts* f) {
    SmallVec<Value, 2> res;
    const Value sp = piece[0], ep = range_end(piece), sw = write[0], ew = range_end(write);
    if (const auto lp = near_len(piece[1]), lw = near_len(write[1]); lp && lw)
        if (const auto d = apart_by(sp, sw)) {
            if (*d >= *lp || *d + *lw <= 0) {
                res.push_back(piece);
                return res;
            }
            if (*d > 0) res.push_back(make_range(sp, small(*d)));
            if (*d + *lw < *lp) res.push_back(make_range(ew, small(*lp - *d - *lw)));
            return res;
        }
    // (r12: or no byte at all for some lengths - the zeroes after a string, `mem[n +
    // 480] = 0`, up to the next word, at ceil32(n) + 480)
    if (sp != sw && pos_le(sp, sw, f) == Tri::True)
        if (auto hi = pos_min(sw, ep, f); hi && *hi != sp) res.push_back(make_range(sp, psub(*hi, sp)));
    if (ep != ew && pos_le(ew, ep, f) == Tri::True)
        if (auto lo = pos_max(ew, sp, f); lo && *lo != ep) res.push_back(make_range(*lo, psub(ep, *lo)));
    return res;
}

}  // namespace

MemWrite as_write(Value line) {
    if (line.is(Op::SETMEM, 2) && is_range(line[0])) return MemWrite{line[0], line[1]};
    return MemWrite{};
}

Value row_index() { return Value::name(NameKind::LOOP, 0xffe00000u); }
bool reads_row_index(Value v) { return mentions(v, row_index()); }

Value in_rows(i64 c, Value t, i64 by) {
    if (by <= 0 || c == 0) return Value();
    // (by = g * d, g their greatest common divisor: d divides t)
    const i64 g = std::gcd(c, by), d = by / g;
    if (d == 1) return alg::mul(Value::small(c / by), t);
    const int bits = std::countr_zero(u64(d));
    if ((d & (d - 1)) != 0 || u32(bits) > alg::low_zero_bits(t)) return Value();
    return alg::mul(Value::small(c / g), alg::shr(Value::small(bits), t));
}

bool beside_rows(Value start, i64 by, i64 len, Value at, i64 n, const Facts* facts) {
    const alg::Linear l = alg::linear(psub(at, start));
    if (by <= 0 || !l.constant.is_small()) return false;
    for (const alg::LinTerm& t : l.terms) {
        if (!t.coeff.is_small() || in_rows(t.coeff.small_val(), t.term, by).nil()) return false;
        // (the sum a number of rows as an integer: no word of it wraps it -
        // but 2^256 is a number of rows itself where by is a power of two)
        if ((by & (by - 1)) != 0 && !(alg::range(t.term, alg::memory_top(), facts).hi < EvmInt::pow2(64))) return false;
    }
    i64 r = l.constant.small_val() % by;
    if (r < 0) r += by;
    return r >= len && r + n <= by;
}

MemState::MemState(bool fresh, const Facts* facts)
    : facts_(facts),
      fresh_(fresh),
      pieces_(cx().budget.resource()),
      placed_(cx().budget.resource()),
      spans_(cx().budget.resource()),
      written_(cx().budget.resource()),
      aliases_(cx().budget.resource()),
      slots_(cx().budget.resource()),
      sums_(cx().budget.resource()),
      same_(cx().budget.resource()) {}

MemState::MemState(const MemState& o)
    : facts_(o.facts_),
      fresh_(o.fresh_),
      pieces_(o.pieces_, o.pieces_.get_allocator()),
      placed_(o.placed_, o.placed_.get_allocator()),
      spans_(o.spans_, o.spans_.get_allocator()),
      written_(o.written_, o.written_.get_allocator()),
      low_(o.low_),
      aliases_(o.aliases_, o.aliases_.get_allocator()),
      slots_(o.slots_, o.slots_.get_allocator()),
      sums_(o.sums_, o.sums_.get_allocator()),
      same_(o.same_, o.same_.get_allocator()),
      read_names_(o.read_names_),
      lost_(o.lost_) {}

namespace {

// A read of memory within the bytes a read `from[i]` got - MEM(RANGE(b + c,
// n)) and MEM(RANGE(b, k)), 0 <= c, c + n <= k <= 32 - is those bytes of
// what to[i] holds: the k bytes big-endian, as the word a read of k bytes
// is, so bytes [c, c + n) are its bits [8(k - c - n), 8(k - c)) - the
// number they are where a word is read (word), else those n bytes. (The
// low 3 bytes of the free memory pointer's word, mem[93 len 3], are
// uint24(_1) where _1 holds mem[64].)
std::optional<Value> read_in_name(Value e, std::span<const Value> from, std::span<const Value> to, bool word) {
    if (!e.is(Op::MEM, 1) || !e[0].is(Op::RANGE, 2)) return std::nullopt;
    const auto n = nat(e[0][1]);
    if (!n || *n == 0 || *n > 32) return std::nullopt;
    for (usize i = 0; i < from.size(); ++i) {
        const Value a = from[i];
        if (!a.is(Op::MEM, 1) || !a[0].is(Op::RANGE, 2)) continue;
        const auto k = nat(a[0][1]);
        if (!k || *k > 32 || *k < *n) continue;
        const auto c = nat(psub(e[0][0], a[0][0]));
        if (!c || *c + *n > *k) continue;
        const i64 shift = 8 * (*k - *c - *n);
        const Value v = alg::mask(8 * *n, shift, -shift, to[i]);
        return word ? v : sized(*n, v);
    }
    return std::nullopt;
}

// operand i of e is read as a word: not a byte element (byte_operands), nor
// what a SIZED, a SETMEM or a STORE_RANGE takes as its bytes or as a word
bool word_operand(Value e, u32 i) {
    if (!e.is_expr()) return false;
    for (u8 b : byte_operands(e))
        if (b == i) return false;
    switch (e.op()) {
        case Op::SIZED:
        case Op::SETMEM: return i == 0;
        case Op::STORE_RANGE: return i != 2;
        case Op::DATA:
        case Op::SHA3:
        case Op::ARR: return false;
        default: return true;
    }
}

// e with each read of `from` (MEM nodes, hash-consed) replaced by `to`'s,
// and each read of a part of one by those bytes of it (read_in_name; word:
// e is read as a word)
Value replace_reads(Value e, std::span<const Value> from, std::span<const Value> to, Memo<Value, Value>& memo,
                    bool word = false) {
    if (!e.has_flags(F_MEM) || !(e.is_expr() || e.is_list())) return e;
    if (e.is(Op::MEM, 1)) {
        for (usize i = 0; i < from.size(); ++i)
            if (from[i] == e) return to[i];
        if (auto part = read_in_name(e, from, to, word)) return *part;
    }
    // (memoized but a read, above: what e is doesn't depend on where it is)
    if (const Value* r = memo.find(e)) return *r;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (u32 i = 0; i < e.size(); ++i) {
        const Value a = e[i];
        Value n = replace_reads(a, from, to, memo, word_operand(e, i));
        // (r12: a whole word among the parts of some bytes: its 32 bytes, the
        // element the passes after look for - an array's length)
        if (n != a && n.is_name() && e.is(Op::DATA) && a.is(Op::MEM, 1)) n = sized(a[0][1], n);
        changed |= n != a;
        args.push_back(n);
    }
    Value r = !changed ? e : e.is_list() ? mk_list(args.span(), ListKind(e.node()->op)) : alg::apply(e.op(), args.span());
    memo.put(e, r);
    return r;
}

// e with each name of `from` replaced by `to`'s (the reads the names hold)
Value replace_names(Value e, std::span<const Value> from, std::span<const Value> to, Memo<Value, Value>& memo) {
    if (e.is_name()) {
        for (usize i = 0; i < from.size(); ++i)
            if (from[i] == e) return to[i];
        return e;
    }
    if (!e.has_flags(F_VAR) || !(e.is_expr() || e.is_list())) return e;
    if (const Value* r = memo.find(e)) return *r;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (u32 i = 0; i < e.size(); ++i) {
        const Value a = e[i];
        Value n = replace_names(a, from, to, memo);
        changed |= n != a;
        args.push_back(n);
    }
    Value r = !changed ? e : e.is_list() ? mk_list(args.span(), ListKind(e.node()->op)) : alg::apply(e.op(), args.span());
    memo.put(e, r);
    return r;
}

}  // namespace

Value MemState::as_reads(Value e) const {
    if (aliases_.empty() || !e.has_flags(F_VAR)) return e;
    SmallVec<Value, kMaxAliases> from, to;
    for (const Alias& a : aliases_) {
        from.push_back(a.name);
        to.push_back(a.value);
    }
    Memo<Value, Value> memo;
    return replace_names(e, from.span(), to.span(), memo);
}

Value MemState::held_reads(Value e, bool word) const {
    if (aliases_.empty() || !e.has_flags(F_MEM)) return e;
    SmallVec<Value, kMaxAliases> from, to;
    for (const Alias& a : aliases_) {
        from.push_back(a.value);
        to.push_back(a.name);
    }
    Memo<Value, Value> memo;
    return replace_reads(e, from.span(), to.span(), memo, word);
}

Value MemState::as_names(Value e) const {
    e = held_reads(e, false);
    // (r10) - and the names that hold one value (same_) as the newest of
    // them: one name for one place
    if (!same_.empty() && e.has_flags(F_VAR)) {
        SmallVec<Value, kMaxSame> from, to;
        for (const Same& x : same_) {
            Value newest = x.newer;
            for (usize k = 0; k < same_.size(); ++k) {
                const auto it = std::find_if(same_.begin(), same_.end(), [&](const Same& y) { return y.older == newest; });
                if (it == same_.end()) break;
                newest = it->newer;
            }
            if (newest != x.older) {
                from.push_back(x.older);
                to.push_back(newest);
            }
        }
        Memo<Value, Value> memo;
        e = replace_names(e, from.span(), to.span(), memo);
    }
    return e;
}

void MemState::alias(Value name, Value value) {
    if (!name.is_name() || !value.is(Op::MEM, 1) || !is_range(value[0]) || mentions(value, name)) return;
    // (the names set to a read of memory nothing knows: read_as)
    if (std::find(read_names_.begin(), read_names_.end(), name) == read_names_.end()) {
        if (read_names_.size() >= kMaxReadNames) read_names_.erase(read_names_.begin());
        read_names_.push_back(name);
    }
    // (r10) the name that held this very read until now - another variable
    // set to it, nothing changed it since: both hold one value, here and
    // until one of them is set again (same_)
    Value older;
    for (const Alias& a : aliases_)
        if (a.value == value && a.name != name) older = a.name;
    std::erase_if(aliases_, [&](const Alias& a) { return a.name == name || a.value == value; });
    if (aliases_.size() >= kMaxAliases) aliases_.erase(aliases_.begin());
    aliases_.push_back(Alias{name, value});
    if (!older.nil()) {
        if (same_.size() >= kMaxSame) same_.erase(same_.begin());
        same_.push_back(Same{older, name});
    }
}

void MemState::hold_slot(Value name, Value read) {
    if (!name.is_name() || !read.is(Op::STORAGE, 3) || !read[0].is_small() || !read[1].is_small() ||
        read.has_flags(F_MEM | F_MSIZE) || mentions(read, name))
        return;
    std::erase_if(slots_, [&](const Alias& a) { return a.name == name || a.value == read; });
    if (slots_.size() >= kMaxSlots) slots_.erase(slots_.begin());
    slots_.push_back(Alias{name, read});
}

void MemState::hold_sum(Value name, Value sum) {
    if (!name.is_name() || !sum.is(Op::ADD) || sum.has_flags(F_MSIZE) || mentions(sum, name)) return;
    // (memory: one word at a constant place)
    u32 words = 0;
    for (Value t : sum.args()) {
        if (!t.has_flags(F_MEM)) continue;
        if (++words > 1 || !t.is(Op::MEM, 1) || !is_range(t[0]) || !t[0][0].is_small() || t[0][1] != small(32)) return;
    }
    sum = as_sums(sum);
    std::erase_if(sums_, [&](const Alias& a) { return a.name == name; });
    if (sums_.size() >= kMaxSums) sums_.erase(sums_.begin());
    sums_.push_back(Alias{name, sum});
}

Value MemState::as_sums(Value e) const {
    if (sums_.empty() || !e.has_flags(F_VAR)) return e;
    SmallVec<Value, kMaxSums> from, to;
    for (const Alias& a : sums_) {
        from.push_back(a.name);
        to.push_back(a.value);
    }
    Memo<Value, Value> memo;
    return replace_names(e, from.span(), to.span(), memo);
}

namespace {

// e with each read of a slot of `from` as `to`'s name, each read of a field
// of one - its bits [o, o + n) within the bits [a, a + b) the name holds -
// as those bits of the name
Value replace_slots(Value e, std::span<const Value> from, std::span<const Value> to, Memo<Value, Value>& memo) {
    if (!e.has_flags(F_STORAGE) || !(e.is_expr() || e.is_list())) return e;
    if (const Value* r = memo.find(e)) return *r;
    check_stack();
    if (e.is(Op::STORAGE, 3) && e[0].is_small() && e[1].is_small())
        for (usize i = 0; i < from.size(); ++i) {
            if (from[i][2] != e[2]) continue;
            const i64 at = e[1].small_val() - from[i][1].small_val();
            if (at < 0 || at + e[0].small_val() > from[i][0].small_val()) continue;
            const Value r = from[i] == e ? to[i] : alg::mask(e[0].small_val(), at, -at, to[i]);
            memo.put(e, r);
            return r;
        }
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value n = replace_slots(a, from, to, memo);
        changed |= n != a;
        args.push_back(n);
    }
    const Value r = !changed ? e : e.is_list() ? mk_list(args.span(), ListKind(e.node()->op)) : alg::apply(e.op(), args.span());
    memo.put(e, r);
    return r;
}

}  // namespace

Value MemState::slots_held(Value e) const {
    if (slots_.empty() || !e.has_flags(F_STORAGE)) return e;
    SmallVec<Value, kMaxSlots> from, to;
    for (const Alias& a : slots_) {
        from.push_back(a.value);
        to.push_back(a.name);
    }
    Memo<Value, Value> memo;
    return replace_slots(e, from.span(), to.span(), memo);
}

// (forget_name: what mentions `from` mentions `to`, a name that holds the
// same value - the pieces, the reads the aliases hold, the writes noted)
void MemState::replace(Value from, Value to) {
    const Value f[1] = {from}, t[1] = {to};
    Memo<Value, Value> memo;
    for (auto* pieces : {&pieces_, &placed_})
        for (Piece& p : *pieces) {
            if (!mentions(p.range, from) && !mentions(p.value, from)) continue;
            const Value r = replace_names(p.range, f, t, memo), v = replace_names(p.value, f, t, memo);
            if (is_range(r)) p = Piece{r, v, p.read, p.below, p.stride};
        }
    for (Piece& p : placed_)
        if (!p.below.nil() && mentions(p.below, from)) p.below = replace_names(p.below, f, t, memo);
    for (Alias& a : aliases_) {
        if (a.name == to || !mentions(a.value, from)) continue;
        const Value v = replace_names(a.value, f, t, memo);
        if (v.is(Op::MEM, 1) && is_range(v[0])) a.value = v;
    }
    for (Written& w : written_) {
        if (!mentions(w.range, from)) continue;
        const Value r = replace_names(w.range, f, t, memo);
        if (is_range(r)) w.range = r;
    }
}

Value MemState::name_of(Value read) const {
    for (const Alias& a : aliases_)
        if (a.value == read) return a.name;
    return Value();
}

Value MemState::read_held(Value name) const {
    for (const Alias& a : aliases_)
        if (a.name == name) return a.value;
    return Value();
}

void MemState::unfresh() noexcept {
    fresh_ = false;
    spans_.clear();
    written_.clear();
    low_ = kNoLow;
}

// a write that started at or past lo, its place not kept
void MemState::note_low(u64 lo) noexcept {
    low_ = std::min(low_, lo);
    if (low_ == 0) unfresh();
}

// A constant the start of range is at least, as the facts here say (the
// memory model's positions: below 2^64); 0 when none.
u64 MemState::least_start(Value range) const {
    if (const auto s = nat(range[0])) return u64(*s);
    const alg::Range r = alg::range(range[0], alg::memory_top(), facts_);
    if (r.lo.sign() <= 0) return 0;
    return r.lo.fits_i64() ? u64(r.lo.to_i64()) : u64(1) << 62;
}

void MemState::note_written(Value range) {
    const auto s = nat(range[0]), n = nat(range[1]);
    if (s && n) {
        if (*n == 0) return;
        // [lo, hi) into the sorted disjoint spans, merged with those it meets
        u64 lo = u64(*s), hi = u64(*s) + u64(*n);
        auto it = std::lower_bound(spans_.begin(), spans_.end(), lo,
                                   [](const Span& x, u64 v) { return x.hi < v; });
        auto first = it;
        while (it != spans_.end() && it->lo <= hi) {
            lo = std::min(lo, it->lo);
            hi = std::max(hi, it->hi);
            ++it;
        }
        it = spans_.erase(first, it);
        spans_.insert(it, Span{lo, hi});
        return;
    }
    const u64 lo = least_start(range);
    if (written_.size() >= kMaxSymbolicWritten) {
        note_low(lo);
        return;
    }
    written_.push_back(Written{range, lo});
}

bool MemState::untouched_since_start(Value gap) const {
    const Facts* f = facts_;
    u64 end = kNoLow;  // (its end where it is a constant)
    if (auto s = nat(gap[0]), n = nat(gap[1]); s && n) {
        const u64 lo = u64(*s), hi = u64(*s) + u64(*n);
        auto it = std::lower_bound(spans_.begin(), spans_.end(), lo,
                                   [](const Span& x, u64 v) { return x.hi <= v; });
        if (it != spans_.end() && it->lo < hi) return false;
        end = hi;
    } else {
        for (const Span& sp : spans_)
            if (overlaps(make_range(small(i64(sp.lo)), small(i64(sp.hi - sp.lo))), gap, f) != Tri::False) return false;
    }
    if (low_ != kNoLow && end > low_ &&
        (end != kNoLow || pos_le(range_end(gap), small(i64(std::min(low_, u64(1) << 62))), f) != Tri::True))
        return false;
    for (const Written& w : written_)
        if (end > w.lo && overlaps(w.range, gap, f) != Tri::False) return false;
    return true;
}

MemState::LowZeroes MemState::low_zeroes() const {
    LowZeroes z;
    if (!fresh_) return z;
    z.low = low_;
    for (const Written& w : written_) z.low = std::min(z.low, w.lo);
    for (const Span& s : spans_)
        if (s.lo < z.low) z.spans.emplace_back(s.lo, s.hi);
    return z;
}

void MemState::set_low_zeroes(const LowZeroes& z) {
    if (fresh_ || z.low == 0) return;
    fresh_ = true;
    low_ = z.low;
    for (const auto& [lo, hi] : z.spans) spans_.push_back(Span{lo, hi});
}

void MemState::key(std::vector<u64>& out) const {
    out.push_back(pieces_.size());
    for (const Piece& p : pieces_) {
        out.push_back(p.range.raw());
        out.push_back(p.value.raw());
    }
    out.push_back(placed_.size());
    for (const Piece& p : placed_) {
        out.push_back(p.range.raw());
        out.push_back(p.value.raw());
        out.push_back(p.below.raw());
        out.push_back(u64(p.stride));
    }
    // (r12: what the variables hold - a walk from here keeps by it what
    // another state's, of the same pieces, would forget)
    for (const auto* names : {&aliases_, &slots_, &sums_}) {
        out.push_back(names->size());
        for (const Alias& a : *names) {
            out.push_back(a.name.raw());
            out.push_back(a.value.raw());
        }
    }
    out.push_back(same_.size());
    for (const Same& x : same_) {
        out.push_back(x.older.raw());
        out.push_back(x.newer.raw());
    }
    out.push_back(fresh_);
    if (!fresh_) return;
    out.push_back(low_);
    out.push_back(spans_.size());
    for (const Span& s : spans_) {
        out.push_back(s.lo);
        out.push_back(s.hi);
    }
    out.push_back(written_.size());
    for (const Written& w : written_) {
        out.push_back(w.range.raw());
        out.push_back(w.lo);
    }
}

template <class Asks>
void MemState::apart_buffers(const Asks& asks, SmallVec<u8, 64>& out) const {
    constexpr i64 kFar = i64(1) << 40;  // (constants past it: pieces asked one by one)
    constexpr u32 kFew = 3;             // (as do the pieces of a buffer that has fewer)
    out.clear();
    if (pieces_.size() < kFew) {
        for (usize k = 0; k < pieces_.size(); ++k) out.push_back(0);
        return;
    }
    struct Buffer {
        Value base;
        i64 lo, hi;
        u32 pieces;
        bool apart;
    };
    std::vector<Buffer> buffers;
    SmallVec<u32, 64> of;  // (each piece's buffer; ~0: none)
    u32 last = 0;          // (the piece before's: a buffer's pieces are written together)
    for (const Piece& p : pieces_) {
        const auto n = nat(p.range[1]);
        const PosMemo::Start at = start_of(p.range[0]);
        if (!n || *n > kFar || at.off < -kFar || at.off > kFar) {
            of.push_back(~u32(0));
            continue;
        }
        u32 b = last;
        if (b >= buffers.size() || buffers[b].base != at.base) {
            b = 0;
            while (b < buffers.size() && buffers[b].base != at.base) ++b;
        }
        if (b == buffers.size()) buffers.push_back({at.base, at.off, at.off + *n, 0, false});
        last = b;
        Buffer& f = buffers[b];
        f.lo = std::min(f.lo, at.off);
        f.hi = std::max(f.hi, at.off + *n);
        ++f.pieces;
        of.push_back(b);
    }
    for (Buffer& b : buffers) {
        if (b.pieces < kFew) continue;
        poll();
        b.apart = asks(make_range(b.base.nil() ? small(b.lo) : padd(b.base, small(b.lo)), small(b.hi - b.lo)));
    }
    for (u32 b : of) out.push_back(b != ~u32(0) && buffers[b].apart);
}

template <class Changes>
void MemState::survive(Piece p, Value range, Value also, Value value, bool names, bool off, const Changes& changes,
                       std::pmr::vector<Piece>& out) {
    const Facts* f = facts_;
    poll();
    // (rows: as they are, or ended)
    if (p.stride) {
        const auto n = nat(range[1]);
        const i64 len = nat(p.value[0]).value_or(p.stride);
        if (overlaps(p.range, range, f) == Tri::False ||
            (names && overlaps(as_names(p.range), as_names(range), f) == Tri::False) ||
            (n && (beside_rows(p.range[0], p.stride, len, range[0], *n, f) ||
                   (names && beside_rows(as_names(p.range[0]), p.stride, len, as_names(range[0]), *n, f)))))
            out.push_back(p);
        else if (why_on())
            lost_.add(p.range, p.value, range, Loss::Overlap);
        return;
    }
    // a piece that reads memory the write may change isn't what it was
    if (changes(p.range) || changes(p.value)) {
        const Piece was = p;
        if (names) p = Piece{as_names(p.range), as_names(p.value), p.read, p.below};
        off = off && p.range == was.range;
        if (!names || changes(p.range) || changes(p.value)) {
            if (why_on()) lost_.add(was.range, was.value, range, Loss::Reads);
            return;
        }
    }
    const Tri ov = off ? Tri::False : overlaps(p.range, range, f);
    // (r12: a position the bytes are below: the write at or past it - then
    // that position as it is past the write, where it reads what the write
    // may change: the free pointer's word, read into a name)
    bool past = false;
    if (!p.below.nil()) {
        // (it, as what the word it reads holds here: what the walk writes the
        // reads of that word as)
        Value known;
        if (p.below.is(Op::MEM, 1))
            if (const std::optional<Value> w = read_word(p.below[0]); w && !w->has_flags(F_MEM | F_MSIZE)) known = *w;
        past = ov == Tri::None && (word_le(p.below, range[0], f) == Tri::True ||
                                   (!known.nil() && word_le(known, names ? as_names(range[0]) : range[0], f) == Tri::True) ||
                                   (names && word_le(as_names(p.below), as_names(range[0]), f) == Tri::True));
        if (changes(p.below)) {
            if (!known.nil())
                p.below = known;
            else if (names)
                p.below = as_names(p.below);
            if (changes(p.below)) p.below = Value();
        }
    }
    if (ov == Tri::False || past || (ov == Tri::None && miss_facts_ && overlaps(p.range, range, miss_facts_) == Tri::False)) {
        out.push_back(p);
        return;
    }
    // (r12: with what else holds of the two places)
    const Facts* d = f;
    Facts both;
    if (ov == Tri::None && pair_facts_) {
        both = (*pair_facts_)(p.range, range);
        d = &both;
        if (overlaps(p.range, range, d) == Tri::False) {
            out.push_back(p);
            return;
        }
    }
    // (r8) A piece and a write, one at a place read through a word, the
    // other through the name that holds that word - `mem[mem[64]] = sel`
    // kept at mem[64] (the word has a floor: the write doesn't change
    // it), then `mem[_1 + 4] = x` where `_1 = mem[64]`: undecided as
    // they are, they compare once both are read with the words as their
    // names - the piece cut, or kept, there (what is left of it at the
    // name's place: the selector's 4 bytes, where the call reads them).
    // (r12: and with the names that are sums as their sums - those the
    // algebra knows meet too: how far one is from the other is a number
    // there)
    Value pr = p.range, wr = range;
    bool summed = false;
    for (const bool by_name : {true, false}) {
        if (by_name ? ov != Tri::None || !names : sums_.empty()) continue;
        const Value pn = by_name ? as_names(p.range) : as_sums(p.range), wn = by_name ? as_names(range) : as_sums(range);
        if ((pn == p.range && wn == range) || !is_range(pn) || !is_range(wn)) continue;
        const Tri on = overlaps(pn, wn, f);
        if (on == Tri::False) {
            out.push_back(p);
            return;
        }
        if (on == Tri::True) {
            pr = pn;
            wr = wn;
            summed = !by_name;
            break;
        }
    }
    if (contains(wr, pr, d) == Tri::True) {
        if (why_on() && value.nil()) lost_.add(p.range, p.value, range, Loss::Unknown);
        return;
    }
    if (why_on() && ov == Tri::None) lost_.add(p.range, p.value, range, Loss::Overlap);
    // what's left of it for sure
    for (Value r : untouched(pr, wr, d)) {
        if (r[1] == kZero) continue;
        const Value from = psub(r[0], pr[0]);
        auto v = slice(p.value, from, psub(range_end(r), pr[0]), d);
        // (at the place the piece was at, not at the sum its variable is: the
        // same place, that another path's piece is compared with - `_1 + 96`)
        if (v) out.push_back(Piece{summed ? make_range(padd(p.range[0], from), r[1]) : r, *v, p.read, p.below});
    }
}

void MemState::write(Value range, Value value) {
    if (range.nil() || !is_range(range)) {
        clear();
        return;
    }
    const Facts* f = facts_;
    // (the aliases: a read of memory the write may change, in its range, is
    // the name that holds what it read)
    const bool names = !aliases_.empty() || !same_.empty();
    if (names && reads_mem_in(range, range, f)) {
        const Value r2 = as_names(range);
        if (r2 != range && is_range(r2) && !reads_mem_in(r2, r2, f)) range = r2;
    }
    const Value len = range[1];
    if (is_empty(len, f) == Tri::True) return;  // no bytes: nothing changes
    // (r12: the place by the sums its variables are - `_9` the length still in
    // memory and 539: past that word, which bounds it)
    Value also = sums_.empty() ? range : as_sums(range);
    if (!is_range(also)) also = range;
    // whether the write may change what e reads of the memory: the floors, of its
    // place as it is and by those sums, and where they leave it open what else
    // holds of the two places (r12) - a word read from a struct past the `bytes`
    // copied in front of it, `mem[_15 + ceil32(n) + 160]`, and a write at a pointer
    // at least 288 past them: n was checked -, as for a piece and the write below.
    // Each place asked once.
    Memo<Value, u8> asked;
    const auto changes = [&](Value e) {
        return reads_mem_where(e, [&](Value at) {
            const Tri ov = overlaps(at, range, f);
            if (ov != Tri::None) return ov == Tri::True;
            if (also == range && !miss_facts_ && !pair_facts_) return true;
            bool ins = false;
            u8& r = asked.slot(at, &ins);
            if (ins) {
                r = !(also != range && overlaps(at, also, f) == Tri::False) && !(miss_facts_ && overlaps(at, range, miss_facts_) == Tri::False);
                if (r && pair_facts_) {
                    const Facts both = (*pair_facts_)(at, range);
                    r = overlaps(at, range, &both) != Tri::False;
                }
            }
            return r != 0;
        });
    };
    // a copy of memory: what's known of its source, read before the write
    if (!value.nil() && value.has_flags(F_MEM)) {
        if (value.is(Op::MEM, 1)) {
            if (auto r = read(value[0])) value = *r;
        } else if (value.is(Op::DATA)) {
            SmallVec<Value, 8> parts;
            bool changed = false;
            for (Value e : value.args()) {
                if (e.is(Op::MEM, 1))
                    if (auto r = read(e[0])) {
                        parts.push_back(*r);
                        changed = true;
                        continue;
                    }
                parts.push_back(e);
            }
            bool arr = false;
            for (Value e : parts) arr = arr || e.is(Op::ARR);
            if (changed && !arr) value = concat_f(parts.span(), f);
        }
    }
    // (the aliases: a read of memory the write may change, in its range or
    // value - evaluated before it - or a piece's, is the name that holds
    // what it read; the pieces kept as they are where they don't, so that
    // they compare with the ranges of the lines as they are)
    if (names && !value.nil() && changes(value)) value = as_names(value);
    std::pmr::vector<Piece> kept(pieces_.get_allocator());
    kept.reserve(pieces_.size() + 2);
    SmallVec<u8, 64> apart;
    apart_buffers(
        [&](Value all) {
            if (overlaps(all, range, f) == Tri::False) return true;
            if (miss_facts_ && overlaps(all, range, miss_facts_) == Tri::False) return true;
            if (!pair_facts_) return false;
            const Facts both = (*pair_facts_)(all, range);
            return overlaps(all, range, &both) == Tri::False;
        },
        apart);
    usize at = 0;
    for (const Piece& p : pieces_) survive(p, range, also, value, names, apart[at++] != 0, changes, kept);
    // (r12: the facts beside them, alike)
    if (!placed_.empty()) {
        std::pmr::vector<Piece> facts(placed_.get_allocator());
        for (const Piece& p : placed_) survive(p, range, also, value, names, false, changes, facts);
        placed_.swap(facts);
    }
    if (fresh_) {
        // (where a write was must be where it is now: a range that reads
        // memory this write may change leaves the constant it started at or
        // past; one that reads msize, nothing)
        for (Written& w : written_)
            if (names && changes(w.range)) w.range = as_names(w.range);
        place_unknown(changes);
    }
    if (fresh_) {
        if (range.has_flags(F_MSIZE))
            unfresh();
        else if (changes(range))
            note_low(least_start(range));
        else
            note_written(range);
    }
    // the sums and the aliases whose read the write may change
    for (Alias& a : sums_)
        if (names && changes(a.value)) a.value = as_names(a.value);
    std::erase_if(sums_, [&](const Alias& a) { return changes(a.value); });
    if (names) std::erase_if(aliases_, [&](const Alias& a) { return changes(a.value); });
    // the write itself, when its value and range stand for its bytes later
    if (!value.nil() && !value.has_flags(F_MSIZE) && !range.has_flags(F_MSIZE) && !changes(value) && !changes(range)) {
        bool ok = true;
        if (is_bytes(value)) {
            auto w = width_of(value);
            ok = w && same_int(*w, len);
        }
        if (ok) kept.push_back(Piece{range, sized(len, value)});
    } else if (!value.nil() && value.is(Op::DATA) && !value.has_flags(F_MSIZE) && !range.has_flags(F_MSIZE) &&
               !changes(range)) {
        // (a concatenation some of whose parts read bytes the write changes -
        // a word copied over the bytes it is read from, abi.encode's 4 bytes
        // a word ahead: the constants among the parts are their bytes still,
        // each where it is written - from its first byte not zero to its
        // last: zeroes known around bytes not known would cut a read of the
        // word they share in two)
        SmallVec<Piece, 4> parts;
        u64 off = 0;
        bool whole = true;
        for (Value e : value.args()) {
            const auto w = width_u64(e);
            if (!w || *w > (u64(1) << 40)) {
                whole = false;
                break;
            }
            if (*w && *w <= 32 && e.is(Op::SIZED, 2) && e[1].is_int()) {
                u8 b[32];
                Word256::from_value(e[1]).to_be(b);
                const u8* bytes = b + (32 - *w);
                u64 lo = 0, hi = *w;
                while (lo < hi && bytes[lo] == 0) ++lo;
                while (hi > lo && bytes[hi - 1] == 0) --hi;
                if (lo < hi)
                    if (auto v = slice(e, small(i64(lo)), small(i64(hi)), f))
                        parts.push_back(Piece{make_range(padd(range[0], small(i64(off + lo))), small(i64(hi - lo))), *v});
            }
            off += *w;
        }
        if (whole && same_int(small(i64(off)), len))
            for (const Piece& p : parts) kept.push_back(p);
    }
    pieces_.swap(kept);
}

bool MemState::holds(Value range, Value value, bool* read) const {
    if (range.nil() || !is_range(range) || value.nil() || value.has_flags(F_MSIZE) || range.has_flags(F_MSIZE)) return false;
    for (const Piece& p : pieces_)
        if (p.range == range) {
            if (read) *read = p.read;
            return p.value == sized(range[1], value);
        }
    return false;
}

void MemState::note_read(Value range) {
    if (!range.nil() && is_range(range))
        // (a piece of that very range: it alone - the pieces are disjoint)
        for (Piece& p : pieces_)
            if (p.range == range) {
                p.read = true;
                return;
            }
    const bool anywhere = range.nil() || !is_range(range);
    for (Piece& p : pieces_) {
        if (p.read) continue;
        poll();
        if (anywhere || overlaps(p.range, range, facts_) != Tri::False) p.read = true;
    }
}

void MemState::clear() noexcept {
    if (why_on())
        for (const Piece& p : pieces_) lost_.add(p.range, p.value, Value(), Loss::Clear);
    if (why_on())
        for (const Piece& p : placed_) lost_.add(p.range, p.value, Value(), Loss::Clear);
    pieces_.clear();
    placed_.clear();
    aliases_.clear();
    slots_.clear();
    sums_.clear();
    same_.clear();
    unfresh();
}

Value MemState::alias_of(Value range) const noexcept {
    for (const Alias& a : aliases_)
        if (a.value[0] == range) return a.name;
    return Value();
}

Value MemState::held(Value range, Value name) { return sized(range[1], name); }

void MemState::forget_flags(u8 content_flags) {
    // (a piece whose bytes a name holds: that name - forget_if)
    const auto changed = [&](Value v) { return v.has_flags(content_flags); };
    forget_pieces(pieces_, changed);
    forget_pieces(placed_, changed);
    std::erase_if(aliases_, [&](const Alias& a) { return a.value.has_flags(content_flags); });
    std::erase_if(slots_, [&](const Alias& a) { return a.name.has_flags(content_flags) || a.value.has_flags(content_flags); });
    std::erase_if(sums_, [&](const Alias& a) { return a.name.has_flags(content_flags) || a.value.has_flags(content_flags); });
    std::erase_if(same_, [&](const Same& x) { return x.older.has_flags(content_flags) || x.newer.has_flags(content_flags); });
    place_unknown([&](Value w) { return w.has_flags(content_flags); });
}

void MemState::forget_name(Value name) {
    // (r10) a name that holds what it held (same_) takes its place in what
    // is known: the same value, still
    if (!same_.empty()) {
        Value before, after;  // (before == name == after)
        for (const Same& x : same_) {
            if (x.older == name) after = x.newer;
            if (x.newer == name) before = x.older;
        }
        const Value other = !after.nil() ? after : before;
        if (!other.nil() && other != name) replace(name, other);
        std::erase_if(same_, [&](const Same& x) { return x.older == name || x.newer == name; });
        if (!before.nil() && !after.nil() && before != after) same_.push_back(Same{before, after});
    }
    for (auto* pieces : {&pieces_, &placed_}) {
        if (why_on())
            for (const Piece& p : *pieces)
                if (mentions(p.range, name) || mentions(p.value, name)) lost_.add(p.range, p.value, name, Loss::Name);
        std::erase_if(*pieces, [&](const Piece& p) { return mentions(p.range, name) || mentions(p.value, name); });
    }
    for (Piece& p : placed_)
        if (!p.below.nil() && mentions(p.below, name)) p.below = Value();
    std::erase_if(aliases_, [&](const Alias& a) { return a.name == name || mentions(a.value, name); });
    std::erase_if(slots_, [&](const Alias& a) { return a.name == name || mentions(a.value, name); });
    std::erase_if(sums_, [&](const Alias& a) { return a.name == name || mentions(a.value, name); });
    place_unknown([&](Value w) { return mentions(w, name); });
}

std::optional<Value> MemState::read(Value range, bool* undecided, const Facts* facts) const {
    std::optional<Value> got = read_as(range, undecided, facts);
    if (!is_range(range) || (got && !got->has_flags(F_MEM))) return got;
    // (the same place through the aliases: the words as their names, the
    // names as their words - what reads no memory, or what the range as it
    // is didn't find)
    if (!aliases_.empty() || !same_.empty())
        for (const bool names : {true, false}) {
            const Value r2 = names ? as_names(range) : as_reads(range);
            if (r2 == range || !is_range(r2)) continue;
            bool u2 = false;
            const std::optional<Value> again = read_as(r2, &u2, facts);
            if (again && !again->has_flags(F_MEM)) return again;
        }
    return got;
}

void MemState::place(Value range, Value bytes, Value below, i64 stride) {
    if (!is_range(range) || range.has_flags(F_MSIZE) || bytes.nil() || bytes.has_flags(F_MSIZE)) return;
    // (rows: made of no memory, their bytes a word's or fewer)
    if (stride && (range.has_flags(F_MEM) || bytes.has_flags(F_MEM) || !bytes.is(Op::SIZED, 2) || !nat(bytes[0]))) return;
    for (Piece& p : placed_)
        if (p.range == range && p.stride == stride) {
            p = Piece{range, bytes, false, below, stride};
            return;
        }
    if (placed_.size() >= kMaxPlaced) placed_.erase(placed_.begin());
    placed_.push_back(Piece{range, bytes, false, below, stride});
}

std::optional<Value> MemState::read_placed(Value range, const Facts* facts) const {
    if (placed_.empty() || !is_range(range)) return std::nullopt;
    const Facts* f = facts ? facts : facts_;
    for (const Piece& p : placed_)
        if (p.range == range && !p.stride) return p.value;
    const Value end = range_end(range);
    for (const Piece& p : placed_) {
        poll();
        if (p.stride || contains(p.range, range, f) != Tri::True) continue;
        const Value at = psub(range[0], p.range[0]);
        if (auto v = slice(p.value, at, padd(at, range[1]), f)) return v;
    }
    // (one after the other, from its start: a length's word, then its bytes
    // - not a word across two of them, `mem[p + 4]` the length's low bytes
    // and the data's first four: the code's own number, read where it is)
    if (const auto n = nat(range[1]); n && *n <= 32) return std::nullopt;
    SmallVec<Value, 8> out;
    SmallVec<u32, 8> used;
    Value pos = range[0];
    while (out.size() < 16) {
        bool more = false;
        for (u32 k = 0; k < placed_.size() && !more; ++k) {
            const Piece& p = placed_[k];
            if (p.stride || std::find(used.begin(), used.end(), k) != used.end()) continue;
            const Value at = psub(pos, p.range[0]);
            if (!nat(at) || pos_le(at, p.range[1], f) != Tri::True) continue;
            const auto hi = pos_min(range_end(p.range), end, f);
            if (!hi) continue;
            auto v = slice(p.value, at, psub(*hi, p.range[0]), f);
            if (!v) continue;
            out.push_back(*v);
            used.push_back(k);
            pos = *hi;
            more = true;
        }
        if (!more) return std::nullopt;
        if (pos == end || pos_le(end, pos, f) == Tri::True) return concat_f(out.span(), f);
    }
    return std::nullopt;
}

namespace {

// the slot whose word but its low byte the 32 bytes v are: `stor[k] & ~0xff`
Value short_string(Value v) {
    if (!v.has_flags(F_STORAGE)) return Value();
    const auto w = as_word(v);
    if (!w) return Value();
    const auto read = [](Value r, i64 size, i64 off) {
        return r.is(Op::STORAGE, 3) && r[0] == small(size) && r[1] == small(off) && !r[2].is(Op::LENGTH) ? r[2] : Value();
    };
    if (w->is(Op::MUL, 2) && (*w)[0] == small(256)) return read((*w)[1], 248, 8);
    if (w->is(Op::MASK_SHL, 4) && (*w)[0] == small(248) && (*w)[1] == small(8) && (*w)[2] == kZero) return read((*w)[3], 256, 0);
    return Value();
}

// v is the words at keccak(k), one or more
bool long_string(Value v, Value k) {
    if (!v.is(Op::STORAGE_RANGE, 2)) return false;
    if (v[0] == mk(Op::SHA3, mk(Op::SIZED, small(32), k))) return true;
    if (!v[0].is_int() || !k.is_int()) return false;
    // (a slot that is a number: its hash computed by the compiler)
    std::vector<u8> bytes;
    return const_bytes(mk(Op::SIZED, small(32), k), bytes) && exec::keccak256(bytes).to_value() == v[0];
}

}  // namespace

Value MemState::string_bytes(const Piece& p, Value n, const Facts* f) const {
    if (n.is_int() || !p.value.has_flags(F_STORAGE)) return Value();
    // (the length as it is read, and as the variable that holds it)
    Value len = n;
    for (const Alias& a : slots_)
        if (a.name == n) len = a.value;
    if (!len.is(Op::STORAGE, 3) || len[0] != small(256) || len[1] != kZero || !len[2].is(Op::LENGTH, 1)) return Value();
    const Value key = len[2][0], k = key.is(Op::LOC, 1) ? key[0] : key;
    const Value forms[2] = {n, n == len ? slots_held(len) : len};
    const auto asked = [&](auto&& what) { return what(forms[0]) || (forms[1] != forms[0] && what(forms[1])); };
    // (by a test of the slot's low bit too, which the code checked with the
    // length: `stor[k] & 1 == (n < 32)`, the encoding no string has, reverts)
    const auto by_bit = [&](bool set) {
        const Value bit = mk(Op::STORAGE, small(1), kZero, k);
        if (alg::eval_bool(bit, f) != tri(set)) return false;
        return asked([&](Value x) { return alg::eval_bool(alg::cmp(Op::EQ, bit, alg::cmp(Op::LT, x, small(32))), f) == Tri::False; });
    };
    if (short_string(p.value) == k) {
        if (!asked([&](Value x) { return pos_le(x, small(31), f) == Tri::True; }) && !by_bit(false)) return Value();
    } else if (long_string(p.value, k)) {
        if (!asked([&](Value x) { return pos_le(small(32), x, f) == Tri::True; }) && !by_bit(true)) return Value();
        // (32 * ((n - 1) / 32 + 1) bytes, n not 0; or as many as something says)
        const auto covered = [&](Value x) {
            return p.range[1] == alg::add(small(32), alg::mask(251, 5, 0, alg::add(x, small(-1)))) || pos_le(x, p.range[1], f) == Tri::True;
        };
        if (!asked(covered)) return Value();
    } else {
        return Value();
    }
    return mk(Op::SALL, mk(Op::SR, key));
}

std::optional<Value> MemState::read_as(Value range, bool* undecided, const Facts* facts) const {
    if (!is_range(range)) return std::nullopt;
    const Facts* f = facts ? facts : facts_;
    const Value sr = range[0], len = range[1];
    if (is_empty(len, f) == Tri::True) return mk(Op::DATA, std::span<const Value>{});
    // a piece of that very range: it (the pieces are disjoint)
    for (const Piece& p : pieces_)
        if (p.range == range) return p.value;
    if (kStorageStrings && !len.is_int())
        for (const Piece& p : pieces_)
            if (p.range[0] == sr)
                if (const Value v = string_bytes(p, len, f); !v.nil()) return v;
    const Value er = range_end(range);
    // the pieces it meets for sure, where: [a, b) from the read's start
    struct Part {
        Value a, b, value;
    };
    SmallVec<Part, 8> parts;
    // (the read with the words the aliases name as their names, with the sums'
    // names as the sums: made once)
    Value rn, rs;
    SmallVec<u8, 64> apart;
    apart_buffers([&](Value all) { return overlaps(all, range, f) == Tri::False; }, apart);
    // (r12: those that may have no bytes last: one of these, its place among
    // the others open, takes the place of none that has bytes for sure)
    SmallVec<const Piece*, 32> order;
    for (const bool counted : {true, false}) {
        usize nth = 0;
        for (const Piece& p : pieces_)
            if (!apart[nth++] && p.range[1].is_int() == counted) order.push_back(&p);
    }
    for (const Piece* const q : order) {
        const Piece& p = *q;
        poll();
        const Tri ov = overlaps(p.range, range, f);
        if (ov == Tri::False) continue;
        // (r10) A piece and a read, one placed through a word, the other
        // through the name that holds it - a piece at `mem[64] + 36`, a read
        // at `_2 + 32`, `_2 = mem[64]`: undecided as they are, they compare
        // once both are read with the words as their names, as a write and a
        // piece do (write); the piece left out, or placed, there.
        // (r12: likewise with the names that are sums as their sums, where
        // the algebra knows they meet as well)
        Value pr = p.range, s0 = sr, e0 = er;
        bool apart = false;
        for (const bool by_name : {true, false}) {
            if (by_name ? ov != Tri::None || (aliases_.empty() && same_.empty()) : sums_.empty()) continue;
            Value& r2 = by_name ? rn : rs;
            if (r2.nil()) r2 = by_name ? as_names(range) : as_sums(range);
            const Value pn = by_name ? as_names(p.range) : as_sums(p.range);
            if ((pn == p.range && r2 == range) || !is_range(pn) || !is_range(r2)) continue;
            // (one range by two spellings, as many bytes as something says)
            if (pn == r2) return p.value;
            const Tri on = overlaps(pn, r2, f);
            apart = on == Tri::False;
            if (on == Tri::True) {
                pr = pn;
                s0 = r2[0];
                e0 = range_end(r2);
            }
            if (on != Tri::None) break;
        }
        if (apart) continue;
        const Value sp = pr[0], ep = range_end(pr);
        // (where the piece's bound and the read's are the same place - the
        // facts make them equal - the read's: its width stays the one it
        // has, a word's 32 where a copy of a length the path fixed ends)
        std::optional<Value> lo, hi;
        const auto lp = near_len(pr[1]), lr = near_len(len);
        const auto d = lp && lr ? apart_by(sp, s0) : std::nullopt;
        if (d) {
            // (r12: a constant apart: they overlap)
            lo = *d >= 0 ? s0 : sp;
            hi = *d + *lr <= *lp ? e0 : ep;
        } else {
            lo = pos_max(sp, s0, f);
            hi = pos_min(e0, ep, f);
        }
        if (!lo || !hi || (!d && pos_le(*lo, *hi, f) != Tri::True)) {
            if (undecided) *undecided = true;
            continue;
        }
        auto v = slice(p.value, psub(*lo, sp), psub(*hi, sp), f);
        if (!v) {
            if (undecided) *undecided = true;
            continue;
        }
        Part part{psub(*lo, s0), psub(*hi, s0), *v};
        // in order (the pieces are disjoint: where it goes, when decided)
        usize at = 0;
        bool placed = true;
        while (at < parts.size()) {
            if (pos_le(parts[at].b, part.a, f) == Tri::True) {
                ++at;
                continue;
            }
            if (pos_le(part.b, parts[at].a, f) != Tri::True) placed = false;
            break;
        }
        if (!placed) {
            if (undecided) *undecided = true;
            continue;
        }
        parts.push_back(part);
        for (usize k = parts.size() - 1; k > at; --k) parts[k] = parts[k - 1];
        parts[at] = part;
    }
    // the bytes between them: zeroes of fresh memory, or memory as it is here
    bool known = !parts.empty();
    auto gap = [&](Value a, Value b, SmallVec<Value, 8>& out) {
        if (a == b) return;
        if (pos_le(b, a, f) == Tri::True) return;
        const Value start = padd(sr, a), glen = psub(b, a);
        if (fresh_) {
            auto n = nat(glen);
            if (n && *n <= i64(limits::MAX_ZEROES_SIZE)) {
                if (untouched_since_start(make_range(start, glen))) {
                    known = true;
                    out.push_back(mk(Op::SIZED, glen, kZero));
                    return;
                }
            }
        }
        // (r12: the facts beside the pieces - not a part of a word)
        const Value hole = make_range(start, glen);
        if (const auto n = nat(range[1]); !placed_.empty() && (parts.empty() || !n || *n > 32))
            if (const std::optional<Value> fact = read_placed(hole, f); fact && !fact->has_flags(F_MEM)) {
                known = true;
                out.push_back(*fact);
                return;
            }
        out.push_back(mk(Op::MEM, hole));
    };
    // (r8) A piece that is itself a read of memory elsewhere - a word copied
    // into the buffer, as the read or the variable set to it (read_names_:
    // a name the trace set to a read of memory nothing knew) - with bytes
    // not known on both sides is read with them, as the buffer's own bytes:
    // one read of memory, `mem[p + 128 len n]`, where the three would say no
    // more of what the buffer holds (`mem[p + 128 len 32 * k], mem[q], mem[p
    // + 32 * k + 160 len ...]`). Not the word that counts the bytes after
    // it - their length is written with it: an array's length before its
    // elements (`_18, mem[q len 32 * _18]`), the form a return or a call's
    // data is decoded by.
    {
        auto raw = [&](Value a, Value b) {
            SmallVec<Value, 8> t;
            const bool k0 = known;
            gap(a, b, t);
            known = k0;
            return t.size() == 1 && t[0].is(Op::MEM, 1);
        };
        usize n = 0;
        for (usize k = 0; k < parts.size(); ++k) {
            const Part p = parts[k];
            // (a read of memory, or the name set to one - an alias: the
            // variable of a word read elsewhere, nothing known of it)
            const Value pv = p.value.is(Op::SIZED, 2) ? p.value[1] : p.value;
            const bool read = pv.is(Op::MEM, 1) || (pv.is_name() && std::find(read_names_.begin(), read_names_.end(), pv) !=
                                                                         read_names_.end());
            const Value next = k + 1 < parts.size() ? parts[k + 1].a : len;
            if (read && raw(n ? parts[n - 1].b : kZero, p.a) && raw(p.b, next) && !mentions(psub(next, p.b), pv)) continue;
            parts[n++] = p;
        }
        if (n != parts.size()) {
            while (parts.size() > n) parts.pop_back();
            known = n != 0;
        }
    }
    SmallVec<Value, 8> out;
    Value pos = kZero;
    for (const Part& p : parts) {
        gap(pos, p.a, out);
        out.push_back(p.value);
        pos = p.b;
    }
    gap(pos, len, out);
    if (!known) return std::nullopt;
    return concat_f(out.span(), f);
}

namespace {

// (r12) The n bytes of the calldata at q as a number, n < 32, where a word of
// the arguments ends with them (q + n is 4 and a multiple of 32 past where the
// data the offsets lead to starts: q a constant and small words): that word's low
// n bytes, `cd[p + 36] == uint32(cd[p + 36])`, an ABI decoder's check of a
// value's type read from the copy it made of the calldata - not the first bytes of
// a word 28 further, `cd[p + 64] >> 224`. The same number: q - 32 + n is no
// less than 0 and q doesn't wrap.
std::optional<Value> low_bytes(Value b, const Facts* f) {
    if (!b.is(Op::CALLDATA_BYTES, 2) || !b[0].is(Op::ADD)) return std::nullopt;
    const auto n = nat(b[1]), c = nat(alg::linear(b[0]).constant);
    if (!n || *n == 0 || *n >= 32 || !c || (*c + *n) % 32 != 4 || !offset_ok(b[0], b[1], f)) return std::nullopt;
    if (alg::range(b[0], Top::Memory, f).lo < EvmInt(32 - *n)) return std::nullopt;
    return alg::mask(8 * *n, 0, 0, mk(Op::CALLDATALOAD, psub(b[0], small(32 - *n))));
}

}  // namespace

std::optional<Value> MemState::read_word(Value range, bool* undecided, const Facts* facts) const {
    auto b = read(range, undecided, facts);
    if (!b) return std::nullopt;
    if (const auto w = low_bytes(*b, facts ? facts : facts_)) return w;
    return as_word(*b);
}

namespace {

// a piece of one word at a constant address: the address and the word
std::optional<std::pair<i64, Value>> word_piece(const MemState::Piece& p) {
    if (!p.range[0].is_small() || p.range[0].small_val() < 0 || p.range[1] != small(32)) return std::nullopt;
    if (p.value.is(Op::SIZED, 2) && p.value[0] == small(32) && !is_bytes(p.value[1]))
        return std::pair{p.range[0].small_val(), p.value[1]};
    auto w = as_word(p.value);
    if (!w) return std::nullopt;
    return std::pair{p.range[0].small_val(), *w};
}

}  // namespace

void MemState::meet(const MemState& other, const std::function<const alg::Facts&(bool ours)>& path) {
    if (&other == this) return;
    // (the pieces each path has where a word at a constant address points
    // plus the same constant, the word different on the two paths: after
    // the join the same bytes are where the word points plus the constant,
    // whichever path ran - the selector and the head of a call's data
    // written at the free word's value in each branch)
    SmallVec<Piece, 8> moved;
    if (!pieces_.empty() && !other.pieces_.empty()) {
        for (const Piece& wp : pieces_) {
            const auto w = word_piece(wp);
            if (!w) continue;
            Value theirs_word;
            for (const Piece& wq : other.pieces_)
                if (const auto u = word_piece(wq); u && u->first == w->first) theirs_word = u->second;
            if (theirs_word.nil() || theirs_word == w->second) continue;
            MemoSet<Key3> theirs;
            for (const Piece& q : other.pieces_) {
                if (q.range[0].is_small()) continue;
                const Value d = psub(q.range[0], theirs_word);
                if (d.is_small()) theirs.add(Key3{d.raw(), q.range[1].raw(), q.value.raw()});
            }
            const Value word = mk(Op::MEM, make_range(small(w->first), small(32)));
            for (const Piece& p : pieces_) {
                if (p.range[0].is_small()) continue;
                const Value d = psub(p.range[0], w->second);
                if (!d.is_small() || !theirs.contains(Key3{d.raw(), p.range[1].raw(), p.value.raw()})) continue;
                const Value r = make_range(padd(word, d), p.range[1]);
                bool dup = false;
                for (const Piece& m : moved) dup = dup || m.range == r;
                if (!dup) moved.push_back(Piece{r, p.value});
            }
        }
    }
    MemoSet<Key2> theirs;
    for (const Piece& p : other.pieces_) theirs.add(Key2{p.range.raw(), p.value.raw()});
    // (a piece of ours the other path hasn't whole: the bytes it shares with
    // one of the other's, both at constant places, when they are the same
    // constant bytes there - a word cut on one path by a write beside it:
    // zeroes written at [52, 84), [32, 64) written again on one path only,
    // [64, 84) known zero on both; the pieces of each path disjoint, so are
    // these. Not the bytes of a value: a word known in part reads as an
    // expression of memory no variable names - a pointer read whole, unknown,
    // is named where it's read, and what is written at it is known there)
    std::pmr::vector<Piece> shared(pieces_.get_allocator());
    usize pairs = 0;
    for (const Piece& p : pieces_) {
        if (theirs.contains(Key2{p.range.raw(), p.value.raw()})) continue;
        const auto ps = nat(p.range[0]), pn = nat(p.range[1]);
        if (!ps || !pn) continue;
        for (const Piece& q : other.pieces_) {
            const auto qs = nat(q.range[0]), qn = nat(q.range[1]);
            if (!qs || !qn) continue;
            if (++pairs > kMaxMeetPairs) break;
            const i64 lo = std::max(*ps, *qs), hi = std::min(*ps + *pn, *qs + *qn);
            if (lo >= hi) continue;
            const auto a = slice(p.value, small(lo - *ps), small(hi - *ps), facts_);
            const auto b = slice(q.value, small(lo - *qs), small(hi - *qs), facts_);
            const bool constant = a && (a->is_bytes() || (a->is(Op::SIZED, 2) && (*a)[1].is_int()));
            if (constant && b && *a == *b) shared.push_back(Piece{make_range(small(lo), small(hi - lo)), *a});
        }
    }
    // (a word both paths hold in a name - the same alias on each: the name
    // was set to what the word reads, neither changed since - which one path
    // reads as that name already: that name after the join, whichever value
    // the other knew - mem[160] = stor[k] read into _10, the slot stored on
    // one path only: there the word is _10, on the other still stor[k],
    // which is _10 too. Not a word each path wrote with values of its own:
    // the free pointer moved on each, set into one merge variable, stays
    // what the paths' pieces make of it)
    SmallVec<Piece, 4> named;
    for (const Alias& a : aliases_) {
        bool both = false;
        for (const Alias& b : other.aliases_) both = both || (a.name == b.name && a.value == b.value);
        const Value r = a.value[0];
        if (!both) continue;
        const Value h = held(r, a.name);
        bool as_name = false;
        for (const Piece& p : pieces_) as_name = as_name || (p.range == r && p.value == h);
        for (const Piece& q : other.pieces_) as_name = as_name || (q.range == r && q.value == h);
        if (as_name) named.push_back(Piece{r, h});
    }
    if (why_on()) {
        // (what each path knew that the other didn't, or knew otherwise)
        lost_.join(other.lost_);
        auto note = [&](std::span<const Piece> a, std::span<const Piece> b, bool twice) {
            for (const Piece& p : a) {
                const Piece* q = nullptr;
                for (const Piece& x : b)
                    if (x.range == p.range) q = &x;
                if (!q)
                    lost_.add(p.range, p.value, Value(), Loss::JoinPath);
                else if (twice && q->value != p.value)
                    lost_.add(p.range, p.value, q->value, Loss::JoinValues);
            }
        };
        note(pieces(), other.pieces(), true);
        note(other.pieces(), pieces(), false);
    }
    // (r12) A piece of one path, of a length that is no number, whose bytes
    // the other path holds too in pieces of its own: the bytes copied from a
    // string with the zeroes that fill its last word, and on the other path
    // its bytes, then a word of zeroes written past them - an encoder's `if
    // ceil32(n) > n: mem[p + n] = 0`. Both hold it: the piece stays, in the
    // place of those within it.
    SmallVec<Piece, 4> alike;
    struct End {
        Piece piece, of;  // (the bytes, and the other path's piece they end)
    };
    SmallVec<End, 4> ends;
    {
        MemoSet<Key2> mine;
        for (const Piece& p : pieces_) mine.add(Key2{p.range.raw(), p.value.raw()});
        u32 asked = 0;
        auto held_by = [&](const MemState& a, const MemState& b, const MemoSet<Key2>& known) {
            for (const Piece& p : a.pieces_) {
                if (p.range[1].is_int() || known.contains(Key2{p.range.raw(), p.value.raw()})) continue;
                if (++asked > kMaxAlike) return;
                // (each state with what holds on its own path)
                const std::optional<Value> v = b.read_as(p.range, nullptr, nullptr);
                if (!v || *v != p.value) continue;
                Piece c = p;
                for (const Piece& q : b.pieces_) c.read = c.read || (q.read && overlaps(q.range, p.range, b.facts_) != Tri::False);
                alike.push_back(c);
            }
        };
        held_by(*this, other, theirs);
        held_by(other, *this, mine);
        // The zeroes one path wrote over the end of a piece the other path
        // still holds whole, where these are no bytes on that other path: the
        // same encoder's zeroes past a string's n bytes, what its source had
        // past them unknown - the path that wrote none is the one where
        // ceil32(n) is n. The ceil32(n) - n bytes at p + n are zeroes after
        // the join, whichever path came to it.
        auto ended_by = [&](const MemState& a, const MemState& b, const MemoSet<Key2>& known, const MemoSet<Key2>& ours) {
            for (const Piece& p : a.pieces_) {
                if (!(p.value.is(Op::SIZED, 2) && p.value[1] == kZero) || p.range[0].is_int() ||
                    known.contains(Key2{p.range.raw(), p.value.raw()}))
                    continue;
                for (const Piece& q : b.pieces_) {
                    if (q.range[1].is_int() || ours.contains(Key2{q.range.raw(), q.value.raw()})) continue;
                    // (q's bytes from p's first on: some of p's on p's path,
                    // none on the other)
                    const Value n = psub(range_end(q.range), p.range[0]);
                    if (n.is_int() || pos_le(kZero, n, a.facts_) != Tri::True || pos_le(n, p.range[1], a.facts_) != Tri::True) continue;
                    if (++asked > kMaxAlike) return;
                    const alg::Facts& there = path(&b == this);
                    if (pos_le(kZero, n, &there) != Tri::True || !none_of(n, &there)) continue;
                    ends.push_back({Piece{make_range(p.range[0], n), sized(n, kZero)}, q});
                    ends.back().piece.read = p.read || q.read;
                    break;
                }
            }
        };
        if (path) {
            ended_by(*this, other, theirs, mine);
            ended_by(other, *this, mine, theirs);
        }
    }
    // (r12) A string of the storage copied to memory by the two arms of a test
    // of its length, as the form it is kept in: the slot's word but its low
    // byte, or the words at the slot's hash. Its bytes past the join, whichever
    // arm ran.
    //
    // And the bytes one path wrote, as many as the other's facts say none are:
    // `if n: mem[p len n] = ...`, n 0 on the path around it. There the range has
    // no byte, and the value - n bytes wide, its width what n is on that path
    // too - none either.
    const auto none_there = [&](const MemState& s, const Piece& x) {
        const Value n = x.range[1];
        if (!kStorageStrings || !path || x.stride || n.is_int()) return false;
        if (const auto w = width_of(x.value); !w || !(same_int(*w, n) || s.slots_held(*w) == n)) return false;
        const Facts& there = path(&s == this);
        for (Value m : {n, s.slots_held(n)})
            if (pos_le(kZero, m, &there) == Tri::True && none_of(m, &there)) return true;
        return false;
    };
    SmallVec<Piece, 4> strings;
    if (path && kStorageStrings)
        for (const bool ours : {true, false}) {
            const MemState &a = ours ? *this : other, &b = ours ? other : *this;
            u32 asked = 0;
            for (const Piece& p : a.pieces_) {
                if (!p.range[1].is_int() && ++asked <= kMaxAlike && none_there(b, p)) strings.push_back(Piece{p.range, p.value});
                if (p.range[1] != small(32) || (ours && theirs.contains(Key2{p.range.raw(), p.value.raw()}))) continue;
                const Value k = short_string(p.value);
                if (k.nil()) continue;
                const Value len = string_length(k), held = a.slots_held(len);
                for (Value n : {len, held}) {
                    if (n == held && (held == len || b.slots_held(len) != held)) continue;
                    const Value r = make_range(p.range[0], n);
                    const auto x = a.read_as(r, nullptr, &path(ours)), y = b.read_as(r, nullptr, &path(!ours));
                    if (x && y && *x == *y && x->is(Op::SALL, 1)) strings.push_back(Piece{r, *x});
                }
            }
        }
    // (r12: the facts both paths know, as a fact or by their pieces)
    if (!placed_.empty() || !other.placed_.empty()) {
        auto knows = [](const MemState& s, const Piece& x) {
            for (auto* pieces : {&s.placed_, &s.pieces_})
                for (const Piece& p : *pieces)
                    if (p.range == x.range && p.value == x.value && p.stride == x.stride) return true;
            if (x.stride) return false;
            const std::optional<Value> got = s.read(x.range);
            return got && *got == x.value;
        };
        std::pmr::vector<Piece> facts(placed_.get_allocator());
        // (what each says its bytes are below: where both say it)
        auto both = [&](Piece p, const MemState& s) {
            bool same = false;
            for (const Piece& q : s.placed_) same = same || (q.range == p.range && q.below == p.below);
            if (!same) p.below = Value();
            facts.push_back(p);
        };
        for (const Piece& p : placed_)
            if (knows(other, p))
                both(p, other);
            else if (none_there(other, p))
                facts.push_back(p);
            else if (why_on())
                lost_.add(p.range, p.value, Value(), Loss::JoinPath);
        for (const Piece& p : other.placed_) {
            bool dup = false;
            for (const Piece& q : placed_) dup = dup || (q.range == p.range && q.stride == p.stride);
            if (!dup && knows(*this, p))
                both(p, *this);
            else if (!dup && none_there(*this, p))
                facts.push_back(p);
            else if (!dup && why_on())
                lost_.add(p.range, p.value, Value(), Loss::JoinPath);
        }
        while (facts.size() > kMaxPlaced) facts.erase(facts.begin());
        placed_.swap(facts);
    }
    for (const Piece& s : strings) place(s.range, s.value);
    std::erase_if(pieces_, [&](const Piece& p) { return !theirs.contains(Key2{p.range.raw(), p.value.raw()}); });
    for (const Piece& c : alike) {
        const auto within = [&](const Piece& p) {
            return contains(c.range, p.range, facts_) == Tri::True && contains(c.range, p.range, other.facts_) == Tri::True;
        };
        const auto misses = [&](const Piece& p) {
            return overlaps(p.range, c.range, facts_) == Tri::False && overlaps(p.range, c.range, other.facts_) == Tri::False;
        };
        bool apart = true;
        for (const Piece& p : pieces_) apart = apart && (within(p) || misses(p));
        if (!apart) continue;
        std::erase_if(pieces_, within);
        pieces_.push_back(c);
    }
    // (within the piece of its own path that was apart from its others, and no
    // bytes on the other path: apart from what both kept, but for the piece
    // it ends)
    for (const auto& [e, q] : ends) {
        bool apart = true;
        for (const Piece& p : pieces_) apart = apart && !(p.range == q.range && p.value == q.value) && p.range[0] != e.range[0];
        if (apart) pieces_.push_back(e);
    }
    // (read on either path)
    {
        MemoSet<Key2> read;
        bool any = false;
        for (const Piece& q : other.pieces_)
            if (q.read) {
                read.add(Key2{q.range.raw(), q.value.raw()});
                any = true;
            }
        if (any)
            for (Piece& p : pieces_)
                if (!p.read && read.contains(Key2{p.range.raw(), p.value.raw()})) p.read = true;
    }
    for (const Piece& m : moved) {
        bool dup = false;
        for (const Piece& p : pieces_) dup = dup || p.range == m.range;
        if (!dup) pieces_.push_back(m);
    }
    for (const Piece& p : shared) pieces_.push_back(p);
    for (const Piece& n : named) {
        bool apart = true;
        for (const Piece& p : pieces_) apart = apart && overlaps(p.range, n.range, facts_) == Tri::False;
        if (apart) pieces_.push_back(n);
    }
    const auto kept_by = [](const std::pmr::vector<Alias>& theirs) {
        return [&theirs](const Alias& a) {
            for (const Alias& b : theirs)
                if (a.name == b.name && a.value == b.value) return false;
            return true;
        };
    };
    std::erase_if(aliases_, kept_by(other.aliases_));
    std::erase_if(slots_, kept_by(other.slots_));
    std::erase_if(sums_, kept_by(other.sums_));
    std::erase_if(same_, [&](const Same& x) {
        for (const Same& y : other.same_)
            if (x.older == y.older && x.newer == y.newer) return false;
        return true;
    });
    if (!(fresh_ && other.fresh_)) {
        unfresh();
        return;
    }
    // written on either path
    for (const Span& sp : other.spans_) note_written(make_range(small(i64(sp.lo)), small(i64(sp.hi - sp.lo))));
    Memo<Value, u32> mine;
    for (usize k = 0; k < written_.size(); ++k) mine.put(written_[k].range, u32(k));
    for (const Written& w : other.written_) {
        if (const u32* k = mine.find(w.range))
            written_[*k].lo = std::min(written_[*k].lo, w.lo);
        else if (written_.size() < kMaxSymbolicWritten)
            written_.push_back(w);
        else
            low_ = std::min(low_, w.lo);
    }
    note_low(other.low_);
}

namespace {

// (r12) v reads no memory, or words at constant places alone - the locals an
// old compiler's code keeps there, words as they are for the walk where two paths
// left them different (`mem[256] * _7 / 10^18`)
bool reads_locals_only(Value v) {
    if (v.has_flags(F_MSIZE)) return false;
    if (!v.has_flags(F_MEM)) return true;
    check_stack();
    if (v.is(Op::MEM, 1)) return is_range(v[0]) && v[0][0].is_small() && v[0][1] == small(32);
    if (!v.is_expr()) return false;
    for (Value a : v.args())
        if (!reads_locals_only(a)) return false;
    return true;
}

}  // namespace

void MemState::join_words(const MemState& other, SmallVec<JoinWord, 8>& out) const {
    if (pieces_.empty() || other.pieces_.empty()) return;
    Memo<Value, Value> theirs;
    for (const Piece& q : other.pieces_)
        if (q.range[1] == small(32)) theirs.put(q.range, q.value);
    // the two paths' words at range: another on each, of no memory but locals
    const auto differ = [&](Value range, Value ours, Value of_theirs) {
        if (ours == of_theirs) return;
        const auto a = as_word(ours), b = as_word(of_theirs);
        if (!a || !b || *a == *b || !reads_locals_only(*a) || !reads_locals_only(*b)) return;
        for (const JoinWord& j : out)
            if (j.range == range) return;
        out.push_back(JoinWord{range, *a, *b});
    };
    for (const Piece& p : pieces_) {
        if (out.size() >= kMaxJoinWords) return;
        if (p.range[1] != small(32) || p.range.has_flags(F_MSIZE)) continue;
        if (const Value* q = theirs.find(p.range)) differ(p.range, p.value, *q);
    }
    // (r12) and those one path holds whole, the other in parts: the bytes a line of
    // it wrote beside those that were there (a line writes only the two bytes it
    // changes: c00785's ltv, `mem[_4 + 30 len 2] = 0`)
    for (const bool ours : {true, false}) {
        const MemState &a = ours ? *this : other, &b = ours ? other : *this;
        const auto holds = [](const MemState& s, Value range) {
            return std::ranges::any_of(s.pieces_, [&](const Piece& p) { return p.range == range; });
        };
        SmallVec<const Piece*, 8> parts;
        for (const Piece& q : b.pieces_)
            if (const auto n = nat(q.range[1]); n && *n > 0 && *n < 32 && !q.range[0].is_small() && !holds(a, q.range)) parts.push_back(&q);
        if (parts.empty()) continue;
        for (const Piece& p : a.pieces_) {
            if (out.size() >= kMaxJoinWords) return;
            if (p.range[1] != small(32) || p.range[0].is_small() || p.range.has_flags(F_MSIZE) || holds(b, p.range)) continue;
            i64 bytes = 0;  // (of the parts within it: all 32)
            for (const Piece& q : b.pieces_)
                if (const auto n = nat(q.range[1]); n && *n < 32)
                    if (const auto d = nat(psub(q.range[0], p.range[0])); d && *d + *n <= 32) bytes += *n;
            if (bytes != 32) continue;
            const auto y = b.read_word(p.range);
            if (!y) continue;
            const Value whole = sized(small(32), *y);
            differ(p.range, ours ? p.value : whole, ours ? whole : p.value);
        }
    }
    // (r12) - and those each path has as far from a place of its own, `ours`
    // on the one and `of_theirs` on the other, that is `base` past the join:
    // what each path wrote in the buffer it made. Not where both places are
    // numbers: any two constant places are a constant apart
    const auto beside = [&](Value base, Value ours, Value of_theirs) {
        if (ours == of_theirs || (ours.is_small() && of_theirs.is_small())) return;
        Memo<Value, Value> at;
        for (const Piece& q : other.pieces_) {
            if (q.range[1] != small(32) || q.range.has_flags(F_MSIZE)) continue;
            if (const Value d = psub(q.range[0], of_theirs); d.is_small()) at.put(d, q.value);
        }
        if (at.empty()) return;
        for (const Piece& p : pieces_) {
            if (out.size() >= kMaxJoinWords) return;
            if (p.range[1] != small(32) || p.range.has_flags(F_MSIZE)) continue;
            const Value d = psub(p.range[0], ours);
            if (const Value* q = d.is_small() ? at.find(d) : nullptr) differ(make_range(padd(base, d), small(32)), p.value, *q);
        }
    };
    // (where a word at a constant address points: another place on each path,
    // meet's `moved` for the bytes the paths have different)
    for (const Piece& wp : pieces_) {
        const auto w = word_piece(wp);
        if (!w) continue;
        Value theirs_word;
        for (const Piece& wq : other.pieces_)
            if (const auto u = word_piece(wq); u && u->first == w->first) theirs_word = u->second;
        if (!theirs_word.nil()) beside(mk(Op::MEM, make_range(small(w->first), small(32))), w->second, theirs_word);
    }
}

void MemState::put(Value range, Value name) {
    for (const Piece& p : pieces_)
        if (p.range == range) return;
    // (r12: what both paths hold of the word, where one has it in parts: the
    // name's bytes too)
    std::erase_if(pieces_, [&](const Piece& p) {
        const auto n = nat(p.range[1]);
        const auto d = n && *n < 32 ? nat(psub(p.range[0], range[0])) : std::nullopt;
        return d && *d + *n <= 32;
    });
    pieces_.push_back(Piece{range, held(range, name)});
}

void MemState::keep(const Piece& p) {
    for (const Piece& q : pieces_)
        if (q.range == p.range) return;
    pieces_.push_back(p);
}

void MemState::name_word(Value range, Value name) {
    const auto lo = nat(range[0]), n = nat(range[1]);
    if (!lo || !n) return;
    // (what is known of some of its bytes: less than the name says)
    std::erase_if(pieces_, [&](const Piece& p) {
        const auto s = nat(p.range[0]), k = nat(p.range[1]);
        return s && k && *s >= *lo && *s + *k <= *lo + *n;
    });
    const Value f[1] = {mk(Op::MEM, range)}, t[1] = {name};
    Memo<Value, Value> memo;
    std::pmr::vector<Piece> kept(pieces_.get_allocator());
    kept.reserve(pieces_.size() + 1);
    kept.push_back(Piece{range, held(range, name)});
    for (const Piece& p : pieces_) {
        Piece q = p;
        if (p.range.has_flags(F_MEM) || p.value.has_flags(F_MEM))
            q = Piece{replace_reads(p.range, f, t, memo), replace_reads(p.value, f, t, memo), p.read};
        if (!is_range(q.range)) q = p;
        bool dup = false;
        for (const Piece& k : kept) dup = dup || k.range == q.range;
        if (!dup) kept.push_back(q);
    }
    pieces_.swap(kept);
    for (Written& w : written_)
        if (w.range.has_flags(F_MEM))
            if (const Value r = replace_reads(w.range, f, t, memo); is_range(r)) w.range = r;
}

std::optional<Value> fill(Value read_range, std::span<const MemWrite> writes, const Facts* facts) {
    MemState st(false, facts);
    for (const MemWrite& w : writes) st.write(w);
    return st.read(read_range);
}

// ---- splits of a write of fields ---------------------------------------------------

namespace {

// t / 2^z, t a multiple of 2^z as a word (low_zero_bits(t) >= z): an int (as
// a signed word), a mask whose field lands at the bit z or above, a product
// with a factor that is one - 2^z times it is t mod 2^256. NIL otherwise.
Value moved_down(Value t, u32 z) {
    check_stack();
    if (t.is_int()) return floordiv(EvmInt(t).to_signed(), EvmInt::pow2(z)).value();
    if (auto m = alg::as_mask(t); m && m->concrete()) {
        if (m->ioff() < 0 || m->lo() < i64(z) || alg::may_be_wide(m->x)) return Value();
        return alg::mask(m->isize(), m->ioff(), m->ishl() - i64(z), m->x);
    }
    if (t.is(Op::MUL)) {
        SmallVec<Value, 8> fs;
        bool moved = false;
        for (Value f : t.args()) {
            if (!moved && alg::low_zero_bits(f) >= z) {
                const Value d = moved_down(f, z);
                if (d.nil()) return Value();
                fs.push_back(d);
                moved = true;
            } else {
                fs.push_back(f);
            }
        }
        return moved ? alg::mul(fs.span()) : Value();
    }
    return Value();
}

}  // namespace

namespace {

// split_word's: finer - where the terms as they are don't make a word of
// fields, the masks cut to the bits their values may have and to the runs of
// ones of the constants in them (a slot's word)
std::optional<SmallVec<Field, 8>> word_fields(Value word, bool slot, bool finer, const Facts* facts) {
    // (what a row is: a constant's bytes, a mask's bits, or a value of as
    // many bits as it may have - x * 2^p, a sum...)
    enum class Src : u8 { Const, Bits, Value };
    struct Row {
        i64 lo, hi;
        Value v;
        Src src = Src::Value;
    };
    SmallVec<Row, 8> rows;
    // the bits a value may have, at most (finer: by the path's tests too - an
    // enum's `x < 3` before it is moved to its byte)
    auto bits_of = [&](Value x) {
        return finer ? std::min(alg::max_bits(x), alg::range_bits(x, alg::Top::Word, facts)) : alg::max_bits(x);
    };
    // (finer) the bits [off, off + size) of x moved by shl, a row for each run
    // of ones of a constant x is masked with - `stor9 & 0xffff..0000..ffff`,
    // the fields a write keeps on both sides of the one it sets -, none past
    // the bits x may have
    auto runs = [&](auto&& self, i64 size, i64 off, i64 shl, Value x) -> void {
        const i64 bits = i64(bits_of(x));
        const bool whole = off == 0 && bits <= size;  // (every bit x may have)
        size = std::min<i64>(size, bits - off);
        if (size <= 0) return;
        if (x.is(Op::AND, 2) && x[0].is_int() != x[1].is_int()) {
            const Word256 w = alg::word_of(x[0].is_int() ? x[0] : x[1]);
            const Value y = x[0].is_int() ? x[1] : x[0];
            auto bit = [&](i64 b) { return (w.limb[usize(b / 64)] >> (b % 64)) & 1; };
            for (i64 b = off; b < off + size;) {
                if (!bit(b)) {
                    ++b;
                    continue;
                }
                i64 e = b;
                while (e < off + size && bit(e)) ++e;
                self(self, e - b, b, shl, y);
                b = e;
            }
            return;
        }
        rows.push_back(Row{off + shl, off + shl + size, whole ? x : alg::mask(size, off, -off, x), Src::Bits});
    };
    auto terms = word.is(Op::OR) ? word.args() : std::span<const Value>(&word, 1);
    for (Value t : terms) {
        poll();
        if (t.is_int()) {
            const Word256 w = alg::word_of(t);
            if (w.is_zero()) continue;
            const alg::BitSpan sp = alg::find_mask(w);
            const i64 off = sp.off, size = sp.size;
            rows.push_back(Row{off, off + size, alg::mask(size, off, -off, t), Src::Const});
            continue;
        }
        if (auto m = alg::as_mask(t); m && m->concrete()) {
            const i64 lo = m->lo(), hi = m->hi();
            if (lo < 0 || hi > 256 || lo >= hi || alg::may_be_wide(m->x)) return std::nullopt;
            if (finer)
                runs(runs, m->isize(), m->ioff(), m->ishl(), m->x);
            else
                rows.push_back(Row{lo, hi, alg::mask(m->isize(), m->ioff(), -m->ioff(), m->x), Src::Bits});
            continue;
        }
        if (finer && t.is(Op::AND, 2) && t[0].is_int() != t[1].is_int() && !alg::may_be_wide(t[0]) && !alg::may_be_wide(t[1])) {
            runs(runs, 256, 0, 0, t);
            continue;
        }
        if (t.is(Op::MUL, 2) && t[0].is_int()) {
            if (auto p = alg::to_exp2(t[0]); p && *p > 0 && *p < 256) {
                // x moved up by p: its bits, as many as it may have
                const i64 bits = i64(bits_of(t[1])), hi = std::min<i64>(256, i64(*p) + bits);
                if (hi <= i64(*p)) continue;
                rows.push_back(Row{i64(*p), hi, hi - i64(*p) == bits ? t[1] : alg::mask(hi - i64(*p), 0, 0, t[1])});
                continue;
            }
        }
        if (t.is(Op::ADD) || t.is(Op::MUL)) {
            // a sum (or a product) of multiples of 2^z, z a whole byte: its
            // bits from z on, the sum of the terms moved down (a field updated
            // in place: (f + d) << z, the shift distributed over the sum;
            // r12: in memory too, the last 4 bytes of a call's data, an amount
            // that is a sum, over the 28 bytes that follow them)
            const u32 z = alg::low_zero_bits(t);
            if (z > 0 && z < 256 && z % 8 == 0) {
                SmallVec<Value, 8> parts;
                bool all = true;
                for (Value a : t.is(Op::ADD) ? t.args() : std::span<const Value>(&t, 1)) {
                    const Value d = moved_down(a, z);
                    if (d.nil()) {
                        all = false;
                        break;
                    }
                    parts.push_back(d);
                }
                if (all) {
                    rows.push_back(Row{i64(z), 256, parts.size() == 1 ? parts[0] : alg::add(parts.span())});
                    continue;
                }
            }
        }
        // anything else at bit 0: as many bits as it may have (a truth value
        // 1, an address 160, a read of k bytes of memory 8k...)
        u32 b = std::min(alg::max_bits(t), alg::range_bits(t, alg::Top::Word, finer ? facts : nullptr));
        if (is_bytes(t))
            if (auto w = width_u64(t); w && *w < 32) b = std::min<u32>(b, u32(8 * *w));
        if (b >= 256) return std::nullopt;
        if (b == 0) continue;
        rows.push_back(Row{0, i64(b), t});
    }
    if (rows.empty()) return std::nullopt;
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.lo < b.lo; });
    i64 end = 0;
    bool overlap = false;
    for (const Row& r : rows) {
        overlap = overlap || r.lo < end;
        end = std::max(end, r.hi);
    }
    if (overlap && slot) {
        // a constant's bytes over the bits of a mask (a flag set in a field
        // kept): the rows cut where one starts or ends, each piece the or of
        // the bits there - of one mask's bits and constants, never of two
        // terms, nor of a constant and a value's (2 * n + 1: no field there)
        SmallVec<i64, 16> cuts;
        for (const Row& r : rows) {
            cuts.push_back(r.lo);
            cuts.push_back(r.hi);
        }
        std::sort(cuts.begin(), cuts.end());
        SmallVec<Row, 8> pieces;
        for (usize i = 0; i + 1 < cuts.size(); ++i) {
            const i64 a = cuts[i], b = cuts[i + 1];
            if (a == b) continue;
            SmallVec<Value, 4> bits;
            u32 terms = 0;
            bool value = false;
            for (const Row& r : rows)
                if (r.lo <= a && b <= r.hi) {
                    terms += r.src == Src::Const ? 0 : 1;
                    value = value || r.src == Src::Value;
                    bits.push_back(alg::mask(b - a, a - r.lo, r.lo - a, r.v));
                }
            if (terms > 1 || (value && bits.size() > 1)) return std::nullopt;
            if (!bits.empty())
                pieces.push_back(Row{a, b, bits.size() == 1 ? bits[0] : alg::bor(bits.span()),
                                     terms ? Src::Bits : Src::Const});
        }
        rows = pieces;
    }
    SmallVec<Field, 8> res;
    i64 pos = 0;
    for (const Row& r : rows) {
        if (r.lo < pos) return std::nullopt;  // their bits are or-ed
        if (r.lo > pos) res.push_back(Field{u32(r.lo - pos), u32(pos), kZero});
        res.push_back(Field{u32(r.hi - r.lo), u32(r.lo), r.v});
        pos = r.hi;
    }
    if (pos < 256) res.push_back(Field{u32(256 - pos), u32(pos), kZero});
    return res;
}

}  // namespace

std::optional<SmallVec<Field, 8>> split_word(Value word, bool slot, const Facts* facts) {
    if (auto f = word_fields(word, slot, false, nullptr)) return f;
    return slot ? word_fields(word, slot, true, facts) : std::nullopt;
}

SmallVec<Value, 4> split_setmem(Value line, bool one_field) {
    SmallVec<Value, 4> one{line};
    if (!line.is(Op::SETMEM, 2) || !is_range(line[0])) return one;
    const Value p = line[0][0], nv = line[0][1];
    const auto n = nat(nv);
    if (!n || *n < 1 || *n > 32) return one;
    Value v = line[1], x;
    if (v.is(Op::SIZED, 2) && same_int(v[0], nv) && !is_bytes(v[1]) && !is_long_const(v[1]))
        x = v[1];
    else if (!is_bytes(v) && !is_long_const(v))
        x = v;
    else
        return one;
    // (python splits ORs only)
    if (!(x.is(Op::OR) || (one_field && (x.is(Op::MUL, 2) || x.is(Op::MASK_SHL, 4)))) || x.has_flags(F_MSIZE)) return one;
    auto fields = split_word(x);
    if (!fields) return one;
    const i64 top = 8 * *n;
    // runs of whole bytes: byte j (from the lowest) holds the bits [8j, 8j + 8)
    struct Seg {
        i64 b0, b1;     // bytes [b0, b1) from the lowest
        u32 first, nf;  // its fields: cut[first, first + nf)
    };
    SmallVec<Field, 8> cut;
    SmallVec<Seg, 8> segs;
    for (const Field& fl : *fields) {
        if (fl.value == kZero || i64(fl.off) >= top) continue;
        Field c = fl;
        if (i64(c.off + c.size) > top) {
            c.size = u32(top - c.off);
            c.value = alg::mask(c.size, 0, 0, c.value);
        }
        const i64 b0 = i64(c.off) / 8, b1 = (i64(c.off + c.size) + 7) / 8;
        cut.push_back(c);
        if (!segs.empty() && segs.back().b1 > b0) {
            segs.back().b1 = std::max(segs.back().b1, b1);
            ++segs.back().nf;
        } else {
            segs.push_back(Seg{b0, b1, u32(cut.size() - 1), 1});
        }
    }
    // with the zeroes between them
    SmallVec<Seg, 8> all;
    i64 pos = 0;
    for (const Seg& s : segs) {
        if (s.b0 > pos) all.push_back(Seg{pos, s.b0, 0, 0});
        all.push_back(s);
        pos = s.b1;
    }
    if (pos < *n) all.push_back(Seg{pos, *n, 0, 0});
    if (all.size() < 2) return one;
    SmallVec<Value, 8> lines;
    for (const Seg& s : all) {
        const i64 k = s.b1 - s.b0;
        SmallVec<Value, 4> vals;
        for (u32 i = s.first; i < s.first + s.nf; ++i) {
            const Field& fl = cut[i];
            vals.push_back(alg::mask(fl.size, 0, i64(fl.off) - 8 * s.b0, fl.value));
        }
        Value val = vals.empty() ? kZero : vals.size() == 1 ? vals[0] : alg::bor(vals.span());
        Value r = make_range(padd(p, small(*n - s.b1)), small(k));
        Value l = mk(Op::SETMEM, r, sized(small(k), val));
        cx().pcs.inherit(l, line);
        lines.push_back(l);
    }
    auto ordered = in_order(lines.span(), [](Value a, Value b) {
        return reads_mem_in(a[1], b[0], nullptr) || a[1].has_flags(F_MSIZE);
    });
    if (!ordered) return one;
    return *ordered;
}

namespace {

// x * 256^k (python times_byte): (x, k)
struct TimesByte {
    Value x, k;
};
std::optional<TimesByte> times_byte(Value e) {
    auto is_pow = [](Value f) { return f.is(Op::EXP, 2) && f[0] == small(256); };
    if (is_pow(e)) return TimesByte{small(1), e[1]};
    if (e.is(Op::SHL, 2)) {
        // x << 8k
        Value s = e[0];
        if (s.is(Op::MUL, 2) && s[0] == small(8)) return TimesByte{e[1], s[1]};
        return std::nullopt;
    }
    if (!e.is(Op::MUL)) return std::nullopt;
    SmallVec<Value, 4> others;
    std::optional<Value> k;
    for (Value f : e.args()) {
        if (is_pow(f)) {
            if (k) return std::nullopt;
            k = f[1];
        } else if (f != small(1)) {
            others.push_back(f);
        }
    }
    if (!k || others.size() != 1) return std::nullopt;
    return TimesByte{others[0], *k};
}

// whether the value of the store a may read bits the store b writes (of
// its slot, or of one that may be it) - python store_reads_written
bool store_reads_written(Value a, Value b, bool (*apart)(Value, Value)) {
    const Value bsize = b[0], boff = b[1], bslot = b[2];
    const Value v = a[3];
    if (!v.has_flags(F_STORAGE)) return false;
    MemoSet<Value> seen;
    SmallVec<Value, 32> todo{v};
    while (!todo.empty()) {
        poll();
        Value x = todo.back();
        todo.pop_back();
        if (!x.is_node() || !x.has_flags(F_STORAGE) || !seen.add(x)) continue;
        // (a mask of a read: the bits it takes of it, alone)
        i64 from = 0, taken = 256;
        if (auto m = alg::as_mask(x); m && m->concrete() && m->x.is(Op::STORAGE, 3) && m->x[1].is_small() &&
                                      m->x[1].small_val() >= 0 && m->ioff() >= 0) {
            from = m->ioff();
            taken = m->isize();
            x = m->x;
        }
        if (x.is(Op::STORAGE, 3)) {
            auto d = alg::const_diff(x[2], bslot);
            if (!(d && *d != kZero) && !(apart && apart(x[2], bslot))) {
                if (!x[0].is_small() || !x[1].is_small() || !bsize.is_small() || !boff.is_small()) return true;
                const i64 roff = std::max<i64>(0, x[1].small_val()) + from;
                const i64 rsize = std::min(x[0].small_val() - from, taken), off = boff.small_val(), size = bsize.small_val();
                if (roff < off + size && off < roff + rsize) return true;
            }
            todo.push_back(x[2]);
            continue;
        } else if (x.op() != Op::NONE && has(x.op(), R_STORAGE)) {
            return true;  // another read of the storage (length, ...)
        }
        for (Value c : x.children()) todo.push_back(c);
    }
    return false;
}

}  // namespace

std::optional<Value> byte_field_store(Value line) {
    if (!line.is(Op::STORE, 4) || line[0] != small(256) || line[1] != kZero) return std::nullopt;
    const Value slot = line[2], val = line[3];
    const Value stor = mk(Op::STORAGE, small(256), kZero, slot);
    // ~(mask * 256^k) & stor[idx], the mask the bits [0, size): the slot with
    // the field of size bits at the byte k cleared (within the word) - (size, k)
    auto cleared_field = [&](Value keep) -> std::optional<std::pair<u32, Value>> {
        if (!keep.is(Op::AND, 2)) return std::nullopt;
        for (int j = 0; j < 2; ++j) {
            const Value cleared = keep[j], s = keep[1 - j];
            if (s != stor || !cleared.is(Op::NOT, 1)) continue;
            auto mask = times_byte(cleared[0]);
            if (!mask || !mask->x.is_int()) continue;
            auto run = alg::as_bit_run(alg::word_of(mask->x));
            if (!run || run->off != 0) continue;
            const alg::Range rk = alg::range(mask->k);
            if (rk.lo.sign() < 0 || rk.hi * EvmInt(8) + EvmInt(i64(run->size)) > EvmInt(256)) continue;
            return std::make_pair(run->size, mask->k);
        }
        return std::nullopt;
    };
    auto field_store = [&](u32 size, Value k, Value v) {
        Value l = mk(Op::STORE, small(size), alg::mul(small(8), k), slot, v);
        cx().pcs.inherit(l, line);
        return l;
    };
    // the field cleared alone (an element deleted, popped): 0 in it
    if (auto f = cleared_field(val)) return field_store(f->first, f->second, kZero);
    if (!val.is(Op::OR, 2)) return std::nullopt;
    for (int i = 0; i < 2; ++i) {
        const Value put = val[i], keep = val[1 - i];
        auto f = cleared_field(keep);
        auto v = times_byte(put);
        if (!f || !v || v->k != f->second || alg::max_bits(v->x) > f->first) continue;
        return field_store(f->first, f->second, v->x);
    }
    return std::nullopt;
}

namespace {

// python merge_zeros: a value that fits in its part with the 0 bits after
// it, up to a whole byte: one store of both
SmallVec<Value, 8> merge_zeros(std::span<const Value> stores, const Facts* facts) {
    SmallVec<Value, 8> res;
    for (Value s : stores) {
        if (!res.empty()) {
            Value last = res.back();
            if (last[0].is_small() && last[1].is_small() && s[0].is_small() && s[1].is_small() && s[3] == kZero) {
                const i64 size = last[0].small_val(), off = last[1].small_val();
                if (s[1].small_val() == off + size && size % 8 &&
                    std::min(alg::max_bits(last[3]), alg::range_bits(last[3], alg::Top::Word, facts)) <= u32(size)) {
                    const i64 grow = std::min<i64>(s[0].small_val(), 8 - size % 8);
                    Value grown = mk(Op::STORE, small(size + grow), last[1], last[2], last[3]);
                    cx().pcs.inherit(grown, last);
                    res.back() = grown;
                    if (grow < s[0].small_val()) {
                        Value rest = mk(Op::STORE, small(s[0].small_val() - grow), small(s[1].small_val() + grow), s[2], kZero);
                        cx().pcs.inherit(rest, s);
                        res.push_back(rest);
                    }
                    continue;
                }
            }
        }
        res.push_back(s);
    }
    return res;
}

// (r12) The fields are bytes of one word of memory, each where it is in that word -
// an id made of a hash and a byte of its own in a buffer, `mem[p len 15]`, 0,
// `mem[p + 16 len 16]` -: the word at p, some of its bytes known. Or bits of one
// hash, or of the variable that holds it, where they are in it. One value, the key
// the code has elsewhere, not the fields of a struct.
bool one_word(std::span<const Field> fields) {
    Value at, hash;
    u32 slices = 0;
    for (const Field& fl : fields) {
        if (fl.size % 8 || fl.off % 8) return false;
        Value v = fl.value;
        if (v.is(Op::MASK_SHL, 4) && v[0] == small(fl.size) && v[1] == small(fl.off) && v[2] == small(-i64(fl.off)) &&
            (v[3].is(Op::SHA3) || (v[3].is_name() && alg::holds_hash(v[3])))) {
            if (!at.nil() || (!hash.nil() && v[3] != hash)) return false;
            hash = v[3];
            ++slices;
            continue;
        }
        if (v.is(Op::MASK_SHL, 4) && v[0] == small(fl.size) && v[1] == kZero && v[2] == kZero) v = v[3];
        if (!v.is(Op::MEM, 1)) continue;
        if (!hash.nil() || !is_range(v[0]) || v[0][1] != small(fl.size / 8)) return false;
        const Value p = psub(v[0][0], small(i64(256 - fl.off - fl.size) / 8));
        if (!at.nil() && p != at) return false;
        at = p;
        ++slices;
    }
    return slices >= 2;
}

}  // namespace

namespace {
// (r12) The word of a short array of bytes, n of them known: they stand at its
// top, 2 * n in its last byte, n from 1 to 31 - `a << 96 | 40`, an address kept
// as `bytes`. One value: its slot is an array's, of no fields.
bool short_array(std::span<const Field> fields) {
    i64 twice = 0;
    for (const Field& f : fields)
        if (f.off == 0) twice = nat(f.value).value_or(0);
    if (twice < 2 || twice > 62 || twice % 2) return false;
    return std::all_of(fields.begin(), fields.end(), [&](const Field& f) {
        return f.off == 0 || f.value == kZero || i64(f.off) >= 256 - 4 * twice;
    });
}
}  // namespace

SmallVec<Value, 4> split_store(Value line, const Facts* facts, bool (*apart)(Value, Value)) {
    SmallVec<Value, 4> one{line};
    if (!line.is(Op::STORE, 4)) return one;
    if (auto r = byte_field_store(line)) return SmallVec<Value, 4>{*r};
    if (line[0] != small(256) || line[1] != kZero) return one;
    const Value slot = line[2], val = line[3];
    auto fields = split_word(val, true, facts);
    if (!fields || short_array(fields->span())) return one;
    // a field that is the slot's own bits there - read narrow, or as the
    // bits of a wider read of it: kept, not written
    const Value word = mk(Op::STORAGE, small(256), kZero, slot);
    auto same = [&](const Field& fl) {
        Value x = fl.value;
        i64 size = 256, off = 0;
        if (auto m = alg::as_mask(x); m && m->concrete() && m->ioff() >= 0 && m->ishl() == -m->ioff()) {
            size = m->isize();
            off = m->ioff();
            x = m->x;
        }
        if (!x.is(Op::STORAGE, 3) || x[2] != slot || !x[0].is_small() || !x[1].is_small() || x[1].small_val() < 0) return false;
        size = std::min(size, x[0].small_val() - off);
        return size == i64(fl.size) && x[1].small_val() + off == i64(fl.off);
    };
    bool any_same = false;
    u32 values = 0;
    for (const Field& fl : *fields) {
        if (same(fl))
            any_same = true;
        else if (fl.value != kZero)
            ++values;
    }
    // one value: the word it makes, rather than it at its bits and zeroes
    // around them (but a store that keeps some bits of the slot is split)
    if (!any_same && (values < 2 || one_word(fields->span()))) return one;
    SmallVec<Value, 8> res;
    for (const Field& fl : *fields) {
        if (same(fl)) continue;
        Value l = mk(Op::STORE, small(fl.size), small(fl.off), slot, fl.value);
        cx().pcs.inherit(l, line);
        res.push_back(l);
    }
    if (res.empty()) {
        // the slot written as it is (an update by 0, a field set to itself):
        // the word read written back, no field changed
        if (val == word) return one;
        Value l = mk(Op::STORE, small(256), kZero, slot, word);
        cx().pcs.inherit(l, line);
        return SmallVec<Value, 4>{l};
    }
    SmallVec<Value, 8> merged = merge_zeros(res.span(), facts);
    auto ordered = in_order(merged.span(), [apart](Value a, Value b) { return store_reads_written(a, b, apart); });
    if (!ordered) return one;
    return *ordered;
}

}  // namespace pan::mem
