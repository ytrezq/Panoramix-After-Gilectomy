// The free-memory floors along a walk of a trace (docs/alloc-floor.md part
// 1; floor.hpp).
#include "simplify/floor.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/call_facts.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/intops.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"
#include "simplify/bounds.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"

namespace pan::simplify {

namespace {

// a floor: of the word at a constant address (key a small int), or of a
// variable (key its name)
struct FloorOf {
    Value key;
    Value floor;
};

void floors_of(const alg::Facts& f, SmallVec<FloorOf, 8>& out) {
    out.clear();
    f.each_newest_first([&](const alg::Fact& x) {
        if (x.kind == alg::FactKind::Floor) out.push_back({x.a, x.b});
        return true;
    });
}

// the floors of f alone
alg::Facts floors_alone(const alg::Facts& f) { return alg::Facts{}.with_floors_of(f); }

Value word_range(u64 a) { return mk(Op::RANGE, Value::small(i64(a)), Value::small(32)); }
Value word_read(u64 a) { return mk(Op::MEM, word_range(a)); }

// the constant address of a write of one word: RANGE(A, 32), A a small int
std::optional<u64> word_at(Value range) {
    if (range.is(Op::RANGE, 2) && range[0].is_small() && range[0].small_val() >= 0 && range[1] == Value::small(32))
        return u64(range[0].small_val());
    return std::nullopt;
}

// the bytes of the word a floor is of: RANGE(A, 32) for a word at a constant
// address, the place's RANGE(P, 32) for a word at a place
// (alg::place_floor_key); NIL for a variable's
Value key_range(Value key) {
    if (key.is_small()) return word_range(u64(key.small_val()));
    if (key.is(Op::MEM, 1)) return key[0];
    return Value();
}

// ---- the words whose floors may decide something (FloorScope) -----------------------------

struct FloorScopes final : ModuleState {
    // what is asked of a trace, sorted: the words whose floors may decide
    // something and (r12) variables of it (Value::raw())
    struct Asked {
        std::vector<u64> words;
        std::vector<u64> joined;  // (those several of its lines set, each to a value of its own)
        std::vector<u64> vars;    // (place_var's)
        std::vector<u64> others;  // (no_place's)
        bool operator==(const Asked&) const = default;
    };
    struct Scope : Asked {
        u64 id = 0;              // 1 + the place of these words in `seen`
        // (r12: above it the id of the trace's least values, LeastLists)
        const alg::LeastTable* before = nullptr;  // (the least values installed before it)
    };
    std::vector<Scope> stack;
    // the word sets (and variables) the scopes had on this context, each
    // once (a scope's id names its set exactly: the memos keyed by it)
    std::vector<Asked> seen;
    // (plain addresses, names: nothing to move when the context compacts)
    bool compact_prepare(Importer&) override { return true; }
};

// (r12) The least values of the traces the scopes were made for
// (bounds.hpp): a trace's list, made once; a list's id (1 + its place in
// lists; 0: none) names what it holds exactly - two traces with the same
// least values have the same list -, a part of the scope's id: what the
// walks remember depends on it. (Dropped with the arena's nodes when the
// context compacts, between two passes.)
struct LeastLists final : ModuleState {
    Memo<Value, u32> index;
    std::deque<alg::LeastTable> lists;
    // (a trace -> 1 + the place in told of what its words are exactly)
    Memo<Value, u32> told_at;
    std::deque<std::vector<std::pair<Value, Value>>> told;
};

// what a word is exactly stands for its read: a word at a place, by no more
// words than the place is made of - a field of an object, given another
// object's place or a number (not the free word: its sum goes on growing, and
// has a name where it is read again)
bool short_place(const LeastValue& v) {
    if (v.key[0][0].is_int()) return false;
    const usize n = alg::linear(v.exact).terms.size();
    return n <= std::max<usize>(1, alg::linear(v.key[0][0]).terms.size());
}

// the list of trace (0: nothing to say)
u32 least_list(Value trace) {
    LeastLists& st = cx().state<LeastLists>();
    if (const u32* k = st.index.find(trace)) return *k - 1;
    alg::LeastTable t;
    std::vector<std::pair<Value, Value>> told;
    for (const LeastValue& v : least_values(trace, run_flags().entry_lines)) {
        if (!v.least.nil()) t.values.emplace_back(v.key, v.least);
        // (the sum it is, where it is known: read both ways)
        if (const Value near = v.exact.nil() ? v.near : v.exact; !near.nil()) {
            t.near.emplace_back(v.key, near);
            t.exact.push_back(!v.exact.nil());
            t.turn.push_back(v.turn);
        }
        if (!v.exact.nil() && v.key.is(Op::MEM, 1) && short_place(v)) told.emplace_back(v.key, v.exact);
    }
    if (!told.empty()) {
        st.told.push_back(std::move(told));
        st.told_at.put(trace, u32(st.told.size()));
    }
    u32 id = 0;
    if (!t.values.empty() || !t.near.empty()) {
        for (usize i = 0; i < st.lists.size() && !id; ++i)
            if (st.lists[i].values == t.values && st.lists[i].near == t.near && st.lists[i].exact == t.exact && st.lists[i].turn == t.turn) id = u32(i + 1);
        if (!id) {
            id = u32(st.lists.size() + 1);
            t.id = id;
            st.lists.push_back(std::move(t));
        }
    }
    st.index.put(trace, id + 1);
    return id;
}

// v (at pos) with each read of words' keys as its word - the 32 bytes of it
// where bytes are read
Value with_words(Value v, Pos pos, const Memo<Value, Value>& words, Memo<Key2, Value>& memo) {
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM)) return v;
    if (const Value* r = words.find(v)) return pos == Pos::Word ? *r : mem::sized(Value::small(32), *r);
    const Key2 key{v.raw(), u64(pos)};
    if (const Value* r = memo.find(key)) return *r;
    check_stack();
    poll();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (u32 i = 0; i < v.size(); ++i) {
        const Value n = with_words(v[i], v.is_list() ? Pos::Word : operand_pos(v.op(), i, v.size()), words, memo);
        changed |= n != v[i];
        args.push_back(n);
    }
    Value r = v;
    if (changed) {
        r = v.is_list()              ? mk_list(args.span(), ListKind(v.node()->op))
            : alg::is_pure(v.op()) ? alg::apply(v.op(), args.span())
                                      : mk_like_checked(v, args.span());
        if (r.is(Op::SIZED, 2) && mem::is_bytes(r[1])) r = mem::sized(r[0], r[1]);
    }
    memo.put(key, r);
    return r;
}

// a floor of the word at a may be made (outside a scope: every word's)
bool floor_word(u64 a) {
    const FloorScopes& s = cx().state<FloorScopes>();
    if (s.stack.empty()) return true;
    const std::vector<u64>& w = s.stack.back().words;
    return std::binary_search(w.begin(), w.end(), a);
}

// (r12) the variable is one the scope's trace reads as a place (the start of
// a range, or what such a variable is set to) and sets to two values or more
// - a pointer two paths, or a loop, give a value each - or that the algebra
// wasn't given the value of. Its value is nowhere written in its place, so
// what it is at least is known through its floor alone - the join's variable
// of the free pointer, `_41 = 704` on one path and `_41 = ceil32(n) + 736` on
// the other: at least 704 past it (outside a scope: none).
bool place_var(Value name) {
    const FloorScopes& s = cx().state<FloorScopes>();
    if (s.stack.empty()) return false;
    const std::vector<u64>& v = s.stack.back().vars;
    return std::binary_search(v.begin(), v.end(), name.raw());
}

// (r12) a floor of the variable decides nothing: the scope's trace sets it, and
// reads it as no place nor part of one, neither itself nor through the
// variables set to it and the words at constant places - a cursor of the
// calldata, a count (outside a scope, and of a name a walk just made: not
// known). The floors kept are so many at once: with_var_floor.
bool no_place(Value name) {
    const FloorScopes& s = cx().state<FloorScopes>();
    if (s.stack.empty()) return false;
    const std::vector<u64>& v = s.stack.back().others;
    return std::binary_search(v.begin(), v.end(), name.raw());
}

// (r12) the paths of the trace give the variable n values of their own (none
// outside a scope)
bool joined(Value n) {
    const FloorScopes& s = cx().state<FloorScopes>();
    return !s.stack.empty() && std::binary_search(s.stack.back().joined.begin(), s.stack.back().joined.end(), n.raw());
}

// the scope's identity (0: none), and which variables get a floor
// (place_past) - the memos of what depends on them
u64 scope_id() {
    const FloorScopes& s = cx().state<FloorScopes>();
    return (s.stack.empty() ? 0 : s.stack.back().id) << 1 | u64(run_flags().unread_gone);
}

// The words at constant addresses a trace reads (MEM(RANGE(A, 32)) anywhere
// in it). floored() reads a word's floor only where an expression reads the
// word, and every expression a walk decides about is made of the trace's
// (a floor of the values written there): a word the trace never reads -
// a selector, revert data, an encoding's head written at constant places,
// read as bytes if at all - has no floor that decides anything.
Value written_word(Value v);

void scope_of(Value trace, FloorScopes::Scope& out) {
    MemoSet<Value> seen, set, in_start;
    MemoSet<u64> words;  // (A + 1: 0 marks an empty slot)
    std::vector<std::pair<u64, Value>> written;  // (A, a value written to the word at A)
    std::vector<Value> places;                     // (the variables a range starts from: place_var)
    std::vector<u64> place_words;                  // (the words at constant places one starts from)
    MemoSet<Value> placed;
    std::vector<std::pair<Value, Value>> sets;     // (a variable once per value it is set to, the value)
    auto place = [&](auto& self, Value v) -> void {
        if (v.is_name()) {
            if (alg::var_floor_key(v) && placed.add(v)) places.push_back(v);
            return;
        }
        if (!v.is_expr() || !v.has_flags(F_VAR | F_MEM) || !in_start.add(v)) return;
        check_stack();
        switch (v.op()) {
            case Op::ADD:
            case Op::MUL:
            case Op::MASK_SHL:
            case Op::MIN:
            case Op::MAX:
                for (Value x : v.args()) self(self, x);
                break;
            case Op::MEM:
                if (auto a = word_at(v[0]); a && std::find(place_words.begin(), place_words.end(), *a) == place_words.end())
                    place_words.push_back(*a);
                break;
            default: break;  // (a read's address, a hash: no term of the place)
        }
    };
    auto walk = [&](auto& self, Value v) -> void {
        if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return;
        check_stack();
        if (v.is(Op::RANGE, 2)) {
            place(place, v[0]);
            // (and where it ends, its length the distance to there: `mem[_799 len
            // _840 - _799 + 32]`, the data a call takes up to where its encoder
            // got, `_840` - no write is at that variable)
            if (v[1].is(Op::ADD) && v[1].has_flags(F_VAR) &&
                std::ranges::any_of(v[1].args(), [](Value x) { return x.is(Op::MUL) && x[0].is_int() && int_sign(x[0]) < 0; }))
                place(place, alg::add(v[0], v[1]));
        }
        if (v.is(Op::SETVAR, 2)) sets.emplace_back(v[0], v[1]);
        if (v.is(Op::MEM, 1))
            if (auto a = word_at(v[0]); a && words.add(*a + 1)) out.words.push_back(*a);
        if (v.is(Op::SETMEM, 2))
            if (auto a = word_at(v[0])) written.emplace_back(*a, written_word(v[1]));
        if (v.is(Op::SETVAR, 2) && v[0].is_name(NameKind::TMP) && !set.add(v[0])) out.joined.push_back(v[0].raw());
        for (Value x : v.args()) self(self, x);
    };
    walk(walk, trace);
    // (and the words given a value that isn't a constant: a variable set to
    // a word's floor gets it - var_floor -, whether the trace reads the word
    // or not; a constant - a selector, a length, a string's bytes - says
    // nothing a variable set to it doesn't)
    for (const auto& [a, x] : written)
        if (!x.nil() && !x.is_int() && words.add(a + 1)) out.words.push_back(a);
    std::sort(out.words.begin(), out.words.end());
    std::sort(out.joined.begin(), out.joined.end());
    out.joined.erase(std::unique(out.joined.begin(), out.joined.end()), out.joined.end());
    // (a SETVAR is one node per name and value: a name twice in `sets` has
    // two values; what a place variable is set to is a place too - the
    // pointer a join leaves, from which a loop's starts -, and what a word a
    // range starts from is written with)
    std::sort(sets.begin(), sets.end(), [](const auto& a, const auto& b) { return a.first.raw() < b.first.raw(); });
    auto of = [&](Value n) {
        return std::equal_range(sets.begin(), sets.end(), std::pair<Value, Value>(n, Value()),
                                [](const auto& a, const auto& b) { return a.first.raw() < b.first.raw(); });
    };
    for (usize k = 0, w = 0; k < places.size() || w < place_words.size();) {
        if (w < place_words.size()) {
            const u64 at = place_words[w++];
            for (const auto& [a, x] : written)
                if (a == at && !x.nil()) place(place, x);
            continue;
        }
        const auto [b, e] = of(places[k++]);
        for (auto it = b; it != e; ++it) place(place, it->second);
    }
    // (a name of one value the algebra wasn't given - one the memory pass made
    // for a word whose value reads what a line after it changes - or was given
    // as a read of memory: its value is no more known than a merge variable's)
    auto known = [](Value n) {
        const auto in = [&](const std::vector<u32>& v) { return std::binary_search(v.begin(), v.end(), n.name_id()); };
        return !n.is_name(NameKind::TMP) || (in(run_flags().installed_tmps) && !in(run_flags().unread_tmps));
    };
    for (Value n : places) {
        const auto [b, e] = of(n);
        if (e - b >= 2 || (e - b == 1 && !known(n))) out.vars.push_back(n.raw());
    }
    std::sort(out.vars.begin(), out.vars.end());
    // (sets is in the names' order. Not a variable set to the word a place
    // starts from: the walk writes through it instead of the word - at_set_name)
    const auto of_place = [&](Value v) {
        const auto a = v.is(Op::MEM, 1) ? word_at(v[0]) : std::nullopt;
        return a && std::find(place_words.begin(), place_words.end(), *a) != place_words.end();
    };
    for (usize i = 0, j = 0; i < sets.size(); i = j) {
        bool place_name = placed.contains(sets[i].first);
        for (; j < sets.size() && sets[j].first == sets[i].first; ++j) place_name = place_name || of_place(sets[j].second);
        if (!place_name) out.others.push_back(sets[i].first.raw());
    }
}

// v reads the node n (hash-consed: one node per value)
bool contains(Value v, Value n) {
    if (v == n) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    if (n.is_name() ? !v.has_flags(name_flags(n.name_kind())) : !v.has_flags(F_MEM)) return false;
    if (n.is_name() && name_flags(n.name_kind()) == F_VAR && v.is_expr() && !has(v.op(), LINE)) {
        // (the names its summary says it reads, where it lists them)
        const EffectSummary& s = summary(v);
        if (!(s.reads_any & S_VARS) && !s.var_reads.nil())
            return std::find(s.var_reads.begin(), s.var_reads.end(), n) != s.var_reads.end();
    }
    check_stack();
    for (Value x : v.args())
        if (contains(x, n)) return true;
    return false;
}

// a at most b where the facts hold (the places' comparison, which remembers its
// answers; but where the contract is decompiled with --exact-memory, whose
// places assume less than the floors)
bool at_most(Value a, Value b, const alg::Facts& facts) {
    if (alg::memory_top() == alg::Top::Memory) return mem::at_most(a, b, &facts) == Tri::True;
    return alg::le(a, b, alg::Top::Memory, &facts) == Tri::True;
}

// a write of `range` may change what the floor f reads (decided with the
// facts before the write: its range is evaluated there)
bool hits_reads(Value range, Value f, const alg::Facts& facts) {
    if (!f.has_flags(F_MEM)) return false;
    if (!range.is(Op::RANGE, 2)) return true;
    const EffectSummary& fs = summary(f);
    if ((fs.reads_any & S_MEM) || fs.mem_reads.nil()) return true;
    for (Value r : fs.mem_reads.args())
        if (mem::overlaps(range, r, &facts) != Tri::False) return true;
    return false;
}


// s sets the variable v
bool sets_var(const EffectSummary& s, Value v) {
    if (!(s.writes & S_VARS)) return false;
    if ((s.writes_any & S_VARS) || s.var_writes.nil()) return true;
    for (Value w : s.var_writes.args())
        if (w == v) return true;
    return false;
}

// a SETMEM's value of 32 bytes as the word written; NIL when it isn't one
Value written_word(Value v) {
    if (v.is(Op::SIZED, 2) && v[0] == Value::small(32)) return v[1];
    if (mem::is_bytes(v)) {
        auto w = mem::as_word(v);
        return w ? *w : Value();
    }
    return v;
}

// The floor of the word w (its read) once v is written there: v itself when
// it doesn't read the word; when v is the word plus terms that don't read
// it (an allocation: mem[a] + size), the old floor plus them; else none.
Value new_floor(Value w, Value v, Value old) {
    if (v.nil() || v.has_flags(F_MSIZE)) return Value();
    if (!contains(v, w)) return v;
    if (old.nil() || !v.is(Op::ADD)) return Value();
    SmallVec<Value, 8> rest;
    bool once = false;
    for (Value t : v.args()) {
        if (t == w && !once) {
            once = true;
            continue;
        }
        if (contains(t, w)) return Value();
        rest.push_back(t);
    }
    if (!once) return Value();
    rest.push_back(old);
    return alg::add(rest.span());
}

// v reads one of the atoms floored() puts in
bool reads_floor_atom(Value v) {
    if (alg::is_floor_atom(v)) return true;
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return false;
    check_stack();
    for (Value x : v.args())
        if (reads_floor_atom(x)) return true;
    return false;
}

// A term of a sum as its floor, one level deep: a word at a constant
// address or a variable that has a floor in the facts - or a positive
// multiple of one - as that floor (that multiple of it). At most the term,
// the word or the variable being at least its floor. NIL when it is no such
// term or has no floor.
Value term_floor(Value t, const alg::Facts& facts) {
    i64 k = 1;
    Value x = t;
    if (t.is(Op::MUL, 2) && t[0].is_small() && t[0].small_val() > 0) {
        k = t[0].small_val();
        x = t[1];
    }
    Value f;
    if (x.is_name()) {
        if (alg::var_floor_key(x)) f = facts.floor_of(x);
    } else if (const auto a = x.is(Op::MEM, 1) ? word_at(x[0]) : std::nullopt) {
        f = facts.floor_of(*a);
    }
    if (f.nil() || f.has_flags(F_MSIZE)) return Value();
    return k == 1 ? f : alg::mul(Value::small(k), f);
}

// (r12) v is some bytes past whole words and other places, as a buffer's place
// past others is: `ceil32(size) + 416`, `_5 + 32 * n + 64` (a guess of what it
// is for, not of what it is: floors for the sums of an arithmetic would take
// the places' room - kMaxVarFloors). The code gives a buffer's place to a
// variable and to the free pointer's word, for the next allocation; the word
// gave the variable its floor (var_floor: a word's floor), until the writes
// nothing reads were dropped (deadwrites.cpp) and that one with them. The
// variable is at least the value it is given, whatever the word holds. (From
// then on alone, RunFlags::unread_gone: a comparison reads a variable that has
// a floor as the floor and some more, not as what the conditions say of it.)
bool place_past(Value v) {
    if (!v.is(Op::ADD)) return false;
    const alg::Linear l = alg::linear(v);
    if (!l.constant.is_small() || l.constant.small_val() < 32 || l.constant.small_val() >= (i64(1) << 16)) return false;
    bool words = false;
    for (const alg::LinTerm& t : l.terms) {
        if (EvmInt(t.coeff).sign() < 0) return false;
        const alg::MaskShl m = t.term.is(Op::MASK_SHL, 4) ? alg::mask_view(t.term) : alg::MaskShl{};
        words = words || (t.coeff.is_small() && t.coeff.small_val() % 32 == 0) || (m.concrete() && m.lo() >= 5);
    }
    return words;
}

// The floor of a variable set to v (evaluated with the facts before the
// SETVAR): v read with its floored words and variables as F + d (floored),
// a sum in which each d is a term of its own, less the d's - v is at least
// that, the d's being >= 0. v itself when it reads nothing floored but is a
// word's floor (the word's value, as the forward pass knows it: _12 =
// ceil32(rds) + 128 where mem[64] = ceil32(rds) + 128 was written) or such a
// place (place_past). NIL when v reads nothing floored (and is neither), or
// isn't such a sum, or what's left reads the variable itself (its old value).
Value floored_sum(Value fv);
Value one_level_down(Value v, const alg::Facts& facts);
Value with_term_floor(Value f, Value y, Value fy);
bool amounts(Value v, Value name);
bool own_floor(Value v, Value name);
Value const_floor(Value v, const alg::Facts& facts);

Value var_floor(Value name, Value v, const alg::Facts& facts) {
    if (v.has_flags(F_MSIZE)) return Value();
    // (r12) a constant given to a variable that is a buffer's place on another
    // path (place_var): where the two meet it is at least the lesser of the
    // two (floor_join) - the bytes at it apart from the words below -, and a
    // path's own where the pointer it is made of is known, a sum of lengths
    // past a constant, `452 + ceil32(n)`: that sum (for the algebra a
    // variable set on two lines has no value)
    const bool merged = place_var(name);
    if (merged && v.is_small() && v.small_val() > 0) return v;
    const Value fv = alg::floored(v, facts);
    if (fv == v) {
        if (v.is_name() || contains(v, name)) return Value();
        if (merged)
            if (!const_floor(v, facts).nil()) return v;
        bool floor = run_flags().unread_gone && place_past(v);
        // (r12: the word's floor or, for a variable the paths give values of
        // their own, a sum that is at least it: `ceil32(n) + 704` on one,
        // `ceil32(n) + 736` on the other, where the free pointer is at least
        // `ceil32(n) + 640`. The name is what it is set to, v is a floor of it
        // whatever v is; and where the paths meet nothing else says more of it
        // than the least of the two. Not for a variable of one value: what is
        // at least a sum of it keeps that sum, the order of the pointers made
        // of it with it)
        const auto past = [&](Value f) {
            if (f == v) return true;
            if (!joined(name)) return false;
            return v.is(Op::ADD) && f.is_expr() && at_most(f, v, facts);
        };
        facts.each_newest_first([&](const alg::Fact& x) {
            if (x.kind == alg::FactKind::Floor && x.a.is_small() && past(x.b)) floor = true;
            return !floor;
        });
        return floor ? v : Value();
    }
    // (r12: where a `d` is inside a mask - the word at 64 at least `floor32(_28
    // + 3944) + 399`, `_28` at least 448: `floor32(448 + d + 3944)` -, the
    // terms' own floors as they are, one level down)
    Value lb = floored_sum(fv);
    if (lb.nil()) lb = one_level_down(v, facts);
    // (r12: where no lower sum of a term is known - the free pointer moved past an
    // array the code measured, `64 + _16 + floor32(_19 - _16 - 33)` -: v as it is,
    // a place past a constant)
    if (lb.nil()) return contains(v, name) || const_floor(v, facts).nil() ? Value() : v;
    if (!contains(lb, name)) return lb;
    // (r12: made of the variable itself, its value before the line - the
    // pointer an iteration leaves its loop with, `_7 = _12` where `_12` is at
    // least `_7` -: at least its floor there)
    const Value f = facts.floor_of(name);
    return f.nil() || contains(f, name) ? Value() : with_term_floor(lb, name, f);
}

// (r8) v read with the floors of the words and variables it reads, less
// their d's (floored_sum): what v is at least where the facts hold; v itself
// when it reads nothing floored; NIL when it isn't such a sum or reads msize
Value lower_sum(Value v, const alg::Facts& facts) {
    if (v.nil() || v.has_flags(F_MSIZE)) return Value();
    const Value fv = alg::floored(v, facts);
    return fv == v ? v : floored_sum(fv);
}

// fv (a floored value) less its d's: a sum in which each d is a term of its
// own (or a positive multiple of one); NIL when it isn't such a sum, or has
// no d
Value floored_sum(Value fv) {
    SmallVec<Value, 8> rest;
    bool atom = false;
    auto term = [&](Value t) {
        if (alg::is_floor_atom(t)) {
            atom = true;
            return true;
        }
        // (a positive multiple of a d: at least 0 as the d is - a length
        // read from memory times a word's size, 32 * mem[128])
        if (t.is(Op::MUL, 2) && t[0].is_small() && t[0].small_val() > 0 && alg::is_floor_atom(t[1])) {
            atom = true;
            return true;
        }
        if (reads_floor_atom(t)) return false;
        rest.push_back(t);
        return true;
    };
    if (fv.is(Op::ADD)) {
        for (Value t : fv.args())
            if (!term(t)) return Value();
    } else if (!term(fv)) {
        return Value();
    }
    if (!atom) return Value();
    return rest.empty() ? Value::small(0) : alg::add(rest.span());
}

// (r12) the sum v with its words at constant places and its variables that
// have a floor (or positive multiples of them) read as that floor as it is,
// its other terms amounts: at most v. NIL when a term is neither, or none has a
// floor.
Value one_level_down(Value v, const alg::Facts& facts) {
    const std::span<const Value> terms = v.is(Op::ADD) ? v.args() : std::span<const Value>(&v, 1);
    SmallVec<Value, 8> out;
    bool any = false;
    for (Value t : terms) {
        if (const Value f = term_floor(t, facts); !f.nil()) {
            any = true;
            out.push_back(f);
        } else if (amounts(t, Value())) {
            out.push_back(t);
        } else {
            return Value();
        }
    }
    return any ? alg::add(out.span()) : Value();
}

// (r12) v is made of amounts at least 0 as they stand - constants, words
// read without memory nor msize, positive multiples of them - none reading
// the variable name: a sum of positions as the floors are
bool amounts(Value v, Value name) {
    if (v.has_flags(F_MEM | F_MSIZE) || contains(v, name)) return false;
    const std::span<const Value> terms = v.is(Op::ADD) ? v.args() : std::span<const Value>(&v, 1);
    for (Value t : terms) {
        if (t.is_int() && (!t.is_small() || t.small_val() < 0)) return false;
        if (t.is(Op::MUL, 2) && t[0].is_int() && !(t[0].is_small() && t[0].small_val() > 0)) return false;
    }
    return true;
}

// (r12) v, what the place variable name is set to, is its floor as it is: a
// sum of amounts, or one that takes some away - an array's end, `p + 32 * end -
// 32 * start + 504`: the variable is that word, whatever the terms are, and
// what it is at least is asked of the sum where it is read (a test bounds the
// difference: ranges.cpp fold_sums).
bool own_floor(Value v, Value name) {
    return amounts(v, name) || (v.is(Op::ADD) && !v.has_flags(F_MEM | F_MSIZE) && !contains(v, name));
}

// (r12) v, what the variable name is set to, is a floor of it as it is, the
// variables v is made of kept: v a variable that has a floor, or a sum with
// one among amounts that are at least 0 as they stand (constants, words read
// without memory, positive multiples), none reading name. The
// variable is v: at least v, for as long as neither changes - and what that
// says beside the constant var_floor gives is the order of the two: `_6`, set
// to `_4 + 164` where one path allocated nothing and to `_4 + ceil32(n) + 196`
// on the other, is past the words written at `_4 + 100`, whatever `_4` is
// (the floor of a word at a constant address is what was written there, as
// it is: new_floor; the variable that holds the word is as well placed).
// floored() reads it link by link down to the constant the first is at least.
// A term read from memory - a length, `_9 + mem[_9 + 256] + 347` - where the
// sum without it is proven at most v: it stays in the floor (a write that may
// change it takes it out: weaker).
bool relative_floor(Value name, Value v, const alg::Facts& facts) {
    if (v.has_flags(F_MSIZE) || contains(v, name)) return false;
    auto based = [&](Value x) { return x.is_name() && alg::var_floor_key(x) && !facts.floor_of(x).nil(); };
    if (v.is_name()) return based(v);
    if (!v.is(Op::ADD)) return false;
    SmallVec<Value, 8> rest;
    bool pointer = false;
    for (Value t : v.args()) {
        pointer = pointer || based(t);
        if (!t.has_flags(F_MEM)) rest.push_back(t);
    }
    if (!pointer) return false;
    if (rest.size() == v.size()) return amounts(v, name);
    const Value w = alg::add(rest.span());
    return amounts(w, name) && alg::le(w, v, alg::Top::Memory, &facts) == Tri::True;
}

// (r12) a term of the sum v is a variable with a floor in facts: a pointer
bool holds_pointer(Value v, const alg::Facts& facts) {
    const std::span<const Value> terms = v.is(Op::ADD) ? v.args() : std::span<const Value>(&v, 1);
    for (Value t : terms)
        if (t.is_name() && alg::var_floor_key(t) && !facts.floor_of(t).nil()) return true;
    return false;
}

// The floor of a variable set to v in the joint walk of a loop's body (r6
// 50): v the read of a word at a constant address that has a floor - a
// pointer the code takes from the free word - is at least that floor as it
// is, the variables it reads kept: `_196 = mem[64]` at least `_61 + 288`
// where the word's floor is that, not at least what `_61` is at least plus
// 288 (var_floor's: the relation to the allocation the pointer follows
// gone, and with it the order of the writes through `_196` and the field at
// `_61 + 128` the walk checks). NIL when v is no such read.
Value pointer_floor(Value name, Value v, const alg::Facts& facts) {
    if (!v.is(Op::MEM, 1)) return Value();
    const auto a = word_at(v[0]);
    if (!a) return Value();
    const Value f = facts.floor_of(*a);
    if (f.nil() || f.has_flags(F_MSIZE) || contains(f, name)) return Value();
    return f;
}

// The floor of the variable name where a line sets it to v (facts: before the
// line): var_floor's - the constant its base is at least -, or v as it is for
// a pointer several paths set (place_var), made of amounts; NIL none
Value set_floor(Value name, Value v, const alg::Facts& facts) {
    if (Value lb = facts.any_floor() ? var_floor(name, v, facts) : Value(); !lb.nil()) return lb;
    return place_var(name) && own_floor(v, name) ? v : Value();
}

// (r12) The floor of a variable set to a pointer and more - the end of an
// array made at the free pointer, `_290 = mem[64] + 32 * n + 320`, where a call
// after writes what it returned -: the sum as it is, while no line moves the
// word: a place read past the word itself, the struct's `mem[64] + 96`, is
// below it - the word's own floor (var_floor's) says nothing of that. Once a
// line moves the word it is the word's floor and the rest (weaker), as before;
// a term a line changes - n read from a slot, over the call - goes. The same of
// a pointer a variable holds, where the sum reads state (one that reads none is
// the variable's value for the algebra). NIL when v is no such sum: the word at
// a constant address or the variable, with a floor, once; the other terms a
// constant and what is at least 0 and small there (so that the sum doesn't
// wrap: lengths, small multiples of them).
Value past_pointer(Value name, Value v, const alg::Facts& facts) {
    if (!v.is(Op::ADD) || !v.has_flags(F_VOLATILE) || v.has_flags(F_MSIZE) || contains(v, name)) return Value();
    static const EvmInt kSmall = EvmInt::pow2(80);
    auto pointer = [&](Value t) {
        if (alg::var_floor_key(t)) return !facts.floor_of(t).nil();
        const auto a = t.is(Op::MEM, 1) ? word_at(t[0]) : std::nullopt;
        return a && !facts.floor_of(*a).nil();
    };
    bool found = false;
    for (Value t : v.args()) {
        if (!found && pointer(t)) {
            found = true;
            continue;
        }
        const alg::Range r = alg::range(t, alg::Top::Memory, &facts);
        if (r.lo.sign() < 0 || !(r.hi < kSmall)) return Value();
    }
    return found ? v : Value();
}

// f with the variable y, a term of its sum (or a positive multiple of one),
// read as its floor fy: at most f, y being at least fy; NIL when y is in f
// otherwise, or f takes something away (`y - 32 * n + 504`: with fy in y's
// place the sum may be below 0 - a word past them all)
Value with_term_floor(Value f, Value y, Value fy) {
    const std::span<const Value> terms = f.is(Op::ADD) ? f.args() : std::span<const Value>(&f, 1);
    SmallVec<Value, 8> out;
    for (Value t : terms) {
        if (t == y) {
            out.push_back(fy);
        } else if (t.is(Op::MUL, 2) && t[0].is_small() && t[0].small_val() > 0 && t[1] == y) {
            out.push_back(alg::mul(t[0], fy));
        } else {
            if (contains(t, y) || (t.is_int() && !(t.is_small() && t.small_val() >= 0)) ||
                (t.is(Op::MUL, 2) && t[0].is_int() && !(t[0].is_small() && t[0].small_val() > 0)))
                return Value();
            out.push_back(t);
        }
    }
    return alg::add(out.span());
}

// (r12) v, what the variable name is set to, with the variable's own value
// before the line - a pointer moved on, `_20 = _20 + ceil32(n) + 96` - read as
// the floor it had, `_18 + 288`: at most v, and made of what the line doesn't
// change, the pointer it started from kept (var_floor's is the constant that
// one is at least). v itself where it doesn't read the variable, or that has
// no such floor.
Value past_itself(Value name, Value v, const alg::Facts& facts) {
    if (!contains(v, name)) return v;
    const Value f = facts.floor_of(name);
    if (f.nil() || f.has_flags(F_MSIZE) || contains(f, name)) return v;
    const Value w = with_term_floor(v, name, f);
    return w.nil() ? v : w;
}

// (at most this many variables' floors at once - fewer facts are as sound:
// the oldest dropped first, but one the new floor or a word's floor reads
// (r6 47, r6_41's POL2): a word's floor written with a variable - mem[64] at
// least _555 + 164 - is as strong as that variable's own floor, and the
// pointer read last, the new floor's operand, is what the next writes are
// placed with; the oldest of them only when every variable's floor is read
// so)
// (r12: 64, not 24: a function that makes forty buffers has a pointer for
// each, a loop's among them, and the first one's floor gone, what the others
// are at least beside it - and a loop's candidates that read it - went too)
constexpr u32 kMaxVarFloors = 64;

alg::Facts with_var_floor(const alg::Facts& facts, Value name, Value lb) {
    alg::Facts r = facts.without_floor(name);
    SmallVec<FloorOf, 8> fs;
    floors_of(r, fs);
    u32 n = 0;
    Value oldest;
    for (const FloorOf& f : fs)
        if (f.key.is_name()) {
            ++n;
            oldest = f.key;  // (newest first: the last one is the oldest)
        }
    if (n < kMaxVarFloors) return r.with_floor(name, lb);
    // (the variables whose floors the new floor or a word's floor reads)
    SmallVec<Value, 32> read;
    auto add_reads = [&](Value f) {
        for (const FloorOf& g : fs)
            if (g.key.is_name() && std::find(read.begin(), read.end(), g.key) == read.end() && contains(f, g.key))
                read.push_back(g.key);
    };
    add_reads(lb);
    for (const FloorOf& g : fs)
        if (g.key.is_small()) {
            add_reads(g.floor);
        } else if (g.key.is(Op::MEM)) {
            // (a word at a place: its floor, and its place's variables)
            add_reads(g.floor);
            add_reads(g.key);
        }
    Value drop;
    for (usize i = fs.size(); i-- > 0 && drop.nil();)
        if (fs[i].key.is_name() && std::find(read.begin(), read.end(), fs[i].key) == read.end()) drop = fs[i].key;
    if (drop.nil()) drop = oldest;
    // (r6 50: the floors that read the variable dropped read its floor
    // instead - x >= y + k and y >= F, so x >= F + k: a chain of pointers
    // whose links are relative, the joint walks' (pointer_floor), keeps the
    // constant its first link is at least; a floor that reads it otherwise
    // goes with it)
    const Value fy = r.floor_of(drop);
    for (const FloorOf& g : fs) {
        if (g.key == drop || !contains(g.floor, drop)) continue;
        r = r.with_floor(g.key, fy.nil() ? Value() : with_term_floor(g.floor, drop, fy));
    }
    if (contains(lb, drop)) lb = fy.nil() ? Value() : with_term_floor(lb, drop, fy);
    r = r.without_floor(drop);
    return lb.nil() ? r : r.with_floor(name, lb);
}

// (at most this many floors of words at places at once - fewer facts are as
// sound: the oldest dropped first)
constexpr u32 kMaxPlaceFloors = 16;

alg::Facts with_place_floor(const alg::Facts& facts, Value key, Value lb) {
    alg::Facts r = facts.without_floor(key);
    if (lb.nil()) return r;
    SmallVec<FloorOf, 8> fs;
    floors_of(r, fs);
    u32 n = 0;
    Value oldest;
    for (const FloorOf& f : fs)
        if (f.key.is(Op::MEM)) {
            ++n;
            oldest = f.key;  // (newest first: the last one is the oldest)
        }
    if (n >= kMaxPlaceFloors) r = r.without_floor(oldest);
    return r.with_floor(key, lb);
}

// A weaker floor than f that a line (its effects others but memory, its
// memory writes) leaves as it is: f's terms it may change dropped, when
// what's left is proven at most f (Top::Memory, with the facts before the
// line - where f is the floor; what's left reads nothing the line changes,
// so it is still at most the word or variable after it). NIL when none:
// a ceil32 of a length read from memory dropped from mem[64]'s floor
// keeps the pointer's floor through a write over that length. A term the
// line changes that is a word or a variable with a floor the line leaves -
// or a positive multiple of one - is that floor instead of nothing
// (term_floor: the word or the variable is at least its floor before the
// line, and the floor is the same after it): a loop's rising variable at
// least `mem[64] + 352` (its start, read as it is) is at least F + 352 past
// a write of the word, F the word's floor there.
// (mem: the line writes memory at all - a call that writes none leaves the
// free pointer's word in a floor, where the slot beside it goes.)
Value weaker(Value f, const EffectSummary& others, Value mem_writes, bool mem_any, const alg::Facts& facts, bool mem = true) {
    auto changes_term = [&](Value t) {
        bool changed = affects(others, t);
        if (!changed && mem && t.has_flags(F_MEM)) {
            changed = mem_any || mem_writes.nil();
            if (!changed)
                for (Value w : mem_writes.args())
                    if (hits_reads(w, t, facts)) {
                        changed = true;
                        break;
                    }
        }
        return changed;
    };
    const std::span<const Value> terms = f.is(Op::ADD) ? f.args() : std::span<const Value>(&f, 1);
    SmallVec<Value, 8> rest;
    bool dropped = false;
    for (Value t : terms) {
        if (!changes_term(t)) {
            rest.push_back(t);
            continue;
        }
        dropped = true;
        if (const Value r = term_floor(t, facts); !r.nil() && !changes_term(r)) rest.push_back(r);
    }
    if (!dropped || rest.empty()) return Value();
    const Value w = alg::add(rest.span());
    if (w == f || !at_most(w, f, facts)) return Value();
    return w;
}

// (r12) - and where nothing of the sum is left, the constant it is at least where
// it holds (const_floor), which no line changes: a pointer's floor made of a
// pointer before it and a length read from memory, past a write that may
// change that length.
Value left_of(Value f, const EffectSummary& others, Value mem_writes, bool mem_any, const alg::Facts& facts, bool mem = true) {
    const Value w = weaker(f, others, mem_writes, mem_any, facts, mem);
    return w.nil() ? const_floor(f, facts) : w;
}

// The floors that every write of a line or a loop (its effects e, the
// memory it writes: mem_writes, or anywhere) leaves as they are, decided with
// the floors that stay: a floor one of the writes may change is dropped (or
// weakened to what the writes leave of it: weaker) and the others decided
// again with that, until none changes - the writes run in some order, and
// each is decided where the floors kept still hold (none of the writes before
// it changed them).
// (keep: variables whose floors hold though e sets them - a loop's rising
// variables at its head; grows: words written only by allocations, mem[A] =
// mem[A] + s, s >= 0 - a loop's at its head: they never go down, their writes
// keep their floors)
alg::Facts stable_floors(const alg::Facts& facts, const EffectSummary& e, Value mem_writes, bool mem_any,
                         std::span<const Value> keep = {}, std::span<const u64> grows = {}) {
    if (!facts.any_floor()) return facts;
    alg::Facts r = facts;
    SmallVec<FloorOf, 8> fs;
    // what doesn't depend on a decision first: a variable set again, a floor
    // reading what the line changes (variables, storage, calls... - memory
    // too when no floor decides it: affects())
    EffectSummary others = e;  // (memory aside: decided below with the floors)
    others.writes &= ~S_MEM;
    others.writes_any &= ~S_MEM;
    others.mem_writes = Value();
    floors_of(r, fs);
    for (const FloorOf& f : fs) {
        const bool kept = std::find(keep.begin(), keep.end(), f.key) != keep.end();
        if (f.key.is_name() && !kept && sets_var(e, f.key))
            r = r.without_floor(f.key);
        // (a word at a place the line moves - it sets what the place reads)
        else if (f.key.is(Op::MEM) && affects(others, f.key[0]))
            r = r.without_floor(f.key);
        else if (affects(others, f.floor))
            r = r.with_floor(f.key, left_of(f.floor, others, mem_writes, mem_any, facts, e.writes & S_MEM));
    }
    if (!(e.writes & S_MEM)) return r;
    for (int round = 0; round < 32; ++round) {
        floors_of(r, fs);
        if (fs.empty()) return r;
        bool changed = false;
        alg::Facts next = r;
        for (const FloorOf& f : fs) {
            const Value kr = key_range(f.key);
            const bool word = !kr.nil();
            if (!word && !f.floor.has_flags(F_MEM)) continue;  // (a variable's: no memory read)
            const bool grows_ok =
                f.key.is_small() && std::find(grows.begin(), grows.end(), u64(f.key.small_val())) != grows.end();
            bool on_word = mem_any || mem_writes.nil(), on_reads = on_word;
            if (!on_word)
                for (Value w : mem_writes.args()) {
                    if (!w.is(Op::RANGE, 2)) {
                        on_word = on_reads = true;
                        break;
                    }
                    if (word && !(grows_ok && w == kr) && mem::overlaps(w, kr, &r) != Tri::False)
                        on_word = true;
                    if (!on_reads && hits_reads(w, f.floor, r)) on_reads = true;
                    if (on_word) break;
                }
            if (on_word) {
                next = next.without_floor(f.key);
                changed = true;
            } else if (on_reads) {
                next = next.with_floor(f.key, left_of(f.floor, others, mem_writes, mem_any, r));
                changed = true;
            }
        }
        if (!changed) return r;
        r = next;
    }
    return r.without_floors();
}

// every path through v ends in it by a halt, a failure or a leave (none
// jumps nor is undefined): it never gets back to a loop's head nor past it
bool dies(Value v) {
    const u32 c = summary(v).control;
    return (c & C_ENDS) && !(c & (C_JUMPS | C_UNDEFINED));
}

// kept_conditions' results by (the line, the identity of the facts but
// their floors): a function of the facts' content and the line's summary
// (the caches cleared with the variables, the state dropped with the
// arena's cells at a compaction)
struct KeptCondsState final : ModuleState {
    Memo<Key2, alg::Facts> memo;
    void clear_caches() override { memo.clear(); }
};

}  // namespace

alg::Facts kept_conditions(const alg::Facts& c, Value l) {
    const EffectSummary& s = summary(l);
    if (c.empty() || c.floors_only() || !s.writes) return c;
    const alg::Facts conds = c.without_floors();
    const Key2 key{l.raw(), conds.identity()};
    if (const alg::Facts* r = cx().state<KeptCondsState>().memo.find(key)) return r->with_floors_of(c);
    const alg::Facts r = conds.kept_if([&](const alg::Fact& f) { return f.kind != alg::FactKind::Cond || !changes(s, summary(f.a)); });
    cx().state<KeptCondsState>().memo.put(key, r);
    return r.with_floors_of(c);
}

namespace {
// a truth value as the one it is of, without the tests of it: ISZERO, BOOL
// (holds: the other way round once per ISZERO)
Value truth_of(Value c, bool& holds) {
    while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
        holds ^= c.is(Op::ISZERO, 1);
        c = c[0];
    }
    return c;
}
// c says that x and y, 0 or 1 each, are the same
bool same_truths(Value c, Value& x, Value& y) {
    if (!c.is(Op::EQ, 2) || alg::max_bits(c[0]) > 1 || alg::max_bits(c[1]) > 1) return false;
    x = c[0], y = c[1];
    return true;
}
// (r12) What the conditions of c and cond (which holds or not) say together of a
// third: two truth values are the same, or are not, and one of them is known: the
// other is - past `if uint1(stor[k]) == (n < 32): revert`, a storage string whose
// lowest bit is 0 is shorter than 32 bytes. NIL: nothing (`other`: whether it holds).
Value third_truth(const alg::Facts& c, Value cond, bool holds, bool& other) {
    cond = truth_of(cond, holds);
    Value r, x, y;
    // `known` is one of the two: the other
    const auto by = [&](Value known, bool is, bool same) {
        for (const auto& [a, b] : {std::pair{x, y}, std::pair{y, x}}) {
            bool as = true;
            if (truth_of(a, as) != known || !r.nil() || b.is_int()) continue;
            other = (is == as) == same;
            r = truth_of(b, other);
        }
    };
    const bool pair = same_truths(cond, x, y);
    c.each_newest_first([&](const alg::Fact& f) {
        if (f.kind != alg::FactKind::Cond) return true;
        bool h = true;
        const Value k = truth_of(f.a, h);
        if (pair)
            by(k, h, holds);
        else if (same_truths(k, x, y))
            by(cond, holds, h);
        return r.nil();
    });
    return r;
}
}  // namespace

alg::Facts with_cond(const alg::Facts& c, Value cond, bool holds) {
    if (cond.is_int() || cond.is_bool() || cond.is_none()) return c;
    alg::Facts r = c.with(cond, holds);
    bool is = true;
    if (const Value x = third_truth(c, cond, holds, is); !x.nil() && !x.is_int()) r = r.with(x, is);
    if (const Value x = said_besides(cond, holds, c); !x.nil()) r = r.with(x, true);
    if (r.size() <= kMaxConds) return r;
    SmallVec<alg::Fact, 32> v;
    r.to_vector(v);
    return alg::Facts::from(std::span<const alg::Fact>(v.data() + (v.size() - kMaxConds), kMaxConds));
}

alg::Facts both_hold(alg::Facts kept, const alg::Facts& ct, const alg::Facts& ce) {
    SmallVec<alg::Fact, 32> v;
    ct.to_vector(v);
    for (const alg::Fact& f : v)
        if (f.kind == alg::FactKind::Cond && ce.contains(f) && !kept.contains(f)) kept = with_cond(kept, f.a, true);
    return kept;
}

alg::Facts facts_with(alg::Facts r, const alg::Facts& conds) {
    // (onto floors alone: the list of the conditions as it is)
    if (!conds.any_floor() && r.without_floors().empty()) return conds.with_floors_of(r);
    SmallVec<alg::Fact, 32> v;
    conds.to_vector(v);
    for (const alg::Fact& f : v) r = r.with(f);
    return r;
}

alg::Facts accessed(alg::Facts facts, std::span<const Value> ranges) {
    const Value top = alg::mul(Value::small(i64(1) << 62), Value::small(4));
    u32 added = 0;
    auto below = [&](Value x) {
        if (x.is_int() || added >= 16) return;
        facts = facts.with_cond(mk(Op::LT, x, top));
        ++added;
    };
    for (Value r : ranges) {
        below(r[1]);
        if (r[1].is_small() && r[1].small_val() > 0) below(r[0]);
    }
    return facts;
}

namespace {

// The lines of t (a loop's body) with the conditions that hold before each
// on its path - the IFs' conditions in their branches, after an IF the one
// of the branch that goes on where the other ends, each dropped where a line
// may change what it reads -: visit(line, conds) on each, false stops (and
// is returned). cont: the paths that go on only (those that end left out).
template <class F>
bool cond_walk(Value t, bool cont, alg::Facts conds, F& visit) {
    if (!t.is_list()) return true;
    check_stack();
    for (Value l : t.args()) {
        poll();
        if (cont && dies(l)) return true;
        if (!visit(l, conds)) return false;
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            const Value c = l[0];
            if (!(cont && dies(l[1])) && !cond_walk(l[1], cont, conds.with(c, true), visit)) return false;
            if (!(cont && dies(l[2])) && !cond_walk(l[2], cont, conds.with(c, false), visit)) return false;
            const bool t_ends = ends(l[1]), e_ends = ends(l[2]);
            alg::Facts after = kept_conditions(conds, l);
            if (t_ends && !e_ends && !changes(summary(l[2]), summary(c)))
                after = after.with(c, false);
            else if (e_ends && !t_ends && !changes(summary(l[1]), summary(c)))
                after = after.with(c, true);
            conds = after;
        } else if (l.is(Op::WHILE, 4)) {
            const alg::Facts in = kept_conditions(conds, l);
            if (!cond_walk(l[1], cont, in.with(l[0], true), visit)) return false;
            conds = in;
        } else if (l.is(Op::LOOP_PATH)) {
            if (!cond_walk(l[0], cont, alg::Facts{}, visit)) return false;
            conds = kept_conditions(conds, l);
        } else {
            conds = kept_conditions(conds, l);
        }
    }
    return true;
}

// an amount in [0, 2^255) where conds hold (Top::Memory: added to an
// address's word, below 2^64, the sum doesn't wrap - it never goes down)
bool never_down(Value d, const alg::Facts& conds) {
    static const EvmInt two255 = EvmInt::pow2(255);
    const alg::Range r = alg::range(d, alg::Top::Memory, conds.empty() ? nullptr : &conds);
    return r.lo.sign() >= 0 && r.hi < two255;
}

// What a loop's floors need of its body, made once per loop (the algebra's
// variables fixed for the run - the caches are cleared with them): its
// stepped variables (LoopSummary::stepped) that never go down - every
// CONTINUE of it sets each to itself plus an amount never_down where it is
// -, and the constant words its body writes only by allocations, SETMEM(
// RANGE(A, 32), mem[A] + s), s never_down where it is - such a word never
// goes down (its other writes are the floors' business); on the paths that
// go on (cont) and on all of them.
struct LoopInfo {
    SmallVec<Value, 4> rising;
    SmallVec<u64, 4> grows[2];  // [0]: all the paths, [1]: those that go on
};

// (a deque: the references given out hold; the index forgotten with the
// caches, the entries kept until the context compacts - as loops::summary's)
struct LoopInfoState final : ModuleState {
    Memo<Value, u32> index;  // the loop -> 1 + its position
    std::deque<LoopInfo> infos;
    void clear_caches() override { index.clear(); }
};

// the allocation SETMEM(RANGE(a, 32), mem[a] + s): s, NIL when it isn't one
Value allocation_step(Value line, u64 a) {
    const Value x = written_word(line[1]), w = word_read(a);
    if (x.nil() || !x.is(Op::ADD)) return Value();
    SmallVec<Value, 8> rest;
    bool once = false;
    for (Value t : x.args()) {
        if (t == w && !once) {
            once = true;
            continue;
        }
        if (contains(t, w)) return Value();
        rest.push_back(t);
    }
    if (!once || rest.empty()) return Value();
    return alg::add(rest.span());
}

const LoopInfo& loop_info(Value loop_line, const loops::LoopSummary& ls) {
    LoopInfoState& st = cx().state<LoopInfoState>();
    if (const u32* k = st.index.find(loop_line)) return st.infos[*k - 1];
    LoopInfo info;
    const Value id = loop_line[2], body = loop_line[1];
    // the rising variables: those the CONTINUEs of the loop (any path that
    // gets back to its head: all of them) step up
    const bool rising = !ls.stepped.nil();
    SmallVec<Value, 8> cand;
    SmallVec<u8, 8> ok;
    if (rising)
        for (Value v : ls.stepped.args()) {
            cand.push_back(v);
            ok.push_back(1);
        }
    bool any_cont = false;
    auto visit_rising = [&](Value l, const alg::Facts& conds) {
        if (!l.is(Op::CONTINUE, 2) || l[0] != id) return true;
        any_cont = true;
        for (usize i = 0; i < cand.size(); ++i) {
            if (!ok[i]) continue;
            Value next;
            if (const Value sets = l[1]; sets.is_list())
                for (Value x : sets.args())
                    if (x.is(Op::SETVAR, 2) && x[0] == cand[i]) next = x[1];
            if (next.nil()) continue;  // (left as it is there)
            const Value d = alg::from_linear(alg::linear_diff(next, cand[i]));
            if (contains(d, cand[i]) || !never_down(d, conds)) ok[i] = 0;
        }
        return true;
    };
    // the growing words, on all the paths (c = 0) and on those that go on
    // (c = 1)
    const bool grows = summary(body).writes & S_MEM;
    SmallVec<u64, 4> good[2], bad[2];
    auto visit_grows = [&](int c, Value l, const alg::Facts& conds) {
        if (!l.is(Op::SETMEM, 2)) return true;
        auto a = word_at(l[0]);
        if (!a) return true;
        if (std::find(bad[c].begin(), bad[c].end(), *a) != bad[c].end()) return true;
        const Value step = allocation_step(l, *a);
        if (step.nil() || !never_down(step, conds)) {
            bad[c].push_back(*a);
            SmallVec<u64, 4> rest;
            for (u64 g : good[c])
                if (g != *a) rest.push_back(g);
            good[c] = rest;
        } else if (std::find(good[c].begin(), good[c].end(), *a) == good[c].end()) {
            good[c].push_back(*a);
        }
        return true;
    };
    // (the rising variables' walk and the growing words' on all the paths
    // are the same walk - every path, from the loop's condition: one walk
    // visits each line for both)
    if (rising || grows) {
        auto visit = [&](Value l, const alg::Facts& conds) {
            if (rising) visit_rising(l, conds);
            if (grows) visit_grows(0, l, conds);
            return true;
        };
        (void)cond_walk(body, false, alg::Facts{}.with(loop_line[0], true), visit);
    }
    if (grows) {
        auto visit = [&](Value l, const alg::Facts& conds) { return visit_grows(1, l, conds); };
        (void)cond_walk(body, true, alg::Facts{}.with(loop_line[0], true), visit);
        info.grows[0] = good[0];
        info.grows[1] = good[1];
    }
    if (rising && any_cont)
        for (usize i = 0; i < cand.size(); ++i)
            if (ok[i]) info.rising.push_back(cand[i]);
    st.infos.push_back(info);
    st.index.put(loop_line, u32(st.infos.size()));
    return st.infos.back();
}

}  // namespace

namespace {

// floor_transfer's results by (the line, the facts' identity, the scope):
// what it decides reads nothing else - the facts' content (the floors, and
// the conditions the decisions about positions read), the line, the words
// the scope gives floors, the algebra's variables (fixed for a run: the
// caches are cleared with them); the results' cells live until the context
// compacts, which drops the state
struct FloorTransferState final : ModuleState {
    Memo<Key3, alg::Facts> memo;
    void clear_caches() override { memo.clear(); }
};

alg::Facts transfer(const alg::Facts& facts, Value line);

}  // namespace

alg::Facts floor_transfer(const alg::Facts& facts, Value line) {
    if (!line.is_expr()) return facts;
    const Key3 key{line.raw(), facts.identity(), scope_id()};
    if (const alg::Facts* r = cx().state<FloorTransferState>().memo.find(key)) return *r;
    const alg::Facts r = transfer(facts, line);
    cx().state<FloorTransferState>().memo.put(key, r);
    return r;
}

namespace {

alg::Facts transfer(const alg::Facts& facts, Value line) {
    if (line.is(Op::SETMEM, 2)) {
        // (one write, evaluated before it: decided with the facts before it)
        const Value range = line[0];
        alg::Facts r = facts;
        SmallVec<FloorOf, 8> fs;
        floors_of(facts, fs);
        for (const FloorOf& f : fs) {
            const Value kr = key_range(f.key);
            if (!range.is(Op::RANGE, 2) || (!kr.nil() && mem::overlaps(range, kr, &facts) != Tri::False)) {
                r = r.without_floor(f.key);
            } else if (hits_reads(range, f.floor, facts)) {
                // (what the write leaves of it)
                const EffectSummary& s = summary(line);
                EffectSummary others = s;
                others.writes &= ~S_MEM;
                others.writes_any &= ~S_MEM;
                others.mem_writes = Value();
                r = r.with_floor(f.key, left_of(f.floor, others, s.mem_writes, s.writes_any & S_MEM, facts));
            }
        }
        // (a word the trace never reads: no floor of it decides anything)
        if (auto a = word_at(range); a && floor_word(*a)) {
            const Value v = written_word(line[1]), old = facts.floor_of(*a);
            Value nf = new_floor(word_read(*a), v, old);
            // (a value at least the word's, where the facts hold: the old
            // floor holds of it - solc's mem[64] = p + floor32(end - p + 31)
            // after its check that the sum isn't below p, its size reading
            // the word; (r12) or isn't below p + 64, a struct's allocation
            // before it one with it: p is then a position, p + 64 past it)
            if (nf.nil() && !old.nil() && !v.nil() && !v.has_flags(F_MSIZE) && contains(v, word_read(*a)) &&
                (alg::le(word_read(*a), v, alg::Top::Word, &facts) == Tri::True ||
                 at_most(word_read(*a), v, facts)))
                nf = old;
            r = r.with_floor(*a, nf);
        } else if (range.is(Op::RANGE, 2) && range[1] == Value::small(32)) {
            // (a word at a place that isn't a constant, given a pointer - a
            // value floored, at least what an allocation gave: its floor, as
            // long as no write may reach the word nor a line set what its
            // place reads - the fields of a struct that hold pointers)
            if (const Value key = mk(Op::MEM, range); alg::place_floor_key(key)) {
                const Value v = written_word(line[1]);
                Value nf = new_floor(key, v, facts.floor_of(key));
                // (no provenance; or what it reads, the write may change)
                if (!nf.nil() &&
                    (nf.has_flags(F_MSIZE) || alg::floored(nf, facts) == nf || hits_reads(range, nf, facts)))
                    nf = Value();
                r = with_place_floor(r, key, nf);
            }
        }
        return r;
    }
    if (line.is(Op::SETVAR, 2)) {
        const Value name = line[0];
        const EffectSummary& s = summary(line);
        alg::Facts r = facts.any_floor() ? stable_floors(facts, s, s.mem_writes, s.writes_any & S_MEM) : facts;
        if (alg::var_floor_key(name) && !no_place(name)) {
            Value lb;
            // (r12: a pointer read - `_418 = mem[64]` - is past what the word
            // was, `_14 + 96`, the struct at _14 with it: pointer_floor)
            if (facts.any_floor()) {
                lb = past_pointer(name, line[1], facts);
                if (lb.nil()) lb = pointer_floor(name, line[1], facts);
            }
            if (lb.nil()) {
                const Value v = past_itself(name, line[1], facts);
                if (facts.any_floor() || run_flags().unread_gone) lb = var_floor(name, line[1], facts);
                // (r12: the variable is at least what it is set to, the pointer
                // that is made of kept - and a pointer set to a value on each
                // of several paths, whatever it is made of: place_var)
                if (!lb.nil() ? relative_floor(name, v, facts) : place_var(name) && own_floor(v, name)) lb = v;
            }
            if (!lb.nil()) r = with_var_floor(r, name, lb);
            // (r12: and the word it was set to is at least the variable, while
            // neither moves: past `_5 = mem[64]`, `mem[64] = mem[64] + 96` is at
            // least `_5 + 96`, past the struct at `_5` - at least the number
            // `_5` is, and 96, otherwise)
            if (const auto a = line[1].is(Op::MEM, 1) ? word_at(line[1][0]) : std::nullopt; a && !lb.nil())
                if (const Value f = facts.floor_of(*a); !f.nil() && !contains(f, name)) r = r.with_floor(*a, name);
        }
        return r;
    }
    if (!facts.any_floor() && !line.is(Op::INTERNAL, 3)) return facts;
    const EffectSummary& s = summary(line);
    const alg::Facts r = stable_floors(facts, s, s.mem_writes, s.writes_any & S_MEM);
    if (line.is(Op::INTERNAL, 3) && line[0].is_small() && cx().shared)
        if (const CallFacts* c = cx().shared->calls_of(u32(line[0].small_val()))) return returned_floors(r, line, *c);
    return r;
}

}  // namespace

namespace {

// The constant a floor is at least where facts hold (the lower end of its
// range, its floors read: Top::Memory); NIL when it says nothing (0) or is
// past what a small int holds.
Value const_floor(Value v, const alg::Facts& facts) {
    if (v.is_small()) return v.small_val() > 0 ? v : Value();
    const alg::Range r = alg::range(v, alg::Top::Memory, &facts);
    if (r.lo.sign() <= 0 || !r.lo.fits_i64()) return Value();
    const Value c = r.lo.value();
    return c.is_small() ? c : Value();
}

// A constant at most two floors, each where it holds (with that path's
// facts, its floors read: Top::Memory) - the least of the lower ends of
// their ranges; NIL when it says nothing (0). Where two branches leave a
// word at least x + 96 and y + 64, x and y pointers at least 128, it is at
// least 192 after them.
Value least_bound(Value a, const alg::Facts& fa, Value b, const alg::Facts& fb) {
    const alg::Range ra = alg::range(a, alg::Top::Memory, &fa);
    if (ra.lo.sign() <= 0) return Value();
    const alg::Range rb = alg::range(b, alg::Top::Memory, &fb);
    if (rb.lo.sign() <= 0) return Value();
    const EvmInt& lo = ra.lo < rb.lo ? ra.lo : rb.lo;
    if (!lo.fits_i64()) return Value();
    return lo.value();
}

}  // namespace

namespace {

// (r8) The part of a sum that nothing ever changes: its constant and its
// terms made of the calldata and the context alone - (r12) and of what the
// calls made so far returned, which only such a call run again changes
// (stable_floors then leaves the rest) -, each a positive multiple - at most
// the sum where its other terms are at least 0 (positive multiples of words:
// the sums of positions the floors are, read without wrap as everywhere
// here). NIL when a term is taken away (a negative multiple) or the constant
// is negative.
alg::Linear fixed_part(Value x, bool& ok) {
    alg::Linear out;
    ok = false;
    if (x.nil()) return out;
    // (`2 * ceil32(n)`, one mask of n in the algebra, is ceil32(n) twice: the
    // term another sum has, the two share it)
    const alg::Linear l = alg::with_multiples(alg::linear(x));
    if (l.constant_int().sign() < 0) return out;
    out.constant = l.constant;
    for (const alg::LinTerm& t : l.terms) {
        if (EvmInt(t.coeff).sign() < 0) return out;
        const EffectSummary& s = summary(t.term);
        if (s.reads_any || (s.reads & ~(S_CALLDATA | S_CTX | S_CALLRES))) continue;
        out.terms.push_back(t);
    }
    ok = true;
    return out;
}

// what the fixed parts of a and b share: the terms both have, each with the
// lesser of its two multiples, and the lesser constant - at most a and at
// most b; NIL when one of them has no fixed part
Value shared_fixed(Value a, Value b) {
    bool oka = false, okb = false;
    const alg::Linear la = fixed_part(a, oka), lb = fixed_part(b, okb);
    if (!oka || !okb) return Value();
    alg::Linear out;
    const EvmInt ca = la.constant_int(), cb = lb.constant_int();
    out.constant = (ca < cb ? ca : cb).value();
    for (const alg::LinTerm& t : la.terms) {
        const Value c = lb.coeff_of(t.term);
        if (!c.is_int() || EvmInt(c).sign() <= 0) continue;
        out.terms.push_back(alg::LinTerm{t.term, EvmInt(c) < EvmInt(t.coeff) ? c : t.coeff});
    }
    return alg::from_linear(out);
}

// (r12) what the sums a and b share: the terms of both, each with the lesser
// of its two multiples, and the lesser constant - at most both, the terms
// left out being at least 0 (positive multiples of words, read without wrap
// as the sums of positions the floors are). NIL where one takes a term away,
// or where they share no term.
Value shared_sum(Value a, Value b) {
    const alg::Linear la = alg::linear(a), lb = alg::linear(b);
    const EvmInt ca = la.constant_int(), cb = lb.constant_int();
    if (ca.sign() < 0 || cb.sign() < 0) return Value();
    for (const alg::Linear* l : {&la, &lb})
        for (const alg::LinTerm& t : l->terms)
            if (EvmInt(t.coeff).sign() < 0) return Value();
    alg::Linear out;
    out.constant = (ca < cb ? ca : cb).value();
    for (const alg::LinTerm& t : la.terms) {
        const Value c = lb.coeff_of(t.term);
        if (c.is_int() && EvmInt(c).sign() > 0)
            out.terms.push_back(alg::LinTerm{t.term, EvmInt(c) < EvmInt(t.coeff) ? c : t.coeff});
    }
    return out.terms.empty() ? Value() : alg::from_linear(out);
}

// (r12) The floor a, then what it is at least as the facts' floors tell it
// one variable after the other: `_26 + 580`, then `_17 + ceil32(n) + 580`
// where `_26` is at least `_17 + ceil32(n)`, and so on down - each at most
// the one before it.
void lower_links(Value a, const alg::Facts& facts, SmallVec<Value, 8>& out) {
    out.push_back(a);
    while (out.size() < 6) {
        const Value x = out.back();
        const std::span<const Value> terms = x.is(Op::ADD) ? x.args() : std::span<const Value>(&x, 1);
        Value y;
        for (Value t : terms)
            if (t.is_name() && alg::var_floor_key(t) && !facts.floor_of(t).nil()) {
                y = t;
                break;
            }
        if (y.nil()) return;
        const Value next = with_term_floor(x, y, facts.floor_of(y));
        if (next.nil() || next == x || next.has_flags(F_MSIZE)) return;
        out.push_back(next);
    }
}

// (r12) what the floors a and b (each with its path's facts) share, a sum
// with a pointer in it that both are past: `_7 + 347 + ceil32(n)` on one
// path, `_7 + 380` on the other, both at least `_7 + 347`, whatever `_7` is
// - or one further down, where each path named its own pointer (`_26 + 580`
// and `_27 + 612`, both made of `_17`): the nearest; NIL none
Value shared_pointer(Value a, const alg::Facts& fa, Value b, const alg::Facts& fb) {
    SmallVec<Value, 8> as, bs;
    lower_links(a, fa, as);
    lower_links(b, fb, bs);
    for (usize n = 0; n + 1 < as.size() + bs.size(); ++n)
        for (usize i = 0; i <= n && i < as.size(); ++i) {
            if (n - i >= bs.size()) continue;
            const Value sh = shared_sum(as[i], bs[n - i]);
            if (!sh.nil() && holds_pointer(sh, fa) && holds_pointer(sh, fb)) return sh;
        }
    return Value();
}

}  // namespace

alg::Facts floor_join(const alg::Facts& into, const alg::Facts& before, const alg::Facts& then_facts,
                      const alg::Facts& else_facts) {
    alg::Facts r = into.without_floors();
    if (!then_facts.any_floor() || !else_facts.any_floor()) return r;
    const alg::Facts t0 = then_facts.without_floors(), e0 = else_facts.without_floors();
    SmallVec<FloorOf, 8> fs;
    floors_of(then_facts, fs);
    for (const FloorOf& f : fs) {
        const Value ft = f.floor, fe = else_facts.floor_of(f.key);
        if (fe.nil()) continue;
        // c qualifies when it is at most the word (the variable) on each
        // path: c <= F there (c and F evaluated at that branch's end, as they
        // are after the IF on that path)
        // (r12: with that path's floors too, which hold at its end - a pointer
        // it read and moved on, `mem[64] = _418 + ceil32(n)`, is at least what
        // the word was before the if, `_14 + 96`, as _418 is)
        auto at_end = [](Value c, Value f, const alg::Facts& bare, const alg::Facts& path) {
            if (c == f || at_most(c, f, bare)) return true;
            return (c.has_flags(F_VAR | F_MEM) || f.has_flags(F_VAR | F_MEM)) && at_most(c, f, path);
        };
        auto at_most_both = [&](Value c) {
            return !c.nil() && at_end(c, ft, t0, then_facts) && at_end(c, fe, e0, else_facts);
        };
        Value pick;
        if (ft == fe)
            pick = ft;
        else if (at_most_both(ft))
            pick = ft;
        else if (at_most_both(fe))
            pick = fe;
        else if (Value fb = before.floor_of(f.key); at_most_both(fb)) {
            pick = fb;
            // (r12: what the two share may say more than what the word was at
            // least before the if - a constant, 128, where both paths moved it
            // past `160 + ceil32(return_data.size)`)
            const Value fx = shared_fixed(lower_sum(ft, then_facts), lower_sum(fe, else_facts));
            if (!fx.nil() && !fx.is_int() && fx != fb && alg::le(fb, fx, alg::Top::Memory, nullptr) == Tri::True) pick = fx;
        }
        // (r12) - or what the two share, where that is a pointer both are past
        else if (Value sh = shared_pointer(ft, then_facts, fe, else_facts); at_most_both(sh))
            pick = sh;
        else {
            // (r8) Neither at most the other as they are - two allocations
            // past pointers each arm read into names of its own: the
            // constant both are at least (least_bound), or better, what the
            // two share of the part of each that nothing ever changes
            // (fixed_part of lower_sum: the constants and the calldata's
            // lengths the allocations before were made of) - `800 + 2 *
            // ceil32(n) + ...` past three buffers of the calldata, where the
            // constant alone, 800, says nothing against a buffer n bytes long
            // at 160. Made of the calldata and the context alone, it holds
            // whatever the lines after change, as the constant does.
            const Value lb = least_bound(ft, then_facts, fe, else_facts);
            const Value fx = shared_fixed(lower_sum(ft, then_facts), lower_sum(fe, else_facts));
            pick = lb;
            // (r12: each at least what the tests of the paths make of them -
            // `984 + ceil32(return_data.size)` where 32 bytes or more were
            // asked for says as much as the constant, 1016, and its terms)
            const auto low = [&](const alg::Facts& f) { return alg::range(fx, alg::Top::Memory, &f).lo; };
            if (!fx.nil() && !fx.is_int() && (lb.nil() || !(low(then_facts) < EvmInt(lb) || low(else_facts) < EvmInt(lb))))
                pick = fx;
        }
        if (!pick.nil()) r = r.with_floor(f.key, pick);
    }
    return r;
}

// The loop's rising variables (LoopSummary::rising) with their floors, their
// start values: each value they take is at least that, the start being
// made of what the loop doesn't change (the same at every iteration) -
// added to r, their keys to keep. A start that reads what the loop changes
// (u = mem[64] + 192, the loop writing memory) gives the floor of its value
// at the entry instead (var_floor with the floors before the loop: F + 192,
// F the word's floor there), when that is made of what the loop doesn't
// change: u is at least its start, which is at least that at the entry, and
// that is the same at every iteration.
// (r12) - and the pointers it steps otherwise (stepped: place_var's, set to
// another variable, the free pointer past the allocations an iteration made
// on several paths: `_12 = _37` at its CONTINUE), or that a line of its body
// sets too (the iteration that leaves the loop, what the pointer is past it):
// the same start values, candidates the walk of the body checks at every
// CONTINUE - what it sets the variable to is at least that (BodyFloors::
// next_head) - and at every line (BodyFloors::check).
alg::Facts with_rising(alg::Facts r, Value loop_line, const loops::LoopSummary& ls, const EffectSummary& e,
                       const alg::Facts& before, SmallVec<Value, 4>& keep, SmallVec<FloorOf, 4>& second,
                       SmallVec<Value, 4>& stepped) {
    if (ls.vars.size() == 0 || !loop_line[3].is_list()) return r;
    auto reads_written = [&](Value x) {
        if (!ls.written.nil())
            for (Value n : ls.written.args())
                if (contains(x, n)) return true;
        return false;
    };
    EffectSummary but_memory = e;
    but_memory.writes &= ~S_MEM;
    but_memory.writes_any &= ~S_MEM;
    but_memory.mem_writes = Value();
    SmallVec<Value, 8> vars(loop_info(loop_line, ls).rising.span());
    const usize rising = vars.size();
    for (Value v : ls.vars.args())
        if (place_var(v) && std::find(vars.begin(), vars.end(), v) == vars.end()) vars.push_back(v);
    for (usize k = 0; k < vars.size(); ++k) {
        const Value v = vars[k];
        if (!alg::var_floor_key(v) || no_place(v)) continue;
        Value start;
        const Value inits = loop_line[3];
        for (Value x : inits.args())
            if (x.is(Op::SETVAR, 2) && x[0] == v) start = x[1];
        if (start.nil() || start.has_flags(F_MSIZE)) continue;
        Value lb = start;
        if (reads_written(start) || affects(e, start)) {
            lb = before.any_floor() ? var_floor(v, start, before) : Value();
            auto holds = [&](Value x) {
                return !(x.nil() || (x.is_small() && x.small_val() <= 0) || x.has_flags(F_MSIZE) || reads_written(x) ||
                         affects(e, x));
            };
            // (r12: else what no iteration changes of the start - `192 + 64 *
            // n`, n a slot the loop stores -, or the constant it is at least
            // at the entry)
            if (!holds(lb)) lb = weaker(start, but_memory, e.mem_writes, (e.writes_any & S_MEM) != 0, before);
            if (!holds(lb)) lb = const_floor(start, before);
            const bool entry = holds(lb);
            // A start that reads memory, in a loop that writes memory but
            // nothing else the start reads: the start itself as the
            // candidate (`v = mem[64] + 64`: at least mem[64] + 64 as long
            // as the body leaves the word - what the walks of the body
            // check line by line, with the floors of its writes; the word
            // read in the floor is the one the positions next to it read,
            // which the entry's floor, a bound of its value, isn't). Should
            // a walk spoil it: the floor of its value at the entry (second).
            if (!reads_written(start) && !affects(but_memory, start)) {
                if (entry) second.push_back(FloorOf{v, lb});
                lb = start;
            } else if (!entry) {
                continue;
            }
        }
        r = with_var_floor(r, v, lb);
        keep.push_back(v);
        if (k >= rising) stepped.push_back(v);
    }
    return r;
}

// ---- a loop's floors: its body walked from the floors at its head ----------------------------

// (r12) The variables a loop reads before it sets them, a LIST: its start
// values', then - its own variables set - those its condition and an
// iteration of its body read before a line sets them. NIL when a line reads
// more of them than its summary tells. One per loop (the caches dropped with
// the variables).
struct ExposedState final : ModuleState {
    Memo<Value, Value> memo;
    void clear_caches() override { memo.clear(); }
};
Value exposed(Value loop_line);

void add_once(SmallVec<Value, 16>& v, Value x) {
    if (std::find(v.begin(), v.end(), x) == v.end()) v.push_back(x);
}

// the names v reads that aren't in set, added to out; false: not all told
bool reads_unset(Value v, const SmallVec<Value, 16>& set, SmallVec<Value, 16>& out) {
    if (v.nil()) return true;
    const EffectSummary& s = summary(v);
    if (!(s.reads & S_VARS)) return true;
    if ((s.reads_any & S_VARS) || s.var_reads.nil()) return false;
    for (Value n : s.var_reads.args())
        if (std::find(set.begin(), set.end(), n) == set.end()) add_once(out, n);
    return true;
}
bool loop_reads_unset(Value l, const SmallVec<Value, 16>& set, SmallVec<Value, 16>& out) {
    const Value ex = exposed(l);
    if (ex.nil()) return false;
    for (Value n : ex.args())
        if (std::find(set.begin(), set.end(), n) == set.end()) add_once(out, n);
    return true;
}
void add_setvars(Value sets, SmallVec<Value, 16>& set) {
    if (sets.is_list())
        for (Value x : sets.args())
            if (x.is(Op::SETVAR, 2)) add_once(set, x[0]);
}

// the same of a list of lines (set: those set before them on every path, then
// after them); false: not all told
bool list_reads_unset(Value t, SmallVec<Value, 16>& set, SmallVec<Value, 16>& out) {
    if (!t.is_list()) return true;
    check_stack();
    for (Value l : t.args()) {
        poll();
        if (!l.is_expr()) continue;
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                SmallVec<Value, 16> st = set, se = set;
                if (!reads_unset(l[0], set, out) || !list_reads_unset(l[1], st, out) || !list_reads_unset(l[2], se, out))
                    return false;
                const bool t_on = !ends(l[1]), e_on = !ends(l[2]);
                if (!t_on && !e_on) return true;
                if (t_on && e_on) {
                    SmallVec<Value, 16> both;
                    for (Value n : st)
                        if (std::find(se.begin(), se.end(), n) != se.end()) both.push_back(n);
                    set = both;
                } else {
                    set = t_on ? st : se;
                }
                break;
            }
            case Op::WHILE:
                if (!loop_reads_unset(l, set, out)) return false;
                add_setvars(l[3], set);
                break;
            case Op::CONTINUE:
            case Op::GOTO:
            case Op::BREAK: return reads_unset(l, set, out);
            case Op::SETVAR:
                if (!reads_unset(l[1], set, out)) return false;
                add_once(set, l[0]);
                break;
            default: {
                if (!reads_unset(l, set, out)) return false;
                const EffectSummary& s = summary(l);
                if ((s.writes & S_VARS) && !s.var_writes.nil())
                    for (Value n : s.var_writes.args()) add_once(set, n);
                break;
            }
        }
    }
    return true;
}
Value exposed(Value l) {
    ExposedState& state = cx().state<ExposedState>();
    if (const Value* r = state.memo.find(l)) return *r;
    SmallVec<Value, 16> set, out;
    bool ok = true;
    const Value sets = l[3];
    if (sets.is_list())
        for (Value x : sets.args())
            if (x.is(Op::SETVAR, 2)) ok = ok && reads_unset(x[1], set, out);
    add_setvars(sets, set);
    ok = ok && reads_unset(l[0], set, out) && list_reads_unset(l[1], set, out);
    const Value r = ok ? mk_list(std::span<const Value>(out.data(), out.size())) : Value();
    state.memo.put(l, r);
    return r;
}

// One walk of a loop's body from candidate floors at its head (the
// induction's hypothesis): the candidates that don't stay what they were at
// some point of a path walked - a word written only by allocations stays as
// long as it has a floor (it only grows) -; the floors of the variables the
// body sets, each where it is set (the same at every place, or none); the
// names read before the iteration sets them on some path (a value carried
// from the iteration before, or from before the loop). cont: the paths that
// end in the body left out. A nested loop: its head's floors (floor_loop),
// what it sets set without a floor of ours.
class BodyFloors {
public:
    // (id, stepped: the loop's, and those of its variables whose candidates
    // hold at the next head only as next_head checks; fixed: the keys whose
    // floors hold whatever the body does - not checked)
    BodyFloors(const alg::Facts& cand, std::span<const u64> grows, bool cont, bool rel, Value id, std::span<const Value> stepped,
               std::span<const Value> fixed)
        : grows_(grows), cont_(cont), rel_(rel), id_(id) {
        const auto in = [](std::span<const Value> l, Value k) { return std::find(l.begin(), l.end(), k) != l.end(); };
        SmallVec<FloorOf, 8> all;
        floors_of(cand, all);
        for (const FloorOf& k : all) {
            if (!in(fixed, k.key)) keys_.push_back(k);
            if (in(stepped, k.key)) stepped_.push_back(k);
        }
    }

    SmallVec<Value, 8> spoiled;
    SmallVec<Value, 8> lows;  // (the spoiled words', in order: const_floor of their floor there, or NIL)
    SmallVec<Value, 8> var_lows;  // (the spoiled variables', in order: what is left of their floor there, or NIL)
    SmallVec<Value, 8> word_nows;  // (the spoiled words', in order: their floor there, or NIL)
    struct Var {
        Value name, floor;
        Value low;  // (the constant it is at least wherever it is set, NIL: none)
        bool ok;
    };
    SmallVec<FloorOf, 4> next_lows;  // (the variables next_head spoiled: the constant the next value is at least)
    SmallVec<Var, 16> vars;
    SmallVec<Value, 16> carried;
    bool all_carried = false;  // (r12: a line reads more names than its summary tells: any may be one of those)

    // the lines of t from f - the floors and the conditions that hold on
    // the path (an IF's in its branches, the one of the branch that goes on
    // after it, each dropped where a line may change what it reads: a length
    // checked before a copy bounds it) - (set: the names the iteration set so
    // far on the path); false when no path goes on past t
    bool walk(Value t, alg::Facts& f, SmallVec<Value, 16>& set) {
        if (!t.is_list()) return true;
        check_stack();
        for (Value l : t.args()) {
            poll();
            check(f);
            if (cont_ && dies(l)) return false;
            if (!l.is_expr()) continue;
            switch (l.op()) {
                case Op::IF:
                case Op::MERGED_IF: {
                    reads(l[0], set);
                    const Value c = l[0];
                    alg::Facts ft = f.with(c, true), fe = f.with(c, false);
                    SmallVec<Value, 16> st = set, se = set;
                    const bool tg = !(cont_ && dies(l[1])) && walk(l[1], ft, st);
                    const bool eg = !(cont_ && dies(l[2])) && walk(l[2], fe, se);
                    // (a branch that ends - a revert, a CONTINUE, a BREAK -
                    // doesn't go on past the IF)
                    const bool t_on = tg && !ends(l[1]), e_on = eg && !ends(l[2]);
                    if (!t_on && !e_on) return false;
                    if (t_on && e_on) {
                        f = floor_join(kept_conditions(f, l), f, ft, fe);
                        SmallVec<Value, 16> both;
                        for (Value n : st)
                            if (std::find(se.begin(), se.end(), n) != se.end()) both.push_back(n);
                        set = both;
                    } else if (t_on) {
                        f = ft;
                        set = st;
                    } else {
                        f = fe;
                        set = se;
                    }
                    break;
                }
                case Op::WHILE: {
                    // (r12: what it reads before setting it; what it sets at
                    // least its floors at its head and inside it, wherever
                    // it sets it - the pointer it moves at each iteration,
                    // a variable of it: floor_loop, floor_loop_inside)
                    if (!loop_reads_unset(l, set, carried)) all_carried = true;
                    const alg::Facts before = kept_conditions(f, l);
                    const alg::Facts h = floor_loop(before, l), in = floor_loop_inside(before, l, !cont_);
                    check(h);
                    f = h;
                    const loops::LoopSummary& ns = loops::summary(l);
                    if (!ns.written.nil())
                        for (Value n : ns.written.args()) note(n, in.floor_of(n), in);
                    add_setvars(l[3], set);
                    break;
                }
                case Op::LABEL:
                case Op::LOOP_PATH:
                    f = alg::Facts{};
                    check(f);
                    return false;
                case Op::CONTINUE:
                case Op::GOTO:
                case Op::BREAK:
                    // (the path leaves this list: back to a loop's head or
                    // past a loop - checked above, before it)
                    reads(l, set);
                    if (l.is(Op::CONTINUE, 2) && l[0] == id_) next_head(l, f);
                    return false;
                case Op::SETVAR: {
                    reads(l[1], set);
                    const Value x = l[0];
                    const bool tmp = alg::var_floor_key(x) && x.name_kind() == NameKind::TMP;
                    // (the joint walk: a pointer read at least its word's
                    // floor as it is - pointer_floor)
                    const Value pf = rel_ && tmp ? pointer_floor(x, l[1], f) : Value();
                    note(x, !pf.nil() ? pf : tmp ? set_floor(x, l[1], f) : Value(), f);
                    f = after_line(f, l);
                    if (!pf.nil()) f = with_var_floor(f, x, pf);
                    if (std::find(set.begin(), set.end(), x) == set.end()) set.push_back(x);
                    break;
                }
                default: {
                    reads(l, set);
                    f = after_line(f, l);
                    const EffectSummary& s = summary(l);
                    if ((s.writes & S_VARS) && !s.var_writes.nil())
                        for (Value n : s.var_writes.args()) {
                            note(n, Value(), f);
                            if (std::find(set.begin(), set.end(), n) == set.end()) set.push_back(n);
                        }
                    break;
                }
            }
        }
        check(f);
        return true;
    }

    // the names v reads that the iteration hasn't set on the path
    void reads(Value v, const SmallVec<Value, 16>& set) {
        if (!reads_unset(v, set, carried)) all_carried = true;
    }

private:
    // the facts after a line l: its floors moved (floor.hpp), the conditions
    // it may change dropped (the same facts when neither changes)
    static alg::Facts after_line(const alg::Facts& f, Value l) {
        const alg::Facts nf = floor_transfer(f, l), kc = kept_conditions(f, l);
        alg::Facts r = nf.identity() == f.identity()   ? kc
                       : kc.identity() == f.identity() ? nf  // (floor_transfer keeps the other facts)
                                                       : floors_from(kc, nf);
        // (r12: and what it wrote is below 2^64 - the pointer an iteration
        // moves past the string it copied, of a length nothing checked)
        SmallVec<Value, 2> ran;
        access_bounds(l, r, ran);
        for (Value c : ran) r = r.with_cond(c);
        return r;
    }

    void check(const alg::Facts& f) {
        // (the same facts as last time: nothing to see; nor where each key had
        // its floor then, and the floors are the same - whatever the conditions)
        const u64 id = f.identity(), floors = floors_alone(f).identity();
        if (checked_ && (id == checked_id_ || (kept_ && floors == checked_floors_))) return;
        checked_ = kept_ = true;
        checked_id_ = id;
        checked_floors_ = floors;
        floors_of(f, now_);
        for (const FloorOf& k : keys_) {
            if (std::find(spoiled.begin(), spoiled.end(), k.key) != spoiled.end()) continue;
            Value now;
            for (const FloorOf& x : now_)
                if (x.key == k.key) {
                    now = x.floor;
                    break;
                }
            const bool grows = k.key.is_small() &&
                               std::find(grows_.begin(), grows_.end(), u64(k.key.small_val())) != grows_.end();
            if (grows ? !now.nil() : now == k.floor) continue;
            kept_ = false;
            // (a word's floor here proven at least the candidate: the word is
            // at least the candidate here too - the loop's own allocations,
            // mem[64] = p + n with p read from it, keep the floor it had at
            // the head; r12: a variable's too - set by the iteration that
            // leaves the loop to what the pointer is there, `_7 = _12`)
            if (!now.nil() && at_most(k.floor, now, f)) continue;
            spoiled.push_back(k.key);
            // (a word's: the least constant its floor is at least here - the
            // walk may start again from that, a constant the loop can't change)
            if (k.key.is_small()) {
                lows.push_back(now.nil() ? Value() : const_floor(now, f));
                word_nows.push_back(now);
            } else {
                var_lows.push_back(now);
            }
        }
    }
    // (f: the facts where it is set. Set at several places - each arm of an
    // if gives a join's variable its value -, x is at least, at each, the
    // floor that is at most all of them there, or the constant they all are
    // at least)
    void note(Value x, Value floor, const alg::Facts& f) {
        const Value low = floor.nil() ? Value() : const_floor(floor, f);
        for (Var& v : vars)
            if (v.name == x) {
                if (!v.ok || v.floor == floor) return;
                if (floor.nil()) {
                    v.ok = false;
                    return;
                }
                const bool less = alg::le(v.floor, floor, alg::Top::Memory, &f) == Tri::True;
                if (!less && alg::le(floor, v.floor, alg::Top::Memory, nullptr) == Tri::True) {
                    v.floor = floor;
                } else if (!less) {
                    const Value sh = shared_sum(v.floor, floor);
                    if (!sh.nil() && holds_pointer(sh, f) && alg::le(sh, v.floor, alg::Top::Memory, nullptr) == Tri::True &&
                        alg::le(sh, floor, alg::Top::Memory, nullptr) == Tri::True) {
                        v.floor = sh;
                    } else if (low.nil() || v.low.nil()) {
                        v.ok = false;
                        return;
                    } else {
                        v.floor = low.small_val() < v.low.small_val() ? low : v.low;
                    }
                }
                v.low = low.nil() || v.low.nil() ? Value() : low.small_val() < v.low.small_val() ? low : v.low;
                return;
            }
        vars.push_back({x, floor, low, !floor.nil()});
    }
    // (the loop's CONTINUE l, from the facts f: the variables the loop steps
    // whose floors are the walk's to check - each, at the next head, at least
    // its candidate: what the CONTINUE sets it to is, here)
    void next_head(Value l, const alg::Facts& f) {
        const Value sets = l[1];
        for (const FloorOf& k : stepped_) {
            if (std::find(spoiled.begin(), spoiled.end(), k.key) != spoiled.end()) continue;
            Value next;
            if (sets.is_list())
                for (Value x : sets.args())
                    if (x.is(Op::SETVAR, 2) && x[0] == k.key) next = x[1];
            if (next.nil() || next == k.key || alg::le(k.floor, next, alg::Top::Memory, &f) == Tri::True) continue;
            spoiled.push_back(k.key);
            const Value lb = lower_sum(next, f);
            var_lows.push_back(lb);
            next_lows.push_back({k.key, lb.nil() ? Value() : const_floor(lb, f)});
        }
    }

    SmallVec<FloorOf, 8> keys_, now_;
    std::span<const u64> grows_;
    bool cont_;
    bool rel_ = false;  // (the joint walk: pointer reads at least their word's floor as it is)
    Value id_;
    SmallVec<FloorOf, 4> stepped_;
    bool checked_ = false, kept_ = false;
    u64 checked_id_ = 0, checked_floors_ = 0;
};

// (the floors alone: the other facts of the walk are added back by the callers)
struct LoopFloors {
    alg::Facts head, inside;
};

// (the floors and the conditions are all a loop's floors depend on: the memo
// is keyed by them)
struct LoopFloorsState final : ModuleState {
    Memo<Key3, u32> index;  // (loop, floors and conditions, paths and scope) -> 1 + its position
    Memo<Key3, u32> whole;  // (loop_floors': the loop, the facts, paths and scope)
    std::deque<LoopFloors> all;
    void clear_caches() override {
        index.clear();
        whole.clear();
    }
};

// What a candidate c and the floor now its key had where the walk spoiled
// it share: the terms both have with the same coefficient, and the least of
// their constants - as a candidate for the next walk when it is at most c
// whatever its terms are (the terms dropped are at least 0: le without
// facts) and reads nothing the loop sets (written): at most the key at the
// head, as c was, and made of what holds there. NIL when there is none, or
// it is a constant (the words' constant candidates are made apart).
Value common_low(Value c, Value now, Value written) {
    if (c.nil() || now.nil() || now == c) return Value();
    const alg::Linear lc = alg::linear(c), ln = alg::linear(now);
    alg::Linear r;
    for (const alg::LinTerm& t : lc.terms)
        if (EvmInt(ln.coeff_of(t.term)) == EvmInt(t.coeff)) r.terms.push_back(t);
    if (r.terms.empty()) return Value();
    const EvmInt k1 = lc.constant_int(), k2 = ln.constant_int();
    r.constant = (k1 < k2 ? lc.constant : ln.constant);
    const Value v = alg::from_linear(r);
    if (v == c || alg::le(v, c, alg::Top::Memory, nullptr) != Tri::True) return Value();
    if (!written.nil())
        for (Value n : written.args())
            if (contains(v, n)) return Value();
    return v;
}

// The floors at a loop's head (head: they hold there at every iteration,
// throughout the paths walked, and after the loop), and with them those of
// the variables its body sets (inside: for the decisions about what its lines
// write - its summary -, each variable at least its floor wherever the
// iteration set it before; none read before it's set, each floor made of
// what the loop doesn't change). cont: the paths that go on (an iteration
// that reverts never gets back); else every path.
//
// By induction over the iterations: the candidates hold at the head of the
// first (they are the facts before it, but those of the variables the loop
// sets - setvars, CONTINUEs: dropped, the rising ones' made anew - and
// those reading what it changes but memory - weakened or dropped); a walk of
// the body from them keeps the ones that stay what they were along every
// path walked (decided with them: true there by the hypothesis, up to the
// point where one doesn't stay - and then it is dropped and the body walked
// again), so they hold at every CONTINUE and BREAK, the next head.
const LoopFloors& loop_floors_of(const alg::Facts& facts, Value loop_line, bool cont, const alg::Facts& conds,
                                 bool rel = false) {
    LoopFloorsState& st = cx().state<LoopFloorsState>();
    const Key3 key{loop_line.raw(), floors_from(conds, facts).identity(), u64(cont) | (u64(rel) << 1) | (scope_id() << 2)};
    if (const u32* k = st.index.find(key)) return st.all[*k - 1];
    const loops::LoopSummary& ls = loops::summary(loop_line);
    const EffectSummary& e = cont ? ls.cont_effects : ls.effects;
    EffectSummary others = e;
    others.writes &= ~S_MEM;
    others.writes_any &= ~S_MEM;
    others.mem_writes = Value();
    // the candidates (the floors, and the path's conditions no iteration
    // changes - a bound checked before the loop on a word its positions read:
    // `require n <= 2^64 - 1`, past which `p + 32 * n + 320` doesn't wrap; the
    // other facts hold at the head, not past a line of the body that changes
    // what they read)
    alg::Facts cand = floors_from(conds, facts);
    if (!ls.written.nil()) {
        SmallVec<FloorOf, 8> fs;
        floors_of(cand, fs);
        for (const FloorOf& f : fs)
            if (f.key.is_name() || f.key.is(Op::MEM))
                for (Value n : ls.written.args())
                    if (f.key.is_name() ? n == f.key : contains(f.key, n)) {
                        cand = cand.without_floor(f.key);
                        break;
                    }
    }
    {
        // (a word at a place the loop moves - it changes what the place
        // reads: another word at each iteration)
        SmallVec<FloorOf, 8> fs;
        floors_of(cand, fs);
        for (const FloorOf& f : fs)
            if (f.key.is(Op::MEM) && affects(others, f.key[0])) cand = cand.without_floor(f.key);
    }
    {
        SmallVec<FloorOf, 8> fs;
        floors_of(cand, fs);
        for (const FloorOf& f : fs)
            if (affects(others, f.floor)) {
                // (decided with the floors before the loop, where f is the
                // floor: a variable the loop sets is at least its floor there)
                Value w = weaker(f.floor, others, Value(), false, facts);
                // (a word's: the constant its floor is at least before the loop, when
                // what the loop leaves of it says less)
                if (f.key.is_small()) {
                    if (Value c = const_floor(f.floor, facts); !c.nil() && (w.nil() || !at_most(c, w, cand))) w = c;
                } else if (w.nil()) {
                    w = const_floor(f.floor, facts);  // (r12: a variable's too, one the loop doesn't set)
                }
                cand = cand.with_floor(f.key, w);
            }
    }
    SmallVec<Value, 4> keep;
    SmallVec<FloorOf, 4> second;  // (the rising variables' floors to fall back on)
    SmallVec<Value, 4> stepped;     // (the variables whose candidates the walk checks at the CONTINUEs)
    cand = with_rising(cand, loop_line, ls, e, facts, keep, second, stepped);
    const SmallVec<u64, 4> grows = loop_info(loop_line, ls).grows[cont ? 1 : 0];
    const std::span<const u64> gs(grows.data(), grows.size());
    // the walks, to a fixpoint
    // (r12: past kWeakRounds what a walk spoils is dropped, not tried again
    // weaker: each walk then has a candidate less - a body of many pointers
    // whose floors a write weakens one after the other keeps those no line of
    // it reaches)
    constexpr int kWeakRounds = 8, kRounds = 40;
    std::optional<BodyFloors> last;
    for (int round = 0; round < kRounds; ++round) {
        // (r12) A variable the loop doesn't set, at least something no line of
        // it changes, is at least that at every point of it: not a hypothesis
        // the walk has to see again - whose facts may have dropped it, the
        // body setting more names than have floors (with_var_floor): the
        // struct made before a loop of forty names an iteration.
        SmallVec<Value, 16> fixed;
        {
            const std::span<const Value> written = ls.written.nil() ? std::span<const Value>{} : ls.written.args();
            SmallVec<FloorOf, 8> fs;
            floors_of(cand, fs);
            for (const FloorOf& f : fs)
                if (f.key.is_name() && !sets_var(e, f.key) && std::find(written.begin(), written.end(), f.key) == written.end() &&
                    !f.floor.has_flags(F_MEM) && !affects(e, f.floor))
                    fixed.push_back(f.key);
        }
        BodyFloors bf(cand, gs, cont, rel, loop_line[2], stepped.span(), fixed.span());
        // (the iteration starts where the loop's condition holds)
        alg::Facts f = cand.with(loop_line[0], true);
        SmallVec<Value, 16> set;
        bf.reads(loop_line[0], set);
        (void)bf.walk(loop_line[1], f, set);
        if (bf.spoiled.empty()) {
            last.emplace(std::move(bf));
            break;
        }
        // (a spoiled word's candidate made the least constant it and its floors
        // where it was spoiled are at least, or what they share - lower at
        // every round, or dropped; a variable's what they share, or the floor
        // of its start at the entry)
        for (usize i = 0, w = 0, x = 0; i < bf.spoiled.size(); ++i) {
            const Value k = bf.spoiled[i];
            Value next;
            if (round >= kWeakRounds) {
                cand = cand.without_floor(k);
                continue;
            }
            if (k.is_small()) {
                const Value now = bf.word_nows[w];
                const Value low = bf.lows[w++], c = cand.floor_of(k);
                const Value cc = c.is_small() ? c : const_floor(c, cand);
                if (!low.nil() && !cc.nil()) next = low.small_val() < cc.small_val() ? low : cc;
                // (what the line where it was spoiled left of its candidate,
                // when that is at most the candidate whatever its terms are
                // and reads nothing the loop sets - as a variable's below)
                if (const Value cl = common_low(c, now, ls.written);
                    !cl.nil() && (next.nil() || at_most(next, cl, cand)))
                    next = cl;
                if (!next.nil() && next == c) next = Value();
            } else {
                // (a variable's: what the line where it was spoiled left of
                // its candidate, when that is at most the candidate whatever
                // its terms are - part of its terms, the rest dropped: at
                // least that at the head too, the variable never going down
                // there - and reads nothing the loop sets: a rising variable
                // at least `mem[64] + 32 * mem[p] + 164`, its start read as
                // it is, is still at least `mem[64] + 164` past a write that
                // may reach the length at p)
                const Value low = bf.var_lows[x++], c = cand.floor_of(k);
                next = common_low(c, low, ls.written);
                // (else, a rising variable whose start, read as it is,
                // didn't hold through the body: the floor of its value at
                // the entry)
                for (FloorOf& s2 : second)
                    if (s2.key == k && !s2.floor.nil()) {
                        if (next.nil()) next = s2.floor;
                        if (next == s2.floor) s2.floor = Value();
                    }
                // (one the CONTINUEs set to less than it: the constant both
                // are at least)
                for (const FloorOf& n : bf.next_lows)
                    if (n.key == k && next.nil() && !n.floor.nil())
                        if (const Value cc = c.is_small() ? c : const_floor(c, cand); !cc.nil())
                            next = n.floor.small_val() < cc.small_val() ? n.floor : cc;
                if (!next.nil() && next == c) next = Value();
            }
            cand = next.nil() ? cand.without_floor(k) : cand.with_floor(k, next);
        }
    }
    LoopFloors r;
    if (last) {
        alg::Facts inside = cand;
        const Value mem_writes = cont ? ls.cont_writes : ls.mem_writes;
        const bool mem_any = cont ? ls.cont_writes_any : ls.mem_writes_any;
        for (const BodyFloors::Var& v : last->vars) {
            if (!v.ok || last->all_carried ||
                std::find(last->carried.begin(), last->carried.end(), v.name) != last->carried.end())
                continue;
            // (made of what the loop doesn't change: the same in every
            // iteration; r12: decided with those of the variables it was
            // set from, set before it in the iteration - a pointer moved
            // twice, each time from the last -; else the constant it is at
            // least wherever it is set)
            Value lb = v.floor;
            if (affects(e, lb)) lb = weaker(lb, others, mem_writes, mem_any || (e.writes_any & S_MEM), inside);
            if (lb.nil() || affects(e, lb)) lb = v.low;
            if (!lb.nil() && !affects(e, lb)) inside = with_var_floor(inside, v.name, lb);
        }
        r.head = cand;
        r.inside = inside;
    }
    st.all.push_back(r);
    st.index.put(key, u32(st.all.size()));
    return st.all.back();
}

// The floors of facts a loop's floors depend on (rel, the floors alone):
// those of the words, and of the variables the loop reads (its condition,
// its body, its start values) or one of those floors reads; the others
// (rest, newest first) only pass through it - no decision about its lines
// reads them (floored() reads a variable's floor where the expression reads
// the variable) - so its floors are made, and memoized, without them.
constexpr u8 kFloorHops = 4;  // (alg::floored's depth)

// The conditions of facts a loop leaves as they are (kept_conditions: none
// reads what an iteration changes), alone: they hold at its head at every
// iteration.
alg::Facts loop_conditions(const alg::Facts& facts, Value loop_line) {
    if (facts.empty() || facts.floors_only()) return alg::Facts{};
    return kept_conditions(facts.without_floors(), loop_line).kept_if([](const alg::Fact& x) { return x.kind == alg::FactKind::Cond; });
}

void split_floors(const alg::Facts& facts, Value loop_line, alg::Facts& rel, SmallVec<FloorOf, 8>& rest) {
    SmallVec<FloorOf, 8> fs;
    floors_of(facts, fs);
    rel = alg::Facts{};
    rest.clear();
    // (names with the number of floors between them and what the loop or a
    // word's floor reads: floored() reads a variable's floor up to
    // kFloorHops floors deep - those further never decide)
    SmallVec<Value, 32> names;
    SmallVec<u8, 32> hops;
    bool all = false;
    auto add_reads = [&](Value v, u8 h) {
        const EffectSummary& s = summary(v);
        if (!(s.reads & S_VARS)) return;
        if ((s.reads_any & S_VARS) || s.var_reads.nil()) {
            all = true;
            return;
        }
        for (Value n : s.var_reads.args()) {
            auto it = std::find(names.begin(), names.end(), n);
            if (it == names.end()) {
                names.push_back(n);
                hops.push_back(h);
            } else if (hops[usize(it - names.begin())] > h) {
                hops[usize(it - names.begin())] = h;
            }
        }
    };
    add_reads(loop_line, 0);
    SmallVec<u8, 8> mark;
    for (const FloorOf& f : fs) {
        // (a word's - at a constant address or at a place, whose place's
        // reads count too: the loop's writes are placed against it)
        const bool word = f.key.is_small() || f.key.is(Op::MEM);
        mark.push_back(word ? 1 : 0);
        if (word) add_reads(f.floor, 0);
        if (f.key.is(Op::MEM)) add_reads(f.key, 0);
    }
    int links = 0;
    for (bool changed = true; changed && !all;) {
        changed = false;
        for (usize i = 0; i < fs.size(); ++i) {
            if (mark[i]) continue;
            auto it = std::find(names.begin(), names.end(), fs[i].key);
            if (it == names.end()) continue;
            const u8 h = hops[usize(it - names.begin())];
            if (h >= kFloorHops) continue;
            mark[i] = 1;
            // (r12: a link of a chain of allocations - `_335` at least `_276`,
            // that at least `_275 + 32` - is followed at no level's cost, as
            // floored() does)
            const bool free = links < alg::kFreeHops && alg::link_floor(fs[i].floor, facts);
            links += free;
            add_reads(fs[i].floor, u8(free ? h : h + 1));
            changed = true;
        }
    }
    // (oldest first: the same order)
    for (usize i = fs.size(); i-- > 0;)
        if (all || mark[i]) rel = rel.with_floor(fs[i].key, fs[i].floor);
    if (!all)
        for (usize i = 0; i < fs.size(); ++i)
            if (!mark[i]) rest.push_back(fs[i]);
}

// a's floors, then b's (newer)
alg::Facts merged(const alg::Facts& a, const alg::Facts& b) {
    SmallVec<FloorOf, 8> fs;
    floors_of(b, fs);
    alg::Facts r = a;
    for (usize i = fs.size(); i-- > 0;) r = r.with_floor(fs[i].key, fs[i].floor);
    return r;
}

// the floors of words at constant addresses among f's
u32 word_floors(const alg::Facts& f) {
    u32 n = 0;
    f.each_newest_first([&](const alg::Fact& x) {
        n += x.kind == alg::FactKind::Floor && x.a.is_small();
        return true;
    });
    return n;
}

// f holds a floor of a word at a place
bool any_place_floor(const alg::Facts& f) {
    bool any = false;
    f.each_newest_first([&](const alg::Fact& x) {
        any = x.kind == alg::FactKind::Floor && x.a.is(Op::MEM);
        return !any;
    });
    return any;
}

// A loop's floors (loop_floors_of) from the floors that it depends on; a
// floor that only passes through is kept when the loop (its paths that go
// on, cont) doesn't set its variable, weakened to what the loop doesn't
// change of it - the writes decided where they are, with the floors inside.
LoopFloors loop_floors_from(const alg::Facts& facts, Value loop_line, bool cont) {
    alg::Facts rel;
    SmallVec<FloorOf, 8> rest;
    split_floors(facts, loop_line, rel, rest);
    const alg::Facts lc = loop_conditions(facts, loop_line);
    const LoopFloors* lfp = &loop_floors_of(rel, loop_line, cont, lc);
    // (r6 50) Where the walk lost a word's floor and the facts before the
    // loop hold words at places - fields given pointers - the induction is
    // made over both (the joint walk, loop_floors_of's rel): the words at
    // places among the hypotheses, the decisions about the body's writes
    // reading them, the pointers the body reads at least their words'
    // floors as they are; its floors where it keeps more words' floors.
    // Each is an induction of its own (sound alone): either holds.
    const u32 words = word_floors(lfp->head);
    if (words < word_floors(rel) && any_place_floor(rel)) {
        const LoopFloors& joint = loop_floors_of(rel, loop_line, cont, lc, true);
        if (word_floors(joint.head) > words) lfp = &joint;
    }
    const LoopFloors& lf = *lfp;
    if (rest.empty()) return lf;
    const loops::LoopSummary& ls = loops::summary(loop_line);
    const EffectSummary& e = cont ? ls.cont_effects : ls.effects;
    EffectSummary others = e;
    others.writes &= ~S_MEM;
    others.writes_any &= ~S_MEM;
    others.mem_writes = Value();
    const Value mem_writes = cont ? ls.cont_writes : ls.mem_writes;
    const bool mem_any = (cont ? ls.cont_writes_any : ls.mem_writes_any) || (e.writes_any & S_MEM);
    alg::Facts kept;
    for (usize i = rest.size(); i-- > 0;) {
        FloorOf f = rest[i];
        if (sets_var(e, f.key)) continue;
        // (r12: one that reads what the loop changes - `352 + 32 * n`, n a
        // slot the loop stores -: what no iteration changes of it, or the
        // constant it is at least before the loop)
        if (affects(others, f.floor)) {
            const Value w = weaker(f.floor, others, mem_writes, mem_any, facts);
            f.floor = w.nil() || affects(others, w) ? const_floor(f.floor, facts) : w;
            if (f.floor.nil()) continue;
        }
        bool written = false;
        if (!ls.written.nil())
            for (Value n : ls.written.args()) written |= n == f.key;
        if (written) continue;
        if ((e.writes & S_MEM) && f.floor.has_flags(F_MEM)) {
            bool hit = mem_any || mem_writes.nil();
            if (!hit)
                for (Value w : mem_writes.args())
                    if (hits_reads(w, f.floor, lf.inside)) {
                        hit = true;
                        break;
                    }
            if (hit) continue;
        }
        kept = kept.with_floor(f.key, f.floor);
    }
    return LoopFloors{merged(kept, lf.head), merged(kept, lf.inside)};
}

// (asked for the head and for the inside, by each walk of the trace)
LoopFloors loop_floors(const alg::Facts& facts, Value loop_line, bool cont) {
    const Key3 key{loop_line.raw(), facts.identity(), u64(cont) | (scope_id() << 1)};
    {
        LoopFloorsState& st = cx().state<LoopFloorsState>();
        if (const u32* k = st.whole.find(key)) return st.all[*k - 1];
    }
    const LoopFloors r = loop_floors_from(facts, loop_line, cont);
    LoopFloorsState& st = cx().state<LoopFloorsState>();
    st.all.push_back(r);
    st.whole.put(key, u32(st.all.size()));
    return r;
}

// (r8) The floors of the words (at constant addresses) before a loop as its
// head may be given them for a hypothesis: what the loop changes but memory -
// the names it sets, the storage, the calls' results - weakened out of them
// (weaker), or the constant they are at least, as loop_floors_of prepares its
// candidates. Nothing is proven of them here: a walk that verifies them at
// every way back to the head keeps them (the forward memory pass's, with
// what it knows of the memory - simplify/mems.cpp verified_head).
alg::Facts floor_loop_candidates(const alg::Facts& facts, Value loop_line) {
    alg::Facts out;
    if (!loop_line.is(Op::WHILE, 4) || !facts.any_floor()) return out;
    const loops::LoopSummary& ls = loops::summary(loop_line);
    EffectSummary others = ls.cont_effects;
    others.writes &= ~S_MEM;
    others.writes_any &= ~S_MEM;
    others.mem_writes = Value();
    SmallVec<FloorOf, 8> fs;
    floors_of(facts, fs);
    for (usize i = fs.size(); i-- > 0;) {
        const FloorOf& f = fs[i];
        if (!f.key.is_small()) continue;
        Value w = f.floor;
        if (affects(others, w)) {
            w = weaker(f.floor, others, Value(), false, facts);
            if (Value c = const_floor(f.floor, facts);
                !c.nil() && (w.nil() || !at_most(c, w, facts)))
                w = c;
        }
        if (w.nil() || affects(others, w)) continue;
        // (nor a name the loop sets at all - its own variables' start values)
        bool set = false;
        if (!ls.written.nil())
            for (Value n : ls.written.args()) set = set || contains(w, n);
        if (set) continue;
        out = out.with_floor(f.key, w);
    }
    return out;
}

alg::Facts floor_loop(const alg::Facts& facts, Value loop_line) {
    if (!loop_line.is(Op::WHILE)) return facts.without_floors();
    if (!facts.any_floor() && loops::summary(loop_line).vars.size() == 0) return facts;
    return floors_from(facts, loop_floors(facts, loop_line, true).head);
}

alg::Facts floor_loop_all(const alg::Facts& facts, Value loop_line) {
    if (!loop_line.is(Op::WHILE)) return facts.without_floors();
    if (!facts.any_floor() && loops::summary(loop_line).vars.size() == 0) return facts;
    return floors_from(facts, loop_floors(facts, loop_line, false).head);
}

alg::Facts floor_loop_inside(const alg::Facts& facts, Value loop_line, bool all_paths) {
    if (!loop_line.is(Op::WHILE)) return facts.without_floors();
    if (!facts.any_floor() && loops::summary(loop_line).vars.size() == 0) return facts;
    return floors_from(facts, loop_floors(facts, loop_line, !all_paths).inside);
}

namespace {

// f, read with the variables' floors in it, comes to the variable name: a
// floor of name made of f would be read from name again
bool comes_to(Value f, Value name, const alg::Facts& facts, u32 depth = 0) {
    if (depth > 16) return true;
    if (f.is_name()) {
        if (f == name) return true;
        const Value g = alg::var_floor_key(f) ? facts.floor_of(f) : Value();
        return !g.nil() && comes_to(g, name, facts, depth + 1);
    }
    if (!f.is_expr() || !f.has_flags(F_VAR)) return false;
    for (Value a : f.args())
        if (comes_to(a, name, facts, depth + 1)) return true;
    return false;
}

}  // namespace

// (r12) What the test of a loop that only its test leaves (no BREAK, no path
// that falls off the end of its body) says once it is false, of a variable of
// the loop: `while idx < p + 118` is left with idx at least p + 118 - its floor
// past the loop where that is at least the one it has at every head (its start,
// for a cursor that rises). The variables are what the last test read. The
// bound a sum that doesn't wrap: made of no word given unchecked (the memory
// model's premise, as for what an allocation adds: docs/alloc-floor.md).
alg::Facts floor_exit(const alg::Facts& head, Value loop_line, Value test) {
    if (!loop_line.is(Op::WHILE, 4)) return head;
    const loops::LoopSummary& ls = loops::summary(loop_line);
    if (ls.breaks || !ls.vars.is_list()) return head;
    Value t = test.nil() ? loop_line[0] : test;
    bool holds = false;  // (t itself, past the loop)
    while (t.is(Op::ISZERO, 1) || t.is(Op::BOOL, 1)) {
        if (t.is(Op::ISZERO, 1)) holds = !holds;
        t = t[0];
    }
    // (high at least low there)
    bool first;  // (high is t's first operand)
    switch (t.op()) {
        case Op::LT:
        case Op::LE: first = !holds; break;
        case Op::GT:
        case Op::GE: first = holds; break;
        default: return head;
    }
    if (!t.is_expr() || t.size() != 2) return head;
    const Value high = t[first ? 0 : 1], low = t[first ? 1 : 0];
    // (the variable plus a constant, `idx + 32 >= B`: the sum wraps or not, idx
    // is at least B - 32)
    Value name = high;
    i64 more = 0;
    if (high.is(Op::ADD)) {
        const alg::Linear l = alg::linear(high);
        if (l.terms.size() != 1 || l.terms[0].coeff != Value::small(1) || !l.constant.is_small()) return head;
        name = l.terms[0].term;
        more = l.constant.small_val();
        if (more < 0) return head;
    }
    if (!name.is_name() || !alg::var_floor_key(name) || no_place(name)) return head;
    if (std::find(ls.vars.args().begin(), ls.vars.args().end(), name) == ls.vars.args().end()) return head;
    if (low.has_flags(F_MEM | F_MSIZE) || comes_to(low, name, head) || alg::unchecked(low, alg::exact_memory())) return head;
    if (more != 0 && alg::le(Value::small(more), low, alg::memory_top(), &head) != Tri::True) return head;
    const Value f = more != 0 ? alg::sub(low, Value::small(more)) : low;
    const Value old = head.floor_of(name);
    if (!old.nil() && alg::le(old, f, alg::memory_top(), &head) != Tri::True) return head;
    return with_var_floor(head, name, f);
}

namespace {

// x is a difference: below 0 it may be, whatever is known of its parts - the
// words of n - 1 elements copied, `32 * n - 32` bytes, say that n is not 0
bool difference(Value x) {
    if (!x.is(Op::ADD)) return false;
    // (a number below 0: as the word it is, past 2^255)
    const auto less = [](Value c) {
        const EvmInt k(c);
        return k.sign() < 0 || k.bit_length() > 255;
    };
    const alg::Linear l = alg::linear(x);
    if (less(l.constant)) return true;
    for (const alg::LinTerm& t : l.terms)
        if (less(t.coeff)) return true;
    return false;
}

}  // namespace

bool has_access_bounds(Value line) {
    if (!line.is(Op::SETMEM, 2) || !line[0].is(Op::RANGE, 2)) return false;
    const bool state = alg::exact_memory();
    return alg::unchecked(line[0][0], state) || alg::unchecked(line[0][1], state) || difference(line[0][1]);
}

void access_bounds(Value line, const alg::Facts& facts, SmallVec<Value, 2>& out) {
    if (!has_access_bounds(line)) return;
    const bool state = alg::exact_memory();
    // (one that reads memory is what it was before the line, not after)
    const auto below = [&](Value x) {
        if (x.is_int() || x.has_flags(F_MEM | F_MSIZE)) return;
        // (a difference bounded as a number that may be below 0: as the word it
        // is)
        if (alg::range(x, difference(x) ? alg::Top::Word : alg::memory_top(), &facts).hi < EvmInt::pow2(65)) return;
        out.push_back(mk(Op::LE, x, (EvmInt::pow2(64) - EvmInt(1)).value()));
    };
    const Value start = line[0][0], len = line[0][1];
    if (alg::unchecked(len, state) || difference(len)) below(len);
    if (len.is_small() && len.small_val() > 0 && alg::unchecked(start, state)) below(start);
}

alg::Facts floors_through(const alg::Facts& facts, Value line) {
    if (!facts.any_floor()) return facts;
    if (line.is_list()) {
        const EffectSummary& s = summary(line);
        return stable_floors(facts, s, s.mem_writes, s.writes_any & S_MEM);
    }
    if (!line.is_expr()) return facts;
    switch (line.op()) {
        case Op::WHILE: return floor_loop_all(facts, line);
        case Op::LABEL:
        case Op::LOOP_PATH: return facts.without_floors();
        case Op::IF:
        case Op::MERGED_IF: {
            const EffectSummary& s = summary(line);
            return stable_floors(facts, s, s.mem_writes, s.writes_any & S_MEM);
        }
        default: return facts;
    }
}

i64 least_value(Value floor, const alg::Facts& facts) {
    const Value c = floor.nil() ? Value() : const_floor(floor, facts);
    return c.nil() ? 0 : c.small_val();
}

alg::Facts called_floors(const CallFacts& c) {
    alg::Facts r;
    for (const CallFacts::Word& w : c.words)
        if (floor_word(w.address)) r = r.with_floor(w.address, Value::small(w.least));
    for (const CallFacts::Item& a : c.args) r = r.with_floor(Value::name(NameKind::PARAM, a.index), Value::small(a.least));
    return r;
}

alg::Facts returned_floors(const alg::Facts& facts, Value line, const CallFacts& c) {
    alg::Facts r = facts;
    // (a floor the call left as it was: made of more than a constant)
    for (const CallFacts::Word& w : c.kept)
        if (floor_word(w.address) && r.floor_of(w.address).nil()) r = r.with_floor(w.address, Value::small(w.least));
    const Value names = line[2];
    if (names.is_list())
        for (const CallFacts::Item& x : c.results)
            if (x.index < names.size() && alg::var_floor_key(names[x.index]) && x.least > 0)
                r = with_var_floor(r, names[x.index], Value::small(x.least));
    return r;
}

alg::Facts floors_from(const alg::Facts& base, const alg::Facts& src) { return base.with_floors_of(src); }

namespace {

// the floors after an IF walked from the floors alone, by (the IF, those
// floors): a walk that meets the same IF again (the copy conversion's, at
// every level of a nest, at every round) doesn't walk it again
struct FloorWalkState final : ModuleState {
    Memo<Key3, u32> index;  // (IF, floors, scope) -> 1 + its position
    std::deque<alg::Facts> after;
    void clear_caches() override { index.clear(); }
};

}  // namespace

alg::Facts floor_walk(const alg::Facts& facts, Value v) {
    // (no floor, and nothing that writes memory or sets a variable: none to
    // make - the IFs of a deep nest aren't walked again at every level)
    if (!facts.any_floor() && !(summary(v).writes & (S_MEM | S_VARS)) && !(summary(v).control & C_CALLS_OUT)) return facts;
    if (v.is_list()) {
        alg::Facts f = facts;
        for (Value l : v.args()) {
            poll();
            f = floor_walk(f, l);
        }
        return f;
    }
    if (!v.is_expr()) return facts;
    switch (v.op()) {
        case Op::IF:
        case Op::MERGED_IF: {
            check_stack();
            // (the branches walked with the floors alone: the other facts
            // hold where the IF starts, not past a line of a branch that
            // may change what they read - nothing here forgets them)
            const alg::Facts base = floors_alone(facts);
            const Key3 key{v.raw(), base.identity(), scope_id()};
            {
                FloorWalkState& st = cx().state<FloorWalkState>();
                if (const u32* k = st.index.find(key)) return floors_from(facts, st.after[*k - 1]);
            }
            const alg::Facts t = floor_walk(base, v[1]), e = floor_walk(base, v[2]);
            const bool t_ends = ends(v[1]), e_ends = ends(v[2]);
            const alg::Facts r = t_ends && !e_ends   ? e
                                 : e_ends && !t_ends ? t
                                                     : floor_join(alg::Facts{}, base, t, e);
            // (the state looked up again: the walks above may have made it)
            FloorWalkState& st = cx().state<FloorWalkState>();
            st.after.push_back(floors_alone(r));
            st.index.put(key, u32(st.after.size()));
            return floors_from(facts, r);
        }
        case Op::WHILE:
            return floor_exit(floor_loop(facts, v), v);
        case Op::LABEL:
        case Op::LOOP_PATH:
            return facts.without_floors();
        default:
            return floor_transfer(facts, v);
    }
}

namespace {

// The floor of a variable set to v as v is written: pointer_floor's, or v
// itself where it is a sum of places - one of them floored, a word at a
// constant address in it as that word's floor. NIL when v is neither.
Value floor_as_written(Value name, Value v, const alg::Facts& facts) {
    if (const Value p = pointer_floor(name, v, facts); !p.nil()) return p;
    if (!v.is(Op::ADD) || v.has_flags(F_MSIZE)) return Value();
    const alg::Linear l = alg::linear(v);
    SmallVec<Value, 8> parts{l.constant};
    bool any = false;
    for (const alg::LinTerm& t : l.terms) {
        if (EvmInt(t.coeff).sign() < 0) return Value();
        Value x = t.term;
        if (x.has_flags(F_MEM)) {
            const auto a = x.is(Op::MEM, 1) ? word_at(x[0]) : std::nullopt;
            x = a ? facts.floor_of(*a) : Value();
            if (x.nil()) return x;
            any = true;
        } else if (alg::var_floor_key(x) && !facts.floor_of(x).nil()) {
            any = true;
        }
        parts.push_back(alg::mul(t.coeff, x));
    }
    const Value f = any ? alg::add(parts.span()) : Value();
    return f.nil() || f.has_flags(F_MSIZE) || contains(f, name) ? Value() : f;
}

}  // namespace

alg::Facts floor_pointer(const alg::Facts& after, const alg::Facts& before, Value line) {
    if (!line.is(Op::SETVAR, 2) || !alg::var_floor_key(line[0]) || !before.any_floor()) return after;
    const Value f = floor_as_written(line[0], line[1], before);
    return f.nil() ? after : with_var_floor(after, line[0], f);
}

alg::Facts floor_rest(const alg::Facts& after, const alg::Facts& before, Value line) {
    if (!line.is(Op::SETVAR, 2) || !line[1].is(Op::ADD) || !line[1].has_flags(F_MEM) || !alg::var_floor_key(line[0]) ||
        !after.floor_of(line[0]).nil())
        return after;
    const Value w = weaker(line[1], EffectSummary{}, Value(), true, before);
    return w.nil() || w.has_flags(F_MSIZE) || contains(w, line[0]) ? after : with_var_floor(after, line[0], w);
}

bool scope_word(u64 a) { return floor_word(a); }
bool scope_no_place(Value name) { return no_place(name); }

bool least_known(Value trace) {
    if (!trace.is_list()) return false;
    // (none in effect while they are made, as a FloorScope's)
    const alg::LeastTable* const before = alg::set_least_values(nullptr);
    const u32 least = least_list(trace);
    (void)alg::set_least_values(before);
    return least || cx().state<LeastLists>().told_at.find(trace);
}

Value told_exactly(Value trace) {
    if (!run_flags().least_values || !least_known(trace)) return trace;
    const LeastLists& st = cx().state<LeastLists>();
    const u32* k = st.told_at.find(trace);
    if (!k) return trace;
    Memo<Value, Value> words;
    Memo<Key2, Value> memo;
    for (const auto& [key, word] : st.told[*k - 1]) words.put(key, word);
    return with_words(trace, Pos::Any, words, memo);
}

FloorScope::FloorScope(Value trace, std::span<const u64> more, bool with_least) {
    FloorScopes::Scope sc;
    if (trace.is_list()) scope_of(trace, sc);
    if (!more.empty()) {
        sc.words.insert(sc.words.end(), more.begin(), more.end());
        std::sort(sc.words.begin(), sc.words.end());
        sc.words.erase(std::unique(sc.words.begin(), sc.words.end()), sc.words.end());
    }
    FloorScopes& s = cx().state<FloorScopes>();
    const FloorScopes::Asked& asked = sc;
    auto it = std::find(s.seen.begin(), s.seen.end(), asked);
    if (it == s.seen.end()) {
        s.seen.push_back(asked);
        it = s.seen.end() - 1;
    }
    sc.id = u64(it - s.seen.begin()) + 1;
    // (none in effect while they are made: they rest on nothing but the trace)
    sc.before = alg::set_least_values(nullptr);
    const u32 least = with_least && run_flags().least_values && trace.is_list() ? least_list(trace) : 0;
    (void)alg::set_least_values(least ? &cx().state<LeastLists>().lists[least - 1] : nullptr);
    sc.id |= u64(least) << 24;
    cx().state<FloorScopes>().stack.push_back(std::move(sc));
}

FloorScope::~FloorScope() {
    FloorScopes& s = cx().state<FloorScopes>();
    if (s.stack.empty()) return;
    (void)alg::set_least_values(s.stack.back().before);
    s.stack.pop_back();
}

}  // namespace pan::simplify
