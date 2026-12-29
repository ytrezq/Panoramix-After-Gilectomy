// Path facts: see facts.hpp. Python vm.py's known, write_memory,
// read_memory, known_zeroes, forget, is_known, decided, upper_bound, bound,
// write_range; arithmetic.eval_bool(exp, fact, symbolic=False) (match);
// memloc.max_value_bits. (The memory facts as lot 5 first wrote them.)
#include "algebra/facts.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <vector>
#include <utility>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/linear.hpp"
#include "algebra/masks.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/intops.hpp"
#include "core/memo.hpp"

namespace pan::alg {

namespace {

// a memory place or size as a number, when it is one we can count with
// (python's ints: past 2^48 the EVM can't reach it - the write is taken as
// one that may go anywhere, which is sound)
std::optional<u64> small_place(Value v) {
    if (!v.is_small()) return std::nullopt;
    i64 x = v.small_val();
    if (x < 0 || x >= (i64(1) << 48)) return std::nullopt;
    return u64(x);
}

// whether v reads transient storage (a walk only below values with F_STATE)
bool mentions_tload(Value v) {
    check_stack();
    if (!v.has_flags(F_STATE)) return false;
    if (v.is(Op::TLOAD)) return true;
    for (Value a : v.children())
        if (mentions_tload(a)) return true;
    return false;
}

bool mentions(Value v, Forget what) {
    switch (what) {
        case Forget::Storage: return v.has_flags(F_STORAGE);
        case Forget::Tload: return mentions_tload(v);
        case Forget::Volatile: return v.has_flags(F_VOLATILE);
    }
    return true;
}

// the condition a fact is: BOOL(x) is x
Value fact_cond(Value a) { return a.is(Op::BOOL, 1) ? a[0] : a; }

// a <= b for every value of what they're made of, as words (python
// algebra.proven_le with is_word: here only what is certain without ranges;
// eval_bool asks the ranges)
bool proven_le_words(Value a, Value b) {
    if (a == b) return true;
    if (a.is_int() && b.is_int()) return !(word_of(b) < word_of(a));
    return false;
}

// python arithmetic.eval_bool(exp, kt, symbolic=False), iz_exp = is_zero(exp),
// iz_kt = is_zero(kt)
Tri match_one(Value exp, Value iz_exp, Value kt, Value iz_kt) {
    check_stack();
    if (exp == kt) return Tri::True;
    if (iz_exp == kt) return Tri::False;
    if (exp == iz_kt) return Tri::False;
    if (exp.is_bool()) return tri(exp.is_true());
    if (exp.is_int()) return tri(!word_of(exp).is_zero());
    if (!exp.is_expr()) return Tri::None;
    switch (exp.op()) {
        case Op::BOOL:
            return match_one(exp[0], iszero(exp[0]), kt, iz_kt);
        case Op::ISZERO: {
            Tri e = match_one(exp[0], iszero(exp[0]), kt, iz_kt);
            if (e != Tri::None) return tri_not(e);
            break;
        }
        case Op::OR: {
            bool res = false;
            for (Value e : exp.args()) {
                Tri r = match_one(e, iszero(e), kt, iz_kt);
                if (r == Tri::None) return Tri::None;
                res = res || r == Tri::True;
            }
            return tri(res);
        }
        case Op::AND:
            // (bitwise too: only an operand known to be 0 decides it)
            for (Value e : exp.args()) {
                Tri r = match_one(e, iszero(e), kt, iz_kt);
                if (r == Tri::False) return Tri::False;
            }
            break;
        default:
            break;
    }
    if ((exp.is(Op::LE, 2) || exp.is(Op::LT, 2)) && kt.is(exp.op(), 2) && exp[0] == kt[0]) {
        // x < b where x < a is known: when a <= b, as words
        if (proven_le_words(kt[1], exp[1])) return Tri::True;
    }
    if (auto w = eval_const(exp)) return tri(!w->is_zero());
    return Tri::None;
}

}  // namespace

Value mask_value(Value v, i64 size, i64 off, i64 shl) {
    if (size == 256 && off == 0 && shl == 0) return v;
    return mask(size, off, shl, v);
}

u32 max_value_bits(Value v, const Facts* facts) { return range_bits(v, Top::Word, facts); }

// ---- the list -------------------------------------------------------------------

namespace {

// The cells made on a context, by (the list they're put on, the fact's a):
// the newest such cell, the others chained by Cell::alt - an index of the
// cells, not a cache: kept until the context compacts (the arena's cells go
// with it, the state with them).
struct FactsIntern final : ModuleState {
    Memo<Key2, const void*> cells;
    u32 made = 0;  // (Cell::id; not 2^32 of them: 256 GB)
};

}  // namespace

void forget_fact_cells() { cx().state<FactsIntern>().cells.clear(); }

const Facts::Cell* Facts::cons(const Fact& f, const Cell* next, const Cell* same) {
    // (a cell rebuilt where it was - a rewrite's unchanged older part - is
    // itself: the one cell of its fact on its list)
    if (same && same->next == next && same->f == f) return same;
    // (a list's first cell has next == nullptr: + 1 keeps the key's first
    // word from 0, the empty slot's)
    const Key2 key{u64(reinterpret_cast<uintptr_t>(next)) + 1, f.a.raw()};
    {
        const void* const* head = cx().state<FactsIntern>().cells.find(key);
        for (const Cell* c = head ? static_cast<const Cell*>(*head) : nullptr; c; c = c->alt)
            if (c->f == f) return c;
    }
    const CondBound* b = nullptr;
    u32 nb = 0;
    if (same && same->f.kind == f.kind && same->f.a == f.a && same->f.b == f.b) {
        b = same->b;
        nb = same->nb;
    } else if (f.kind == FactKind::Cond || f.kind == FactKind::VarBits) {
        // a condition's bounds; a variable's bits: [0, 2^bits - 1]
        CondBounds cb;
        if (f.kind == FactKind::Cond) {
            cb = cond_bounds(f.a);
        } else if (f.b.is_small() && f.b.small_val() >= 0 && f.b.small_val() < 256) {
            cb.push_back(CondBound{f.a, Value::small(0), (EvmInt::pow2(u64(f.b.small_val())) - EvmInt(1)).value()});
        }
        if (!cb.empty()) {
            void* p = cx().arena.alloc_raw(cb.size() * sizeof(CondBound));
            CondBound* arr = static_cast<CondBound*>(p);
            for (usize i = 0; i < cb.size(); ++i) new (arr + i) CondBound(cb[i]);
            b = arr;
            nb = u32(cb.size());
        }
    }
    // (looked up again: the bounds' computation may have made cells)
    FactsIntern& st = cx().state<FactsIntern>();
    const void*& head = st.cells.slot(key);
    void* p = cx().arena.alloc_raw(sizeof(Cell));
    const Cell* c = new (p) Cell{next, f, b, nb, ++st.made, static_cast<const Cell*>(head)};
    head = c;
    return c;
}

Facts Facts::with(const Fact& f) const {
    Facts r = *this;
    if (f.kind == FactKind::Floor) {
        r.floors_ = cons(f, floors_);
        return r;
    }
    Fact g = f;
    if (g.kind == FactKind::Cond && g.c.nil()) {
        // its negation, computed once (match compares with it)
        g.c = iszero(fact_cond(g.a));
    }
    r.head_ = cons(g, head_);
    ++r.n_;
    r.nbounds_ += r.head_->nb;
    return r;
}

Facts Facts::with(Value cond, bool holds) const { return with_cond(holds ? cond : iszero(cond)); }

namespace {

// the cells of a list, oldest first
template <class Cell>
void cells_of(const Cell* head, SmallVec<const Cell*, 32>& out) {
    out.clear();
    for (const Cell* c = head; c; c = c->next) out.push_back(c);
    std::reverse(out.begin(), out.end());
}

}  // namespace

namespace {

// the words a value is computed from, each as one bit in either of two sets
// (two values that share a word share its bits in both; the converse may be a
// chance: a fact kept for nothing), but the sizes of the calldata (1) and of
// the return data (2)
struct Words {
    u64 a = 0, b = 0;
    u8 sizes = 0;
    void add(u64 x) {
        x ^= x >> 31;
        x *= 0x9e3779b97f4a7c15ull;
        a |= u64(1) << (x >> 58);
        b |= u64(1) << ((x >> 52) & 63);
    }
    void add(const Words& o) {
        a |= o.a;
        b |= o.b;
        sizes |= o.sizes;
    }
    bool meets(const Words& o) const { return ((a & o.a) && (b & o.b)) || (sizes & o.sizes); }
};
struct WordsState final : ModuleState {
    Memo<Value, Words> memo;
    void clear_caches() override { memo.clear(); }
};
// (the word at a constant address: its read, or the key of its floor)
u64 address_key(Value a) { return u64(a.small_val()) * 2 + 1; }

Words words_of(Value v) {
    Words w;
    if (v.nil() || v.is_int()) return w;
    if (v.is_leaf() && (v.op() == Op::CALLDATASIZE || v.op() == Op::RETURNDATASIZE)) {
        w.sizes = v.op() == Op::CALLDATASIZE ? 1 : 2;
        return w;
    }
    if (!v.is_expr() && !v.is_list()) {
        w.add(v.raw() * 2);
        return w;
    }
    if (const Words* r = cx().state<WordsState>().memo.find(v)) return *r;
    check_stack();
    if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][0].is_small() && v[0][1] == Value::small(32))
        w.add(address_key(v[0][0]));
    else if (v.is_list() || is_pure(v.op()))
        for (Value x : v.args()) w.add(words_of(x));
    else
        w.add(v.raw() * 2);
    cx().state<WordsState>().memo.put(v, w);
    return w;
}

// (r12) what the fact x is about
Words words_of(const Fact& x) {
    Words w = words_of(x.b);
    if (x.kind == FactKind::Floor && x.a.is_small())
        w.add(address_key(x.a));
    else
        w.add(words_of(x.a));
    return w;
}

// (r12) What the facts of the last list are about, the newest first, and the lists
// picked of it, by the words they share: a line that writes asks for each piece
// of memory it may meet.
struct RelevantState final : ModuleState {
    struct Picked {
        u64 a, b;
        u8 sizes;
        Facts facts;
    };
    static constexpr usize kMost = 32;
    u64 of = 0;  // (the list's identity)
    std::vector<Words> about;
    std::vector<Picked> picked;
    void clear_caches() override {
        of = 0;
        about.clear();
        picked.clear();
    }
};

}  // namespace

Facts Facts::relevant_to(std::span<const Value> of) const {
    if (empty()) return *this;
    Words want;
    for (Value v : of) want.add(words_of(v));
    const auto always = [](const Fact& f) { return f.kind == FactKind::Fresh || f.kind == FactKind::RdZero || f.kind == FactKind::Mem; };
    if (cx().state<RelevantState>().of != identity()) {
        std::vector<Words> about;
        each_newest_first([&](const Fact& f) {
            if (!always(f)) about.push_back(words_of(f));
            return true;
        });
        RelevantState& st = cx().state<RelevantState>();
        st.of = identity();
        st.about = std::move(about);
        st.picked.clear();
    }
    // (those that read none of these words, so far)
    SmallVec<Words, 32> left;
    for (const Words& w : cx().state<RelevantState>().about) left.push_back(w);
    for (bool more = true; more;) {
        more = false;
        usize n = 0;
        for (usize i = 0; i < left.size(); ++i) {
            if (!left[i].meets(want)) {
                left[n++] = left[i];
                continue;
            }
            want.a |= left[i].a;
            want.b |= left[i].b;
            more = true;
        }
        while (left.size() > n) left.pop_back();
    }
    for (const RelevantState::Picked& p : cx().state<RelevantState>().picked)
        if (p.a == want.a && p.b == want.b && p.sizes == want.sizes) return p.facts;
    const Facts r = kept_if([&](const Fact& f) { return always(f) || words_of(f).meets(want); });
    RelevantState& st = cx().state<RelevantState>();
    if (st.picked.size() >= RelevantState::kMost) st.picked.clear();
    if (st.of == identity()) st.picked.push_back({want.a, want.b, want.sizes, r});
    return r;
}

u32 Facts::size() const noexcept {
    u32 n = n_;
    for (const Cell* c = floors_; c; c = c->next) ++n;
    return n;
}

bool Facts::contains(const Fact& f) const noexcept {
    for (const Cell* c = f.kind == FactKind::Floor ? floors_ : head_; c; c = c->next) {
        const Fact& g = c->f;
        if (g.kind != f.kind || g.a != f.a || g.b != f.b) continue;
        // (a condition's c is its cached negation)
        if (g.kind == FactKind::Cond || g.c == f.c) return true;
    }
    return false;
}

bool Facts::has(FactKind k) const noexcept {
    if (k == FactKind::Floor) return any_floor();
    for (const Cell* c = head_; c; c = c->next)
        if (c->f.kind == k) return true;
    return false;
}

void Facts::to_vector(SmallVec<Fact, 32>& out) const {
    out.clear();
    each_newest_first([&](const Fact& f) {
        out.push_back(f);
        return true;
    });
    std::reverse(out.begin(), out.end());
}

Facts Facts::from(std::span<const Fact> oldest_first) {
    Facts r;
    for (const Fact& f : oldest_first) r = r.with(f);
    return r;
}

bool Facts::operator==(const Facts& o) const noexcept {
    const auto same = [](const Cell* a, const Cell* b) {
        for (; a && b && a != b; a = a->next, b = b->next)
            if (!(a->f == b->f)) return false;
        return a == b;  // (a shared tail, or the ends of both)
    };
    return n_ == o.n_ && same(head_, o.head_) && same(floors_, o.floors_);
}

Tri Facts::match(Value exp) const {
    try {
        return match_all(exp);
    } catch (const DepthLimit&) {
        return Tri::None;  // (too deep for the stack: undecided)
    }
}

Tri Facts::match_all(Value exp, bool resolve) const {
    if (exp.is_int()) return tri(!word_of(exp).is_zero());
    if (exp.is_bool()) return tri(exp.is_true());
    if (!head_) return Tri::None;
    if (auto w = eval_const(exp)) return tri(!w->is_zero());
    // exp's truth is its core's (pos) or the negation of it, through BOOL /
    // ISZERO - peeled once, so that a fact costs a few compares unless the
    // core needs python's walk through OR / AND, or is x < b
    Value core = exp;
    bool pos = true;
    while (core.is(Op::BOOL, 1) || core.is(Op::ISZERO, 1)) {
        if (core.is(Op::ISZERO)) pos = !pos;
        core = core[0];
    }
    if (core.is_int() || core.is_bool()) return Tri::None;  // (eval_const said)
    const Value iz_core = iszero(core);
    const bool deep = core.is(Op::OR) || core.is(Op::AND);
    const bool ltle = core.is(Op::LE, 2) || core.is(Op::LT, 2);
    auto as_exp = [&](Tri core_truth) { return pos ? core_truth : tri_not(core_truth); };
    // core against a condition k known to hold (iz_k: its negation, or NIL)
    auto against = [&](Value k, Value iz_k) {
        if (core == k) return as_exp(Tri::True);
        if (iz_core == k || (!iz_k.nil() && core == iz_k)) return as_exp(Tri::False);
        if (deep) {
            Tri r = match_one(core, iz_core, k, iz_k.nil() ? iszero(k) : iz_k);
            if (r != Tri::None) return as_exp(r);
        } else if (ltle && k.is(core.op(), 2) && core[0] == k[0] && proven_le_words(k[1], core[1])) {
            // x < b where x < a is known: when a <= b, as words
            return as_exp(Tri::True);
        }
        return Tri::None;
    };
    for (const Cell* c = head_; c; c = c->next) {
        const Fact& f = c->f;
        if (f.kind != FactKind::Cond) continue;
        poll();
        const Value kt = fact_cond(f.a);
        Tri r = against(kt, f.c);
        if (r != Tri::None) return r;
        if (kt.is(Op::AND)) {
            // an AND that isn't 0: none of its operands is
            for (Value k : kt.args()) {
                r = against(fact_cond(k), Value());
                if (r != Tri::None) return r;
            }
        }
        if (resolve && kt.is(Op::OR)) {
            // an OR that isn't 0, one of whose operands is exp's core (or its
            // negation) and whose others are 0 where the facts hold (without
            // this step): that operand isn't 0 - the default function's `the
            // calldata is short or it isn't that selector` (vm/discover.cpp)
            Value hit;
            for (Value k : kt.args()) {
                const Value kc = fact_cond(k);
                if (kc == core || kc == iz_core || (kc.is(Op::ISZERO, 1) && kc[0] == core)) {
                    if (!hit.nil()) {
                        hit = Value();
                        break;
                    }
                    hit = kc;
                }
            }
            if (!hit.nil()) {
                bool others = true;
                for (Value k : kt.args())
                    if (fact_cond(k) != hit && match_all(k, false) != Tri::False) {
                        others = false;
                        break;
                    }
                if (others) {
                    r = against(hit, Value());
                    if (r != Tri::None) return r;
                }
            }
        }
    }
    return Tri::None;
}

Tri Facts::is_known(Value cond) const { return eval_bool(cond, this); }

Value Facts::decided(Value exp) const {
    if (exp.is_int()) return exp;
    Tri r = is_known(exp);
    if (r == Tri::False) return Value::small(0);
    if (r == Tri::True && is_bool(exp)) return Value::small(1);
    return exp;
}

std::optional<Range> Facts::bounds(Value x) const {
    std::optional<Range> res;
    auto take = [&](const Range& r) {
        if (!res) {
            res = r;
        } else if (auto m = res->meet(r)) {
            res = *m;
        }
    };
    each_bound([&](Value bx, Value lo, Value hi) {
        if (bx == x) take(Range{EvmInt(lo), EvmInt(hi)});
    });
    if (u32 b = var_bits(x)) take(Range::bits(b));
    return res;
}

namespace {

// what a change of the state leaves of the fact f, changed(v): whether it
// changes v's value; reads: whether it is what RdZero is about. false: nothing
template <class F>
bool after_change(Fact& f, bool reads, F&& changed) {
    switch (f.kind) {
        case FactKind::Cond:
        case FactKind::VarBits: return !changed(f.a);
        case FactKind::Mem:
            if (!f.c.nil() && changed(f.c)) f.c = Value();
            return true;
        case FactKind::RdZero: return !reads;
        case FactKind::Floor: return !changed(f.b);
        case FactKind::Fresh: return true;
    }
    return true;
}

}  // namespace

Facts Facts::forget(Forget what) const {
    Facts r = *this;
    const auto left = [&](Fact& f) {
        return after_change(f, what == Forget::Volatile, [&](Value v) { return mentions(v, what); });
    };
    r.rewrite(r.head_, left);
    r.rewrite(r.floors_, left);
    return r;
}

Facts Facts::forget_flags(u8 flags) const {
    Facts r = *this;
    const auto left = [&](Fact& f) {
        return after_change(f, (flags & F_STATE) != 0, [&](Value v) { return v.has_flags(flags); });
    };
    r.rewrite(r.head_, left);
    r.rewrite(r.floors_, left);
    return r;
}

Facts Facts::without_memory() const {
    Facts r = without_floors();
    r.rewrite(r.head_, [](const Fact& f) { return f.kind != FactKind::Mem && f.kind != FactKind::Fresh; });
    return r;
}

// ---- floors (docs/alloc-floor.md) -----------------------------------------------------

Value Facts::floor_of(u64 addr) const noexcept { return floor_of(Value::small(i64(addr))); }

Value Facts::floor_of(Value a) const noexcept {
    for (const Cell* c = floors_; c; c = c->next)
        if (c->f.a == a) return c->f.b;
    return Value();
}

bool Facts::any_word_floor() const noexcept {
    for (const Cell* c = floors_; c; c = c->next)
        if (c->f.a.is_small() || c->f.a.is(Op::MEM)) return true;
    return false;
}

bool Facts::any_var_floor() const noexcept {
    for (const Cell* c = floors_; c; c = c->next)
        if (c->f.a.is_name()) return true;
    return false;
}

Facts Facts::without_floor(u64 addr) const { return without_floor(Value::small(i64(addr))); }

Facts Facts::without_floor(Value a) const {
    Facts r = *this;
    r.rewrite(r.floors_, [&](const Fact& f) { return f.a != a; });
    return r;
}

// (the LOOP ids no trace has: d_A at 0xfe000000 | A, d_x at 0xfd000000 |
// a TMP's id, 0xfc000000 | a loop variable's, 0xfa000000 | a param's index,
// d_P at 0xfb000000 | its number; mems.cpp's fresh atoms at 0xfff00000. A
// loop variable's id is
// its loop's key << 12 | its place
// (vm_rounds.cpp): 24 bits of id keep the variables of a function's first
// 4096 loops - 20 kept its first 256's, and a large function's later loops
// had no floors, their writes placed anywhere)
constexpr u32 kFloorAtoms = 0xfe000000u, kTmpFloorAtoms = 0xfd000000u, kLoopFloorAtoms = 0xfc000000u,
              kPlaceFloorAtoms = 0xfb000000u, kParamFloorAtoms = 0xfa000000u, kAtomIds = 0xffffffu;

// The atoms d_P of the floors of words at places (place_floor_key): one per
// key - two keys sharing one would tie their words' values -, numbered in
// the order the context first floors them; NIL past 2^24 keys. (Keyed by
// nodes: dropped when the context compacts, as the memos of what floored()
// made with them are.)
struct PlaceAtoms final : ModuleState {
    Memo<Value, u32> ids;
};


Value floor_atom(u64 addr) { return Value::name(NameKind::LOOP, kFloorAtoms | u32(addr & kAtomIds)); }

bool var_floor_key(Value name) noexcept {
    return name.is_name() &&
           (name.name_kind() == NameKind::TMP || name.name_kind() == NameKind::LOOP || name.name_kind() == NameKind::PARAM) &&
           name.name_id() <= kAtomIds;
}

Value var_floor_atom(Value name) {
    const u32 base = name.name_kind() == NameKind::TMP     ? kTmpFloorAtoms
                     : name.name_kind() == NameKind::PARAM ? kParamFloorAtoms
                                                           : kLoopFloorAtoms;
    return Value::name(NameKind::LOOP, base | (name.name_id() & kAtomIds));
}

bool place_floor_key(Value read) noexcept {
    if (!read.is(Op::MEM, 1) || !read[0].is(Op::RANGE, 2) || read[0][1] != Value::small(32)) return false;
    const Value p = read[0][0];
    return !p.is_small() && !p.has_flags(F_MEM | F_MSIZE);
}

Value place_floor_atom(Value read) {
    PlaceAtoms& st = cx().state<PlaceAtoms>();
    if (const u32* k = st.ids.find(read)) return Value::name(NameKind::LOOP, kPlaceFloorAtoms | *k);
    const usize n = st.ids.size();
    if (n > kAtomIds) return Value();
    st.ids.put(read, u32(n));
    return Value::name(NameKind::LOOP, kPlaceFloorAtoms | u32(n));
}

bool is_floor_atom(Value v) noexcept {
    if (!v.is_name() || v.name_kind() != NameKind::LOOP) return false;
    const u32 hi = v.name_id() & ~kAtomIds;
    return hi == kFloorAtoms || hi == kTmpFloorAtoms || hi == kLoopFloorAtoms || hi == kPlaceFloorAtoms ||
           hi == kParamFloorAtoms;
}

namespace {

// (a floor put in place is floored in turn - a floor of the word reading a
// variable that has one - this many levels deep: each substitution alone is
// sound, the chain only gives the decisions more)
constexpr int kFlooredDepth = 4;

// (a link of a chain of pointers - a floor that is one variable with a floor
// plus what reads no such variable, `_3992 >= _3990 + 352`: the floor a pointer
// read keeps in the walks (simplify/floor.cpp pointer_floor) - is followed at
// no level's cost, this many of them at most in one floored(): a chain of
// allocations read to its start, the constant it is at least there kept, not
// cut four links down; r12: the other terms lengths a variable may hold, `_3992
// >= _3990 + ceil32(_12) + 32`): link_floor, kFreeHops

// v reads a variable that has a floor (f: the facts, or the answers noted)
template <class Floors>
bool reads_floored(Value v, Floors& f) {
    if (v.is_name()) return var_floor_key(v) && !f.floor_of(v).nil();
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return false;
    check_stack();
    for (Value a : v.args())
        if (reads_floored(a, f)) return true;
    return false;
}

template <class Floors>
bool links(Value fl, Floors& f) {
    const std::span<const Value> terms = fl.is(Op::ADD) ? fl.args() : std::span<const Value>(&fl, 1);
    int vars = 0;
    for (Value t : terms) {
        if (!reads_floored(t, f)) continue;
        if (!t.is_name()) return false;
        ++vars;
    }
    return vars == 1;
}

}  // namespace

bool link_floor(Value fl, const Facts& f) { return links(fl, f); }

namespace {

// The floors of a list by their keys, its identity: what those are found by (the
// flags), and, asked of for a second value, a table - many values are asked for
// at one line, each by several keys.
struct FloorList {
    u64 id = 0;
    u8 flags = 0;
    bool told = false;
    Memo<Value, Value> floors;

    static u64 identity(const Facts& facts) { return Facts().with_floors_of(facts).identity(); }
    void read(const Facts& facts) {
        const u64 now = identity(facts);
        if (id == now && told) return;
        told = id == now;
        if (told) floors.clear();
        id = now;
        if (!told) flags = 0;
        facts.each_newest_first([&](const Fact& x) {
            if (x.kind != FactKind::Floor) return false;  // (the floors are the first)
            if (told) {
                bool first = false;
                Value& floor = floors.slot(x.a, &first);
                if (first) floor = x.b;
            } else {
                // (a param's name is calldata)
                flags |= x.a.is_name() ? name_flags(x.a.name_kind()) : u8(F_MEM);
            }
            return true;
        });
    }
    // the floor of key among those of facts, whose list has the identity of
    Value floor_of(Value key, const Facts& facts, u64 of) const {
        if (!told || id != of) return facts.floor_of(key);
        const Value* f = floors.find(key);
        return f ? *f : Value();
    }
};

// The floors of a list, each answer noted: what a value is with its floors in
// place is a function of these answers alone (floored)
struct FloorAsked {
    Value key, floor;  // (NIL: none)
};
struct FloorsAsked {
    const Facts& facts;
    const FloorList& list;
    const u64 id = FloorList::identity(facts);
    SmallVec<FloorAsked, 4> asked;
    FloorsAsked(const Facts& f, const FloorList& l) : facts(f), list(l) {}
    Value floor_of(Value key) {
        for (const FloorAsked& a : asked)
            if (a.key == key) return a.floor;
        const Value r = list.floor_of(key, facts, id);
        asked.push_back(FloorAsked{key, r});
        return r;
    }
    Value floor_of(u64 addr) { return floor_of(Value::small(i64(addr))); }
};

Value floored_rec(Value v, FloorsAsked& f, Memo<Value, Value>& memo, u8 flags, int depth, int& hops) {
    if (v.is_name()) {
        if (depth < kFlooredDepth && (flags & name_flags(v.name_kind())) && var_floor_key(v))
            if (Value fl = f.floor_of(v); !fl.nil()) {
                // (r12: read twice in one sum - `end + floor32(end - 129) + 36` -
                // the same both times: the chain is followed once)
                if (depth == 0)
                    if (const Value* m = memo.find(v)) return *m;
                const bool free = hops > 0 && links(fl, f);
                if (free) --hops;
                const Value r = add(floored_rec(fl, f, memo, flags, free ? depth : depth + 1, hops), var_floor_atom(v));
                if (depth == 0) memo.put(v, r);
                return r;
            }
        return v;
    }
    if (!v.has_flags(flags) || !(v.is_expr() || v.is_list())) return v;
    if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][0].is_small() && v[0][1] == Value::small(32)) {
        const i64 a = v[0][0].small_val();
        if (a >= 0 && depth < kFlooredDepth)
            if (Value fl = f.floor_of(u64(a)); !fl.nil())
                return add(floored_rec(fl, f, memo, flags, depth + 1, hops), floor_atom(u64(a)));
        return v;
    }
    // (a word at a place that has a floor of its own: a pointer a field holds)
    if (depth < kFlooredDepth && place_floor_key(v))
        if (Value fl = f.floor_of(v); !fl.nil())
            if (const Value atom = place_floor_atom(v); !atom.nil())
                return add(floored_rec(fl, f, memo, flags, depth + 1, hops), atom);
    // (through the arithmetic of positions only - sums, products, masks,
    // minimums and maximums, ranges: a read's address, a calldata word's
    // offset stay as they are, atoms the facts' bounds are about)
    if (v.is_expr()) switch (v.op()) {
            case Op::ADD:
            case Op::MUL:
            case Op::MASK_SHL:
            case Op::MIN:
            case Op::MAX:
            case Op::RANGE: break;
            default: return v;
        }
    if (depth == 0)
        if (Value* m = memo.find(v)) return *m;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value x : v.args()) {
        Value y = floored_rec(x, f, memo, flags, depth, hops);
        changed |= y != x;
        args.push_back(y);
    }
    Value r = !changed ? v : v.is_list() ? mk_list(args.span()) : apply(v.op(), args.span());
    if (depth == 0) memo.put(v, r);
    return r;
}

}  // namespace

// (by the value and the identity of the floors alone: the cells live in the
// arena until the context compacts, which drops this state; r12: and by the
// value alone, the last results with the floors each was made of - the floor of
// another pointer makes another list of floors, not another result: the chain of
// a function's allocations was read again, sum after sum, for every piece at
// every line)
struct FlooredState final : ModuleState {
    struct Known {
        SmallVec<FloorAsked, 4> asked;
        Value result;
        u8 flags = 0;
    };
    static constexpr usize kKnown = 3;           // (per value: the last ones)
    static constexpr usize kMost = usize(1) << 16;  // (of all: forgotten past it)
    struct Last {
        std::vector<Known> known;
        usize next = 0;
    };
    Memo<Key2, Value> memo;
    Memo<Value, u32> index;  // (value -> its place in last)
    std::vector<Last> last;
    usize kept = 0;
    FloorList list;  // (the last one asked of)
    void forget() {
        index.clear();
        last.clear();
        kept = 0;
    }
    void clear_caches() override {
        memo.clear();
        forget();
        list = FloorList{};
    }
    // v's result where the floors it was made of are those of facts
    const Known* find(Value v, const Facts& facts, u8 flags) const {
        const u32* at = index.find(v);
        if (!at) return nullptr;
        const u64 id = FloorList::identity(facts);
        for (const Known& x : last[*at].known) {
            bool same = x.flags == flags;
            for (usize i = 0; same && i < x.asked.size(); ++i) same = list.floor_of(x.asked[i].key, facts, id) == x.asked[i].floor;
            if (same) return &x;
        }
        return nullptr;
    }
    void put(Value v, Known&& k) {
        if (kept >= kMost) forget();
        bool first = false;
        u32& at = index.slot(v, &first);
        if (first) {
            at = u32(last.size());
            last.emplace_back();
        }
        Last& l = last[at];
        if (l.known.size() < kKnown) {
            l.known.push_back(std::move(k));
            ++kept;
        } else {
            l.known[l.next++ % kKnown] = std::move(k);
        }
    }
};

Value floored(Value v, const Facts& facts) {
    if (!facts.any_floor() || !(v.is_expr() || v.is_list() || v.is_name())) return v;
    FlooredState& st = cx().state<FlooredState>();
    st.list.read(facts);
    const u8 flags = st.list.flags;
    if (!(v.has_flags(flags) || (v.is_name() && (flags & name_flags(v.name_kind()))))) return v;
    const Key2 key{v.raw(), st.list.id};
    if (const Value* r = st.memo.find(key)) return *r;
    Value r;
    if (const FlooredState::Known* k = st.find(v, facts, flags)) {
        r = k->result;
    } else {
        Memo<Value, Value> memo;
        int hops = kFreeHops;
        FloorsAsked asked(facts, st.list);
        r = floored_rec(v, asked, memo, flags, 0, hops);
        cx().state<FlooredState>().put(v, FlooredState::Known{std::move(asked.asked), r, flags});
    }
    cx().state<FlooredState>().memo.put(key, r);
    return r;
}

// ---- the least values of the function (r12: simplify/bounds.hpp) -----------------------

namespace {

// (the constant of a sum taken apart by least_le: past it, asked whole)
constexpr i64 kMaxPlace = i64(1) << 39;
// (atoms that say nothing but "some word of an address": which key each
// stands for doesn't matter to what is decided and remembered with them)
constexpr u32 kLeastAtoms = 0xfa000000u;

struct LeastState final : ModuleState {
    const LeastTable* table = nullptr;
    u32 off = 0;                   // (WithoutLeastValues alive)
    u32 turns_off = 0;             // (WithoutTurns alive)
    Memo<Value, u32> index, near;  // the key -> 1 + its place in the table's values, in its near
    Memo<Value, Value> memo;       // lowered's
    // least_le's, by the table's number: two sums but their constants, a's and
    // b's, and how much more b's constant is than a's from where on b is a and
    // more (yes), up to where nothing says so (no) - the sums that don't wrap
    // hold with any constants
    struct Gap {
        i64 no, yes;
    };
    Memo<Key3, Gap> gaps;
    struct Part {
        Value rest;  // (NIL: its constant isn't one of a place)
        i64 at;
    };
    Memo<Value, Part> parts;
    Memo<Key3, bool> le;    // (those with no such constant)
    Memo<Key2, bool> left;  // what it asks of the ranges, whatever the table
    void clear_caches() override {
        memo.clear();
        gaps.clear();
        parts.clear();
        le.clear();
        left.clear();
    }
    bool on() const noexcept { return table && !off; }
};

// the words a and b are made of - names, reads - have one in common: else no
// more than their own ranges says anything of one by the other
bool share_word(Value a, Value b) {
    const auto words = [](Value e, SmallVec<Value, 16>& out) {
        SmallVec<Value, 16> todo{e};
        while (!todo.empty()) {
            const Value x = todo.back();
            todo.pop_back();
            if (x.is_int()) continue;
            if (x.is_expr() && is_pure(x.op()) && x.size() && out.size() + todo.size() < 64)
                for (Value y : x.args()) todo.push_back(y);
            else
                out.push_back(x);
        }
    };
    SmallVec<Value, 16> xs, ys;
    words(a, xs);
    words(b, ys);
    for (Value x : xs)
        for (Value y : ys)
            if (x == y) return true;
    return xs.size() >= 64 || ys.size() >= 64;
}

// a <= b (a < b): b - a, a sum of integers (words below 2^64: none given
// unchecked, alg::unchecked), with the keys b has more of read as what they are
// at least by those before them, the last first, has nothing left that a has
// more of - or the ranges alone place what is left.
bool least_le_of(Value a, Value b, bool strict, LeastState& st) {
    struct Part {
        Value word;
        i64 k;
    };
    constexpr i64 kMaxConst = i64(1) << 60;
    constexpr i64 kMaxTimes = i64(1) << 20;
    constexpr u32 kMaxHops = 64;
    SmallVec<Part, 8> d;
    i64 c = strict ? -1 : 0;
    // d and c with k times e more; false: e is no such sum
    const auto more = [&](Value e, i64 k) {
        const Linear l = linear(e);
        if (!l.constant.is_small() || l.constant.small_val() <= -kMaxConst / kMaxTimes || l.constant.small_val() >= kMaxConst / kMaxTimes) return false;
        c += l.constant.small_val() * k;
        for (const LinTerm& t : l.terms) {
            if (!t.coeff.is_small() || t.coeff.small_val() <= 0 || t.coeff.small_val() > kMaxTimes) return false;
            if (range_bits(t.term) > 64 && unchecked(t.term)) return false;
            const i64 m = t.coeff.small_val() * k;
            Part* p = nullptr;
            for (Part& x : d)
                if (x.word == t.term) p = &x;
            if (!p) {
                d.push_back(Part{t.term, 0});
                p = &d.back();
            }
            p->k += m;
            if (p->k > kMaxTimes || p->k < -kMaxTimes) return false;
        }
        return c < kMaxConst && c > -kMaxConst;
    };
    if (!more(b, 1) || !more(a, -1)) return false;
    bool read = false;
    for (u32 n = 0; n < kMaxHops; ++n) {
        bool past = c >= 0;
        for (const Part& p : d) past = past && p.k >= 0;
        if (past) return true;
        u32 at = 0, after = 0;
        for (const Part& p : d)
            if (const u32* k = p.k ? st.near.find(p.word) : nullptr) {
                const bool exact = st.table->exact[*k - 1] && !(st.turns_off && st.table->turn[*k - 1]);
                u32& m = p.k > 0 || exact ? at : after;
                m = std::max(m, *k);
            }
        // (a key a has more of, after all those b has: none comes to it - but
        // one that is told exactly, on either side)
        if (!at || after > at) break;
        const auto& [key, near] = st.table->near[at - 1];
        // (two turns' words: what the key is at least in every turn)
        const Value least = st.turns_off && st.table->turn[at - 1] ? least_value(key) : near;
        if (least.nil()) return false;
        i64 k = 0;
        for (Part& p : d)
            if (p.word == key) k = std::exchange(p.k, 0);
        if (!more(least, k)) return false;
        read = true;
    }
    if (!read) return false;
    // (what a has more of is a word of any size and nothing of b's is made of
    // the same: no range places it)
    for (const Part& p : d)
        if (p.k < 0 && range_bits(p.word) >= 64 && std::ranges::none_of(d, [&](const Part& q) { return q.k > 0 && share_word(p.word, q.word); })) return false;
    SmallVec<Value, 8> more_b{Value::small(std::max<i64>(c, 0))}, more_a{Value::small(std::max<i64>(-c, 0))};
    for (const Part& p : d)
        if (p.k) (p.k > 0 ? more_b : more_a).push_back(mul(Value::small(p.k > 0 ? p.k : -p.k), p.word));
    const Value x = add(more_a.span()), y = add(more_b.span());
    const Key2 key{x.raw(), y.raw()};
    if (const bool* r = st.left.find(key)) return *r;
    const bool r = le(x, y, memory_top(), nullptr) == Tri::True;
    st.left.put(key, r);
    return r;
}

Value lowered_rec(Value v, const LeastState& st, Memo<Value, Value>& memo) {
    if (v.is_name() || v.is(Op::MEM, 1)) {
        const u32* k = st.index.find(v);
        return k ? add(st.table->values[*k - 1].second, Value::name(NameKind::LOOP, kLeastAtoms | (*k - 1))) : v;
    }
    if (!v.is_expr() || !v.has_flags(F_VAR | F_MEM)) return v;
    // (through the arithmetic of positions only, as floored_rec)
    switch (v.op()) {
        case Op::ADD:
        case Op::MUL:
        case Op::MASK_SHL:
        case Op::MIN:
        case Op::MAX:
        case Op::RANGE: break;
        default: return v;
    }
    if (const Value* r = memo.find(v)) return *r;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value x : v.args()) {
        const Value y = lowered_rec(x, st, memo);
        changed |= y != x;
        args.push_back(y);
    }
    const Value r = changed ? apply(v.op(), args.span()) : v;
    memo.put(v, r);
    return r;
}

}  // namespace

const LeastTable* set_least_values(const LeastTable* table) {
    LeastState& st = cx().state<LeastState>();
    if (table && table->values.empty() && table->near.empty()) table = nullptr;
    const LeastTable* const before = st.table;
    if (before == table) return before;
    st.table = table;
    st.index.clear();
    st.near.clear();
    st.memo.clear();
    if (table) {
        for (usize i = 0; i < table->values.size() && i <= kAtomIds; ++i) st.index.put(table->values[i].first, u32(i + 1));
        for (usize i = 0; i < table->near.size(); ++i) st.near.put(table->near[i].first, u32(i + 1));
    }
    return before;
}
bool least_values_on() { return cx().state<LeastState>().on(); }
u32 least_values_id() {
    const LeastState& st = cx().state<LeastState>();
    return st.on() ? 2 * st.table->id + (st.turns_off ? 1 : 0) : 0;
}
WithoutLeastValues::WithoutLeastValues() { ++cx().state<LeastState>().off; }
WithoutLeastValues::~WithoutLeastValues() { --cx().state<LeastState>().off; }
WithoutTurns::WithoutTurns() { ++cx().state<LeastState>().turns_off; }
WithoutTurns::~WithoutTurns() { --cx().state<LeastState>().turns_off; }
Value least_value(Value key) {
    const LeastState& st = cx().state<LeastState>();
    const u32* k = st.on() ? st.index.find(key) : nullptr;
    return k ? st.table->values[*k - 1].second : Value();
}
Value near_value(Value key) {
    const LeastState& st = cx().state<LeastState>();
    if (!st.on()) return Value();
    if (const u32* k = st.near.find(key); k && !(st.turns_off && st.table->turn[*k - 1])) return st.table->near[*k - 1].second;
    const u32* k = st.index.find(key);
    return k ? st.table->values[*k - 1].second : Value();
}
Value lowered(Value v) {
    LeastState& st = cx().state<LeastState>();
    if (!st.on() || !(v.is_expr() || v.is_name())) return v;
    return lowered_rec(v, st, st.memo);
}
bool least_le(Value a, Value b, bool strict) {
    LeastState& st = cx().state<LeastState>();
    if (!st.on() || st.table->near.empty() || a.nil() || b.nil() || b.is_int()) return false;
    // (a key is a variable, or a read of memory: neither has one)
    if (!a.has_flags(F_VAR | F_MEM) && !b.has_flags(F_VAR | F_MEM)) return false;
    const auto ask = [&] {
        try {
            return least_le_of(a, b, strict, st);
        } catch (const DepthLimit&) {
            return false;  // (nothing said)
        }
    };
    const auto part = [&](Value v) {
        if (v.is_int()) return v.is_small() && v.small_val() >= 0 && v.small_val() < kMaxPlace ? LeastState::Part{Value::small(0), v.small_val()} : LeastState::Part{};
        if (const LeastState::Part* p = st.parts.find(v)) return *p;
        LeastState::Part p{v, 0};
        if (v.is(Op::ADD) && v.size() >= 2 && v[0].is_int())
            p = v[0].is_small() && v[0].small_val() >= 0 && v[0].small_val() < kMaxPlace ? LeastState::Part{sub(v, v[0]), v[0].small_val()} : LeastState::Part{};
        st.parts.put(v, p);
        return p;
    };
    const u64 table = u64(st.table->id) << 1 | u64(st.turns_off != 0);
    const LeastState::Part x = part(a), y = part(b);
    if (x.rest.nil() || y.rest.nil()) {
        const Key3 key{a.raw(), b.raw(), table << 1 | u64(strict)};
        if (const bool* r = st.le.find(key)) return *r;
        const bool r = ask();
        st.le.put(key, r);
        return r;
    }
    const Key3 key{x.rest.raw(), y.rest.raw(), table};
    const i64 more = y.at - x.at - (strict ? 1 : 0);
    if (const LeastState::Gap* g = st.gaps.find(key)) {
        if (more >= g->yes) return true;
        if (more <= g->no) return false;
    }
    const bool r = ask();
    bool made = false;
    LeastState::Gap& g = st.gaps.slot(key, &made);
    if (made) g = LeastState::Gap{std::numeric_limits<i64>::min(), std::numeric_limits<i64>::max()};
    i64& end = r ? g.yes : g.no;
    end = r ? std::min(end, more) : std::max(end, more);
    return r;
}
bool floors_on(const Facts* facts) { return facts && (facts->any_floor() || least_values_on()); }

Facts Facts::with_floor(u64 addr, Value floor) const { return with_floor(Value::small(i64(addr)), floor); }

Facts Facts::with_floor(Value key, Value floor) const {
    // (a constant floor of 0 says nothing - and floored() would read the
    // word or the variable as a fresh atom, the conditions about it lost -,
    // one of 2^63 or more is past the addresses of the memory model: none)
    if (floor.is_big() || (floor.is_small() && floor.small_val() <= 0)) floor = Value();
    // (the same floor: the same facts - the walks see nothing changed)
    const Value was = floor_of(key);
    if (was == floor) return *this;
    const Facts r = was.nil() ? *this : without_floor(key);
    if (floor.nil()) return r;
    return r.with(Fact{FactKind::Floor, key, floor, {}});
}

// ---- memory -------------------------------------------------------------------------

Facts Facts::write_memory(Value start, Value size, Value value) const {
    auto s = small_place(start);
    auto n = small_place(size);
    if (!s || !n) {
        if (auto r = write_range(start, size)) {
            // somewhere there - a range the facts count with: one past 2^48
            // (a constant place, a size bounded that high) would come back
            // here as it is, again and again
            if (r->hi.fits_i64() && r->lo.fits_i64()) {
                const Value lo = r->lo.value(), len = (r->hi - r->lo).value();
                if (small_place(lo) && small_place(len)) return write_memory(lo, len, Value());
            }
        }
        // anywhere
        return without_memory();
    }
    if (*n == 0) return *this;
    if (any_floor()) {
        // (a floor of a word this write may change goes: the walks that
        // keep floors - mem/floor.hpp - set them again from what is written)
        Facts r = *this;
        r.rewrite(r.floors_, [&](const Fact& f) {
            if (!f.a.is_small()) return true;
            const u64 a = u64(f.a.small_val());
            return (a + 32 <= *s || *s + *n <= a) && !f.b.has_flags(F_MEM);
        });
        if (r.floors_ != floors_) return r.write_memory(start, size, value);
    }
    if (!value.nil()) {
        // of n bytes but 1 and 32: a word (its low n bytes, as SETMEM's: an
        // int, or the number a short copy of the calldata is - vm::
        // memory_fact), not a bytes expression
        const bool bytes = value.is_none() || value.is_bytes() ||
                           (value.is_expr() && info(value.op()).sort == Sort::Bytes);
        if (*n != 1 && *n != 32 && !(*n < 32 && !bytes)) value = Value();
    }
    if (!value.nil() && value.has_flags(F_MEM)) {
        // a read of memory (mcopy's), made before the write: what the memory
        // has there then - the write may change it
        if (*n == 32 && value.is(Op::MEM, 1) && value[0].is(Op::RANGE, 2) && value[0][1] == Value::small(32)) {
            Value src = value[0][0];
            value = small_place(src) ? read_memory(src) : Value();
        } else {
            value = Value();
        }
    }
    const u64 st = *s, end = *s + *n;
    bool overlap = false;
    for (const Cell* c = head_; c && !overlap; c = c->next) {
        const Fact& f = c->f;
        if (f.kind != FactKind::Mem) continue;
        u64 fs = u64(f.a.small_val()), fe = fs + u64(f.b.small_val());
        overlap = !(fe <= st || end <= fs);
    }
    Fact nf{FactKind::Mem, Value::small(i64(st)), Value::small(i64(*n)), value};
    if (!overlap) return with(nf);
    SmallVec<const Cell*, 32> cs;
    cells_of(head_, cs);
    Facts r = Facts().with_floors_of(*this);
    auto push = [&](const Fact& f, const Cell* same) {
        r.head_ = cons(f, r.head_, same);
        ++r.n_;
        r.nbounds_ += r.head_->nb;
    };
    for (const Cell* c : cs) {
        const Fact& f = c->f;
        if (f.kind != FactKind::Mem) {
            push(f, c);
            continue;
        }
        u64 fs = u64(f.a.small_val()), fe = fs + u64(f.b.small_val());
        if (fe <= st || end <= fs) {
            push(f, c);
            continue;
        }
        // what the write leaves of a value written before, on each side
        if (fs < st) {
            u64 k = st - fs;
            i64 off = i64(8 * (fe - st));
            Value nv = f.c.nil() || f.c == Value::small(0) ? f.c : mask_value(f.c, i64(8 * k), off, -off);
            push(Fact{FactKind::Mem, f.a, Value::small(i64(k)), nv}, nullptr);
        }
        if (end < fe) {
            u64 k = fe - end;
            Value nv = f.c.nil() || f.c == Value::small(0) ? f.c : mask_value(f.c, i64(8 * k));
            push(Fact{FactKind::Mem, Value::small(i64(end)), Value::small(i64(k)), nv}, nullptr);
        }
    }
    push(nf, nullptr);
    return r;
}

Value Facts::read_memory(Value addr) const {
    auto a = small_place(addr);
    if (!a) return Value();
    bool any = false;
    for (const Cell* c = head_; c && !any; c = c->next)
        any = c->f.kind == FactKind::Mem || c->f.kind == FactKind::Fresh;
    if (!any) return Value();
    const u64 end = *a + 32;
    SmallVec<const Cell*, 32> cs;
    cells_of(head_, cs);
    Value res = Value::small(0);
    u64 covered = 0;
    for (const Cell* c : cs) {
        const Fact& f = c->f;
        if (f.kind != FactKind::Mem) continue;
        u64 fs = u64(f.a.small_val()), fe = fs + u64(f.b.small_val());
        u64 lo = std::max(fs, *a), hi = std::min(fe, end);
        if (lo >= hi) continue;
        if (f.c.nil()) return Value();
        // the bytes lo..hi of the value of fs..fe, to their place in the word
        i64 off = i64(8 * (fe - hi));
        res = bor(res, mask_value(f.c, i64(8 * (hi - lo)), off, i64(8 * (end - hi)) - off));
        covered += hi - lo;
    }
    if (covered < 32 && !fresh()) return Value();
    return res;
}

bool Facts::known_zeroes(Value start, Value size) const {
    auto s = small_place(start);
    auto n = small_place(size);
    if (!s || !n || *n == 0 || *n > limits::MAX_ZEROES_SIZE) return false;
    for (u64 off = 0; off < *n; off += 32) {
        poll();
        Value w = read_memory(Value::small(i64(*s + off)));
        if (w != Value::small(0)) return false;
    }
    return true;
}

// ---- bounds ---------------------------------------------------------------------------

std::optional<EvmInt> Facts::upper_bound(Value v) const {
    std::optional<EvmInt> res;
    each_bound([&](Value x, Value, Value hi) {
        if (x != v) return;
        EvmInt n(hi);
        if (!res || n < *res) res = n;
    });
    return res;
}

std::optional<EvmInt> Facts::bound(Value v) const {
    check_stack();
    static const EvmInt two128 = EvmInt::pow2(128);
    auto ok = [&](const EvmInt& t) { return t.sign() >= 0 && t < two128; };
    if (v.is(Op::MIN)) {
        // (the size of what a call wrote)
        std::optional<EvmInt> top;
        for (Value x : v.args()) {
            std::optional<EvmInt> t = x.is_int() ? std::optional<EvmInt>(EvmInt(x)) : bound(x);
            if (t && (!top || *t < *top)) top = *t;
        }
        if (top && ok(*top)) return top;
        return std::nullopt;
    }
    // the known conditions and what v is made of: its range (python's
    // upper_bound, else max_value_bits - the range has both)
    Range r = range(v, Top::Word, this);
    if (ok(r.hi)) return r.hi;
    return std::nullopt;
}

std::optional<Facts::Span> Facts::write_range(Value start, Value size) const {
    static const EvmInt two128 = EvmInt::pow2(128);
    static const EvmInt two64 = EvmInt::pow2(64);
    std::optional<EvmInt> size_top = size.is_int() ? std::optional<EvmInt>(EvmInt(size)) : bound(size);
    if (!size_top) return std::nullopt;
    if (start.is_int()) {
        EvmInt s(start);
        return Span{s, s + *size_top};
    }
    if (!start.is(Op::ADD)) return std::nullopt;
    SmallVec<Value, 8> bases, rest;
    for (Value t : start.args()) (t.is_int() ? bases : rest).push_back(t);
    if (bases.size() != 1 || rest.empty()) return std::nullopt;
    EvmInt base(bases[0]);
    if (base.sign() < 0 || !(base < two128)) return std::nullopt;
    Value offset = rest.size() == 1 ? rest[0] : add(rest.span());
    EvmInt k(1);
    Value i = offset;
    if (offset.is(Op::MUL, 2) && offset[0].is_int()) {
        k = EvmInt(offset[0]);
        i = offset[1];
    } else if (offset.is(Op::MASK_SHL, 4) && offset[0].is_small() && offset[1] == Value::small(0) &&
               offset[2].is_small() && offset[2].small_val() >= 0 && offset[2].small_val() < 256) {
        // (i & mask) << shl: at most i << shl
        k = EvmInt::pow2(u64(offset[2].small_val()));
        i = offset[3];
    }
    auto top = bound(i);
    if (top && k.sign() > 0 && k < two64) return Span{base, base + k * *top + *size_top};
    return std::nullopt;
}

u32 Facts::var_bits(Value var) const noexcept {
    for (const Cell* c = head_; c; c = c->next)
        if (c->f.kind == FactKind::VarBits && c->f.a == var) return u32(c->f.b.small_val());
    return 0;
}

}  // namespace pan::alg
