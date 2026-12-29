// The memory that may be read later (live.hpp): the ranges said before a line
// from what they are after it, exactly or by a bound.
#include "simplify/live.hpp"

#include <algorithm>
#include <optional>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/linear.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/intops.hpp"
#include "core/memo.hpp"
#include "loops/internal.hpp"
#include "mem/memory.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"

namespace pan::simplify {

namespace {

const Value kZero = Value::small(0);

// at most this many conditions a range is read under (the ones of the tests
// nearest to the point kept: fewer conditions, more bytes)
constexpr u32 kMaxConditions = 24;
// a start or a length of more nodes than this is a bound (the walk meets
// each range at every line); a condition, a comparison of two, may have twice
// as many
constexpr u32 kMaxNodes = 256;
constexpr u32 kMaxTest = 2 * kMaxNodes;
// at most this many places a range is written again at before it is read (the
// last met kept)
constexpr usize kMaxAgain = 24;
// how deep a bound is looked for (a floor made of floors, a rounded sum)
constexpr u32 kMaxDepth = 6;

bool is_all(const LiveRange& r) { return r.len.nil() && r.start == kZero; }

// the places both lists have (LiveRange::again)
Value common_places(Value a, Value b) {
    if (a == b || a.nil()) return a;
    if (b.nil()) return b;
    SmallVec<Value, 32> v;
    const std::span<const Value> l = b.args();
    for (Value x : a.args())
        if (std::find(l.begin(), l.end(), x) != l.end()) v.push_back(x);
    return v.empty() ? Value() : v.size() == a.size() ? a : mk_list(v.span());
}
// x with the bytes r reads too: it leaves out no more than r does
void leave_out_less(LiveRange& x, const LiveRange& r) {
    x.but.keep(r.but);
    x.again = common_places(x.again, r.again);
}
// the list with w, the last one
Value with_place(Value places, Value w) {
    SmallVec<Value, 32> v;
    if (!places.nil())
        for (Value x : places.args())
            if (x != w) v.push_back(x);
    v.push_back(w);
    const usize more = v.size() > kMaxAgain ? v.size() - kMaxAgain : 0;
    return mk_list(v.span().subspan(more));
}

// x may read, from before, a byte that r leaves out (LiveRange::but)
bool leaves_out_low(const LiveRange& r, const LiveRange& x) {
    if (x.but.has(r.but)) return false;
    if (!x.start.is_small() || x.start.small_val() < 0) return true;
    const i64 at = x.start.small_val(), low = std::max<i64>(LowBytes::kEnd - at, 0);
    LowBytes only = r.but;
    only.keep(LowBytes::of(at, x.len.is_small() ? std::clamp<i64>(x.len.small_val(), 0, low) : low));
    return !x.but.has(only);
}
// - or at one of the places written again (LiveRange::again)
bool leaves_out(const LiveRange& r, const LiveRange& x) {
    return leaves_out_low(r, x) || common_places(r.again, x.again) != r.again;
}

// a range before a line
struct Said {
    LiveRange is;  // (its bytes left out aside)
    bool read;     // (no: a condition it is read under doesn't hold there)
    bool bound;    // a bound of it: was, what it is after the line
};
// the conditions of a range before a line, or past a test (hold: no, one of
// them doesn't)
struct Conditions {
    alg::Facts is;
    bool hold;
};

struct LiveState final : ModuleState {
    Memo<Key2, alg::Facts> both, common;  // by the two lists' identities
    Memo<Value, u64> things, atoms;
    Memo<Value, u64> given;        // (values) the things they give a value to
    Memo<Key2, u64> facts_things;  // (conditions)
    Memo<Value, Value> subjects;   // (a condition): a LIST of what it is about
    Memo<Key2, u64> touching;      // (conditions, expression)
    Memo<Key2, u64> sums_of;       // (conditions, atoms)
    Memo<Key2, alg::Facts> kept;   // (conditions, which of them)
    Memo<Key2, alg::Facts> about;  // (conditions, things)
    Memo<Key3, Value> with_values;  // (values, how many of their pairs, expression)
    Memo<Key2, alg::Facts> valued;  // (conditions, values)
    Memo<Key3, Value> zeroed;       // (expression, words, the zero ones)

    // The walk of a loop's body again, and the next pass's, ask the same of
    // the same line, the same range and the same known there: what was said,
    // by the numbers of a range, of its place alone and of what is known. All
    // of it goes at once (room), the numbers with it.
    struct Reads {  // (as LiveRange has them)
        u32 state = 0;
        u64 things = 0;
        Value reads = {};
    };
    struct Numbered {
        u64 number;  // its start, its length, its conditions
        Reads what;
    };
    Memo<Key3, Numbered> ranges;
    Memo<Key2, Reads> conditions;  // (a list's)
    // where a range, or a write, starts and ends, as it is or with some floors
    struct Ends {
        mem::Place start, end;
        i64 least;   // its start is at least this
        i64 len;     // its number of bytes (-1: none)
        bool plain;  // what orders its ends decides all of it (WriteAt)
    };
    Memo<Key3, Ends> ends;  // (start, length, floors: 0 none)
    Memo<Key2, u32> places;
    Memo<Key3, u32> points;
    Memo<Key3, Said> said;             // (line, point, range)
    Memo<Key3, Value> exact;           // (line, floors, expression): Before::exact
    Memo<Key3, Conditions> before_it;  // (line, point, conditions): Before::conditions
    Memo<Key3, Value> again;           // (line, point, places): LiveRange::again before the line
    Memo<Key3, Conditions> past_test;  // (test, conditions, what the place is made of): assume
    Memo<Key3, Value> left;            // (write, point, range): WriteAt::left
    // the same of one comparison, with some facts: (write, place, facts)
    Memo<Key3, i8> apart_with;
    Memo<Key3, Value> left_with;
    static constexpr usize kMostSaid = 130'000;
    // (what is decided with facts, none among them included, is decided with the
    // least values of the function too, alg::floors_on: with others, all of it
    // is asked again)
    u32 least = 0;

    void room() {
        if (const u32 now = alg::least_values_id(); now != least) {
            forget();
            least = now;
        }
        if (std::max({ranges.size(), conditions.size(), ends.size(), places.size(), points.size(), said.size(), exact.size(), before_it.size(), again.size(), past_test.size(),
                      left.size(), apart_with.size(), left_with.size(), touching.size()}) >= kMostSaid)
            forget();
    }
    void forget() {
        ranges.clear();
        conditions.clear();
        ends.clear();
        places.clear();
        points.clear();
        said.clear();
        exact.clear();
        before_it.clear();
        again.clear();
        past_test.clear();
        left.clear();
        touching.clear();
        sums_of.clear();
        apart_with.clear();
        left_with.clear();
    }
    template <class K>
    static u64 number(Memo<K, u32>& m, const K& key) {
        bool made = false;
        u32& n = m.slot(key, &made);
        if (made) n = u32(m.size());
        return n;
    }
    Numbered range(const LiveRange& r);
    // what the comparisons of a write and a range read of what is known, and
    // what a range before a line reads of it (the lists' identities are
    // addresses of words: none is another plus 1)
    u64 compared(const alg::Facts* floors, const alg::Facts& tests, Value values) {
        return number(points, Key3{(floors ? floors->identity() : 0) + 1, tests.identity(), values.raw()});
    }
    u64 before(const Known& k) {
        return number(points, Key3{(k.floors ? k.floors->identity() : 0) + 2, k.zero.words.raw(), k.zero.bits});
    }

    void clear_caches() override {
        both.clear();
        common.clear();
        things.clear();
        atoms.clear();
        given.clear();
        facts_things.clear();
        subjects.clear();
        kept.clear();
        about.clear();
        with_values.clear();
        valued.clear();
        zeroed.clear();
        forget();
    }
};

// what r reads: its start, its length, its conditions
void describe(LiveRange& r) {
    const LiveState::Reads x = cx().state<LiveState>().range(r).what;
    r.state = x.state;
    r.things = x.things;
    r.reads = x.reads;
}

// the floors, with the conditions a range is read under: what is known where
// it is read from
alg::Facts both(const alg::Facts* floors, const alg::Facts& when) {
    if (when.empty()) return floors ? *floors : alg::Facts{};
    if (!floors || floors->empty()) return when;
    const Key2 key{floors->identity(), when.identity()};
    if (const alg::Facts* r = cx().state<LiveState>().both.find(key)) return *r;
    SmallVec<alg::Fact, 32> v;
    when.to_vector(v);
    alg::Facts r = *floors;
    for (const alg::Fact& f : v) r = r.with(f);
    cx().state<LiveState>().both.put(key, r);
    return r;
}

// a's conditions are among b's
bool among(const alg::Facts& a, const alg::Facts& b) {
    if (a.empty() || a.identity() == b.identity()) return true;
    bool all = true;
    a.each_newest_first([&](const alg::Fact& f) {
        all = b.contains(f);
        return all;
    });
    return all;
}

// positions, a <= b for sure (mem::overlaps's)
bool le(Value a, Value b, const alg::Facts* f) { return mem::at_most(a, b, f) == Tri::True; }

// ---- a range and a write --------------------------------------------------------------------

// no byte of w is one of [start, start + len) (len NIL: from start on), where
// f holds (nullptr: whatever the values)
bool apart_in(Value w, Value start, Value len, const alg::Facts* f) {
    if (len.nil()) return start != kZero && le(mem::range_end(w), start, f);
    const Value r = mem::make_range(start, len);
    return (f ? mem::overlaps(w, r, f) : overlaps(w, r)) == Tri::False;
}

// a bit of 64 for a Value
u64 bit_of(Value v) { return u64(1) << (v.raw() * 0x9e3779b97f4a7c15ull >> 58); }

// What e is made of, a bit for each of its variables, leaves and reads - and
// for what is made of numbers alone and is none itself, the bytes from 0 on that
// a call returned: two expressions without a bit in common share nothing (with
// one, they may).
u64 things(Value e) {
    if (e.nil() || e.is_int()) return 0;
    if (e.is_name() || e.is_leaf()) return bit_of(e);
    if (!(e.is_expr() || e.is_list())) return 0;
    if (const u64* m = cx().state<LiveState>().things.find(e)) return *m;
    check_stack();
    const bool read = e.size() == 0 || e.is(Op::MEM) || e.is(Op::CALLDATALOAD) || e.is(Op::STORAGE);
    u64 m = read ? bit_of(e) : 0;
    for (Value a : e.args()) m |= things(a);
    if (!m && e.is_expr()) m = bit_of(e);
    cx().state<LiveState>().things.put(e, m);
    return m;
}
u64 things(const alg::Facts& c) {
    if (c.empty()) return 0;
    Memo<Key2, u64>& known = cx().state<LiveState>().facts_things;
    const Key2 key{c.identity(), 0};
    if (const u64* m = known.find(key)) return *m;
    u64 m = 0;
    c.each_newest_first([&](const alg::Fact& f) {
        m |= things(f.a);
        return true;
    });
    known.put(key, m);
    return m;
}
// (r12) What the value of e is computed from, a bit each: the variables, the
// leaves and the reads its sums, products and fields are made of - of a read,
// itself, not what its place is made of.
u64 atoms(Value e) {
    if (e.nil() || e.is_int()) return 0;
    if (!e.is_expr() || !alg::is_pure(e.op())) return bit_of(e);
    if (const u64* m = cx().state<LiveState>().atoms.find(e)) return *m;
    check_stack();
    u64 m = 0;
    for (Value a : e.args()) m |= atoms(a);
    cx().state<LiveState>().atoms.put(e, m);
    return m;
}
// what `values` (Known::values) gives a value to: an expression made of none of
// them is the same with them
u64 given(Value values) {
    if (values.nil()) return 0;
    if (const u64* m = cx().state<LiveState>().given.find(values)) return *m;
    u64 m = 0;
    for (u32 i = 0; i + 1 < values.size(); i += 2) m |= bit_of(values[i]);
    cx().state<LiveState>().given.put(values, m);
    return m;
}


// What a condition is about: the sides of a comparison, a word that is 0 or
// isn't; each one's, of several. The comparison of two places reads it only
// where one of these is a part of them: the ranges know the bounds of their
// parts, a comparison known serves for one that has a side of it
// (algebra/compare.cpp Decider::chain).
void subjects_of(Value c, SmallVec<Value, 8>& out) {
    while (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1)) c = c[0];
    if (c.is_int() || c.is_bool()) return;
    check_stack();
    switch (c.op()) {
        case Op::AND:
        case Op::OR:
            for (Value a : c.args()) subjects_of(a, out);
            out.push_back(c);
            return;
        case Op::EQ:
        case Op::LT:
        case Op::GT:
        case Op::LE:
        case Op::GE:
        case Op::SLT:
        case Op::SGT:
        case Op::SLE:
        case Op::SGE:
            for (Value a : c.args()) {
                if (!a.is_int()) out.push_back(a);
                // (at least what the least of several is: each of them)
                if (a.is(Op::MIN))
                    for (Value x : a.args()) out.push_back(x);
            }
            return;
        default: out.push_back(c); return;
    }
}
std::span<const Value> subjects(Value c) {
    Memo<Value, Value>& known = cx().state<LiveState>().subjects;
    if (const Value* l = known.find(c)) return l->args();
    SmallVec<Value, 8> v;
    subjects_of(c, v);
    const Value l = mk_list(v.span());
    known.put(c, l);
    return l.args();
}

// s is a part of e (true past so many of them)
bool part_of(Value s, Value e) {
    const u64 t = things(s);
    SmallVec<Value, 32> todo{e};
    for (u32 left = 512; !todo.empty(); --left) {
        const Value x = todo.back();
        todo.pop_back();
        if (x == s || !left) return true;
        if (!(x.is_expr() || x.is_list()) || (t & ~things(x))) continue;
        for (Value a : x.args()) todo.push_back(a);
    }
    return false;
}

// the conditions of c about a part of e: bit k, the k-th (all of them where they
// are more than 64)
u64 touching(const alg::Facts& c, Value e) {
    if (c.empty() || e.nil() || e.is_int()) return 0;
    if (c.size() > 64) return ~u64(0);
    const Key2 key{c.identity(), e.raw()};
    if (const u64* m = cx().state<LiveState>().touching.find(key)) return *m;
    SmallVec<alg::Fact, 32> v;
    c.to_vector(v);
    const u64 t = things(e);
    u64 m = 0;
    for (usize i = 0; i < v.size(); ++i) {
        if (!(things(v[i].a) & t)) continue;
        const std::span<const Value> of = subjects(v[i].a);
        if (std::any_of(of.begin(), of.end(), [&](Value s) { return part_of(s, e); })) m |= u64(1) << i;
    }
    cx().state<LiveState>().touching.put(key, m);
    return m;
}
// (r12) those that bound a sum, or a multiple, made of the atoms in m alone (two
// places'): `_2 + 288 <= size`, asked as `size - _2 >= 288`, says how far a word of
// what a call returned is from what is written past it (algebra/ranges.cpp
// fold_sums)
u64 sums_of(const alg::Facts& c, u64 m) {
    if (c.empty()) return 0;
    if (c.size() > 64) return ~u64(0);
    const Key2 key{c.identity(), m};
    if (const u64* k = cx().state<LiveState>().sums_of.find(key)) return *k;
    SmallVec<alg::Fact, 32> v;
    c.to_vector(v);
    u64 r = 0;
    for (usize i = 0; i < v.size(); ++i) {
        const std::span<const Value> of = subjects(v[i].a);
        if (std::any_of(of.begin(), of.end(), [&](Value s) { return (s.is(Op::ADD) || s.is(Op::MUL)) && !(atoms(s) & ~m); })) r |= u64(1) << i;
    }
    cx().state<LiveState>().sums_of.put(key, r);
    return r;
}
// those about the places from start to end, as they are and with the floors
// (nullptr: none), and the length
u64 touching(const alg::Facts& c, Value start, Value end, Value len, const alg::Facts* floors) {
    if (c.empty()) return 0;
    u64 m = touching(c, start) | touching(c, end) | touching(c, len);
    if (floors) m |= touching(c, alg::floored(start, *floors)) | (end.nil() ? 0 : touching(c, alg::floored(end, *floors)));
    return m;
}
// c, those of m alone
alg::Facts only(const alg::Facts& c, u64 m) {
    if (!m || c.empty()) return alg::Facts{};
    if (c.size() > 64 || m == ~u64(0) >> (64 - c.size())) return c;
    const Key2 key{c.identity(), m};
    if (const alg::Facts* r = cx().state<LiveState>().kept.find(key)) return *r;
    SmallVec<alg::Fact, 32> v;
    c.to_vector(v);
    alg::Facts r;
    for (usize i = 0; i < v.size(); ++i)
        if (m >> i & 1) r = r.with(v[i]);
    cx().state<LiveState>().kept.put(key, r);
    return r;
}

Value end_of(Value start, Value len) { return len.nil() ? Value() : mem::range_end(mem::make_range(start, len)); }

// a number of bytes the place v is at or past
i64 least_place(Value v) {
    if (v.is_small()) return std::max<i64>(v.small_val(), 0);
    const alg::Range r = alg::range(v, alg::memory_top());
    return r.lo.sign() > 0 && r.lo.fits_i64() ? std::min(r.lo.to_i64(), i64(1) << 40) : 0;
}

// what several expressions read
LiveState::Reads all_read(std::span<const Value> es) {
    LiveState::Reads r;
    SmallVec<Value, 8> places;
    bool said = true;
    for (Value e : es) {
        if (e.nil()) continue;
        const EffectSummary& s = summary(e);
        r.state |= s.reads;
        r.things |= things(e);
        if (!(s.reads & S_MEM)) continue;
        said = said && !(s.reads_any & S_MEM) && !s.mem_reads.nil();
        if (said)
            for (Value q : s.mem_reads.args())
                if (std::find(places.begin(), places.end(), q) == places.end()) places.push_back(q);
    }
    if (said) r.reads = mk_list(places.span());
    return r;
}

LiveState::Numbered LiveState::range(const LiveRange& r) {
    const Key3 key{r.start.raw(), r.len.raw(), r.when.identity()};
    if (const Numbered* n = ranges.find(key)) return *n;
    const Value own[2] = {r.start, r.len};
    Numbered n{ranges.size() + 1, all_read(own)};
    if (!r.when.empty()) {
        const Key2 list{r.when.identity(), 0};
        const Reads* known = conditions.find(list);
        Reads c = known ? *known : Reads{};
        if (!known) {
            SmallVec<Value, 16> es;
            r.when.each_newest_first([&](const alg::Fact& f) {
                es.push_back(f.a);
                return true;
            });
            c = all_read(es.span());
            conditions.put(list, c);
        }
        n.what.state |= c.state;
        n.what.things |= c.things;
        if (n.what.reads.nil() || c.reads.nil()) {
            n.what.reads = Value();
        } else if (c.reads.size()) {
            SmallVec<Value, 8> places(n.what.reads.args());
            for (Value q : c.reads.args())
                if (std::find(places.begin(), places.end(), q) == places.end()) places.push_back(q);
            n.what.reads = mk_list(places.span());
        }
    }
    ranges.put(key, n);
    return n;
}

// the ends of the len bytes (NIL: all of them) from start on, with the floors
// (nullptr: as they are)
LiveState::Ends ends_with(Value start, Value len, const alg::Facts* floors) {
    Memo<Key3, LiveState::Ends>& known = cx().state<LiveState>().ends;
    const Key3 key{start.raw(), len.raw(), floors ? floors->identity() : 0};
    if (const LiveState::Ends* e = known.find(key)) return *e;
    const Value end = end_of(start, len), at = floors ? alg::floored(start, *floors) : start;
    LiveState::Ends e{mem::place(at), end.nil() ? mem::Place{} : mem::place(floors ? alg::floored(end, *floors) : end), least_place(at),
                      len.is_small() ? len.small_val() : -1, false};
    // (a least of several words is read as each of them too: apart_in; one
    // that is 0 is no byte)
    e.plain = !e.start.base.nil() && (len.nil() || (!e.end.base.nil() && !len.is(Op::MIN) &&
                                                    (e.len > 0 || overlaps(mem::make_range(start, len), mem::make_range(start, len)) != Tri::False)));
    cx().state<LiveState>().ends.put(key, e);
    return e;
}

// The conditions of c that say something of the things in m, or of what those
// conditions compare them with, and so on: the others decide nothing about
// them - and lists of the ones that do come back at many points (what was
// decided with them is remembered: mem/memory.cpp).
alg::Facts about(const alg::Facts& c, u64 m) {
    if (c.empty() || !m) return alg::Facts{};
    const Key2 key{c.identity(), m};
    if (const alg::Facts* r = cx().state<LiveState>().about.find(key)) return *r;
    SmallVec<alg::Fact, 32> v;
    c.to_vector(v);
    SmallVec<char, 32> in;
    for (usize i = 0; i < v.size(); ++i) in.push_back(0);
    usize n = 0;
    for (bool more = true; more;) {
        more = false;
        for (usize i = 0; i < v.size(); ++i) {
            if (in[i]) continue;
            const u64 t = things(v[i].a);
            if (!(t & m)) continue;
            in[i] = 1;
            ++n;
            more = more || (t & ~m);
            m |= t;
        }
    }
    alg::Facts r = c;
    if (n < v.size()) {
        r = alg::Facts{};
        for (usize i = 0; i < v.size(); ++i)
            if (in[i]) r = r.with(v[i]);
    }
    cx().state<LiveState>().about.put(key, r);
    return r;
}

// e with the variables and the words of the first n pairs of `values`
// (Known::values) as those values, each said with the pairs before its own:
// a value is made of what was there when it was set, and so is a word's place
// (the pairs a line after them makes wrong are gone). Every step looks at
// fewer pairs: it ends - `_16 = mem[_127 + 256]` is not looked for at the
// place of the word written after it, `mem[_127 + _16 + 347]`, which reads _16.
Value with_values(Value e, Value values, u32 n) {
    if (!n || e.nil() || e.is_int()) return e;
    auto value = [&](u32 i) { return with_values(values[2 * i + 1], values, i); };
    if (e.is_name()) {
        for (u32 i = n; i-- > 0;)
            if (values[2 * i] == e) return value(i);
        return e;
    }
    if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR | F_MEM)) return e;
    const Key3 key{values.raw(), n, e.raw()};
    if (const Value* r = cx().state<LiveState>().with_values.find(key)) return *r;
    check_stack();
    Value r;
    if (e.is(Op::MEM, 1))
        for (u32 i = n; r.nil() && i-- > 0;)
            if (values[2 * i] == e) r = value(i);
    if (r.nil()) {
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value x = with_values(a, values, n);
            changed |= x != a;
            args.push_back(x);
        }
        r = !changed ? e : e.is_list() ? mk_list(args.span(), ListKind(e.node()->op)) : alg::apply(e.op(), args.span());
        // (the word's place said so: the word, where it is one of them)
        if (changed && r.is(Op::MEM, 1))
            for (u32 i = n; i-- > 0;)
                if (values[2 * i].is(Op::MEM, 1) && with_values(values[2 * i][0], values, i) == r[0]) {
                    r = value(i);
                    break;
                }
    }
    cx().state<LiveState>().with_values.put(key, r);
    return r;
}
Value with_values(Value e, Value values) { return things(e) & given(values) ? with_values(e, values, values.size() / 2) : e; }

// the conditions of c, and each said with those values where that is another:
// `mem[p] >= 32` where a line before set the word at p to a return_data.size
alg::Facts with_values(const alg::Facts& c, Value values) {
    if (!(things(c) & given(values))) return c;
    const Key2 key{c.identity(), values.raw()};
    if (const alg::Facts* r = cx().state<LiveState>().valued.find(key)) return *r;
    SmallVec<alg::Fact, 32> v;
    c.to_vector(v);
    alg::Facts r = c;
    for (const alg::Fact& f : v) {
        if (f.kind != alg::FactKind::Cond) continue;
        const Value x = with_values(f.a, values);
        if (x != f.a && !x.is_int() && !x.is_bool() && exp_size(x, kMaxTest) <= kMaxTest) r = r.with_cond(x);
    }
    cx().state<LiveState>().valued.put(key, r);
    return r;
}

// decide(w, r, f) with what is known here, true once it says so: nothing
// first (f nullptr) - what holds whatever the values are -, then the floors;
// the same of w and r said with the values some variables and words have
// here; then with the conditions r is read under and the tests passed before
// that are about them, said with those values too
template <class F>
bool sure(Value w, const LiveRange& r, const Known& known, F&& decide) {
    const alg::Facts* fl = alg::floors_on(known.floors) ? known.floors : nullptr;
    auto plain = [&](Value x, const LiveRange& y) {
        return decide(x, y, static_cast<const alg::Facts*>(nullptr)) || (fl && decide(x, y, fl));
    };
    if (plain(w, r)) return true;
    const Value w2 = with_values(w, known.values);
    LiveRange r2 = r;
    r2.start = with_values(r.start, known.values);
    if (!r.len.nil()) r2.len = with_values(r.len, known.values);
    const bool other = (w2 != w || r2.start != r.start || r2.len != r.len) &&
                       exp_size(r2.start, kMaxNodes) + (r.len.nil() ? 0 : exp_size(r2.len, kMaxNodes)) <= kMaxNodes;
    if (other && plain(w2, r2)) return true;
    const alg::Facts when = with_values(r.when, known.values), tests = known.tests ? with_values(*known.tests, known.values) : alg::Facts{};
    auto known_too = [&](Value x, const LiveRange& y) {
        auto about_them = [&](const alg::Facts& c) {
            // (a least of several words, read as each of them too)
            if (x[1].is(Op::MIN) || (!y.len.nil() && y.len.is(Op::MIN))) return about(c, things(x) | things(y.start) | things(y.len));
            return only(c, touching(c, x[0], mem::range_end(x), x[1], fl) | touching(c, y.start, end_of(y.start, y.len), y.len, fl) |
                               sums_of(c, atoms(x[0]) | atoms(x[1]) | atoms(y.start) | atoms(y.len)));
        };
        const alg::Facts a = about_them(when), b = about_them(tests);
        if (a.empty() && b.empty()) return false;
        const alg::Facts c = both(&b, a), f = both(fl, c);
        return decide(x, y, &f);
    };
    return known_too(w, r) || (other && known_too(w2, r2));
}

// no byte of w is one r may read, with what is known here
bool apart(Value w, const LiveRange& r, const Known& known) {
    LiveState& st = cx().state<LiveState>();
    return sure(w, r, known, [&](Value x, const LiveRange& y, const alg::Facts* f) {
        const Key3 with{x.raw(), LiveState::number(st.places, Key2{y.start.raw(), y.len.raw()}), f ? f->identity() + 1 : 0};
        if (const i8* a = st.apart_with.find(with)) return *a > 0;
        const auto decide = [&] {
            if (apart_in(x, y.start, y.len, f)) return true;
            // (a length that is the least of several words is at most each of
            // them: the bytes are among as many as that one says)
            if (const Value len = x[1]; len.is(Op::MIN))
                for (Value n : len.args())
                    if (!n.is_int() && apart_in(mem::make_range(x[0], n), y.start, y.len, f)) return true;
            if (!y.len.nil() && y.len.is(Op::MIN))
                for (Value n : y.len.args())
                    if (!n.is_int() && apart_in(x, y.start, n, f)) return true;
            return false;
        };
        const bool a = decide();
        st.apart_with.put(with, a ? i8(1) : i8(-1));
        return a;
    });
}

// what a write of w leaves of r to be read from before it, where f holds,
// into out; false: that isn't decided, or it leaves r whole
bool cut(const LiveRange& r, Value w, const alg::Facts* f, std::vector<LiveRange>& out) {
    auto part = [&](Value start, Value len) {
        LiveRange x = r;
        x.start = start;
        x.len = len;
        out.push_back(x);
    };
    if (!r.len.nil()) {
        const Value range = mem::make_range(r.start, r.len);
        const SmallVec<Value, 2> left = mem::survivors(range, w, f);
        if (left.size() != 1 || left[0] != range) {
            for (Value x : left) part(x[0], x[1]);
            return true;
        }
        // (w goes to r's end, or past it, and starts at r's start or after
        // it, before r's end or not: what it leaves is before it - a number
        // of bytes, where r's length isn't one: `mem[64 len size - 36]`
        // written, `[0, size + 28)` read)
        const Value before = alg::sub(w[0], r.start);
        if (!before.is_small() || before.small_val() < 0 || r.len.is_int()) return false;
        if (!le(mem::range_end(range), mem::range_end(w), f) || (f ? mem::overlaps(w, range, f) : overlaps(w, range)) == Tri::False)
            return false;
        part(r.start, before);
        return true;
    }
    const Value start = w[0], end = mem::range_end(w);
    if (le(start, r.start, f)) {
        if (!le(r.start, end, f)) return false;
        part(end, Value());
        return true;
    }
    if (!le(r.start, start, f)) return false;
    part(r.start, alg::sub(start, r.start));
    part(end, Value());
    return true;
}

// what a write of w, not apart from r, leaves of it here: a LIST of starts and
// lengths (-1: none), 0 where it leaves it whole, or that isn't known
Value cut_by(Value w, const LiveRange& r, const Known& known) {
    LiveState& st = cx().state<LiveState>();
    std::vector<LiveRange> parts;
    Value is = kZero;
    (void)sure(w, r, known, [&](Value x, const LiveRange& y, const alg::Facts* f) {
        const Key3 with{x.raw(), LiveState::number(st.places, Key2{y.start.raw(), y.len.raw()}), f ? f->identity() + 1 : 0};
        if (const Value* a = st.left_with.find(with)) {
            is = *a;
            return is != kZero;
        }
        parts.clear();
        is = kZero;
        if (cut(y, x, f, parts)) {
            SmallVec<Value, 8> v;
            for (const LiveRange& p : parts) {
                v.push_back(p.start);
                v.push_back(p.len.nil() ? Value::small(-1) : p.len);
            }
            is = mk_list(v.span());
        }
        st.left_with.put(with, is);
        return is != kZero;
    });
    return is;
}

// A write of w (a RANGE) at a point of the trace, for the ranges live there.
class WriteAt {
public:
    WriteAt(Value w, const Known& known) : w_(w), known_(known), things_(things(w)), given_(given(known.values)) {
        LiveState& st = cx().state<LiveState>();
        alg::Facts tests;  // (said with the values too)
        if (known.tests) tests = with_values(*known.tests, known.values);
        point_ = st.compared(known.floors, tests, Value());
        valued_ = known.values.nil() ? point_ : st.compared(known.floors, tests, known.values);
        tests_ = mem::known_of(tests);
        if (alg::floors_on(known.floors)) floors_ = known.floors;
        ends_ = ends_with(w[0], w[1], nullptr);
        if (floors_) floored_ = ends_with(w[0], w[1], floors_);
        plain_ = ends_.plain && (!floors_ || (floored_.plain && (floors_->empty() || floors_->floors_only())));
    }

    // What it leaves of r to be read from before it: NIL, r whole, no byte of
    // it written; 0, r whole, for what is known here; else what cut_by says.
    // Most of it is told by the ends of the two at once, as apart and cut_by
    // would find it; the rest is remembered by the write, the range and the
    // point - which is the same at the next line, but for what that line
    // changed of the floors, the tests or the values: those only where w, r or
    // a test is made of one of them.
    Value left(const LiveRange& r) const {
        LiveState& st = cx().state<LiveState>();
        const LiveState::Numbered n = st.range(r);
        const bool values = ((things_ | n.what.things) & given_) != 0;
        const Ends ends = ends_with(r.start, r.len, nullptr);
        // (the numbers of two places of one base; a number, and what the other
        // is at least)
        const auto floored = [&] { return ends_with(r.start, r.len, floors_); };
        if (ends_.len > 0 && ends.len > 0 && !ends.start.base.nil() && ends_.start.base == ends.start.base) {
            if (ends_.start.at + ends_.len <= ends.start.at || ends.start.at + ends.len <= ends_.start.at) return Value();
        } else {
            const auto before = [](const Ends& a, i64 least) {
                return a.len > 0 && a.start.v.is_small() && !a.start.base.nil() && a.start.at + a.len <= least;
            };
            if (before(ends_, ends.least) || before(ends, ends_.least)) return Value();
            if (floors_ && ((ends_.start.v.is_small() && before(ends_, floored().least)) || before(ends, floored_.least))) return Value();
        }
        if (!values && plain_ && ends.plain) {
            const mem::Known known[2] = {tests_, mem::known_of(r.when)};
            if (unordered(ends_, ends, known) && (!floors_ || (unordered(floored_, floored(), known) && !by_least(ends, floored())))) return kZero;
        }
        const Key3 key{w_.raw(), values ? valued_ : point_, n.number};
        if (const Value* x = st.left.find(key)) return *x == kApart ? Value() : *x;
        const Value is = apart(w_, r, known_) ? kApart : cut_by(w_, r, known_);
        st.left.put(key, is);
        return is == kApart ? Value() : is;
    }

private:
    using Ends = LiveState::Ends;
    // nothing orders an end of the write w and one of the range x
    static bool unordered(const Ends& w, const Ends& x, std::span<const mem::Known> known) {
        return mem::unordered(w.start, x.start, known) && mem::unordered(w.end, x.start, known) &&
               (x.end.v.nil() || (mem::unordered(w.start, x.end, known) && mem::unordered(w.end, x.end, known)));
    }
    // (r12) one of the ends of w is before or after one of the range's, x - f:
    // with the floors -, by what the pointers of the function are at least by
    // one another
    bool by_least(const Ends& x, const Ends& f) const {
        if (!alg::least_values_on()) return false;
        const auto ordered = [](Value p, Value q) { return alg::least_le(p, q) || alg::least_le(q, p); };
        const auto any = [&](const Ends& a, const Ends& b) {
            return ordered(a.start.v, b.start.v) || ordered(a.end.v, b.start.v) || (!b.end.v.nil() && (ordered(a.start.v, b.end.v) || ordered(a.end.v, b.end.v)));
        };
        const auto same = [](const Ends& a, const Ends& b) { return a.start.v == b.start.v && a.end.v == b.end.v; };
        return any(ends_, x) || (!same(floored_, ends_) && any(floored_, x)) || (!same(f, x) && any(ends_, f));
    }
    static inline const Value kApart = Value::small(1);
    Value w_;
    const Known& known_;
    u64 things_, given_, point_ = 0, valued_ = 0;
    mem::Known tests_;                    // what the tests passed say
    const alg::Facts* floors_ = nullptr;  // (any)
    Ends ends_{}, floored_{};
    bool plain_ = false;
};

// e, its reads of words that are zero here as 0
Value zeroed(Value e, const ZeroWords& zero) {
    if (!zero.bits || !(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return e;
    const Key3 key{e.raw(), zero.words.raw(), zero.bits};
    if (const Value* r = cx().state<LiveState>().zeroed.find(key)) return *r;
    check_stack();
    if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2)) {
        const Value p = e[0][0], n = e[0][1];
        if (p.is_small() && n.is_small() && p.small_val() >= 0 && n.small_val() > 0 && n.small_val() <= 32 &&
            zero.holds(u64(p.small_val()), u64(n.small_val())))
            return kZero;
    }
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value x = zeroed(a, zero);
        changed |= x != a;
        args.push_back(x);
    }
    const Value r = !changed ? e : e.is_list() ? mk_list(args.span(), ListKind(e.node()->op)) : alg::apply(e.op(), args.span());
    cx().state<LiveState>().zeroed.put(key, r);
    return r;
}
LiveRange zeroed(LiveRange r, const ZeroWords& zero) {
    if (!zero.bits || !(r.state & S_MEM)) return r;
    r.start = zeroed(r.start, zero);
    if (!r.len.nil()) r.len = zeroed(r.len, zero);
    return r;
}

// ---- an expression before a line ---------------------------------------------------------------

// What the expressions read after a line are before it (a loop's head: what
// the iterations change, at any of them): exactly (exact), or a bound made
// of parts that are.
class Before {
public:
    // floors: those before the line; point: LiveState::before's number of what
    // is known there
    Before(Value line, const EffectSummary& s, const alg::Facts* floors, u64 point) : s_(s), floors_(floors), line_(line), point_(point) {
        if (line.is(Op::SETMEM, 2) && line[0].is(Op::RANGE, 2)) {
            write_ = line;
        } else if ((s.writes & ~(S_MSIZE | S_GAS)) == S_VARS) {
            SmallVec<Value, 8> names, values;
            if (assignments(line, names, values)) assign(names.span(), values.span());
        }
    }
    // setvars, all at once
    Before(Value setvars, const EffectSummary& s) : s_(s) {
        SmallVec<Value, 8> names, values;
        setvars_of(setvars, names, values);
        assign(names.span(), values.span());
    }
    // a loop's iterations: what they may change (s), with the floors that
    // hold wherever they write
    Before(const EffectSummary& s, const alg::Facts* floors) : s_(s), floors_(floors) {}
    Before(const Before&) = delete;
    Before& operator=(const Before&) = delete;

    // e, read after the line, as an expression read before it: the same
    // value; NIL when none is known
    Value exact(Value e) { return exact(e, floors_); }
    // (facts: what holds before the line where e is read)
    Value exact(Value e, const alg::Facts* facts) {
        if (!(s_.writes & summary(e).reads)) return e;
        const u64 id = facts ? facts->identity() : 0;
        if (line_.nil()) {
            const Key2 key{e.raw(), id};
            if (const Value* x = exact_.find(key)) return *x;
            const Value x = compute(e, facts);
            exact_.put(key, x);
            return x;
        }
        LiveState& st = cx().state<LiveState>();
        const Key3 key{line_.raw(), id, e.raw()};
        if (const Value* x = st.exact.find(key)) return *x;
        const Value x = compute(e, facts);
        st.exact.put(key, x);
        return x;
    }
    // e, read after the line where `when` held before it: a word written in
    // part or by as many bytes as a length says is known where they say so -
    // the offset a call returned, `mem[p]` past `mem[p len return_data.size] =
    // ext_call.return_data` and `require return_data.size >= 32`
    Value exact_where(Value e, const alg::Facts& when) {
        const Value x = exact(e);
        if (!x.nil() || write_.nil() || when.empty()) return x;
        const alg::Facts f = both(floors_, when);
        return exact(e, &f);
    }

    // r, read after the line - where `after` holds, the floors, and its own
    // conditions; when: those before the line - said before it
    LiveRange operator()(const LiveRange& r, const alg::Facts& after, const char* cause, Value line, const alg::Facts& when = {}) {
        LiveRange x = r;
        x.again = Value();  // (said apart: LiveMemory::before)
        x.start = exact_where(r.start, when);
        // (with the conditions alone, and it may wrap for all they say: a bound
        // is better - the call before has none of such a word, a returned one)
        if (!x.start.nil() && exact(r.start).nil()) {
            const alg::Facts f = both(floors_, when);
            if (!alg::is_word(x.start, alg::memory_top(), &f)) x.start = Value();
        }
        x.len = r.len.nil() ? Value() : exact_where(r.len, when);
        if (!x.start.nil() && (r.len.nil() || !x.len.nil())) {
            // (too large to be carried on: from the least constant its start
            // may be)
            if (exp_size(x.start, kMaxNodes) + (x.len.nil() ? 0 : exp_size(x.len, kMaxNodes)) <= kMaxNodes) return x;
            x.start = least(x.start, floors_ ? *floors_ : alg::Facts{});
            x.len = Value();
        } else {
            const alg::Facts f = both(&after, r.when);
            if (x.start.nil()) x.start = exact(low(r.start, f, 0));
            if (x.start.nil()) x.start = kZero;
            x.len = Value();
            if (!r.len.nil()) {
                const Value h = high(alg::add(r.start, r.len), f, 0);
                const Value end = h.nil() ? h : exact(h);
                if (!end.nil()) x.len = alg::sub(end, x.start);
                // (no such range: not one to be read)
                if (x.len.is_int() && int_sign(x.len) < 0) x.len = Value();
            }
        }
        if (!r.cause) {
            x.cause = cause;
            x.line = line;
            x.was = r.len.nil() ? r.start : mem::make_range(r.start, r.len);
        }
        return x;
    }

    // the conditions of w that are known before the line (zero: the words
    // zero there), into out; false: one of them doesn't hold - what is read
    // under them isn't read on this path
    bool conditions(const alg::Facts& w, const ZeroWords& zero, alg::Facts& out) {
        if (w.empty()) {
            out = w;
            return true;
        }
        for (const Was& c : conditions_)
            if (c.was == w.identity()) {
                out = c.is.is;
                return c.is.hold;
            }
        LiveState& st = cx().state<LiveState>();
        const Key3 key{line_.raw(), point_, w.identity()};
        const Conditions* known_so = line_.nil() ? nullptr : st.before_it.find(key);
        const Conditions r = known_so ? *known_so : said(w, zero);
        if (!known_so && !line_.nil()) st.before_it.put(key, r);
        conditions_.push_back(Was{w.identity(), r});
        out = r.is;
        return r.hold;
    }

private:
    Conditions said(const alg::Facts& w, const ZeroWords& zero) {
        SmallVec<alg::Fact, 32> v;
        w.to_vector(v);
        Conditions r{{}, true};
        const auto add = [&](const alg::Fact& f, Value c) {
            c = zeroed(c, zero);
            if (c.is_int() || c.is_bool()) {
                if (c.is_int() ? int_sign(c) == 0 : c.is_false()) r.hold = false;
                return;
            }
            if (exp_size(c, kMaxTest) > kMaxTest) return;
            r.is = c == f.a ? r.is.with(f) : r.is.with_cond(c);
        };
        SmallVec<alg::Fact, 8> left;
        for (const alg::Fact& f : v) {
            if (const Value c = exact(f.a); !c.nil())
                add(f, c);
            else
                left.push_back(f);
        }
        // (the others where these hold, then where those hold too: that the
        // offset a call returned is within what was copied of it is said by its
        // bytes, and what is read there - a length, checked in turn - by that)
        for (bool more = !left.empty(); more && !r.is.empty();) {
            more = false;
            const alg::Facts known = r.is;
            SmallVec<alg::Fact, 8> still;
            for (const alg::Fact& f : left) {
                const Value c = exact_where(f.a, known);
                if (c.nil()) {
                    still.push_back(f);
                    continue;
                }
                add(f, c);
                more = true;
            }
            left = still;
        }
        return r;
    }

    void assign(std::span<const Value> names, std::span<const Value> values) {
        for (usize i = 0; i < names.size(); ++i) values_.add(names[i], values[i]);
    }

    Value compute(Value e, const alg::Facts* facts) {
        const u32 changed = s_.writes & summary(e).reads;
        if (!values_.empty()) return changed & ~S_VARS ? Value() : values_(e);
        if (!write_.nil()) return changed & ~S_MEM ? Value() : written(e, facts);
        return changes(s_, summary(e), facts) ? Value() : e;
    }

    // e with each of its reads of memory as it is before the write: what the
    // write leaves, or what it writes there
    Value written(Value e, const alg::Facts* facts) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return e;
        if (e.is(Op::INTERNAL) || e.is(Op::LEAVE)) return Value();  // (reads all of it)
        const Key2 key{e.raw(), facts ? facts->identity() : 0};
        if (const Value* x = written_.find(key)) return *x;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false, known = true;
        for (Value a : e.args()) {
            const Value x = written(a, facts);
            if (x.nil() && !a.nil()) {
                known = false;
                break;
            }
            changed |= x != a;
            args.push_back(x);
        }
        Value r;
        if (known) {
            r = !changed      ? e
                : e.is_list() ? mk_list(args.span(), ListKind(e.node()->op))
                              : alg::apply(e.op(), args.span());
            if (r.is(Op::MEM, 1)) r = word_before(r, facts);
        }
        written_.put(key, r);
        return r;
    }
    // a read of memory after the write, at a place read before it
    Value word_before(Value read, const alg::Facts* facts) const {
        const Value q = read[0], w = write_[0];
        if (!q.is(Op::RANGE, 2)) return Value();
        if (overlaps(w, q) == Tri::False || (facts && mem::overlaps(w, q, facts) == Tri::False)) return read;
        if (!q[1].is_small() || q[1].small_val() <= 0 || q[1].small_val() > 32) return Value();
        if (mem::contains(w, q, facts) != Tri::True) return Value();
        const Value from = alg::sub(q[0], w[0]);
        const auto b = mem::slice(mem::sized(w[1], write_[1]), from, alg::add(from, q[1]), facts);
        if (!b) return Value();
        const auto x = mem::as_word(*b);
        return x ? *x : Value();
    }

    // An expression at most e where f holds (what is known after the line),
    // that exact() says; 0 at the least.
    Value low(Value e, const alg::Facts& f, u32 depth) {
        if (!exact(e).nil()) return e;
        if (depth < kMaxDepth)
            if (const Value x = sum_bound(e, f, depth, false); !x.nil()) return x;
        return least(e, f);
    }
    // One at least e; NIL when none is known.
    Value high(Value e, const alg::Facts& f, u32 depth) {
        if (!exact(e).nil()) return e;
        if (depth < kMaxDepth)
            if (const Value x = sum_bound(e, f, depth, true); !x.nil()) return x;
        return most(e, f);
    }
    // e, a sum, with each term exact() doesn't say as a bound of it: at most
    // e (at least: up). Proven by the comparison of the two - or term by
    // term: a term's bound is at most (at least) the term as a word, so the
    // sum of the bounds is at most (at least) e's as an integer; where e's
    // integer, the bounds' and their sum's are words (no wrap), so are the
    // words.
    Value sum_bound(Value e, const alg::Facts& f, u32 depth, bool up) {
        const alg::Top top = alg::memory_top();
        const alg::Linear l = alg::linear(e);
        SmallVec<Value, 8> parts{l.constant};
        bool words = true;
        for (const alg::LinTerm& t : l.terms) {
            Value b = t.term;
            if (exact(b).nil()) {
                b = (EvmInt(t.coeff).sign() > 0) == up ? term_high(b, f, depth + 1) : term_low(b, f, depth + 1);
                if (b.nil()) return Value();
                words = words && (!b.is(Op::ADD) || alg::is_word(b, top, &f));
            }
            parts.push_back(alg::mul(t.coeff, b));
        }
        const Value x = alg::add(parts.span());
        if (exact(x).nil()) return Value();
        if (up ? le(e, x, &f) : le(x, e, &f)) return x;
        return words && alg::is_word(e, top, &f) && alg::is_word(x, top, &f) ? x : Value();
    }
    Value term_low(Value t, const alg::Facts& f, u32 depth) {
        // a word, or a variable, that has a floor
        if (const Value x = floor_of(t, f); !x.nil() && !x.has_flags(F_MSIZE))
            if (const Value b = low(x, f, depth); b != kZero) return b;
        if (t.is(Op::MASK_SHL, 4) && t[0].is_small() && t[1].is_small() && t[2] == kZero && t[1].small_val() > 0 &&
            t[0].small_val() > 0 && t[0].small_val() + t[1].small_val() == 256) {
            // (the multiple of 2^k at or below a word: it grows with it)
            const Value b = alg::mask(t[0], t[1], kZero, low(t[3], f, depth));
            if (b != kZero && !exact(b).nil()) return b;
        }
        if (t.is(Op::MIN) || t.is(Op::MAX)) {
            // (each operand's: the least, the most, of what they are at least)
            SmallVec<Value, 8> args;
            for (Value a : t.args()) args.push_back(low(a, f, depth));
            const Value b = t.is(Op::MIN) ? alg::min(args.span()) : alg::max(args.span());
            if (!exact(b).nil()) return b;
        }
        return least(t, f);
    }
    Value term_high(Value t, const alg::Facts& f, u32 depth) {
        // a comparison known: t < x, t <= x
        Value by;
        auto test = [&](auto& self, Value c) -> void {
            if (!by.nil() || !c.is_expr()) return;
            if (c.is(Op::AND)) {
                for (Value a : c.args()) self(self, a);
                return;
            }
            if (c.size() != 2) return;
            Value x;
            bool strict = false;
            if ((c.is(Op::LT) || c.is(Op::LE)) && c[0] == t) {
                x = c[1];
                strict = c.is(Op::LT);
            } else if ((c.is(Op::GT) || c.is(Op::GE)) && c[1] == t) {
                x = c[0];
                strict = c.is(Op::GT);
            }
            // (t < x: x isn't 0, x - 1 no wrap)
            if (!x.nil() && !exact(x).nil()) by = strict ? alg::sub(x, Value::small(1)) : x;
        };
        f.each_newest_first([&](const alg::Fact& x) {
            if (x.kind == alg::FactKind::Cond) test(test, x.a.is(Op::BOOL, 1) ? x.a[0] : x.a);
            return by.nil();
        });
        const Value k = most(t, f);
        if (!by.nil() && k.nil()) return by;
        if (!k.nil()) return k;
        if (t.is(Op::MIN)) {
            // (at most each operand)
            for (Value a : t.args())
                if (const Value b = high(a, f, depth); !b.nil()) return b;
        }
        return Value();
    }
    // what t is at least there: its floor, or (r12) what it is wherever the
    // trace reads it
    static Value floor_of(Value t, const alg::Facts& f) {
        const Value here = floor_at(t, f);
        return here.nil() ? alg::near_value(t) : here;
    }
    static Value floor_at(Value t, const alg::Facts& f) {
        if (!f.any_floor()) return Value();
        if (t.is_name()) return alg::var_floor_key(t) ? f.floor_of(t) : Value();
        if (!t.is(Op::MEM, 1) || !t[0].is(Op::RANGE, 2) || t[0][1] != Value::small(32)) return Value();
        if (t[0][0].is_small()) return t[0][0].small_val() >= 0 ? f.floor_of(u64(t[0][0].small_val())) : Value();
        return alg::place_floor_key(t) ? f.floor_of(t) : Value();
    }
    // the constant e is at least, at most (NIL: none that says something)
    static Value least(Value e, const alg::Facts& f) {
        const alg::Range r = alg::range(e, alg::memory_top(), &f);
        return r.lo.sign() > 0 && r.lo.fits_i64() ? r.lo.value() : kZero;
    }
    static Value most(Value e, const alg::Facts& f) {
        const alg::Range r = alg::range(e, alg::memory_top(), &f);
        return r.hi.fits_i64() && r.hi.to_i64() < (i64(1) << 40) ? r.hi.value() : Value();
    }

    const EffectSummary& s_;
    const alg::Facts* floors_ = nullptr;
    loops::detail::Subst values_;  // the variables an assignment sets, their values
    Value write_;                  // the write of memory the line is
    Value line_;  // (NIL: a loop's iterations, its setvars - nothing remembered)
    u64 point_ = 0;
    Memo<Key2, Value> exact_, written_;  // (by the expression and the facts)
    struct Was {
        u64 was;
        Conditions is;
    };
    std::vector<Was> conditions_;
};

// ---- the conditions ----------------------------------------------------------------------------

}  // namespace

void LowBytes::add(i64 from, i64 to) noexcept {
    for (i64 k = from; k < to; ++k) bits_[k / 64] |= u64(1) << (k % 64);
}

LowBytes LowBytes::in(Value w) {
    LowBytes r;
    if (!w.is(Op::RANGE, 2) || !w[0].is_small() || !w[1].is_small()) return r;
    const i64 a = w[0].small_val(), n = w[1].small_val();
    if (a < 0 || a >= kEnd || n <= 0) return r;
    r.add((a + 3) / 4, (n >= kEnd - a ? kEnd : a + n) / 4);
    return r;
}

LowBytes LowBytes::of(i64 a, i64 n) {
    LowBytes r;
    if (a < kEnd && n > 0) r.add(a / 4, (std::min(a + n, kEnd) + 3) / 4);
    return r;
}

std::optional<LowBytes> LowBytes::of(Value w) {
    if (!w.is(Op::RANGE, 2) || !w[0].is_small() || !w[1].is_small()) return std::nullopt;
    const i64 a = w[0].small_val(), n = w[1].small_val();
    if (a < 0 || a >= kEnd || n <= 0 || n > kEnd - a) return std::nullopt;
    return of(a, n);
}

// (a word compared, or known to be 0 or not to be - not a truth value: a
// flag, a call's success)
bool LiveMemory::says_something(Value c) {
    for (const alg::CondBound& b : alg::cond_bounds(c))
        if (!b.x.is_int() && !alg::is_bool(b.x)) return true;
    while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) c = c[0];
    switch (c.op()) {
        case Op::LT:
        case Op::GT:
        case Op::LE:
        case Op::GE: return c.size() == 2 && !c[0].is_int() && !c[1].is_int();
        // (a signed one bounds a word below 2^255: one read from memory, or a
        // variable, may have such a value where the condition is asked; and how
        // much of a length is left past an offset, a sum: as_words)
        case Op::SLT:
        case Op::SGT:
        case Op::SLE:
        case Op::SGE:
            return c.size() == 2 && ((!c[0].is_int() && !c[1].is_int()) || c.has_flags(F_MEM | F_VAR) || c[0].is(Op::ADD) || c[1].is(Op::ADD));
        default: return false;
    }
}

// (r12) A signed test that a word is at least a number from 0 up - `size - _2 >='
// 288`, a decoder's - as the comparison of places reads it: the word isn't
// negative, so it is that number to 2^255 - 1 as it stands.
static Value as_words(Value c) {
    const bool left = c.is(Op::SGE, 2) || c.is(Op::SGT, 2), right = c.is(Op::SLE, 2) || c.is(Op::SLT, 2);
    if (!left && !right) return c;
    const Value x = c[left ? 0 : 1], k = c[left ? 1 : 0];
    if (x.is_int() || !k.is_small() || k.small_val() < 0) return c;
    return mk(Op::AND, mk(c.is(Op::SGT) || c.is(Op::SLT) ? Op::GT : Op::GE, x, k),
              mk(Op::LE, x, (EvmInt::pow2(255) - EvmInt(1)).value()));
}

alg::Facts LiveMemory::with_condition(const alg::Facts& when, Value c, u32 most, u64 of) {
    if (!most) most = kMaxConditions;
    c = as_words(c);
    bool there = false;
    when.each_newest_first([&](const alg::Fact& f) {
        there = f.a == c;
        return !there;
    });
    if (there) return when;
    if (when.size() < most) return when.with_cond(c);
    SmallVec<alg::Fact, 32> v;
    when.to_vector(v);
    usize over = v.size() + 1 - most;
    // (those about nothing the place is made of first: a buffer past six lengths,
    // each checked where it was read - what bounds it is these checks, not the
    // tests of twelve other words between them)
    SmallVec<char, 32> gone;
    for (usize i = 0; i < v.size(); ++i) {
        gone.push_back(of && over && !(atoms(v[i].a) & of));
        over -= gone.back();
    }
    if (over && of && !(atoms(c) & of)) return when;
    alg::Facts r;
    for (usize i = 0; i < v.size(); ++i) {
        if (gone[i]) continue;
        if (over)
            --over;
        else
            r = r.with(v[i]);
    }
    return r.with_cond(c);
}

namespace {

// ---- the places read ----------------------------------------------------------------------------

// each place v reads memory at; false: anywhere
bool places_read(Value v, MemoSet<Value>& seen, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list()) || !(summary(v).reads & S_MEM) || !seen.add(v)) return true;
    if (v.is(Op::INTERNAL) || v.is(Op::LEAVE)) return false;
    check_stack();
    if (v.is(Op::MEM, 1)) {
        if (!v[0].is(Op::RANGE, 2)) return false;
        out.push_back(v[0]);
    }
    for (Value a : v.args())
        if (!places_read(a, seen, out)) return false;
    return true;
}

}  // namespace

alg::Facts common_conditions(const alg::Facts& a, const alg::Facts& b) {
    if (a.empty() || a.identity() == b.identity()) return a;
    if (b.empty()) return b;
    const Key2 key{a.identity(), b.identity()};
    if (const alg::Facts* r = cx().state<LiveState>().common.find(key)) return *r;
    SmallVec<alg::Fact, 32> v;
    a.to_vector(v);
    alg::Facts r;
    for (const alg::Fact& f : v)
        if (b.contains(f)) r = r.with(f);
    cx().state<LiveState>().common.put(key, r);
    return r;
}

bool covers(const LiveRange& r, const LiveRange& x, const alg::Facts* floors) {
    bool all = is_all(r) || (r.start == x.start && (r.len.nil() || r.len == x.len));
    if (!all) {
        // (told at once: by the numbers of two places of one base; where
        // nothing orders their starts)
        const LiveState::Ends a = ends_with(r.start, r.len, nullptr), b = ends_with(x.start, x.len, nullptr);
        if (!a.start.base.nil() && a.start.base == b.start.base) {
            if (a.start.at > b.start.at) return false;
            all = r.len.nil() || (a.len >= 0 && b.len >= 0 && b.start.at + b.len <= a.start.at + a.len);
            if (!all && a.len >= 0 && b.len > 0) return false;
        } else {
            const mem::Known known[1] = {mem::known_of(x.when)};
            const bool floored = floors && floors->any_floor();
            if ((!floored || floors->floors_only()) && mem::unordered(a.start, b.start, known) &&
                (!floored || mem::unordered(ends_with(r.start, r.len, floors).start, ends_with(x.start, x.len, floors).start, known)) &&
                !(alg::least_values_on() && alg::least_le(r.start, x.start)))
                return false;
        }
    }
    if (!among(r.when, x.when) || leaves_out(r, x)) return false;
    if (all) return true;
    const alg::Facts f = both(floors, x.when);
    if (r.len.nil()) return le(r.start, x.start, &f);
    if (x.len.nil()) return false;
    return mem::contains(mem::make_range(r.start, r.len), mem::make_range(x.start, x.len), &f) == Tri::True;
}

// ---- a loop's head --------------------------------------------------------------------------------

namespace {

// the CONTINUEs of the loop id in v, its nested lists' with them
void continues_of(Value v, Value id, SmallVec<Value, 8>& out) {
    if (!v.is_list() || !v.has_flags(F_LOOPCTL)) return;
    check_stack();
    for (Value l : v.args()) {
        if (l.is(Op::CONTINUE, 2) || l.is(Op::GOTO, 2)) {
            if (l[0] == id && std::find(out.begin(), out.end(), l) == out.end()) out.push_back(l);
        } else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            continues_of(l[1], id, out);
            continues_of(l[2], id, out);
        } else if (l.is(Op::WHILE, 4)) {
            continues_of(l[1], id, out);
        } else if (l.is(Op::LOOP_PATH)) {
            continues_of(l[0], id, out);
        }
    }
}

}  // namespace

LoopHead::LoopHead(Value loop, const alg::Facts* floors) : loop_(loop) {
    if (!floors) return;
    before_ = *floors;
    head_ = floor_loop(before_, loop);
    writes_ = floor_loop_inside(before_, loop);
}

LiveRange LoopHead::bound(const LiveRange& r) const {
    // (what changes between two heads: what the iterations that get back to
    // it write, placed with what holds where they write)
    Before at(loops::summary(loop_).cont_effects, &writes_);
    LiveRange x = at(r, head_, "a loop moves it", loop_);
    (void)at.conditions(r.when, ZeroWords{}, x.when);
    return x;
}

LiveRange LoopHead::bound_inside(const LiveRange& r) const {
    // (its lines anywhere in it, on every path)
    if (!all_) all_ = floor_loop_inside(before_, loop_, true);
    Before at(summary(loop_), &*all_);
    LiveRange x = at(r, *all_, "a loop moves it", loop_);
    (void)at.conditions(r.when, ZeroWords{}, x.when);
    return x;
}

LiveRange raw_loop_bound(const LiveRange& r, const EffectSummary& e, Value line) {
    Before at(e, nullptr);
    LiveRange x = at(r, alg::Facts{}, "a loop moves it", line);
    (void)at.conditions(r.when, ZeroWords{}, x.when);
    return x;
}

const LoopHead::Moves& LoopHead::moves() const {
    if (moves_) return *moves_;
    moves_.emplace();
    Moves& m = *moves_;
    if (const auto i = loops::induction(loop_)) m.trips = i->trips;
    // (its counter places memory: below 2^64, as positions are)
    if (m.trips.nil())
        if (const auto i = loops::detail::induction_at(loop_, alg::memory_top(), &head_, nullptr)) m.trips = i->trips;
    loops::detail::setvar_names(loop_[3], m.names);
    continues_of(loop_[1], loop_[2], m.conts);
    bool ok = false;
    m.others = loops::detail::but_vars(loops::summary(loop_).cont_effects, m.names.span(), ok);
    if (!ok || m.conts.empty()) m.trips = Value();
    return m;
}

std::optional<std::pair<Value, i64>> LoopHead::last(Value e, bool runs) const {
    const Moves& m = moves();
    if (m.trips.nil()) return std::nullopt;
    std::optional<i64> by;
    for (Value c : m.conts) {
        const auto d = loops::detail::move_of(e, m.names.span(), c[1], m.others);
        if (!d || !d->is_small() || d->small_val() < 0 || (by && *by != d->small_val())) return std::nullopt;
        by = d->small_val();
    }
    // (iteration j, from 0: its value at the start plus j times by)
    const Value first = loops::detail::at(e, m.names.span(), loop_[3]);
    const Value more = runs ? alg::sub(m.trips, Value::small(1)) : m.trips;
    const Value x = alg::add(first, alg::mul(Value::small(*by), more));
    // (said at every head as before the loop: made of what no iteration changes)
    if (changes(loops::summary(loop_).cont_effects, summary(x), &writes_)) return std::nullopt;
    return std::pair{x, *by};
}

bool LoopHead::runs(const LiveRange& r) const {
    bool in = false;
    r.when.each_newest_first([&](const alg::Fact& f) {
        in = f.a == loop_[0];
        return !in;
    });
    return in;
}

std::optional<LiveRange> LoopHead::onward(const LiveRange& r) const {
    if (r.len.nil()) return std::nullopt;
    const bool in = runs(r);
    const auto start = last(r.start, in), end = last(alg::add(r.start, r.len), in);
    if (!start || !end || start->second != end->second) return std::nullopt;
    LiveRange x = r;
    x.len = alg::sub(end->first, r.start);
    onward_.push_back(Onward{r.start, r.len, end->first, in});
    return x;
}

bool LoopHead::made(const LiveRange& r, const LiveRange& range) const {
    if (range.len.nil() || r.start != range.start || leaves_out(range, r)) return false;
    const Value to = alg::add(range.start, range.len);
    for (const Onward& x : onward_)
        if (x.start == r.start && x.len == r.len && x.to == to && (!x.runs || runs(r)) && among(range.when, r.when)) return true;
    return false;
}

// ---- LiveMemory ------------------------------------------------------------------------------------------

void LiveMemory::everything(const char* cause, Value line) {
    LiveRange r;
    r.start = kZero;
    r.cause = cause;
    r.line = line;
    add(r);
}

void LiveMemory::add(const LiveRange& r) {
    LiveRange x = r;
    describe(x);
    put(x);
}

void LiveMemory::put(const LiveRange& r) {
    if (r.len == kZero) return;
    for (LiveRange& x : ranges_) {
        if (x.start == r.start && x.len == r.len) {
            x.when = common_conditions(x.when, r.when);
            leave_out_less(x, r);
            return;
        }
        if ((is_all(x) && x.when.empty()) || (x.start == r.start && x.len.nil() && among(x.when, r.when))) {
            if (!leaves_out(x, r)) return;
            // (r reads some of what x leaves out: a range of its own where its
            // place is a number, else x leaves out no more than r does)
            if (r.start.is_small()) continue;
            leave_out_less(x, r);
            return;
        }
        if (x.start != r.start) continue;
        if (r.len.nil() && among(r.when, x.when)) {
            LiveRange made = r;
            if (leaves_out_low(r, x)) made.but.keep(x.but);
            made.again = common_places(r.again, x.again);
            x = made;
            return;
        }
    }
    LiveRange made = r;
    if (is_all(r) && r.when.empty()) {
        for (const LiveRange& x : ranges_)
            if (!x.start.is_small()) leave_out_less(made, x);
        std::erase_if(ranges_, [&](const LiveRange& x) { return !leaves_out(made, x); });
    }
    ranges_.push_back(made);
}

void LiveMemory::forget_again() {
    for (LiveRange& r : ranges_) r.again = Value();
}

void LiveMemory::widen(const LiveRange& r, const LoopHead& loop) {
    // one of the head's, read an iteration later: at the same place, or some
    // number of bytes further
    LiveRange* near = nullptr;
    i64 by = 0;
    for (LiveRange& x : ranges_) {
        // (the same bytes, but for those it leaves out)
        if (x.start == r.start && x.len == r.len && among(x.when, r.when)) {
            leave_out_less(x, r);
            return;
        }
        const auto d = alg::const_diff(r.start, x.start);
        if (!d || !d->is_small() || d->small_val() < 0) continue;
        if (near && d->small_val() >= by) continue;
        near = &x;
        by = d->small_val();
    }
    if (near) {
        // from where this iteration reads it on: to where the last one does,
        // where that is known (r, then, is near an iteration later)
        LiveRange x = *near;
        if (auto on = loop.onward(*near); on && r.len == near->len) {
            x = *on;
        } else if (by == 0 && r.len.is_small() && near->len.is_small()) {
            if (r.len.small_val() > near->len.small_val()) x.len = r.len;
        } else {
            x.len = Value();
        }
        x.when = common_conditions(near->when, r.when);
        leave_out_less(x, r);
        if (!x.cause) {
            x.cause = "a loop moves it";
            x.line = loop.line();
            x.was = near->len.nil() ? near->start : mem::make_range(near->start, near->len);
        }
        *near = x;
        describe(*near);
        return;
    }
    add(loop.bound(r));
}

void LiveMemory::reads(Value v, const Known& known, std::span<const Value> only) {
    const EffectSummary& s = summary(v);
    if ((s.reads | s.reads_any) & S_MSIZE) msize = true;
    if (!(s.reads & S_MEM)) return;
    std::vector<WriteAt> asked;
    for (Value w : only) asked.emplace_back(w, known);
    auto place = [&](Value range) {
        LiveRange r;
        r.start = zeroed(range[0], known.zero);
        r.len = zeroed(range[1], known.zero);
        if (!asked.empty() && std::all_of(asked.begin(), asked.end(), [&](const WriteAt& w) { return w.left(r).nil(); })) return;
        add(r);
    };
    if (!(s.reads_any & S_MEM)) {
        if (!s.mem_reads.nil())
            for (Value r : s.mem_reads.args()) place(r);
        return;
    }
    // (the summary lists a few places: the line's own, all of them)
    MemoSet<Value> seen;
    std::vector<Value> places;
    if (!places_read(v, seen, places)) {
        everything("a line reads anywhere", v);
        return;
    }
    for (Value r : places) place(r);
}

void LiveMemory::unite(const LiveMemory& o) {
    msize = msize || o.msize;
    names.unite(o.names);
    for (const LiveRange& r : o.ranges_) put(r);
}

void LiveMemory::assume(Value cond, bool holds) {
    const Value c = holds ? cond : alg::iszero(cond);
    if (c.is_int() || c.is_bool()) {
        // (no path goes this way: what follows it reads nothing - a loop with
        // no test is left by its BREAKs alone)
        if (alg::eval_bool(c, nullptr) == Tri::False) *this = LiveMemory{};
        return;
    }
    if (ranges_.empty() || !says_something(c)) return;
    // (the conditions a range is read under, with c: none where c can't hold
    // with them - the path that reads it doesn't go this way)
    LiveState& st = cx().state<LiveState>();
    st.room();
    const LiveState::Reads more = all_read({&c, 1});
    std::erase_if(ranges_, [&](LiveRange& r) {
        const u64 of = atoms(r.start) | atoms(r.len);
        const Key3 key{c.raw(), r.when.identity(), of};
        const Conditions* known_so = st.past_test.find(key);
        Conditions is = known_so ? *known_so : Conditions{};
        if (!known_so) {
            const alg::Facts of_it = about(r.when, things(c));
            is = Conditions{with_condition(r.when, c, 0, of), of_it.empty() || alg::eval_bool(c, &of_it) != Tri::False};
            st.past_test.put(key, is);
        }
        if (!is.hold) return true;
        r.when = is.is;
        if (more.reads.nil() || more.reads.size()) {
            describe(r);
        } else {
            r.state |= more.state;
            r.things |= more.things;
        }
        return false;
    });
}

void LiveMemory::before(Value line, const Known& known) {
    const EffectSummary& s = summary(line);
    // (a word is zero before a write that may not be after it)
    const bool zero = known.zero.bits && (s.writes & S_MEM);
    const u32 touched = s.writes | (zero ? S_MEM : 0u);
    // (the places written again: said before the line, or no longer known)
    const bool again = s.writes && std::any_of(ranges_.begin(), ranges_.end(), [](const LiveRange& r) { return !r.again.nil(); });
    if (!again && std::none_of(ranges_.begin(), ranges_.end(), [&](const LiveRange& r) { return (r.state & touched) != 0; })) return;
    const alg::Facts* floors = known.floors;
    std::optional<Before> at;
    std::optional<alg::Facts> after;
    cx().state<LiveState>().room();
    const u64 point = cx().state<LiveState>().before(known);
    if (again) {
        Value was, is;
        for (LiveRange& r : ranges_) {
            if (r.again.nil()) continue;
            if (r.again != was) {
                was = r.again;
                is = was;
                if (s.writes & summary(was).reads) {
                    Memo<Key3, Value>& memo = cx().state<LiveState>().again;
                    const Key3 key{line.raw(), point, was.raw()};
                    if (const Value* x = memo.find(key)) {
                        is = *x;
                    } else {
                        if (!at) at.emplace(line, s, floors, point);
                        SmallVec<Value, 32> v;
                        for (Value w : was.args())
                            if (const Value x = at->exact(w); x.is(Op::RANGE, 2)) v.push_back(x);
                        is = v.empty() ? Value() : mk_list(v.span());
                        memo.put(key, is);
                    }
                }
            }
            r.again = is;
        }
    }
    // r, before the line
    auto say = [&](const LiveRange& r) -> Said {
        if (!at) at.emplace(line, s, floors, point);
        LiveRange x = r;
        x.cause = nullptr;
        alg::Facts when;
        if (!at->conditions(r.when, known.zero, when)) return Said{};
        if (at->exact(r.start) != r.start || (!r.len.nil() && at->exact(r.len) != r.len)) {
            if (!after) after = floors ? floor_transfer(*floors, line) : alg::Facts{};
            x = (*at)(x, *after, "a line moves it", line, when);
        }
        x.when = when;
        describe(x);
        x = zeroed(x, known.zero);
        describe(x);
        return Said{x, true, x.cause != nullptr};
    };
    // (told at once: no variable the line sets is a part of r; the place it
    // writes is apart from each one r reads, none of them a zero word)
    const bool sets = !(touched & ~(S_VARS | S_MSIZE | S_GAS)) && !(s.writes_any & S_VARS) && !s.var_writes.nil();
    const bool writes = line.is(Op::SETMEM, 2) && line[0].is(Op::RANGE, 2) && !(s.writes & ~(S_MEM | S_MSIZE | S_GAS));
    u64 changed = 0;
    if (sets)
        for (Value x : s.var_writes.args()) changed |= bit_of(x);
    struct Placed {
        Value at;
        bool apart;
    };
    SmallVec<Placed, 8> places;
    auto spared = [&](const LiveRange& r) {
        if (sets) return !(r.state & touched & ~S_VARS) && !(r.things & changed);
        if (!writes || r.reads.nil() || (r.state & touched & ~S_MEM)) return false;
        for (Value q : r.reads.args()) {
            auto p = std::find_if(places.begin(), places.end(), [&](const Placed& x) { return x.at == q; });
            if (p == places.end()) {
                const bool held = q.is(Op::RANGE, 2) && q[0].is_small() && q[1].is_small() && q[0].small_val() >= 0 && q[1].small_val() > 0 &&
                                  known.zero.bits && known.zero.holds(u64(q[0].small_val()), u64(q[1].small_val()));
                places.push_back(Placed{q, q.is(Op::RANGE, 2) && !held &&
                                               (overlaps(line[0], q) == Tri::False || (floors && mem::overlaps(line[0], q, floors) == Tri::False))});
                p = places.end() - 1;
            }
            if (!p->apart) return false;
        }
        return true;
    };
    LiveState& st = cx().state<LiveState>();
    std::vector<Said> said(ranges_.size());
    std::vector<char> asked(ranges_.size());
    bool same = true;
    for (usize i = 0; i < ranges_.size(); ++i) {
        const LiveRange& r = ranges_[i];
        if (!(r.state & touched) || spared(r)) continue;
        asked[i] = 1;
        const Key3 key{line.raw(), point, st.range(r).number};
        const Said* known_so = st.said.find(key);
        const Said b = known_so ? *known_so : say(r);
        if (!known_so) st.said.put(key, b);
        said[i] = b;
        same = same && b.read && !b.bound && b.is.start == r.start && b.is.len == r.len && b.is.when.identity() == r.when.identity();
    }
    if (same) return;
    std::vector<LiveRange> was;
    was.swap(ranges_);
    for (usize i = 0; i < was.size(); ++i) {
        const LiveRange& r = was[i];
        if (!asked[i]) {
            put(r);
            continue;
        }
        const Said& b = said[i];
        if (!b.read) continue;
        LiveRange x = b.is;
        x.but = r.but;
        x.again = r.again;
        if (!b.bound || r.cause) {
            x.cause = r.cause;
            x.line = r.line;
            x.was = r.was;
        }
        put(x);
    }
}

void LiveMemory::before_setvars(Value setvars) {
    if (ranges_.empty() || !setvars.is_list() || setvars.size() == 0) return;
    Before at(setvars, summary(setvars));
    std::vector<LiveRange> was;
    was.swap(ranges_);
    for (const LiveRange& r : was) {
        LiveRange x = at(r, alg::Facts{}, "a loop's start moves it", setvars);
        if (at.conditions(r.when, ZeroWords{}, x.when)) add(x);
    }
}

namespace {

// the bytes of w are all written at one of the places: the same, or w is within
// it by the numbers of two places of one base
bool written_again(Value places, Value w) {
    const LiveState::Ends in = ends_with(w[0], w[1], nullptr);
    for (Value x : places.args()) {
        if (x == w) return true;
        if (in.len <= 0 || in.start.base.nil()) continue;
        const LiveState::Ends out = ends_with(x[0], x[1], nullptr);
        if (out.start.base == in.start.base && out.start.at <= in.start.at && in.start.at + in.len <= out.start.at + out.len) return true;
    }
    return false;
}

}  // namespace

bool LiveMemory::meets(Value w, const Known& known, const LiveRange** which) {
    bool any = false;
    left_.assign(ranges_.size(), Value());
    const std::optional<LowBytes> low = LowBytes::of(w);
    cx().state<LiveState>().room();
    const WriteAt at(w, known);
    Value places;
    bool within = false;
    for (usize i = 0; i < ranges_.size(); ++i) {
        // (each of its bytes written again before it is read there)
        if (low && ranges_[i].but.has(*low)) continue;
        if (const Value again = ranges_[i].again; !again.nil()) {
            if (again != places) {
                places = again;
                within = written_again(again, w);
            }
            if (within) continue;
        }
        left_[i] = at.left(ranges_[i]);
        if (left_[i].nil()) continue;
        if (which && !any) *which = &ranges_[i];
        any = true;
    }
    return any;
}

void LiveMemory::overwrite(Value w) {
    const LowBytes low = LowBytes::in(w);
    bool cut = false;
    Value places, with;  // (the last list, with w)
    for (usize i = 0; i < ranges_.size(); ++i) {
        if (left_[i].nil()) continue;
        cut = cut || left_[i] != kZero;
        if (left_[i] != kZero) continue;
        // (what w leaves of it isn't one range or two: it, but w's bytes)
        LiveRange& x = ranges_[i];
        if (low.any()) {
            x.but.unite(low);
            continue;
        }
        if (with.nil() || x.again != places) {
            places = x.again;
            with = with_place(places, w);
        }
        x.again = with;
    }
    if (!cut) return;
    std::vector<LiveRange> was;
    was.swap(ranges_);
    for (usize i = 0; i < was.size(); ++i) {
        const Value left = left_[i];
        LiveRange x = was[i];
        if (left.nil() || left == kZero) {
            put(x);
            continue;
        }
        for (u32 k = 0; k + 1 < left.size(); k += 2) {
            x.start = left[k];
            x.len = left[k + 1] == Value::small(-1) ? Value() : left[k + 1];
            add(x);
        }
    }
}

void LiveMemory::fit(const alg::Facts* floors) {
    if (ranges_.size() <= kMaxRanges) return;
    // the ranges by what their starts are made of but a constant (base), in
    // each such family by that constant; end: past the last byte (kOn: from
    // the start on, or a length that isn't a number)
    constexpr i64 kOn = i64(1) << 62;
    constexpr usize kFit = kMaxRanges / 2;
    struct Part {
        i64 at, end;
        LiveRange r;
    };
    struct Family {
        Value base;
        std::vector<Part> parts;
    };
    std::vector<Family> families;
    std::vector<LiveRange> others;
    for (const LiveRange& r : ranges_) {
        poll();
        alg::Linear l = alg::linear(r.start);
        if (!l.constant.is_small() || std::abs(l.constant.small_val()) > (i64(1) << 48) ||
            (r.len.is_small() && r.len.small_val() > (i64(1) << 48))) {
            others.push_back(r);
            continue;
        }
        const i64 at = l.constant.small_val();
        l.constant = kZero;
        const Value base = alg::from_linear(l);
        auto it = std::find_if(families.begin(), families.end(), [&](const Family& f) { return f.base == base; });
        if (it == families.end()) it = families.insert(families.end(), Family{base, {}});
        it->parts.push_back(Part{at, r.len.is_small() ? at + r.len.small_val() : kOn, r});
    }
    // b's bytes, and those between, with a's (a before b)
    auto join = [](Part& a, const Part& b, bool more) {
        a.end = std::max(a.end, b.end);
        a.r.len = a.end == kOn ? Value() : Value::small(a.end - a.at);
        a.r.when = common_conditions(a.r.when, b.r.when);
        leave_out_less(a.r, b.r);
        if (more && !a.r.cause) {
            a.r.cause = "too many ranges";
            a.r.line = b.r.start;
        }
    };
    usize n = others.size();
    for (Family& f : families) {
        std::stable_sort(f.parts.begin(), f.parts.end(), [](const Part& a, const Part& b) { return a.at < b.at; });
        // next to each other: one range (a length that isn't a number stays
        // as it is: nothing says where it ends)
        std::vector<Part> out;
        for (const Part& p : f.parts) {
            const bool known = p.end != kOn || p.r.len.nil();
            if (!out.empty() && (out.back().end != kOn || out.back().r.len.nil()) && known && p.at <= out.back().end &&
                (p.r.when == out.back().r.when))
                join(out.back(), p, false);
            else
                out.push_back(p);
        }
        f.parts.swap(out);
        n += f.parts.size();
    }
    // the last two of the largest family, with what is between them
    while (n > kFit) {
        poll();
        Family* most = nullptr;
        for (Family& f : families)
            if (f.parts.size() > 2 && (!most || f.parts.size() > most->parts.size())) most = &f;
        if (!most) break;
        const Part last = most->parts.back();
        most->parts.pop_back();
        join(most->parts.back(), last, true);
        --n;
    }
    ranges_.clear();
    for (const Family& f : families)
        for (const Part& p : f.parts) add(p.r);
    for (const LiveRange& r : others) add(r);
    if (ranges_.size() <= kMaxRanges) return;
    // those at constants kept; the others, from the least constant one of
    // them may start at
    std::vector<LiveRange> was;
    was.swap(ranges_);
    LiveRange on;
    bool any = false;
    EvmInt lo;
    for (const LiveRange& r : was) {
        if (r.start.is_int()) {
            add(r);
            continue;
        }
        const alg::Facts f = both(floors, r.when);
        const alg::Range x = alg::range(r.start, alg::memory_top(), &f);
        if (!any || x.lo < lo) lo = x.lo;
        LiveRange out = r;
        if (any) leave_out_less(out, on);
        any = true;
        if (!on.cause) on = r;
        on.but = out.but;
        on.again = out.again;
    }
    if (any) {
        on.start = lo.sign() > 0 && lo.fits_i64() ? lo.value() : kZero;
        on.len = Value();
        on.when = alg::Facts{};
        if (!on.cause) on.cause = "too many ranges";
        add(on);
    }
    if (ranges_.size() > kMaxRanges) everything("too many ranges", Value());
}

}  // namespace pan::simplify
