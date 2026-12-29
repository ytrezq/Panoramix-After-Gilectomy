// (r12) What two paths leave at the places of their merge variables: see
// joined.hpp.
#include "simplify/joined.hpp"

#include <algorithm>
#include <optional>
#include <utility>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/linear.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

// ---- the reads of a trace through its variables --------------------------------------------

PlaceReads::PlaceReads(Value trace) {
    walk(trace);
    // (the variables one is set from, up the chain: a pass reads each copy
    // once - a chain of joins longer than the passes is looked at less far)
    constexpr int kPasses = 8;
    constexpr usize kMaxReads = 4096;
    for (int pass = 0; pass < kPasses; ++pass) {
        bool more = false;
        for (const Copy& c : copies_) {
            if (places_.contains(c.name)) more |= places_.add(c.of);
            if (ranges_.contains(c.name)) more |= ranges_.add(c.of);
            for (usize i = 0, n = reads_.size(); i < n && reads_.size() < kMaxReads; ++i) {
                if (reads_[i].name != c.name) continue;
                const Read r{c.of, reads_[i].at + c.add, reads_[i].len};
                if (std::find(reads_.begin(), reads_.end(), r) != reads_.end()) continue;
                reads_.push_back(r);
                more = true;
            }
        }
        if (!more) break;
    }
}

void PlaceReads::names_in(Value v, MemoSet<Value>& out, MemoSet<Value>& seen) {
    if (v.is_name()) {
        out.add(v);
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
    check_stack();
    for (Value a : v.args()) names_in(a, out, seen);
}

void PlaceReads::walk(Value v) {
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen_.add(v)) return;
    check_stack();
    if (v.is(Op::RANGE, 2)) {
        const alg::Linear l = alg::linear(v[0]);
        for (const alg::LinTerm& t : l.terms)
            if (t.term.is_name() && t.coeff == Value::small(1)) places_.add(t.term);
        names_in(v, ranges_, seen_ranges_);
    }
    if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2)) {
        const alg::Linear l = alg::linear(v[0][0]);
        if (l.terms.size() == 1 && l.terms[0].term.is_name() && l.terms[0].coeff == Value::small(1) && l.constant.is_small() &&
            l.constant.small_val() >= 0)
            reads_.push_back({l.terms[0].term, l.constant.small_val(), v[0][1].is_small() ? v[0][1].small_val() : -1});
    }
    if (v.is(Op::SETVAR, 2) && v[0].is_name() && v[1].has_flags(F_VAR)) {
        const alg::Linear l = alg::linear(v[1]);
        if (l.terms.size() == 1 && l.terms[0].term.is_name() && l.terms[0].coeff == Value::small(1) && l.constant.is_small() &&
            l.terms[0].term != v[0])
            copies_.push_back({v[0], l.terms[0].term, l.constant.small_val()});
    }
    for (Value a : v.args()) walk(a);
}

bool PlaceReads::word(Value name, i64 at) const {
    for (const Read& r : reads_)
        if (r.name == name && r.at < at + 32 && (r.len < 0 || r.at + r.len > at)) return true;
    return false;
}

namespace {

// ---- the variables an arm ends with -------------------------------------------------------

constexpr u32 kMaxEndLines = 64;  // (the lines of an arm looked at, from its end)

// the variables the lines that end an arm set, each with the value it has
// there - what the line that set it last gave it, where nothing after changes
// what that reads; NIL otherwise (a join inside the arm, a loop...)
struct Ends {
    struct Set {
        Value name, value;
    };
    SmallVec<Set, 8> sets;
    const Set* find(Value name) const {
        for (const Set& s : sets)
            if (s.name == name) return &s;
        return nullptr;
    }
    // (what the variable holds at the arm's end, said there: itself at least)
    Value of(Value name) const {
        const Set* s = find(name);
        return s && !s->value.nil() ? s->value : name;
    }
};

// (after: what the lines past these may change; a check on the way - an if
// one of whose branches ends -: the lines of the branch that goes on are the
// lines before those after it; an if both of whose branches go on - a join more
// than two paths reach is a nest of them, each setting its variables, `if a: p = x
// else: ..; if b: p = y, q = 1 else: p = y, q = 0` -: what both leave a variable at)
constexpr u32 kMaxEndIfs = 4;  // (such ifs, one in the other)
bool ends_of(Value list, EffectSummary& after, u32& budget, Ends& out, u32 depth = 0) {
    if (!list.is_list()) return true;
    check_stack();
    for (u32 i = list.size(); i-- > 0;) {
        if (budget == 0) return false;
        --budget;
        const Value l = list[i];
        if (l.is(Op::SETVAR, 2) && l[0].is_name()) {
            if (!out.find(l[0])) out.sets.push_back({l[0], changes(after, summary(l[1])) ? Value() : l[1]});
            after = combine(after, summary(l), true);
            continue;
        }
        const bool test = l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3);
        if (test && ends(l[1]) != ends(l[2])) {
            if (!ends_of(ends(l[1]) ? l[2] : l[1], after, budget, out, depth)) return false;
            continue;
        }
        const EffectSummary& s = summary(l);
        if (s.writes & S_VARS) {
            if ((s.writes_any & S_VARS) || s.var_writes.nil()) return false;
            Ends arm[2];
            bool whole = test && !ends(l[1]) && depth < kMaxEndIfs;
            for (u32 k = 0; k < 2 && whole; ++k) {
                EffectSummary past = after;
                whole = ends_of(l[k + 1], past, budget, arm[k], depth + 1);
            }
            for (Value n : s.var_writes.args()) {
                if (out.find(n)) continue;
                const Ends::Set *a = whole ? arm[0].find(n) : nullptr, *b = whole ? arm[1].find(n) : nullptr;
                out.sets.push_back({n, a && b && a->value == b->value ? a->value : Value()});
            }
        }
        after = combine(after, s, true);
    }
    return true;
}

// ---- the places ---------------------------------------------------------------------------

constexpr i64 kMaxOffset = 4096;     // (the bytes looked at from a variable's place)
constexpr usize kMaxVars = 16;       // (the merge variables of a join)
constexpr usize kMaxFacts = 32, kMaxNames = 12, kMaxChecks = 96;

struct Merged {
    Value name, t, e;  // the variable, its values at the end of the arms
};

// v with x read as y
Value read_as(Value v, Value x, Value y) {
    if (v == x) return y;
    if (!(v.is_expr() || v.is_list())) return v;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : v.args()) {
        const Value n = read_as(a, x, y);
        changed |= n != a;
        args.push_back(n);
    }
    return changed ? simplify_exp(mk_like_checked(v, args.span())) : v;
}
// v with x (NIL: nothing) read as 0
Value zeroed(Value v, Value x) { return x.nil() ? v : read_as(v, x, Value::small(0)); }

// the constant b is past a, when it is one of [0, kMaxOffset)
std::optional<i64> offset(Value b, Value a) {
    const auto d = alg::const_diff(b, a);
    if (!d || !d->is_small() || d->small_val() < 0 || d->small_val() >= kMaxOffset) return std::nullopt;
    return d->small_val();
}

bool same_bytes(Value a, Value b) {
    if (a == b) return true;
    const std::optional<Value> x = mem::as_word(a), y = mem::as_word(b);
    return x && y && *x == *y;
}


bool mentions(Value v, Value x) {
    if (v == x) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    check_stack();
    for (Value a : v.args())
        if (mentions(a, x)) return true;
    return false;
}

// bytes are none where len, as it is written, is 0: `len` of them by what they are
// made of (a string of the storage is as long as its slot says, whatever a variable
// that held its length is on another path; 32 * k bytes of words of the storage as
// many as k says)
bool as_many(Value bytes, Value len) {
    const std::optional<Value> w = mem::width_of(bytes);
    return w && *w == len;
}

}  // namespace

std::vector<std::pair<Value, Value>> arm_ends(Value list) {
    Ends ends;
    EffectSummary after;
    u32 budget = kMaxEndLines;
    (void)ends_of(list, after, budget, ends);
    std::vector<std::pair<Value, Value>> r;
    for (const Ends::Set& s : ends.sets)
        if (!s.value.nil()) r.emplace_back(s.name, s.value);
    return r;
}

Joined join_arms(const ArmEnd& t, const ArmEnd& e, std::span<const Value> after, const PlaceReads& reads,
                 std::span<const u64> pointers, const std::function<Value()>& fresh) {
    Joined out;
    Ends et, ee;
    {
        EffectSummary a, b;
        u32 na = kMaxEndLines, nb = kMaxEndLines;
        (void)ends_of(t.list, a, na, et);
        (void)ends_of(e.list, b, nb, ee);
    }
    // the merge variables the trace's ranges read, in the order the first arm
    // sets them
    SmallVec<Merged, 16> vars;
    auto add = [&](Value n) {
        if (vars.size() >= kMaxVars || !n.is_name(NameKind::TMP) || !reads.in_range(n)) return;
        for (const Merged& m : vars)
            if (m.name == n) return;
        const Value vt = et.of(n), ve = ee.of(n);
        if (vt != ve) vars.push_back({n, vt, ve});
    };
    for (usize i = et.sets.size(); i-- > 0;) add(et.sets[i].name);
    for (usize i = ee.sets.size(); i-- > 0;) add(ee.sets[i].name);
    if (vars.empty()) return out;

    // the variables that keep one difference on both paths
    SmallVec<Value, 16> bases;  // (each variable's base: itself, or the one it is a shift of)
    for (const Merged& m : vars) bases.push_back(m.name);
    for (usize i = 0; i < vars.size(); ++i) {
        if (bases[i] != vars[i].name) continue;
        for (usize j = 0; j < vars.size(); ++j) {
            if (j == i || bases[j] != vars[j].name) continue;
            const Merged &v = vars[i], &w = vars[j];
            // (each arm gave both a value of its own)
            if (v.t == v.name || v.e == v.name || w.t == w.name || w.e == w.name) continue;
            const auto dt = alg::const_diff(w.t, v.t), de = alg::const_diff(w.e, v.e);
            if (!dt || !de || *dt != *de || !dt->is_small() || dt->small_val() < 0 || dt->small_val() >= (i64(1) << 32)) continue;
            // (of two of one value: the one set first)
            if (*dt == Value::small(0) && j < i) continue;
            if (!reads.place(v.name)) continue;
            out.shifts.push_back({w.name, v.name, *dt});
            bases[j] = v.name;
        }
    }

    auto word_read = [&](Value v, i64 k) {
        if (reads.word(v, k)) return true;
        for (const Joined::Shift& s : out.shifts)
            if (s.base == v && k >= s.add.small_val() && reads.word(s.name, k - s.add.small_val())) return true;
        return false;
    };
    // (no line past the if sets the variable again)
    auto kept_after = [&](Value name) {
        bool set = false;
        for (Value l : after) {
            const EffectSummary& x = summary(l);
            if (!(x.writes & S_VARS)) continue;
            if ((x.writes_any & S_VARS) || x.var_writes.nil())
                set = true;
            else
                for (Value w : x.var_writes.args()) set = set || w == name;
        }
        return !set;
    };
    // a variable that holds a word on each path: one both arms end with, no
    // line past the if sets again; the name the walk made in an arm for the
    // word (a join inside it), the other arm to set it too - not one more
    // name set to the first at every level of a chain of ifs; or a new one
    auto name_of = [&](Value wt, Value we) -> Value {
        for (const Joined::Name& n : out.names)
            if (n.in_then == wt && n.in_else == we) return n.name;
        for (const Ends::Set& s : et.sets) {
            if (s.value != wt || ee.of(s.name) != we || !kept_after(s.name)) continue;
            out.names.push_back({s.name, wt, we});
            return s.name;
        }
        if (out.names.size() >= kMaxNames) return Value();
        auto taken = [&](Value n) {
            for (const Joined::Name& x : out.names)
                if (x.name == n) return true;
            return false;
        };
        if (t.own && t.own(wt) && !taken(wt)) {
            out.names.push_back({wt, wt, we, false, true});
            return wt;
        }
        if (e.own && e.own(we) && !taken(we)) {
            out.names.push_back({we, wt, we, true, false});
            return we;
        }
        const Value n = fresh();
        out.names.push_back({n, wt, we, true, true});
        return n;
    };

    // (the word of a pointer that the bytes [p + k, + len) end at or below at
    // the end of each arm - the word read past the join: what it holds on
    // the path that ran; NIL when none does. lt, le: len on each path)
    auto below = [&](const Merged& v, i64 k, Value lt, Value le) -> Value {
        for (u64 a : pointers) {
            const Value range = mem::make_range(Value::small(i64(a)), Value::small(32)), word = mk(Op::MEM, range);
            auto past = [&](const ArmEnd& x, Value at, Value len) {
                const std::optional<Value> w = x.st->read_word(range);
                const Value end = alg::add({x.st->named(at), Value::small(k), zeroed(len, x.zero)});
                return alg::le(end, x.st->named(w ? *w : word), alg::memory_top(), x.st->facts()) == Tri::True;
            };
            if (past(t, v.t, lt) && past(e, v.e, le)) return word;
        }
        return Value();
    };

    usize checks = 0;
    // (the bytes of one arm the other doesn't hold alike, as many as a word
    // says: its place, the arm's (side), what they are)
    struct Open {
        usize var;
        int side;
        i64 k;
        Value len, bytes;
    };
    SmallVec<Open, 8> open;
    for (usize i = 0; i < vars.size(); ++i) {
        const Merged& v = vars[i];
        if (bases[i] != v.name || !reads.place(v.name)) continue;
        // (each arm's bytes, looked for in the other: the else arm's first -
        // where a buffer is usually made)
        for (int side = 0; side < 2; ++side) {
            const ArmEnd &x = side ? t : e, &y = side ? e : t;
            // (a place the arm reads from a word a name holds, `mem[64] + 32`
            // where `_1 = mem[64]`, is that name's: MemState::named)
            const Value ax = x.st->named(side ? v.t : v.e), ay = side ? v.e : v.t;
            for (const auto pieces : {x.st->placed(), x.st->pieces()})
                for (const auto& p : pieces) {
                    if (p.stride) continue;
                    if (out.facts.size() >= kMaxFacts || checks >= kMaxChecks) return out;
                    const Value start = p.range[0].has_flags(F_MEM) ? x.st->named(p.range[0]) : p.range[0];
                    auto k = offset(start, ax);
                    if (!k && ax != v.name) k = offset(start, v.name);
                    if (!k) continue;
                    const Value len = p.range[1], bytes = p.value;
                    if (len.has_flags(F_MEM | F_MSIZE) || bytes.has_flags(F_MEM | F_MSIZE)) continue;
                    const Value at = alg::add(v.name, Value::small(*k));
                    bool dup = false;
                    for (const Joined::Fact& f : out.facts) dup = dup || (f.range[0] == at && f.range[1] == len);
                    if (dup) continue;
                    ++checks;
                    const Value olen = zeroed(len, y.zero);
                    std::optional<Value> got;
                    // (none on the other path: the length is 0 there, and the bytes
                    // as many as it, or as something else that is)
                    bool same = false;
                    if (olen == Value::small(0))
                        if (const std::optional<Value> w = mem::width_of(bytes)) same = *w == len || zeroed(*w, y.zero) == olen;
                    if (!same) {
                        got = y.st->read(mem::make_range(alg::add(ay, Value::small(*k)), olen));
                        if (!got && ay != v.name) got = y.st->read(mem::make_range(at, olen));
                        same = got && same_bytes(*got, zeroed(bytes, y.zero));
                    }
                    if (same) {
                        out.facts.push_back({mem::make_range(at, len), bytes, below(v, *k, len, len), true});
                        continue;
                    }
                    // (a word of a value on each path)
                    Value n;
                    if (got && len == Value::small(32) && !got->has_flags(F_MEM | F_MSIZE) && word_read(v.name, *k)) {
                        const std::optional<Value> wx = mem::as_word(bytes), wy = mem::as_word(*got);
                        if (wx && wy && *wx != *wy) n = side ? name_of(*wx, *wy) : name_of(*wy, *wx);
                    }
                    if (!n.nil())
                        out.facts.push_back({mem::make_range(at, len), mem::sized(len, n), below(v, *k, len, len)});
                    else if (!len.is_int() && !len.is_name() && open.size() < 8)
                        open.push_back({i, side, *k, len, bytes});
                    else if (mem::why_on())
                        out.misses.push_back({mem::make_range(at, len), bytes, got ? *got : Value()});
                }
        }
    }
    // Bytes as many as a word each arm has a value of its own of - the
    // message one arm got back, the empty one of the other: `_n = return_data.size`
    // / `_n = 0`, then `mem[p + 32 len _n]` -: that name's many, the bytes of
    // the arm with the name for its length, where the other arm holds those
    // too with its own (none of them where it is 0).
    // Or as many as such a word says, 32 * n of an array's (`_n = 0` on the path of
    // the empty one): the word the name in how many, and in what they are.
    SmallVec<Joined::Name, 16> names;  // (the names of now, and the variables both arms set)
    if (!open.empty()) {
        for (const Joined::Name& x : out.names) names.push_back(x);
        if (kToldPlaces)
            for (const Ends::Set& s : et.sets) {
                const Value we = ee.of(s.name);
                if (s.value.nil() || s.value == s.name || we == s.name || s.value == we || names.size() >= 16) continue;
                if (std::ranges::none_of(names, [&](const Joined::Name& x) { return x.name == s.name; }) && kept_after(s.name))
                    names.push_back({s.name, s.value, we});
            }
    }
    for (const Open& o : open) {
        const Merged& v = vars[o.var];
        const ArmEnd& y = o.side ? e : t;
        const Joined::Name* n = nullptr;
        for (const Joined::Name& x : names)
            if ((o.side ? x.in_then : x.in_else) == o.len) n = &x;
        if (!n && kToldPlaces && as_many(o.bytes, o.len))
            for (const Joined::Name& x : names) {
                const Value w = o.side ? x.in_then : x.in_else, other = zeroed(o.side ? x.in_else : x.in_then, y.zero);
                if (n || w.is_int() || other != Value::small(0)) continue;
                // (how many by the name: where the length reads the word, or is
                // some times it - the algebra writes 32 * (n & 7) as one mask)
                Value many;
                if (mentions(o.len, w)) {
                    if (read_as(o.len, w, other) == Value::small(0)) many = read_as(o.len, w, x.name);
                } else {
                    for (const i64 k : {32, 64, 96, 128})
                        if (many.nil() && alg::mul(Value::small(k), w) == o.len) many = alg::mul(Value::small(k), x.name);
                }
                if (many.nil() || out.facts.size() >= kMaxFacts) continue;
                // (none on the other path: as many as the name says there too)
                const Value at = alg::add(v.name, Value::small(o.k)), bytes = read_as(read_as(o.bytes, o.len, many), w, x.name);
                if (!as_many(bytes, many)) continue;
                n = &x;
                bool same = true;
                for (const Joined::Fact& f : out.facts) same = same && !(f.range[0] == at && f.range[1] == many);
                if (same)
                    out.facts.push_back({mem::make_range(at, many), bytes,
                                         below(v, o.k, o.side ? o.len : other, o.side ? other : o.len)});
            }
        if (n && (o.side ? n->in_then : n->in_else) != o.len) continue;
        if (!n || out.facts.size() >= kMaxFacts) {
            if (mem::why_on()) out.misses.push_back({mem::make_range(alg::add(v.name, Value::small(o.k)), o.len), o.bytes, Value()});
            continue;
        }
        const Value other = zeroed(o.side ? n->in_else : n->in_then, y.zero);
        const Value bytes = read_as(o.bytes, o.len, n->name);
        // (none where the name is 0: what they are made of has none then either)
        bool same = other == Value::small(0) && as_many(bytes, n->name);
        if (!same) {
            const Value place = alg::add(o.side ? v.e : v.t, Value::small(o.k));
            const std::optional<Value> got = y.st->read(mem::make_range(y.st->named(place), other));
            same = got && same_bytes(*got, zeroed(read_as(o.bytes, o.len, other), y.zero));
        }
        const Value at = alg::add(v.name, Value::small(o.k));
        for (const Joined::Fact& f : out.facts) same = same && !(f.range[0] == at && f.range[1] == n->name);
        if (same)
            out.facts.push_back({mem::make_range(at, n->name), bytes, below(v, o.k, n->in_then, n->in_else)});
    }
    return out;
}

}  // namespace pan::simplify
