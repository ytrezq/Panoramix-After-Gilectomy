// The backward walk of the memory pass (mems.cpp's header, 2): the memory
// live - read later on some path - carried from the end of the trace to its
// start (live.hpp: what it means at each point, and why a write none of it
// meets can go), a SETMEM no read may see dropped. Two of them: the quick one
// of the rounds (QuickWalk: the ranges read later as the lines have them, all
// of memory once a line changes what one is placed from), and the exact one
// (ExactWalk), once the rounds are done: what follows is its.
//
// An IF: what either branch reads before anything writes it, each under its
// side of the test. A loop: what is live at its head is found by walking its
// body to a fixpoint - at first what follows it reads (it may be left at
// once), then what an iteration reads before it writes it with that at each
// CONTINUE, again until nothing is added: that set holds at every head, by
// induction on the iterations left. The ranges an iteration reads further
// than the one before (a source copied word by word) are one range from there
// on, to where the last iteration reads when the loop's trips are known
// (LiveMemory::widen). A write of the body that only another iteration's dropped
// write reads is dropped with it: a copy nothing reads. An INTERNAL, a LEAVE,
// what runs past an UNDEFINED read all of it; the head of a raw loop (a
// LABEL) all that its lines read.
#include <algorithm>
#include <span>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"
#include "mem/why.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"
#include "simplify/live.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

// e with each read `from` (a MEM node, hash-consed) replaced by `to`
Value replace_read(Value e, Value from, Value to) {
    if (e == from) return to;
    if (!e.has_flags(F_MEM) || !(e.is_expr() || e.is_list())) return e;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value n = replace_read(a, from, to);
        changed |= n != a;
        args.push_back(n);
    }
    if (!changed) return e;
    return e.is_list() ? mk_list(args.span(), ListKind(e.node()->op)) : alg::apply(e.op(), args.span());
}

namespace {

// The words at constant addresses some place may be read from - read there by
// the trace, or a variable's value (`p = 96`, then the length at p) -, at most
// 64 of them: those the exact walk is told are still zero (ZeroWords).
std::vector<u64> words_placed(Value trace) {
    std::vector<u64> out;
    MemoSet<Value> seen;
    std::vector<Value> todo{trace};
    auto word = [&](Value a) {
        if (a.is_small() && a.small_val() >= 0 && a.small_val() < (i64(1) << 32)) out.push_back(u64(a.small_val()));
    };
    while (!todo.empty()) {
        poll();
        const Value v = todo.back();
        todo.pop_back();
        if (!(v.is_expr() || v.is_list()) || !seen.add(v)) continue;
        if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2)) word(v[0][0]);
        if (v.is(Op::SETVAR, 2)) word(v[1]);
        for (Value a : v.args()) todo.push_back(a);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    if (out.size() > 64) out.resize(64);
    return out;
}

// The floors before each line of a trace (floor.hpp), for the backward walk:
// a forward walk first, carrying them as the forward pass does, each line's
// kept by its place: its list, its index and the place of the list (a
// context, the places the walk went through: a list hash-consed into
// several places has the floors of each, which the backward walk, at each
// place in turn, asks for with the same context). Two places of one key
// (a collision of contexts) keep the floors both have.
//
// For the exact walk (all) also the tests passed on every path to the line;
// what some variables and words of memory hold there, as the lines that set
// them had it; and which of the words the trace may read at constant places
// are zero there: memory is zeroes where the run starts (RunFlags::fresh), and
// stays so where no write on any path here may have reached it.
class FloorsAt {
public:
    explicit FloorsAt(bool all = false) : all_(all) {}

    void walk(Value t, const alg::Facts& f) {
        State s;
        s.floors = f;
        if (all_ && run_flags().fresh) {
            words_ = words_placed(t);
            SmallVec<Value, 64> list_of;
            for (const u64 w : words_) list_of.push_back(Value::small(i64(w)));
            words_list_ = mk_list(list_of.span());
            s.zero = words_.size() >= 64 ? ~u64(0) : (u64(1) << words_.size()) - 1;
            // (the lines before the trace, from their own start)
            if (const Value entry = run_flags().entry_lines; entry.is_list()) {
                State e;
                e.zero = s.zero;
                s.zero = list(entry, e, 1).zero;
                names_.clear();
                bumped_.clear();
            }
        }
        (void)list(t, s, 0);
    }
    // the floors before line i of the list t at context ctx (nullptr: none known)
    const alg::Facts* at(Value t, u32 i, u64 ctx) const { return memo_.find(Key3{t.raw(), i, ctx}); }
    // all that is known there
    Known known(Value t, u32 i, u64 ctx) const {
        Known k;
        k.floors = at(t, i, ctx);
        k.tests = tests_.find(Key3{t.raw(), i, ctx});
        if (const Value* v = values_.find(Key3{t.raw(), i, ctx})) k.values = *v;
        k.zero.at = words_;
        k.zero.words = words_list_;
        if (const u64* z = zero_.find(Key3{t.raw(), i, ctx})) k.zero.bits = *z;
        return k;
    }
    // (r6 49) the same with the floor of a word known to be a name plus a
    // constant there made of that name (bumped_) - another lower bound of
    // the word, one that places what the name's buffer holds apart from
    // what is past the word (nullptr: none)
    const alg::Facts* alt_at(Value t, u32 i, u64 ctx) const {
        const alg::Facts* a = alt_.find(Key3{t.raw(), i, ctx});
        return a && !a->empty() ? a : nullptr;
    }
    // the context of the lists of line i of t (at ctx), branch b (1: then,
    // or a loop's body; 2: else)
    static u64 sub(Value t, u32 i, u64 ctx, u64 b) {
        u64 h = ctx ^ 0x9e3779b97f4a7c15ull;
        for (u64 x : {u64(t.raw()), u64(i), b}) {
            h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h *= 0xff51afd7ed558ccdull;
        }
        return h | 1;  // (never 0, the root's)
    }

private:
    struct State {
        alg::Facts floors;
        alg::Facts tests;  // (all_) conditions
        Value values;      // (all_) Known::values
        u64 zero = 0;      // (all_) words_[k] is zero: bit k
    };

    State list(Value t, State s, u64 ctx) {
        if (!t.is_list()) return s;
        check_stack();
        for (u32 i = 0; i < t.size(); ++i) {
            poll();
            note(t, i, ctx, s.floors);
            if (all_) {
                // (two places of one key: what both know)
                const Key3 key{t.raw(), i, ctx};
                bool ins = false;
                u64& z = zero_.slot(key, &ins);
                z = ins ? s.zero : z & s.zero;
                alg::Facts& c = tests_.slot(key, &ins);
                c = ins ? s.tests : common_conditions(c, s.tests);
                Value& v = values_.slot(key, &ins);
                v = ins ? s.values : common_values(v, s.values);
            }
            s = line(t, i, ctx, s);
        }
        return s;
    }
    State line(Value t, u32 i, u64 ctx, const State& s) {
        const Value l = t[i];
        const alg::Facts& f = s.floors;
        if (!l.is_expr()) return s;
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                const std::vector<WordName> n0 = names_;
                const std::vector<Bumped> b0 = bumped_;
                const State st = list(l[1], tested(s, l[0], true), sub(t, i, ctx, 1));
                std::vector<WordName> nt = std::move(names_);
                std::vector<Bumped> bt = std::move(bumped_);
                names_ = n0;
                bumped_ = b0;
                const State se = list(l[2], tested(s, l[0], false), sub(t, i, ctx, 2));
                const bool t_ends = ends(l[1]), e_ends = ends(l[2]);
                if (t_ends && !e_ends) return se;
                if (e_ends && !t_ends) {
                    names_ = std::move(nt);
                    bumped_ = std::move(bt);
                    return st;
                }
                if (t_ends && e_ends) return s;  // (nothing after it runs)
                // (what both branches keep)
                std::erase_if(names_, [&](const WordName& w) {
                    for (const WordName& x : nt)
                        if (x.addr == w.addr && x.name == w.name) return false;
                    return true;
                });
                std::erase_if(bumped_, [&](const Bumped& w) {
                    for (const Bumped& x : bt)
                        if (x.addr == w.addr && x.name == w.name && x.k == w.k) return false;
                    return true;
                });
                State r;
                r.floors = floor_join(alg::Facts{}, f, st.floors, se.floors);
                r.tests = common_conditions(st.tests, se.tests);
                r.values = common_values(st.values, se.values);
                r.zero = st.zero & se.zero;
                if (all_) r.floors = joined_by(r.floors, st, se);
                return r;
            }
            case Op::WHILE: {
                names_.clear();
                bumped_.clear();
                State head;
                head.floors = floor_loop(f, l);
                if (all_) {
                    // (at every head: what no iteration that gets back to it
                    // may have changed)
                    const loops::LoopSummary& ls = loops::summary(l);
                    const alg::Facts in = floor_loop_inside(f, l);
                    head.tests = kept_conditions(s.tests, l);
                    if (!ls.cont_writes_any && !(ls.cont_effects.writes_any & S_MEM)) {
                        head.values = kept_values(s.values, ls.cont_effects, in);
                        head.zero = left_zero(s.zero, ls.cont_writes, (ls.cont_effects.writes & S_MEM) != 0, in);
                    } else {
                        // (a summary cut at its number of places: each line's own)
                        EffectSummary others = ls.cont_effects, one;
                        others.writes &= ~S_MEM;
                        others.writes_any &= ~S_MEM;
                        others.mem_writes = Value();
                        one.writes = S_MEM;
                        head.values = kept_values(s.values, others, in);
                        head.zero = s.zero;
                        each_write(l[1], [&](Value places) {
                            one.mem_writes = places;
                            one.writes_any = places.nil() ? S_MEM : 0;
                            head.values = kept_values(head.values, one, in);
                            head.zero = left_zero(head.zero, places, true, in);
                            return head.zero || !head.values.nil();
                        });
                    }
                }
                (void)list(l[1], tested(head, l[0], true), sub(t, i, ctx, 1));
                names_.clear();
                bumped_.clear();
                // (left where its test fails, unless its body leaves it too; its
                // variables at least what that says)
                const alg::Facts past = floor_exit(head.floors, l);
                if (all_ && !loops::summary(l).breaks) head = tested(head, l[0], false);
                head.floors = past;
                return head;
            }
            case Op::LABEL:
                names_.clear();
                bumped_.clear();
                return State{};
            case Op::LOOP_PATH:
                names_.clear();
                bumped_.clear();
                (void)list(l[0], State{}, sub(t, i, ctx, 1));
                names_.clear();
                bumped_.clear();
                return State{};
            default: break;
        }
        State r;
        r.floors = floor_transfer(f, l);
        if (all_) r.floors = floor_pointer(r.floors, f, l);
        if (all_) {
            const EffectSummary& e = summary(l);
            r.tests = kept_conditions(s.tests, l);
            if (l.is(Op::REQUIRE) || l.is(Op::ASSERT)) r = tested(std::move(r), l[0], true);
            r.values = with_set(s.values, kept_values(s.values, e, f), l, f);
            r.zero = left_zero(s.zero, (e.writes_any & S_MEM) ? Value() : e.mem_writes, (e.writes & S_MEM) != 0, f);
        } else {
            note_names(l, f);
        }
        return r;
    }
    // v is a part of e
    static bool part_of(Value e, Value v) {
        if (e == v) return true;
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return false;
        return std::ranges::any_of(e.args(), [&](Value x) { return part_of(x, v); });
    }
    // Where both ways set a variable to a place of their own and leave a word, or
    // another variable, so many bytes past it - `_88 = _68 + 416` on one, `_88 =
    // _68 + 768` on the other, a struct each time, the free pointer 192 past it -,
    // it is that far past the variable after them. The lesser of its two floors
    // (floor_join), 608 past _68, doesn't say so: what is allocated next and the
    // struct the paths chose could meet. As a word the sum is one of the two
    // floors on one way, at most the other's on the other; it takes the lesser's
    // place where it is no less, by what the variable is at least.
    static alg::Facts joined_by(alg::Facts r, const State& a, const State& b) {
        if (a.values.nil() || b.values.nil() || !r.any_floor()) return r;
        const auto held = [](const State& s, Value thing) {
            for (u32 i = 0; i + 1 < s.values.size(); i += 2)
                if (s.values[i] == thing) return s.values[i + 1];
            return Value();
        };
        SmallVec<Value, 32> keys;
        r.each_newest_first([&](const alg::Fact& x) {
            if (x.kind == alg::FactKind::Floor && (x.a.is_small() || x.a.is_name())) keys.push_back(x.a);
            return true;
        });
        for (u32 i = 0; i + 1 < a.values.size(); i += 2) {
            const Value v = a.values[i], va = a.values[i + 1], vb = held(b, v);
            if (!v.is_name() || vb.nil() || va == vb || !alg::var_floor_key(v)) continue;
            // (it is at least the lesser of its two places, by the variables
            // they are made of: `_88` at least _68 + 416, or _68 itself)
            const auto lesser = [&](Value x, Value y, const State& s) {
                const Value was = r.floor_of(v);
                if (x == was || x.has_flags(F_MEM | F_MSIZE) || !x.has_flags(F_VAR) || part_of(x, v)) return;
                if (mem::at_most(x, y, &s.floors) == Tri::True && (was.nil() || mem::at_most(was, x, &r) == Tri::True)) r = r.with_floor(v, x);
            };
            lesser(va, vb, b);
            lesser(vb, va, a);
            const Value low = r.floor_of(v);
            if (low.nil()) continue;
            for (const Value key : keys) {
                const Value thing = key.is_small() ? mk(Op::MEM, mem::make_range(key, Value::small(32))) : key;
                if (key == v || low == thing || low.has_flags(F_MEM)) continue;
                // how far past the variable it is on each way
                const auto past = [&](const State& s, Value at, Value& floor) -> std::optional<i64> {
                    floor = held(s, thing);
                    if (floor.nil()) floor = s.floors.floor_of(key);
                    if (floor.nil()) return std::nullopt;
                    auto d = alg::const_diff(floor, at);
                    if (!d) d = alg::const_diff(floor, v);
                    return d && d->is_small() ? std::optional<i64>(d->small_val()) : std::nullopt;
                };
                Value fa, fb;
                const auto da = past(a, va, fa), db = past(b, vb, fb);
                if (!da || !db) continue;
                const i64 d = std::min(*da, *db);
                if (d < 0 || (*da != d && mem::at_most(alg::add(va, Value::small(d)), fa, &a.floors) != Tri::True) ||
                    (*db != d && mem::at_most(alg::add(vb, Value::small(d)), fb, &b.floors) != Tri::True))
                    continue;
                const Value sum = alg::add(v, Value::small(d)), was = r.floor_of(key);
                if (was != sum && mem::at_most(was, sum, &r) == Tri::True) r = r.with_floor(key, sum);
            }
        }
        return r;
    }
    // at most this many things are known to hold a value (the last set), each
    // value of at most so many nodes (a place past twenty lengths has two hundred)
    static constexpr usize kMaxValues = 24;
    static constexpr u32 kMaxValueNodes = 256;
    // the pairs of `values` that lines of these effects leave as they are
    // (f: the floors that hold wherever they write)
    static Value kept_values(Value values, const EffectSummary& s, const alg::Facts& f) {
        if (values.nil() || !(s.writes & ~S_GAS)) return values;
        SmallVec<Value, 2 * kMaxValues> kept;
        for (u32 i = 0; i + 1 < values.size(); i += 2)
            if (!changes(s, summary(values[i]), &f) && !changes(s, summary(values[i + 1]), &f)) {
                kept.push_back(values[i]);
                kept.push_back(values[i + 1]);
            }
        return kept.size() == values.size() ? values : kept.size() ? mk_list(kept.span()) : Value();
    }
    // e with each word of memory a variable of `values` holds as the variable
    static Value by_names(Value e, Value values) {
        if (!e.is_expr() || !e.has_flags(F_MEM)) return e;
        for (u32 i = 0; i + 1 < values.size(); i += 2)
            if (values[i].is_name() && values[i + 1] == e) return values[i];
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            args.push_back(by_names(a, values));
            changed = changed || args.back() != a;
        }
        return changed ? alg::apply(e.op(), args.span()) : e;
    }
    // values (before: those known before the line l), with what l sets: a
    // variable, a word of memory (f: the floors before it) - unless the line
    // changes what its value, or the word's place, reads: said before the line,
    // they aren't it after it. (A word moved from itself, `mem[64] = mem[64] +
    // 608` where `_68 = mem[64]`: 608 past _68, which stays.)
    static Value with_set(Value before, Value values, Value l, const alg::Facts& f) {
        Value x, v;
        if (l.is(Op::SETVAR, 2)) {
            x = l[0];
            v = l[1];
        } else if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][1] == Value::small(32)) {
            const auto word = mem::as_word(mem::sized(l[0][1], l[1]));
            if (!word) return values;
            x = mk(Op::MEM, l[0]);
            v = *word;
        }
        if (x.nil() || x == v || exp_size(v, kMaxValueNodes + 1) > kMaxValueNodes) return values;
        const EffectSummary& s = summary(l);
        if (!before.nil() && v.has_flags(F_MEM) && changes(s, summary(v), &f)) v = by_names(v, before);
        if (changes(s, summary(v), &f) || (!x.is_name() && changes(s, summary(x[0]), &f))) return values;
        SmallVec<Value, 2 * kMaxValues + 2> all;
        if (!values.nil())
            for (u32 i = values.size() >= 2 * kMaxValues ? 2 : 0; i < values.size(); ++i) all.push_back(values[i]);
        all.push_back(x);
        all.push_back(v);
        return mk_list(all.span());
    }
    // the pairs both have
    static Value common_values(Value a, Value b) {
        if (a == b || a.nil()) return a;
        if (b.nil()) return b;
        SmallVec<Value, 2 * kMaxValues> r;
        for (u32 i = 0; i + 1 < a.size(); i += 2)
            for (u32 j = 0; j + 1 < b.size(); j += 2)
                if (a[i] == b[j] && a[i + 1] == b[j + 1]) {
                    r.push_back(a[i]);
                    r.push_back(a[i + 1]);
                    break;
                }
        return r.size() == a.size() ? a : r.size() ? mk_list(r.span()) : Value();
    }
    // s where cond holds (or doesn't)
    State tested(State s, Value cond, bool holds) const {
        if (!all_) return s;
        const Value c = holds ? cond : alg::iszero(cond);
        if (!c.is_int() && LiveMemory::says_something(c)) s.tests = LiveMemory::with_condition(s.tests, c);
        return s;
    }
    // f(the places a line writes: a LIST, NIL: anywhere), for each line of t and
    // of its nested lists that writes memory; f returns false: no more
    template <class F>
    static bool each_write(Value t, F&& f) {
        if (!t.is_list()) return true;
        check_stack();
        for (Value l : t.args()) {
            if (!l.is_expr()) continue;
            const EffectSummary& s = summary(l);
            if (!(s.writes & S_MEM)) continue;
            const bool nested = l.is(Op::IF) || l.is(Op::MERGED_IF) || l.is(Op::WHILE);
            if (!(nested ? each_write(l[1], f) && (l.is(Op::WHILE) || each_write(l[2], f))
                         : f((s.writes_any & S_MEM) ? Value() : s.mem_writes)))
                return false;
        }
        return true;
    }
    // the words of `zero` that writes at the ranges of a LIST (NIL: anywhere,
    // where some write there is) surely leave as they are, placed with the
    // floors
    u64 left_zero(u64 zero, Value ranges, bool some, const alg::Facts& floors) const {
        if (!some || !zero) return zero;
        if (ranges.nil()) return 0;
        for (usize k = 0; k < words_.size(); ++k) {
            if (!(zero >> k & 1)) continue;
            const Value w = mem::make_range(Value::small(i64(words_[k])), Value::small(32));
            for (Value x : ranges.args())
                if (!x.is(Op::RANGE, 2) || (overlaps(x, w) != Tri::False && mem::overlaps(x, w, &floors) != Tri::False)) {
                    zero &= ~(u64(1) << k);
                    break;
                }
        }
        return zero;
    }
    // the names a line changes forgotten (f: the floors before it, with
    // which its writes are placed), the one it sets to a word's read noted;
    // a write of that word whose value reads it - the free pointer moved,
    // `mem[64] = mem[64] + 96` past `_58 = mem[64]` - noted as the word's
    // value, the name plus a constant (bumped_)
    void note_names(Value l, const alg::Facts& f) {
        const EffectSummary& s = summary(l);
        // (the word's write: its value with the name for the word's read)
        Bumped made{};
        bool make = false;
        if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][0].is_small() && l[0][0].small_val() >= 0 &&
            l[0][1] == Value::small(32) && l[1].is(Op::SIZED, 2) && l[1][0] == Value::small(32)) {
            const u64 a = u64(l[0][0].small_val());
            for (const WordName& w : names_)
                if (w.addr == a) {
                    const Value v = replace_read(l[1][1], mk(Op::MEM, l[0]), w.name);
                    const auto k = alg::const_diff(v, w.name);
                    if (v != l[1][1] && k && k->is_small() && k->small_val() >= 0 && k->small_val() < (i64(1) << 32)) {
                        made = Bumped{a, w.name, *k};
                        make = true;
                    }
                }
        }
        auto forget = [&](auto& v, auto addr_of, auto name_of) {
            if (v.empty()) return;
            if (s.writes & S_VARS) {
                if ((s.writes_any & S_VARS) || s.var_writes.nil()) {
                    v.clear();
                    return;
                }
                std::erase_if(v, [&](const auto& w) {
                    for (Value x : s.var_writes.args())
                        if (x == name_of(w)) return true;
                    return false;
                });
            }
            if (s.writes & S_MEM) {
                if ((s.writes_any & S_MEM) || s.mem_writes.nil()) {
                    v.clear();
                    return;
                }
                std::erase_if(v, [&](const auto& w) {
                    const Value wr = mem::make_range(Value::small(i64(addr_of(w))), Value::small(32));
                    for (Value x : s.mem_writes.args())
                        if (!x.is(Op::RANGE, 2) || mem::overlaps(x, wr, &f) != Tri::False) return true;
                    return false;
                });
            }
        };
        forget(names_, [](const WordName& w) { return w.addr; }, [](const WordName& w) { return w.name; });
        forget(bumped_, [](const Bumped& b) { return b.addr; }, [](const Bumped& b) { return b.name; });
        if (make && bumped_.size() < 8) bumped_.push_back(made);
        if (l.is(Op::SETVAR, 2) && l[0].is_name() && l[1].is(Op::MEM, 1) && l[1][0].is(Op::RANGE, 2) &&
            l[1][0][0].is_small() && l[1][0][0].small_val() >= 0 && l[1][0][1] == Value::small(32)) {
            const u64 a = u64(l[1][0][0].small_val());
            std::erase_if(names_, [&](const WordName& w) { return w.addr == a; });
            if (names_.size() < 8) names_.push_back(WordName{a, l[0]});
        }
    }
    // a word at a constant place known to be a name plus a constant k
    struct Bumped {
        u64 addr;
        Value name;
        Value k;
    };
    std::vector<Bumped> bumped_;
    struct WordName {
        u64 addr;
        Value name;
    };
    std::vector<WordName> names_;
    void note(Value t, u32 i, u64 ctx, const alg::Facts& f) {
        if (!all_) {
            // (the alternative floors: an empty one where none, or where two
            // places of the key have different ones)
            alg::Facts alt;
            if (!bumped_.empty() && f.any_floor()) {
                alt = f;
                for (const Bumped& b : bumped_) alt = alt.with_floor(b.addr, alg::add(b.name, b.k));
            }
            bool ins = false;
            alg::Facts& slot = alt_.slot(Key3{t.raw(), i, ctx}, &ins);
            if (ins)
                slot = alt;
            else if (!(slot == alt))
                slot = alg::Facts{};
        }
        bool ins = false;
        alg::Facts& slot = memo_.slot(Key3{t.raw(), i, ctx}, &ins);
        if (ins || slot == f) {
            slot = f;
            return;
        }
        // (the floors both places have, the same)
        alg::Facts common;
        f.each_newest_first([&](const alg::Fact& x) {
            if (x.kind == alg::FactKind::Floor && slot.floor_of(x.a) == x.b) common = common.with_floor(x.a, x.b);
            return true;
        });
        slot = common;
    }
    Memo<Key3, alg::Facts> memo_;
    Memo<Key3, alg::Facts> alt_;
    bool all_ = false;
    std::vector<u64> words_;
    Value words_list_;
    Memo<Key3, alg::Facts> tests_;
    Memo<Key3, Value> values_;
    Memo<Key3, u64> zero_;
};

// A line of t from line i on (its nested lists' with them) goes on at a loop
// around it: a CONTINUE, a GOTO or a BREAK of no loop in `own` - those of t
// already met - nor of one within it. What runs next is that loop's head, or
// what follows it: at the head of a loop with such a line, what those read is
// live too.
bool jumps_out(Value t, u32 i, SmallVec<Value, 8>& own) {
    if (!t.is_list() || !t.has_flags(F_LOOPCTL)) return false;
    check_stack();
    const usize mark = own.size();
    bool out = false;
    for (; i < t.size() && !out; ++i) {
        const Value l = t[i];
        if (!l.is_expr()) continue;
        switch (l.op()) {
            case Op::CONTINUE:
            case Op::GOTO:
            case Op::BREAK: out = std::find(own.begin(), own.end(), l[0]) == own.end(); break;
            case Op::IF:
            case Op::MERGED_IF: out = jumps_out(l[1], 0, own) || jumps_out(l[2], 0, own); break;
            case Op::WHILE:
                own.push_back(l[2]);
                out = jumps_out(l[1], 0, own);
                own.pop_back();
                break;
            case Op::LABEL: own.push_back(l[0]); break;  // (its lines: the rest of this list)
            case Op::LOOP_PATH: out = jumps_out(l[0], 0, own); break;
            default: break;
        }
    }
    while (own.size() > mark) own.pop_back();
    return out;
}

// ---- the rounds' walk ----------------------------------------------------------------------------

constexpr usize kMaxLive = 64;

struct QuickLive {
    bool all = false;
    std::vector<Value> ranges;  // RANGEs that may be read later
    bool msize = false;         // msize may be read later (the trace reads it)
    // (why.hpp) what made it all: the cause, the line, the range
    const char* why = "";
    Value why_line, why_range;

    void everything(const char* cause, Value line, Value range) {
        if (!all) {
            why = cause;
            why_line = line;
            why_range = range;
        }
        all = true;
        ranges.clear();
    }
    void add(Value r) {
        if (all) return;
        for (Value x : ranges)
            if (x == r) return;
        ranges.push_back(r);
        if (ranges.size() > kMaxLive) everything("too many ranges", Value(), r);
    }
    void unite(const QuickLive& o) {
        msize = msize || o.msize;
        if (o.all) {
            everything(o.why, o.why_line, o.why_range);
            return;
        }
        for (Value r : o.ranges) add(r);
    }
    // (the floors given to these hold before the line asked about, or
    // throughout a compound one: floors_through. A live range is read after
    // the line: when the line may change what it reads, it also may write
    // the bytes that range's address or length reads - live too, the summary
    // of the read having them - so the decisions below stay with ranges the
    // line leaves as they were, where the floors before it hold)
    static bool may_overlap(Value w, Value r, const alg::Facts* floors) {
        if (overlaps(w, r) == Tri::False) return false;
        if (!alg::floors_on(floors)) return true;
        return mem::overlaps(w, r, floors) != Tri::False;
    }
    // a write of w may be read later
    bool read(Value w, const alg::Facts* floors = nullptr) const {
        if (all) return true;
        for (Value r : ranges)
            if (may_overlap(w, r, floors)) return true;
        return false;
    }
    // before a line that changes what a live range reads (its address,
    // its length: memory...), that range isn't the same bytes: anything may
    // be read; before an assignment of variables (a SETVAR, setvars), the
    // range with their values in their place (what it is before it)
    void before(Value line, const alg::Facts* floors = nullptr) {
        if (all || ranges.empty()) return;
        const EffectSummary& s = summary(line);
        if (!s.writes) return;
        SmallVec<Value, 8> names, values;
        // (an assignment whose value reads memory also moves msize: a range
        // reading msize isn't the same bytes before it - but every write is
        // then kept anyway, msize being read after it: the msize rule)
        if ((s.writes & ~(S_MSIZE | S_GAS)) == S_VARS && assignments(line, names, values)) {
            assign(names, values);
            return;
        }
        before(s, floors, "a line changes what a range reads", line);
    }
    void before(const EffectSummary& s, const alg::Facts* floors, const char* cause, Value line = Value()) {
        if (all || !s.writes) return;
        for (Value& r : ranges)
            if (changes(s, summary(r), floors)) {
                // (r12: a range of more bytes the line doesn't change)
                if (const Value w = widened(r, s, floors); !w.nil()) {
                    r = w;
                    continue;
                }
                everything(cause, line, r);
                return;
            }
    }
    // (r12) A range read after a line that changes a term of its place or of
    // its length, as one that holds it whatever the line makes of the term:
    // from the least the term may be to the most - `mem[p + ceil32(min(32,
    // size)) + k len n]` before the call whose result's size it is, from p +
    // k on, 32 bytes more. More bytes live than are read keeps more writes,
    // no fewer. NIL where a term has no bound (terms of a sum, at least 0,
    // below 2^12).
    static Value widened(Value r, const EffectSummary& s, const alg::Facts* floors) {
        if (!r.is(Op::RANGE, 2)) return Value();
        struct Part {
            Value rest;           // the terms the line leaves
            i64 least = 0, most = 0;  // what the others add
        };
        auto split = [&](Value e) -> std::optional<Part> {
            SmallVec<Value, 8> keep;
            Part p;
            const std::span<const Value> terms = e.is(Op::ADD) ? e.args() : std::span<const Value>(&e, 1);
            for (Value t : terms) {
                if (!changes(s, summary(t), floors)) {
                    keep.push_back(t);
                    continue;
                }
                const alg::Range g = alg::range(t);
                if (g.lo.sign() < 0 || !(g.hi < EvmInt(4096))) return std::nullopt;
                p.least += g.lo.to_i64();
                p.most += g.hi.to_i64();
            }
            p.rest = alg::add(keep.span());
            return p;
        };
        const auto at = split(r[0]), len = split(r[1]);
        if (!at || !len) return Value();
        return mem::make_range(alg::add(at->rest, Value::small(at->least)),
                               alg::add(len->rest, Value::small(len->most + at->most - at->least)));
    }
    void assign(std::span<const Value> names, std::span<const Value> values) {
        if (all || names.empty()) return;
        for (Value& r : ranges) r = substitute(r, names, values);
    }
    // the ranges must not read what s changes (a loop's head: ranges valid
    // at every iteration), else anything may be read
    void invariant(const EffectSummary& s, const alg::Facts* floors = nullptr) {
        before(s, floors, "a loop changes what a range reads");
    }
    // what a write of w leaves to be read from before it
    void overwrite(Value w, const alg::Facts* floors = nullptr) {
        if (all) return;
        const alg::Facts* f = alg::floors_on(floors) ? floors : nullptr;
        std::vector<Value> next;
        for (Value r : ranges) {
            if (!may_overlap(w, r, f)) {
                next.push_back(r);
                continue;
            }
            for (Value s : mem::survivors(r, w, f)) next.push_back(s);
        }
        ranges.swap(next);
    }
};

class QuickWalk {
public:
    // where msize is read: msize is at least `msize_lo` bytes everywhere in
    // the trace (what the entry lines wrote) - a write within it doesn't
    // move msize; floors: those before each line (FloorsAt)
    QuickWalk(u64 msize_lo, const FloorsAt& floors) : msize_lo_(msize_lo), floors_(floors) {}

    Value walk(Value trace, QuickLive& live, u64 ctx = 0) {
        if (!trace.is_list()) return trace;
        check_stack();
        const u32 n = trace.size();
        const usize mark = loops_.size();
        for (u32 i = 0; i < n; ++i) {
            Value l = trace[i];
            if (l.is(Op::LABEL, 2)) {
                // at the loop's head (any iteration): what follows the trace
                // reads, and what the lines after the label read - when none
                // of those ranges reads what the loop changes
                EffectSummary region;
                for (u32 j = i + 1; j < n; ++j) region = combine(region, summary(trace[j]), true);
                QuickLive head = live;
                add_reads(region, head);
                SmallVec<Value, 8> own{l[0]};
                if (jumps_out(trace, i + 1, own)) around(head);
                head.invariant(region);
                loops_.push_back({l[0], std::move(head), QuickLive{}});
            }
        }
        SmallVec<Value, 32> out;
        for (u32 i = 0; i < n; ++i) out.push_back(Value());
        bool changed = false;
        for (u32 i = n; i-- > 0;) {
            poll();
            Value l = trace[i];
            Value r = line(l, live, floors_.at(trace, i, ctx), trace, i, ctx);
            if (r != l) changed = true;
            out[i] = r;
        }
        loops_.resize(mark);
        if (!changed) return trace;
        SmallVec<Value, 32> lines;
        for (u32 i = 0; i < n; ++i)
            if (!out[i].nil()) lines.push_back(out[i]);
        return mk_trace(lines.span());
    }

private:
    struct Loop {
        Value id;
        QuickLive head;
        QuickLive after;  // (a WHILE's: what follows it reads - where a BREAK goes)
    };

    // (r8) A loop whose body is one write of memory and its CONTINUE - a
    // copy in words: `mem[q + idx] = mem[p + idx]` - reads its own writes
    // where source and destination overlap (the last word read past the
    // source's end: bytes the first iteration wrote), which keeps the write
    // by the line-by-line rule even when nothing else ever reads it. But
    // what its write reads only makes what it writes: when no read after
    // the loop (live: what follows it reads, none of them made of what the
    // loop sets) may see any iteration's write (its range with the loop's
    // variables as they are: any value), and the loop's condition, its
    // variables' steps and the write's own place read no memory, the write
    // is read by nothing - the body without it (the loop then only moves
    // its variables: loops_to_setmems drops it where its induction proves it
    // ends). NIL: not such a loop, or its write may be read. (fl: the floors
    // before the loop.)
    static Value unread_copy(Value l, const QuickLive& live, const alg::Facts* fl) {
        if (run_flags().msize || live.all || live.msize) return Value();
        const Value body = l[1];
        if (!body.is_list() || body.size() != 2 || !body[0].is(Op::SETMEM, 2) || !body[1].is(Op::CONTINUE, 2) ||
            body[1][0] != l[2])
            return Value();
        const Value w = body[0][0];
        if (!w.is(Op::RANGE, 2)) return Value();
        const u8 mem = F_MEM | F_MSIZE;
        if (w.has_flags(mem) || l[0].has_flags(mem) || l[3].has_flags(mem) || body[1][1].has_flags(mem)) return Value();
        const loops::LoopSummary& ls = loops::summary(l);
        for (Value r : live.ranges) {
            if (r.has_flags(F_MEM | F_MSIZE)) return Value();
            const EffectSummary& rs = summary(r);
            if (!(rs.reads & S_VARS) || ls.written.nil()) continue;
            if ((rs.reads_any & S_VARS) || rs.var_reads.nil()) return Value();
            for (Value n : ls.written.args())
                for (Value x : rs.var_reads.args())
                    if (x == n) return Value();
        }
        const alg::Facts fh = fl ? floor_loop_inside(*fl, l, true) : alg::Facts{};
        if (live.read(w, &fh)) return Value();
        const Value rest[1] = {body[1]};
        return mk_trace(std::span<const Value>(rest));
    }
    static void add_reads(const EffectSummary& s, QuickLive& live) {
        if ((s.reads | s.reads_any) & S_MSIZE) live.msize = true;
        if (!(s.reads & S_MEM)) return;
        if (s.reads_any & S_MEM) {
            live.everything("a line reads anywhere", Value(), Value());
            return;
        }
        if (!s.mem_reads.nil())
            for (Value r : s.mem_reads.args()) live.add(r);
    }
    // what the loops around read at their heads, and what follows them
    void around(QuickLive& live) const {
        for (const Loop& k : loops_) {
            live.unite(k.head);
            live.unite(k.after);
        }
        if (loops_.empty()) {  // (a loop this walk doesn't know)
            live.everything("a jump out of the known loops", Value(), Value());
            live.msize = true;
        }
    }
    const QuickLive* loop_head(Value id) const {
        for (usize k = loops_.size(); k-- > 0;)
            if (loops_[k].id == id) return &loops_[k].head;
        return nullptr;
    }
    const QuickLive* loop_after(Value id) const {
        for (usize k = loops_.size(); k-- > 0;)
            if (loops_[k].id == id) return &loops_[k].after;
        return nullptr;
    }

    // (fl: the floors before the line, nullptr when none are known; the
    // line is line i of the list t, at context ctx - FloorsAt's)
    Value line(Value l, QuickLive& live, const alg::Facts* fl, Value t, u32 i, u64 ctx) {
        if (!l.is_expr()) return l;
        switch (l.op()) {
            case Op::SETMEM: {
                Value w = l[0];
                if (!w.is(Op::RANGE, 2)) {
                    add_reads(summary(l), live);
                    return l;
                }
                // no read sees it (where msize is read: nor msize, or it
                // doesn't move it)
                if (!live.read(w, fl) && (!run_flags().msize || !live.msize || within_lo(w))) return Value();
                // (r6 49: decided again with the word's floor made of the
                // name it is that plus a constant: ensdom122's resolver
                // calls' data at `_58 + 96` on, past `mem[64] = mem[64] +
                // 96`, apart from the log's buffer word past the pointer)
                if (const alg::Facts* alt = floors_.alt_at(t, i, ctx))
                    if (!live.read(w, alt) && (!run_flags().msize || !live.msize || within_lo(w))) return Value();
                if (mem::why_on()) report(w, live, fl);
                live.before(l, fl);
                live.overwrite(w, fl);
                // what it reads: its range's and its value's
                add_reads(summary(l), live);
                return l;
            }
            case Op::IF:
            case Op::MERGED_IF: {
                QuickLive lt = live, le = live;
                Value then = walk(l[1], lt, FloorsAt::sub(t, i, ctx, 1));
                Value e = walk(l[2], le, FloorsAt::sub(t, i, ctx, 2));
                live = lt;
                live.unite(le);
                add_reads(summary(l[0]), live);
                Value r = mk_like(l, std::span<const Value>({l[0], then, e}));
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::WHILE: {
                // (r8) a copy nothing reads: gone (unread_copy)
                if (const Value b = unread_copy(l, live, fl); !b.nil()) {
                    const Value l2 = mk(Op::WHILE, l[0], b, l[2], l[3]);
                    cx().pcs.inherit(l2, l);
                    l = l2;
                }
                // at its head (any iteration): what follows it reads and what
                // it reads anywhere, when none of those ranges reads what the
                // loop changes (decided with the floors no iteration changes)
                const EffectSummary& ls = summary(l);
                QuickLive head = live;
                add_reads(ls, head);
                // (r12: and, where a line of it goes on at a loop around it,
                // what that one's next iteration reads: a word an inner loop
                // writes, then `continue` of the outer)
                if (loops::summary(l).continues_outer) around(head);
                const alg::Facts fh = fl ? floor_loop_inside(*fl, l, true) : alg::Facts{};
                head.invariant(ls, &fh);
                loops_.push_back({l[2], head, live});
                QuickLive in_body = live;
                Value body = walk(l[1], in_body, FloorsAt::sub(t, i, ctx, 1));
                loops_.pop_back();
                live = head;
                live.unite(in_body);
                // before its setvars (the first iteration's values)
                {
                    SmallVec<Value, 8> names, values;
                    setvars_of(l[3], names, values);
                    live.assign(names, values);
                }
                add_reads(summary(l[3]), live);
                Value r = body == l[1] ? l : mk(Op::WHILE, l[0], body, l[2], l[3]);
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::CONTINUE:
            case Op::GOTO: {
                const QuickLive* head = loop_head(l[0]);
                if (head) {
                    live = *head;
                } else {
                    live = QuickLive{};
                    live.everything("a jump out of the known loops", l, Value());
                    live.msize = true;
                }
                live.before(l);
                add_reads(summary(l), live);
                return l;
            }
            case Op::BREAK: {
                // the loop is left for what follows its WHILE (review 2026-11-02,
                // 10-simplify1 F1: C_ENDS emptied the live set, dropping a write
                // before the BREAK that is read after the loop)
                if (const QuickLive* after = loop_after(l[0])) {
                    live = *after;
                } else {
                    live = QuickLive{};
                    live.everything("a jump out of the known loops", l, Value());
                    live.msize = true;
                }
                return l;
            }
            case Op::LABEL: {
                if (const QuickLive* head = loop_head(l[0])) live.unite(*head);
                live.before(l);
                add_reads(summary(l), live);
                return l;
            }
            case Op::LOOP_PATH: {
                live.everything("what runs next isn't known", l, Value());
                live.msize = true;
                return l;
            }
            default: break;
        }
        const EffectSummary& s = summary(l);
        if (s.control & C_UNDEFINED) {
            live = QuickLive{};
            live.everything("what runs next isn't known", l, Value());
            live.msize = true;
            return l;
        }
        if (s.control & C_ENDS) live = QuickLive{};
        // (a LEAVE: the caller goes on, and may read msize)
        if (s.control & C_LEAVES) live.msize = true;
        {
            const alg::Facts through = fl ? floors_through(*fl, l) : alg::Facts{};
            live.before(l, &through);
        }
        add_reads(s, live);
        if (live.all && live.why_line.nil()) live.why_line = l;
        return l;
    }

    // (why.hpp) a write of w kept: the range that reads it, or what made
    // everything live
    static void report(Value w, const QuickLive& live, const alg::Facts* fl) {
        if (live.all) {
            mem::why_write(live.why, w, live.why_line, live.why_range);
            return;
        }
        for (Value r : live.ranges)
            if (QuickLive::may_overlap(w, r, fl)) {
                mem::why_write("read", w, Value(), r);
                return;
            }
        mem::why_write("msize", w, Value(), Value());
    }

    // w (a RANGE) ends within the memory that's there anyway
    bool within_lo(Value w) const {
        if (!w[0].is_small() || !w[1].is_small()) return false;
        const i64 p = w[0].small_val(), n = w[1].small_val();
        if (p < 0 || n < 0 || p > (i64(1) << 40) || n > (i64(1) << 40)) return false;
        return u64(p + n) <= msize_lo_;
    }

    std::vector<Loop> loops_;
    u64 msize_lo_ = 0;
    const FloorsAt& floors_;
};

// ---- the exact walk -------------------------------------------------------------------------------

// (a trace's lines, those of its nested lists with them)
u64 lines_of(Value t) {
    if (!t.is_list()) return 0;
    check_stack();
    u64 n = t.size();
    for (Value l : t.args())
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3))
            n += lines_of(l[1]) + lines_of(l[2]);
        else if (l.is(Op::WHILE, 4))
            n += lines_of(l[1]);
        else if (l.is(Op::LOOP_PATH))
            n += lines_of(l[0]);
    return n;
}

class ExactWalk {
public:
    // where msize is read: msize is at least `msize_lo` bytes everywhere in
    // the trace (what the entry lines wrote) - a write within it doesn't
    // move msize; floors: those before each line (FloorsAt); lines: how many
    // it may walk (budget)
    // (keep: no write dropped - what the trace as it is may read; only: of
    // these ranges, at constant places, all of them where there are none)
    ExactWalk(u64 msize_lo, const FloorsAt& floors, i64 lines, bool keep = false, std::span<const Value> only = {})
        : msize_lo_(msize_lo), floors_(floors), left_(lines), keep_(keep), only_(only) {}

    // The lines walked for a trace, at most (the loops' bodies walked again
    // counted): past them a loop's head is what its lines read, one walk each.
    static i64 budget(Value trace) { return i64(kWalks * lines_of(trace) + kLines); }

    Value walk(Value trace, LiveMemory& live, u64 ctx = 0) {
        if (!trace.is_list()) return trace;
        check_stack();
        const u32 n = trace.size();
        left_ -= n;
        const usize mark = loops_.size();
        for (u32 i = 0; i < n; ++i)
            if (trace[i].is(Op::LABEL, 2)) loops_.push_back(Loop{trace[i][0], raw_head(trace, i, live), LiveMemory{}});
        SmallVec<Value, 32> out;
        for (u32 i = 0; i < n; ++i) out.push_back(Value());
        bool changed = false;
        for (u32 i = n; i-- > 0;) {
            poll();
            const Known known = floors_.known(trace, i, ctx);
            out[i] = line(trace[i], live, known, trace, i, ctx);
            changed |= out[i] != trace[i];
            live.fit(known.floors);
        }
        loops_.resize(mark);
        if (!changed) return trace;
        SmallVec<Value, 32> lines;
        for (u32 i = 0; i < n; ++i)
            if (!out[i].nil()) lines.push_back(out[i]);
        return mk_trace(lines.span());
    }

    // The writes that trace keeps and what for (why.hpp), after its walk: once
    // more, each loop from what that one found at its head - so one walk of
    // its lines, each write said once.
    void report_kept(Value trace) {
        says_ = true;
        left_ = budget(trace);
        LiveMemory live;
        (void)walk(trace, live);
    }

private:
    static constexpr u64 kWalks = 24, kLines = 4096;
    // the walks of one body before everything is live at its head
    static constexpr u32 kRounds = 10;
    // ... and before every variable is
    static constexpr u32 kNameRounds = 4;

    struct Loop {
        Value id;
        LiveMemory head;
        LiveMemory after;  // (a WHILE's: what follows it reads - where a BREAK goes)
    };
    const Loop* loop_of(Value id) const {
        for (usize k = loops_.size(); k-- > 0;)
            if (loops_[k].id == id) return &loops_[k];
        return nullptr;
    }

    // what the loops around read at their heads, and what follows them
    void around(LiveMemory& live) const {
        for (const Loop& k : loops_) {
            live.unite(k.head);
            live.unite(k.after);
        }
        if (loops_.empty()) {  // (a loop this walk doesn't know)
            live.everything("a jump out of the known loops", Value());
            live.msize = live.names.all = true;
        }
    }

    // ---- the variables read later (LiveNames) ----

    u32 number(Value name) {
        if (const u32* k = numbers_.find(name)) return *k;
        const u32 k = u32(numbers_.size());
        numbers_.put(name, k);
        return k;
    }
    // what v reads
    void read_names(Value v, LiveMemory& live) {
        const EffectSummary& s = summary(v);
        if (!(s.reads & S_VARS) || live.names.all) return;
        if ((s.reads_any & S_VARS) || s.var_reads.nil())
            live.names.all = true;
        else
            for (Value n : s.var_reads.args()) live.names.add(number(n));
    }
    // nothing after a line that sets x and does nothing else (s) reads x: the
    // line computes a value for no one. (What it reads may move msize: a use
    // where msize is read - names_.)
    bool for_no_one(Value x, const EffectSummary& s, const LiveMemory& live) {
        return names_ && !live.names.has(number(x)) && !s.control && !(s.writes & ~(S_VARS | S_MSIZE | S_GAS));
    }
    // What sv sets the loop's variables to, before its head or going back to
    // it, read; the variables set all at once. (Each counts as read, as in
    // cleanup_vars: a value a loop carries for no one stays in the text, and
    // with it what it is read from.)
    void set_names(Value sv, LiveMemory& live, const Known& known) {
        live.reads(sv, known, only_);
        if (!sv.is_list()) {
            read_names(sv, live);
            return;
        }
        for (Value x : sv.args())
            if (x.is(Op::SETVAR, 2)) live.names.remove(number(x[0]));
        for (Value x : sv.args()) read_names(x.is(Op::SETVAR, 2) ? x[1] : x, live);
    }

    // At the head of a raw loop (line i of t, a LABEL; its body the lines
    // after it), at any iteration: what follows the trace reads, and what the
    // lines after the label do, as bounds made of what none of them changes.
    LiveMemory raw_head(Value t, u32 i, const LiveMemory& live) const {
        EffectSummary region;
        LiveMemory in = live;
        for (u32 j = i + 1; j < t.size(); ++j) {
            region = combine(region, summary(t[j]), true);
            in.reads(t[j], Known{});
        }
        SmallVec<Value, 8> own{t[i][0]};
        if (jumps_out(t, i + 1, own)) around(in);
        LiveMemory head;
        head.msize = in.msize;
        head.names.all = true;
        for (const LiveRange& r : in.ranges()) head.add(raw_loop_bound(r, region, t[i]));
        return head;
    }

    // l, a WHILE, line i of t at context ctx; known: before it
    Value loop(Value l, LiveMemory& live, const Known& known, Value t, u32 i, u64 ctx) {
        const LoopHead at(l, known.floors);
        const u64 in = FloorsAt::sub(t, i, ctx, 1);
        const LiveMemory after = live;
        // (left at once: what follows it, where its test fails)
        LiveMemory head = after;
        head.forget_again();
        head.assume(l[0], false);
        head.reads(l[0], Known{&at.floors()}, only_);
        read_names(l[0], head);
        Value body = l[1];
        auto body_walk = [&] {
            loops_.push_back(Loop{l[2], head, after});
            LiveMemory first = after;  // (a body that ends without a CONTINUE leaves the loop)
            body = walk(l[1], first, in);
            loops_.pop_back();
            first.assume(l[0], true);
            return first;
        };
        if (left_ < 0) {
            // what its lines read anywhere, at any iteration, and what follows
            // it - left with its condition as it may be, by a BREAK too -, or
            // follows a jump to a loop around it
            LiveMemory out = after, lines, any;
            if (loops::summary(l).continues_outer) around(out);
            out.reads(l[0], Known{});
            lines.reads(l[1], Known{});
            any.msize = out.msize || lines.msize;
            any.names.all = true;
            for (const LiveRange& r : out.ranges()) any.add(at.bound(r));
            for (const LiveRange& r : lines.ranges()) any.add(at.bound_inside(r));
            any.fit(&at.floors());
            head = any;
            (void)body_walk();
        } else {
            // (where this loop was walked before - an outer loop's walks - it
            // starts from what it found then: less live after it, less live
            // in it)
            const Key3 key{t.raw(), i, ctx};
            if (const u32* k = heads_index_.find(key)) head.unite(heads_[*k - 1]);
            for (u32 round = 0;; ++round) {
                const LiveMemory first = body_walk();
                // (a variable more at each round, each set to the next: all)
                const bool names = head.names.unite(first.names);
                if (names && round >= kNameRounds) head.names.all = true;
                if (!grow(head, first, round, at) && !names) break;
                head.fit(&at.floors());
            }
            u32& k = heads_index_[key];
            if (!k) {
                heads_.emplace_back();
                k = u32(heads_.size());
            }
            heads_[k - 1] = head;
        }
        live = head;
        // before its setvars (the first iteration's values)
        live.before_setvars(l[3]);
        set_names(l[3], live, known);
        const Value r = body == l[1] ? l : mk(Op::WHILE, l[0], body, l[2], l[3]);
        cx().pcs.inherit(r, l);
        return r;
    }

    // what an iteration reads (first) added to what is live at the head;
    // false: it was there already
    static bool grow(LiveMemory& head, const LiveMemory& first, u32 round, const LoopHead& at) {
        const bool msize = first.msize && !head.msize;
        head.msize |= first.msize;
        std::vector<LiveRange> more;
        for (const LiveRange& r : first.ranges()) {
            bool there = false;
            for (const LiveRange& x : head.ranges())
                if (x.start == r.start) there = there || at.made(r, x) || covers(x, r, nullptr);
            for (const LiveRange& x : head.ranges()) {
                if (there) break;
                there = covers(x, r, &at.floors());
            }
            if (!there) more.push_back(r);
        }
        if (more.empty()) return msize;
        if (round >= kRounds) {
            head.everything("a loop's reads don't settle", at.line());
            return true;
        }
        for (LiveRange& r : more) {
            r.again = Value();  // (LiveMemory::forget_again)
            if (round == 0)
                head.add(r);
            else
                head.widen(r, at);
        }
        return true;
    }

    // (known: before the line; the line is line i of the list t, at context
    // ctx - FloorsAt's)
    Value line(Value l, LiveMemory& live, const Known& known, Value t, u32 i, u64 ctx) {
        if (!l.is_expr()) return l;
        switch (l.op()) {
            case Op::SETMEM: {
                const Value w = l[0];
                live.before(l, known);
                if (w.is(Op::RANGE, 2)) {
                    // no read sees it (where msize is read: nor msize, or it
                    // doesn't move it)
                    const bool met = live.meets(w, known);
                    if (!met && !keep_ && (!run_flags().msize || !live.msize || within_lo(w))) return Value();
                    if (says_) report(w, live, known);
                    if (met) live.overwrite(w);
                }
                // what it reads: its range's and its value's
                live.reads(l, known, only_);
                read_names(l, live);
                return l;
            }
            case Op::IF:
            case Op::MERGED_IF: {
                LiveMemory lt = live, le = live;
                const Value then = walk(l[1], lt, FloorsAt::sub(t, i, ctx, 1));
                const Value e = walk(l[2], le, FloorsAt::sub(t, i, ctx, 2));
                lt.assume(l[0], true);
                le.assume(l[0], false);
                live = lt;
                live.unite(le);
                live.reads(l[0], known, only_);
                read_names(l[0], live);
                const Value r = mk_like(l, std::span<const Value>({l[0], then, e}));
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::WHILE: return loop(l, live, known, t, i, ctx);
            case Op::CONTINUE:
            case Op::GOTO: {
                if (const Loop* k = loop_of(l[0]))
                    live = k->head;
                else
                    unknown(live, "a jump out of the known loops", l);
                live.before(l, known);
                set_names(l[1], live, known);
                return l;
            }
            case Op::BREAK: {
                // the loop is left for what follows its WHILE (review 2026-11-02,
                // 10-simplify1 F1: C_ENDS emptied the live set, dropping a write
                // before the BREAK that is read after the loop)
                if (const Loop* k = loop_of(l[0]))
                    live = k->after;
                else
                    unknown(live, "a jump out of the known loops", l);
                return l;
            }
            case Op::LABEL: {
                if (const Loop* k = loop_of(l[0])) live.unite(k->head);
                live.before(l, known);
                live.reads(l, known, only_);
                return l;
            }
            case Op::LOOP_PATH: unknown(live, "what runs next isn't known", l); return l;
            default: break;
        }
        const EffectSummary& s = summary(l);
        if (s.control & C_UNDEFINED) {
            unknown(live, "what runs next isn't known", l);
            return l;
        }
        if (s.control & C_ENDS) live = LiveMemory{};
        // (a LEAVE: the caller goes on, and may read msize)
        if (s.control & C_LEAVES) live.msize = true;
        live.before(l, known);
        if (l.is(Op::REQUIRE) || l.is(Op::ASSERT)) live.assume(l[0], true);
        if (l.is(Op::SETVAR, 2)) {
            if (for_no_one(l[0], s, live)) return l;
            live.names.remove(number(l[0]));
        }
        live.reads(l, known, only_);
        read_names(l, live);
        return l;
    }

    static void unknown(LiveMemory& live, const char* cause, Value line) {
        live = LiveMemory{};
        live.msize = live.names.all = true;
        live.everything(cause, line);
    }

    // (why.hpp) a write of w kept: the range that reads it, or that is a
    // bound of what is read, and what made it one
    static void report(Value w, LiveMemory& live, const Known& known) {
        const LiveRange* r = nullptr;
        if (!live.meets(w, known, &r)) {
            mem::why_write("msize", w, Value(), Value());
            return;
        }
        const Value range = r->len.nil() ? r->start : mem::make_range(r->start, r->len);
        mem::why_write(r->cause ? r->cause : "read", w, r->line, range);
    }

    // w (a RANGE) ends within the memory that's there anyway
    bool within_lo(Value w) const {
        if (!w[0].is_small() || !w[1].is_small()) return false;
        const i64 p = w[0].small_val(), n = w[1].small_val();
        if (p < 0 || n < 0 || p > (i64(1) << 40) || n > (i64(1) << 40)) return false;
        return u64(p + n) <= msize_lo_;
    }

    std::vector<Loop> loops_;
    u64 msize_lo_ = 0;
    const FloorsAt& floors_;
    i64 left_;  // lines to walk (kWalks)
    bool keep_ = false;
    bool says_ = false;  // (report_kept's walk)
    std::span<const Value> only_;
    // (a line that computes a value for no one reads nothing: not where every
    // line of the trace stays, nor where msize is read)
    const bool names_ = !keep_ && !run_flags().msize;
    Memo<Value, u32> numbers_;
    // what the walks before found at each loop's head, by its place
    Memo<Key3, u32> heads_index_;
    std::vector<LiveMemory> heads_;
};

}  // namespace

Value drop_dead_writes(Value trace, const alg::Facts& entry_floors, u64 msize_lo, i64 lines) {
    FloorsAt floors(run_flags().exact_writes);
    floors.walk(trace, entry_floors);
    if (!run_flags().exact_writes) {
        QuickWalk quick(msize_lo, floors);
        QuickLive live;
        return quick.walk(trace, live);
    }
    ExactWalk exact(msize_lo, floors, lines < 0 ? ExactWalk::budget(trace) : lines);
    LiveMemory live;
    const Value kept = exact.walk(trace, live);
    if (mem::why_on()) exact.report_kept(trace);
    return kept;
}

LiveMemory live_before(Value trace, const alg::Facts& entry_floors, std::span<const Value> only) {
    FloorsAt floors(true);
    floors.walk(trace, entry_floors);
    // (a number of bytes at a number of bytes: the same ones wherever asked)
    const bool placed = std::all_of(only.begin(), only.end(), [](Value w) { return w.is(Op::RANGE, 2) && w[0].is_small() && w[1].is_small(); });
    ExactWalk exact(0, floors, ExactWalk::budget(trace), true, placed ? only : std::span<const Value>{});
    LiveMemory live;
    (void)exact.walk(trace, live);
    return live;
}

}  // namespace pan::simplify
