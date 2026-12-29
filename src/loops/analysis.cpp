// Loop analyses (python parse_counters, extract_setmems, while_touches_mem,
// while_uses_mem, leaves_loop; asm loops.s): summaries and induction
// variables, per WHILE node, memoized.
//
// The induction (python parse_counters as a proof): a WHILE(cond, body, id,
// S0) whose cond compares u = v + c (v a variable of the loop, c an int)
// with a bound b nothing the loop changes is read in, v set nowhere in the
// loop but by its CONTINUEs, each adding the same constant d to it. Then u
// runs s + c, s + c + d, ... (mod 2^256) while the condition holds, and
// when it can't wrap on its way to b (proven from b's range) the iterations
// are, from u's start s_u (x = max(b, s_u) - s_u, never negative):
//   u < b,  d > 0, b <= 2^256 - d:      ceil(x / d)
//   u <= b, d > 0, b <= 2^256 - 1 - d:  the same with b + 1
//   u > b,  d < 0, b >= -d - 1:         ceil((max(s_u, b) - b) / -d)
//   u >= b, d < 0, b >= -d:             the same with b - 1
//   u != b, d = 1 (-1):                 b - s_u (s_u - b), mod 2^256: exact
// (ceil(x / e) = (x + e - 1) / e: no wrap, x <= b). The other variables w
// that every CONTINUE moves by the same amount e_w (nothing the loop changes
// read in it), set nowhere else in the loop, end at w0 + e_w * trips; the
// counter at s + d * trips. Those endvars hold after the WHILE line when no
// path of the body falls off it (a break: python leaves_loop).
#include "core/off66.hpp"  // TEMP66
#include "loops/loops.hpp"

#include <algorithm>
#include <deque>
#include <memory_resource>

#include "algebra/compare.hpp"
#include "algebra/facts.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/linear.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/evmint.hpp"
#include "core/order.hpp"
#include "loops/internal.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"

namespace pan::loops {

using namespace detail;

namespace {

Value small(i64 x) { return Value::small(x); }

// ---- what the body does ----------------------------------------------------------------

// The body of a loop walked once: its CONTINUEs, the names it sets (but by
// its own CONTINUEs' setvars), its jumps out.
struct BodyWalk {
    Value id;
    SmallVec<Value, 8> conts;    // the CONTINUE(id, sv) lines, distinct, in walk order
    SmallVec<Value, 16> sets;    // names set in the body (not the CONTINUEs' setvars of this loop)
    SmallVec<Value, 16> cont_sets;  // names the CONTINUEs of this loop set
    bool continues_outer = false;   // a CONTINUE / GOTO / BREAK of a loop around this one
    bool breaks_id = false;         // a BREAK of this loop
    bool any_set = false;           // a line setting names not known (none today: kept for safety)

    explicit BodyWalk(Value loop_id) : id(loop_id) {}

    static void add(SmallVec<Value, 16>& v, Value x) {
        if (std::find(v.begin(), v.end(), x) == v.end()) v.push_back(x);
    }
    void setvars(Value sv, SmallVec<Value, 16>& into) {
        if (!sv.is_list()) return;
        for (Value x : sv.args())
            if (x.is(Op::SETVAR, 2)) add(into, x[0]);
    }

    void walk(Value trace, SmallVec<Value, 8>& nested) {
        if (!trace.is_list()) return;
        check_stack();
        for (Value l : trace.args()) {
            poll();
            if (!l.is_expr()) continue;
            switch (l.op()) {
                case Op::SETVAR: add(sets, l[0]); break;
                case Op::PRECOMPILED:
                    if (l.size() == 4) add(sets, l[1]);
                    break;
                case Op::INTERNAL:
                    if (l.size() == 3) {
                        const Value results = l[2];
                        if (results.is_list())
                            for (Value r : results.args()) add(sets, r);
                    }
                    break;
                case Op::IF:
                case Op::MERGED_IF:
                    walk(l[1], nested);
                    walk(l[2], nested);
                    break;
                case Op::LOOP_PATH: walk(l[0], nested); break;
                case Op::WHILE:
                    setvars(l[3], sets);
                    nested.push_back(l[2]);
                    walk(l[1], nested);
                    nested.pop_back();
                    break;
                case Op::LABEL:
                    // (a raw loop in it: its lines are the rest of this trace)
                    setvars(l[1], sets);
                    nested.push_back(l[0]);
                    break;
                case Op::CONTINUE:
                case Op::GOTO:
                    if (l[0] == id) {
                        if (std::find(conts.begin(), conts.end(), l) == conts.end()) conts.push_back(l);
                        setvars(l[1], cont_sets);
                    } else {
                        if (std::find(nested.begin(), nested.end(), l[0]) == nested.end()) continues_outer = true;
                        setvars(l[1], sets);
                    }
                    break;
                case Op::BREAK:
                    if (l[0] == id)
                        breaks_id = true;
                    else if (std::find(nested.begin(), nested.end(), l[0]) == nested.end())
                        continues_outer = true;
                    break;
                default: break;
            }
        }
    }
};

// the module's memos: the summaries kept (references given out), the
// inductions; the indexes forgotten with the context's caches (the ranges
// depend on the algebra's variables)
struct LoopsState final : ModuleState {
    Memo<Value, u32> summary_index;  // WHILE -> 1 + its slot
    std::pmr::deque<LoopSummary> summaries{cx().budget.resource()};
    Memo<Value, u32> induction_index;  // WHILE -> 1 + its slot (in inductions), or 0x80000000 for none
    std::pmr::deque<std::optional<Induction>> inductions{cx().budget.resource()};
    void clear_caches() override {
        summary_index.clear();
        induction_index.clear();
    }
};

LoopsState& lst() { return cx().state<LoopsState>(); }

// ---- the induction -------------------------------------------------------------------------

// side = v + c (v one of the names, c an int): v and c
struct CounterSide {
    Value var;
    Value offset;  // an int Value in [-2^255, 2^255)
};
std::optional<CounterSide> counter_side(Value side, std::span<const Value> names) {
    if (side.is_name()) {
        if (std::find(names.begin(), names.end(), side) != names.end()) return CounterSide{side, small(0)};
        return std::nullopt;
    }
    if (!side.is(Op::ADD)) return std::nullopt;
    alg::Linear l = alg::linear(side);
    if (l.terms.size() != 1) return std::nullopt;
    if (!(l.terms[0].coeff == small(1))) return std::nullopt;
    const Value v = l.terms[0].term;
    if (std::find(names.begin(), names.end(), v) == names.end()) return std::nullopt;
    return CounterSide{v, l.constant};
}

// the condition as `u cmp b`, the counter's side u
struct CondForm {
    CounterSide u;
    Cmp cmp;
    Value bound;
    bool is_signed = false;  // (r12) the two read as signed numbers
};
std::optional<Op> unsigned_of(Op op) {
    switch (op) {
        case Op::SLT: return Op::LT;
        case Op::SGT: return Op::GT;
        case Op::SLE: return Op::LE;
        case Op::SGE: return Op::GE;
        default: return std::nullopt;
    }
}
std::optional<CondForm> cond_form(Value cond, std::span<const Value> names) {
    // c: the condition; flip: whether a and b swap
    auto two = [&](Value a, Value b, Cmp ab, Cmp ba) -> std::optional<CondForm> {
        if (auto ua = counter_side(a, names)) return CondForm{*ua, ab, b};
        if (auto ub = counter_side(b, names)) return CondForm{*ub, ba, a};
        return std::nullopt;
    };
    if (cond.is(Op::BOOL, 1)) cond = cond[0];
    // (r12) a signed test, as the unsigned one of the same name (unsigned_test
    // tells where it is that one)
    if (const Value c = cond.is(Op::ISZERO, 1) ? cond[0] : cond; c.is_expr() && c.size() == 2)
        if (const auto op = unsigned_of(c.op()); op && !off66('s')) {  // TEMP66
            auto form = cond_form(c == cond ? mk(*op, c[0], c[1]) : mk(Op::ISZERO, mk(*op, c[0], c[1])), names);
            if (form) form->is_signed = true;
            return form;
        }
    switch (cond.op()) {
        case Op::LT: return cond.size() == 2 ? two(cond[0], cond[1], Cmp::Lt, Cmp::Gt) : std::nullopt;
        case Op::GT: return cond.size() == 2 ? two(cond[0], cond[1], Cmp::Gt, Cmp::Lt) : std::nullopt;
        case Op::LE: return cond.size() == 2 ? two(cond[0], cond[1], Cmp::Le, Cmp::Ge) : std::nullopt;
        case Op::GE: return cond.size() == 2 ? two(cond[0], cond[1], Cmp::Ge, Cmp::Le) : std::nullopt;
        // a xor b isn't 0 while a != b (Vyper's `!=`)
        case Op::XOR: return cond.size() == 2 ? two(cond[0], cond[1], Cmp::Ne, Cmp::Ne) : std::nullopt;
        case Op::ISZERO: {
            // a comparison negated (the algebra's normal forms have none: a
            // pass's may)
            const Value x = cond[0];
            if (!x.is_expr() || x.size() != 2) return std::nullopt;
            switch (x.op()) {
                case Op::EQ: return two(x[0], x[1], Cmp::Ne, Cmp::Ne);
                case Op::LT: return two(x[0], x[1], Cmp::Ge, Cmp::Le);  // !(a < b): a >= b
                case Op::GT: return two(x[0], x[1], Cmp::Le, Cmp::Ge);
                case Op::LE: return two(x[0], x[1], Cmp::Gt, Cmp::Lt);
                case Op::GE: return two(x[0], x[1], Cmp::Lt, Cmp::Gt);
                default: return std::nullopt;
            }
        }
        default:
            // the condition itself a counter: it goes on while u != 0
            if (auto u = counter_side(cond, names)) return CondForm{*u, Cmp::Ne, small(0)};
            return std::nullopt;
    }
}

// (r12) a loop's signed test, `end <' s` down by 32, is the unsigned one at every
// head: the counter moves towards the bound, both start below 2^255, and the
// bound is a step or more from 0 and from 2^255 - so is no value of the counter
// past them, the one that ends the loop neither -, or is the value the counter
// ends at (whole: it comes there by whole steps, the test then failing).
bool unsigned_test(Cmp cmp, const EvmInt& d, const alg::Range& bound, const alg::Range& start, bool whole) {
    const EvmInt half = EvmInt::pow2(255);
    if (start.hi >= half || bound.hi >= half) return false;
    if (cmp == Cmp::Lt || cmp == Cmp::Le) return d.sign() > 0 && ((whole && cmp == Cmp::Lt) || bound.hi + d < half);
    return (cmp == Cmp::Gt || cmp == Cmp::Ge) && d.sign() < 0 && ((whole && cmp == Cmp::Gt) || bound.lo + d >= EvmInt(0));
}

// (r12) x / e where x is a multiple of e as its linear form reads - every
// coefficient and the constant one - and that form's integer is x's word (no
// wrap, under the facts): `(32 * n - 32) / 32` is n - 1 where 0 < n < 2^251.
// NIL: not known.
Value multiple_of(Value x, const EvmInt& e, const alg::Facts* facts, bool exact = false) {
    alg::Linear l = alg::linear(x);
    if (l.terms.empty()) return Value();
    const EvmInt zero(0);
    if (!(pymod(l.constant_int(), e) == zero)) return Value();
    for (usize i = 0; i < l.terms.size(); ++i)
        if (!(pymod(l.coeff_int(i), e) == zero)) return Value();
    if (!exact && !alg::int_range(l, alg::Top::Word, facts).is_word()) return Value();
    l.constant = floordiv(l.constant_int(), e).value();
    for (usize i = 0; i < l.terms.size(); ++i) l.terms[i].coeff = floordiv(l.coeff_int(i), e).value();
    return alg::from_linear(l);
}

// what the loop changes doesn't reach e's value
bool invariant(const simplify::EffectSummary& loop, Value e) {
    if (e.is_int()) return true;
    return !simplify::changes(loop, simplify::summary(e));
}

}  // namespace

// The induction (the public one: wrap_top Word, no facts, memoized). wrap_top
// and facts: what the proofs that the counter can't wrap may assume (the
// path's conditions; lot 4's memory model for a counter that indexes
// memory); the MAXes of the trip count decided by the ranges under the
// facts. finals (when not null): a LIST of SETVAR(v, e) for every variable of
// the loop, e its value once the loop is left by its condition - evaluated
// where the loop starts (made of the start values) - NIL unless every one of
// them moves by the same loop-invariant amount at every CONTINUE, the trips
// are proven and no path of the body falls off it.
std::optional<Induction> detail::induction_at(Value w, alg::Top wrap_top, const alg::Facts* facts, Value* finals,
                                              Value* deferred_bound, bool* unsure) {
    if (unsure) *unsure = false;
    if (finals) *finals = Value();
    if (deferred_bound) *deferred_bound = Value();
    if (!w.is(Op::WHILE, 4)) return std::nullopt;
    const Value cond = w[0], body = w[1], id = w[2], sv = w[3];
    if (!sv.is_list() || !body.is_list()) return std::nullopt;
    SmallVec<Value, 8> names, starts;
    setvar_names(sv, names);
    setvar_values(sv, starts);
    if (names.empty()) return std::nullopt;
    const std::span<const Value> ns(names.data(), names.size());
    const auto form = cond_form(cond, ns);
    if (!form) return std::nullopt;
    BodyWalk bw(id);
    SmallVec<Value, 8> nested;
    bw.walk(body, nested);
    if (bw.conts.empty()) return std::nullopt;  // (no iteration but the first)
    const Value v = form->u.var;
    // the counter: set nowhere but by the CONTINUEs, each adding the same constant
    if (std::find(bw.sets.begin(), bw.sets.end(), v) != bw.sets.end()) return std::nullopt;
    std::optional<Value> step;
    for (Value c : bw.conts) {
        const Value next = setvar_of(c[1], v);
        if (next.nil()) return std::nullopt;  // (left as it is: a step of 0 there)
        auto d = alg::const_diff(next, v);
        if (!d || *d == small(0)) return std::nullopt;
        if (step && *step != *d) return std::nullopt;
        step = *d;
    }
    const simplify::EffectSummary& eff = simplify::summary(w);
    const Value b = form->bound;
    if (!invariant(eff, b)) {
        // (read from memory the loop's writes only may change: the caller's)
        if (!deferred_bound) return std::nullopt;
        simplify::EffectSummary nw = eff;
        nw.writes &= ~simplify::S_MEM;
        nw.writes_any &= ~simplify::S_MEM;
        nw.mem_writes = Value();
        if (!invariant(nw, b)) return std::nullopt;
        *deferred_bound = b;
    }
    Value s;
    for (usize i = 0; i < names.size(); ++i)
        if (names[i] == v) s = starts[i];
    if (s.nil()) return std::nullopt;

    Induction ind;
    ind.var = v;
    ind.start = s;
    ind.step = *step;
    ind.offset = form->u.offset;
    ind.cmp = form->cmp;
    ind.bound = b;

    // ---- the trip count, when the counter can't wrap on its way --------------------
    const EvmInt d = EvmInt(*step);
    const Value su = alg::add(s, ind.offset);  // u's start
    const alg::Range br = alg::range(b, wrap_top, facts);
    // (r12) x and y are whole steps apart, a power of two each
    const EvmInt by = d.sign() > 0 ? d : -d;
    auto steps = [&](Value x, Value y) {
        const u32 m = u32(by.bit_length()) - 1;
        return by == EvmInt::pow2(m) && alg::low_zero_bits(alg::sub(x, y)) >= m && !off66('m');  // TEMP66
    };
    // (so from its start the counter meets the bound itself, whatever word that is, and
    // wraps past none)
    const bool whole = steps(b, su);
    if (form->is_signed && !unsigned_test(ind.cmp, d, br, alg::range(su, wrap_top, facts), whole)) {
        if (!unsure) return std::nullopt;
        *unsure = true;
        return ind;
    }
    Value trips, end;  // (end: the counter's last value, where the test says it)
    // (open: past's two values, which one is the larger isn't decided; exact: it is, and
    // their difference is the sum it is written as, no word past an end)
    bool open = false, exact = false;
    // (multiple: x is a number of whole steps)
    auto ceil_div = [&](Value x, const EvmInt& e, bool multiple = false) -> Value {
        if (e == EvmInt(1)) return x;
        if (const Value q = multiple_of(x, e, facts, exact); !q.nil()) return q;
        return multiple ? alg::div(x, e.value()) : alg::div(alg::add(x, (e - 1).value()), e.value());
    };
    // the larger of two words, decided where the ranges (and the facts) can
    auto larger = [&](Value x, Value y) { return alg::reduce_minmax(alg::max({x, y}), alg::Top::Word, facts); };
    // max(x, y) - y, how far x is past y
    auto past = [&](Value x, Value y) {
        auto word = [&](Value v) { return alg::int_range(v, alg::Top::Word, facts).is_word(); };
        const Value m = larger(x, y);
        open = m.is(Op::MAX);
        exact = !off66('x') && !open && m == x && facts && word(x) && word(y);  // TEMP66
        if (!open) return alg::sub(m, y);
        if (!off66('x') && facts) {  // TEMP66
            // (r12: whole steps apart, x past the step before y by a test of the path -
            // the loop's own, before the element that the code copies apart: no less than y)
            if (steps(x, y) && alg::range(y, alg::Top::Word, facts).lo >= by && alg::lt(alg::sub(y, by.value()), x, alg::Top::Word, facts) == Tri::True) {
                open = false;
                exact = word(x) && word(y);
                return alg::sub(x, y);
            }
            // (without what both have: `max(p + 36, p + 32 * n + 4) - p - 36` is `max(32, 32 *
            // n) - 32`, neither sum past a word)
            const alg::Linear lx = alg::linear(x), ly = alg::linear(y);
            Value both = small(0);
            for (const alg::LinTerm& t : lx.terms)
                for (const alg::LinTerm& u : ly.terms)
                    if (t.term == u.term && t.coeff == u.coeff) both = alg::add(both, alg::mul(t.coeff, t.term));
            if (both != small(0)) {
                const EvmInt c = std::min(lx.constant_int(), ly.constant_int());
                both = alg::add(both, c.value());
                const Value x1 = alg::sub(x, both), y1 = alg::sub(y, both);
                if (word(x) && word(y) && word(x1) && word(y1)) {
                    // (in steps where both are)
                    auto count = [&](Value v) {
                        if (!v.is_int()) return multiple_of(v, by, facts);
                        return pymod(EvmInt(v), by).is_zero() ? floordiv(EvmInt(v), by).value() : Value();
                    };
                    const Value x2 = count(x1), y2 = count(y1);
                    const bool both_steps = !x2.nil() && !y2.nil();
                    const Value m1 = both_steps ? larger(x2, y2) : larger(x1, y1);
                    open = m1.is(Op::MAX);
                    return both_steps ? alg::mul(by.value(), alg::sub(m1, y2)) : alg::sub(m1, y1);
                }
            }
        }
        return alg::sub(m, y);
    };
    switch (ind.cmp) {
        case Cmp::Lt:
            if (const bool far = br.hi > two_256() - d; d.sign() > 0 && (whole || !far)) {
                const Value more = past(b, su);
                // (r12: from one of the counter's own steps on - 32, the first
                // word copied before the loop -, where the path says the end is
                // past the step before it: the steps from 0 on, less those.
                // max(b, 32) says nothing the reader needs: ceil32(b) - 32)
                const EvmInt from = su.is_int() ? EvmInt(su) : EvmInt(0);
                if (open && from.sign() > 0 && pymod(from, d).is_zero() &&
                    alg::lt((from - d).value(), b, alg::Top::Word, facts) == Tri::True)
                    trips = alg::sub(ceil_div(b, d, whole), floordiv(from, d).value());
                else if (!far || !open)
                    // (a bound of any size: counted where it is known to be past the
                    // start; `max(b, s)` says less than the loop)
                    trips = ceil_div(more, d, whole);
            }
            break;
        case Cmp::Le:
            if (d.sign() > 0 && br.hi <= two_256() - 1 - d) {
                const Value b1 = alg::add(b, small(1));
                trips = ceil_div(past(b1, su), d);
            }
            break;
        case Cmp::Gt:
            // (r12: down by e while above e - 1: u / e times)
            if (d.sign() < 0 && b.is_int() && EvmInt(b) == -d - 1) trips = alg::div(su, (-d).value());
            else if (const bool near = br.lo < -d - 1; d.sign() < 0 && (whole || !near)) {
                if (const Value more = past(su, b); !(near && open)) trips = ceil_div(more, -d, whole);
            }
            break;
        case Cmp::Ge:
            // (r12: down by e while at least e: the whole e's in u - an older
            // encoder's words left to copy, `while idx >= 32`)
            if (d.sign() < 0 && b.is_int() && EvmInt(b) == -d) {
                trips = alg::div(su, (-d).value());
            } else if (d.sign() < 0 && br.lo >= -d) {
                const Value b1 = alg::sub(b, small(1));
                trips = ceil_div(past(su, b1), -d);
            }
            break;
        case Cmp::Ne:
            if (d == EvmInt(1)) {
                trips = alg::sub(b, su);
            } else if (d == EvmInt(-1)) {
                trips = alg::sub(su, b);
            } else {
                // (r12: by e = 2^m to a value whole steps away - the word between
                // the two has its m low bits 0 -: that word / e steps, the
                // fewest that bring the counter there, whatever it wraps by)
                const bool up = d.sign() > 0;
                const EvmInt e = up ? d : -d;
                const Value way = up ? alg::sub(b, su) : alg::sub(su, b);
                const u32 m = u32(e.bit_length()) - 1;
                if (e == EvmInt::pow2(m) && i64(alg::low_zero_bits(way)) >= i64(m)) {
                    trips = alg::div(way, e.value());
                    end = alg::sub(b, form->u.offset);
                }
            }
            break;
    }
    if (trips.nil()) return ind;
    ind.trips = trips;
    ind.last = end.nil() ? alg::add(s, alg::mul(ind.step, trips)) : end;

    // ---- the values after the loop -------------------------------------------------------
    // (a path that falls off the body leaves the loop with other values)
    if (falls_through(body) || bw.breaks_id) return ind;
    // (endvars: each value made of what the loop doesn't change - the same
    // evaluated after it as before it, where the start values were; finals:
    // evaluated where the loop starts, all of them)
    SmallVec<Value, 8> ends, all, mem_ends;
    // (the loop's effects but its memory writes: an end that only they may
    // change is the caller's to decide - endvars_mem)
    simplify::EffectSummary but_memory = eff;
    but_memory.writes &= ~simplify::S_MEM;
    but_memory.writes_any &= ~simplify::S_MEM;
    but_memory.mem_writes = Value();
    auto end_of = [&](Value x, Value end) {
        if (invariant(eff, end))
            ends.push_back(mk(Op::SETVAR, x, end));
        else if (invariant(but_memory, end))
            mem_ends.push_back(mk(Op::SETVAR, x, end));
    };
    bool every = true;
    for (usize i = 0; i < names.size(); ++i) {
        const Value x = names[i];
        if (x == v) {
            end_of(x, ind.last);
            all.push_back(mk(Op::SETVAR, x, ind.last));
            continue;
        }
        if (std::find(bw.sets.begin(), bw.sets.end(), x) != bw.sets.end()) {
            every = false;
            continue;
        }
        // its move at every CONTINUE: the same, loop invariant
        Value move;
        bool ok = true;
        for (Value c : bw.conts) {
            Value next = setvar_of(c[1], x);
            Value m = next.nil() ? small(0) : alg::from_linear(alg::linear_diff(next, x));
            if (move.nil())
                move = m;
            else if (move != m)
                ok = false;
            if (!ok) break;
        }
        if (!ok || move.nil() || !invariant(eff, move)) {
            every = false;
            continue;
        }
        const Value end = alg::add(starts[i], alg::mul(move, trips));
        end_of(x, end);
        all.push_back(mk(Op::SETVAR, x, end));
    }
    ind.endvars = mk_list(ends.span());
    ind.endvars_mem = mk_list(mem_ends.span());
    if (finals && every) *finals = mk_list(all.span());
    return ind;
}

std::optional<Induction> induction(Value while_line) {
    if (!while_line.is(Op::WHILE, 4)) return std::nullopt;
    LoopsState& st = lst();
    if (const u32* k = st.induction_index.find(while_line)) return st.inductions[*k - 1];
    std::optional<Induction> r = induction_at(while_line, alg::Top::Word, nullptr, nullptr);
    st.inductions.push_back(r);
    st.induction_index.put(while_line, u32(st.inductions.size()));
    return r;
}

// ---- the summary ------------------------------------------------------------------------------

namespace {

// A range RANGE(p, n) the loop reads or writes, over all its iterations,
// made of the values before the loop (NIL when it can't be): n loop
// invariant, p made of the loop's variables and of what the loop doesn't
// change, moving by the same constant D at every CONTINUE, the loop's trips
// proven - iteration j (j < trips: the body's; j <= trips: the
// condition's, the CONTINUEs' values) at p0 + j D, p0 its value at the
// start:
//   D >= 0: RANGE(p0, D k + n)          k = trips - 1 (writes: the body's)
//   D < 0:  RANGE(p0 - |D| k, |D| k + n)    or trips (reads: the condition's too)
// (a loop left before - a break, a halt - runs fewer: inside it too; with
// no iteration the range is past what's needed: an over-approximation).
//
// With others_nw (the loop's effects but its variables and its memory
// writes), an address may also read memory the loop writes - taken as the
// same in every iteration, the address added to `deferred`: what it reads
// in memory has to be shown out of every write's range (summary_ranges).
struct Hull {
    std::span<const Value> names;
    Value setvars;
    std::span<const Value> conts;
    const simplify::EffectSummary* eff;
    const simplify::EffectSummary* others;
    Value trips;
    const simplify::EffectSummary* others_nw = nullptr;

    Value of(Value r, bool write, SmallVec<Value, 8>* deferred = nullptr) const {
        if (!r.is(Op::RANGE, 2)) return Value();
        const Value p = r[0], n = r[1];
        if (simplify::changes(*eff, simplify::summary(n))) return Value();
        std::optional<Value> d;
        bool defer = false;
        for (Value c : conts) {
            auto dc = move_of(p, names, c[1], *others);
            if (!dc && deferred && others_nw) {
                dc = move_of(p, names, c[1], *others_nw);
                defer = dc.has_value();
            }
            if (!dc || (d && *d != *dc)) return Value();
            d = dc;
        }
        if (!d) return Value();
        if (defer) deferred->push_back(p);
        const Value p0 = at(p, names, setvars);
        if (*d == small(0)) return mem::make_range(p0, n);
        const Value k = write ? alg::sub(trips, small(1)) : trips;
        const EvmInt dd(*d);
        if (dd.sign() > 0) return mem::make_range(p0, alg::add(alg::mul(*d, k), n));
        const Value span = alg::mul((-dd).value(), k);
        return mem::make_range(alg::sub(p0, span), alg::add(span, n));
    }
};

// the ranges of a places LIST, each made a hull where it can be
Value hulls(Value ranges, const Hull* h, bool write, SmallVec<Value, 8>* deferred = nullptr) {
    if (ranges.nil() || !h) return ranges;
    SmallVec<Value, 16> out;
    bool changed = false;
    for (Value r : ranges.args()) {
        poll();
        Value x = h->of(r, write, deferred);
        if (x.nil()) x = r;
        changed |= x != r;
        if (std::find(out.begin(), out.end(), x) == out.end()) out.push_back(x);
    }
    if (!changed) return ranges;
    std::sort(out.begin(), out.end(), StructuralLess{});
    return mk_list(out.span());
}

// The summary's ranges (writes, reads): each a hull where it can be - first
// with addresses reading nothing the loop writes; then, when some address
// reads memory only the loop's writes could change (the free memory
// pointer: mem[64] + 32 + idx), with it taken as the same in every
// iteration, kept when every write is a hull (made of the values at the
// start) and none meets what those addresses read in memory: by induction
// over the iterations, each reads what it read at the start, every write is
// in its hull.
void summary_ranges(const simplify::EffectSummary& e, const Hull* h, std::span<const Value> written, Value& writes,
                    Value& reads) {
    writes = hulls(e.mem_writes, h, true);
    reads = hulls(e.mem_reads, h, false);
    if (!h || !h->others_nw || (e.writes_any & simplify::S_MEM) || e.mem_writes.nil()) return;
    SmallVec<Value, 8> deferred;
    const Value w2 = hulls(e.mem_writes, h, true, &deferred);
    if (deferred.empty() || w2.nil()) return;
    const Value r2 = hulls(e.mem_reads, h, false, &deferred);
    for (Value x : w2.args())
        if (reads_any(x, written)) return;
    for (Value p : deferred) {
        const simplify::EffectSummary& sp = simplify::summary(p);
        if ((sp.reads_any & simplify::S_MEM) || sp.mem_reads.nil()) return;
        for (Value m : sp.mem_reads.args()) {
            if (reads_any(m, written) || (simplify::summary(m).reads & simplify::S_MEM)) return;
            for (Value x : w2.args())
                if (mem::overlaps(x, m) != Tri::False) return;
        }
    }
    writes = w2;
    reads = r2;
}

// every path through v ends in it by a halt, a failure or a leave (none
// jumps - a CONTINUE, a BREAK, a GOTO - nor is undefined): it never gets
// back to a loop's head nor past the loop
bool dies(Value v) {
    const u32 c = simplify::summary(v).control;
    return (c & simplify::C_ENDS) && !(c & (simplify::C_JUMPS | simplify::C_UNDEFINED));
}

// v's effects on the paths that go on (dies() left out): a trace's lines up
// to one that dies, an IF's condition and its branches that don't die; a
// nested loop whole
simplify::EffectSummary continuing(Value v) {
    if (v.is_list()) {
        check_stack();
        simplify::EffectSummary r;
        for (Value l : v.args()) {
            poll();
            if (dies(l)) break;
            r = simplify::combine(r, continuing(l), true);
        }
        return r;
    }
    if (v.is(Op::IF, 3) || v.is(Op::MERGED_IF, 3)) {
        const bool td = dies(v[1]), ed = dies(v[2]);
        simplify::EffectSummary b;
        if (!td && !ed)
            b = simplify::combine(continuing(v[1]), continuing(v[2]), false);
        else if (!td)
            b = continuing(v[1]);
        else if (!ed)
            b = continuing(v[2]);
        return simplify::combine(simplify::summary(v[0]), b, true);
    }
    return simplify::summary(v);
}

}  // namespace

const LoopSummary& summary(Value while_line) {
    if (!while_line.is(Op::WHILE, 4)) throw InternalError("loops::summary of something else than a WHILE");
    LoopsState& st = lst();
    if (const u32* k = st.summary_index.find(while_line)) return st.summaries[*k - 1];
    LoopSummary s;
    s.id = while_line[2];
    const simplify::EffectSummary& e = simplify::summary(while_line);
    s.effects = e;
    const Value sv = while_line[3], body = while_line[1];
    SmallVec<Value, 8> vars;
    setvar_names(sv, vars);
    s.vars = mk_list(vars.span());
    BodyWalk bw(s.id);
    SmallVec<Value, 8> nested;
    bw.walk(body, nested);
    SmallVec<Value, 16> written;
    for (Value x : vars) BodyWalk::add(written, x);
    for (Value x : bw.cont_sets) BodyWalk::add(written, x);
    for (Value x : bw.sets) BodyWalk::add(written, x);
    std::sort(written.begin(), written.end(), StructuralLess{});
    s.written = written.empty() ? Value() : mk_list(written.span());
    s.breaks = falls_through(body) || bw.breaks_id;
    s.breaks_id = bw.breaks_id;
    s.continues_outer = bw.continues_outer;
    s.continues = u32(bw.conts.size());
    s.ind = induction(while_line);
    // the memory, at the loop's bounds where the induction proves them
    std::optional<Hull> hull;
    simplify::EffectSummary others, others_nw;
    if (s.ind && !s.ind->trips.nil()) {
        SmallVec<Value, 8> starts;
        setvar_values(sv, starts);
        bool plain_starts = true;
        for (Value x : starts)
            if (reads_any(x, std::span<const Value>(vars.data(), vars.size()))) plain_starts = false;
        bool ok = false;
        others = but_vars(e, std::span<const Value>(vars.data(), vars.size()), ok);
        others_nw = others;
        others_nw.writes &= ~simplify::S_MEM;
        others_nw.writes_any &= ~simplify::S_MEM;
        others_nw.mem_writes = Value();
        if (ok && plain_starts)
            hull = Hull{std::span<const Value>(vars.data(), vars.size()), sv,
                        std::span<const Value>(bw.conts.data(), bw.conts.size()), &e, &others, s.ind->trips, &others_nw};
    }
    summary_ranges(e, hull ? &*hull : nullptr, std::span<const Value>(written.data(), written.size()), s.mem_writes,
                   s.mem_reads);
    s.mem_writes_any = (e.writes_any & simplify::S_MEM) != 0;
    s.mem_reads_any = (e.reads_any & simplify::S_MEM) != 0;
    // (the paths that go on: the condition, the setvars, the body's)
    s.cont_effects = simplify::combine(simplify::combine(simplify::summary(while_line[0]), simplify::summary(sv), true),
                                       continuing(body), true);
    if (s.cont_effects.mem_writes == e.mem_writes && s.cont_effects.writes_any == e.writes_any) {
        s.cont_writes = s.mem_writes;
    } else {
        Value cont_reads;
        summary_ranges(s.cont_effects, hull ? &*hull : nullptr, std::span<const Value>(written.data(), written.size()),
                       s.cont_writes, cont_reads);
    }
    s.cont_writes_any = (s.cont_effects.writes_any & simplify::S_MEM) != 0;
    // the variables only the setvars and the CONTINUEs set
    {
        SmallVec<Value, 8> st;
        for (Value x : vars)
            if (std::find(bw.sets.begin(), bw.sets.end(), x) == bw.sets.end()) st.push_back(x);
        if (!st.empty()) s.stepped = mk_list(st.span());
    }
    st.summaries.push_back(s);
    st.summary_index.put(while_line, u32(st.summaries.size()));
    return st.summaries.back();
}

namespace {

Tri may_touch(const LoopSummary& s, bool any, Value ranges, Value range) {
    if (any) return Tri::None;
    if (ranges.nil()) return Tri::False;
    // the query must not read what the loop changes (its atoms would be
    // shared with the ranges' free ones)
    if (simplify::changes(s.effects, simplify::summary(range))) return Tri::None;
    Tri res = Tri::False;
    for (Value r : ranges.args()) {
        const Tri t = mem::overlaps(r, range);
        if (t != Tri::False) res = Tri::None;  // (some value of the variables: not every iteration)
    }
    return res;
}

}  // namespace

Tri may_write(Value while_line, Value range) {
    const LoopSummary& s = summary(while_line);
    return may_touch(s, s.mem_writes_any, s.mem_writes, range);
}

Tri may_read(Value while_line, Value range) {
    const LoopSummary& s = summary(while_line);
    return may_touch(s, s.mem_reads_any, s.mem_reads, range);
}

}  // namespace pan::loops
