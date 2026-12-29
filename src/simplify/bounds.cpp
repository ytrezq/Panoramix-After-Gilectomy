// (r12) The least values of a function (bounds.hpp; docs/alloc-floor.md, "The
// least values of a function").
//
// What is proven, for a trace: a number (Bound: a constant and positive
// multiples of words nothing changes) under every value each variable is
// given anywhere, and under what the word at each place the trace reads
// holds at every point a read of it is. The proof is an induction on the
// steps of a run. Suppose every variable set so far was given at least its
// Bound, and every word of memory holds at least what the walk's state says
// at the point the run is at. The next step
//  - gives a variable a value: a sum of words each at least what is supposed
//    of it, so at least the sum of those (least) - and the variable's Bound
//    is at most that (assign lowers it until it is);
//  - writes memory: the range written is apart from a word - it starts at or
//    past the word's end, its start being at least a sum that is at least that
//    end (covers), or ends at or before the word's start, that start being at
//    least where it ends at most, or the memory model says so whatever the
//    words are (mem::overlaps without facts) - and the word keeps what it holds; or it
//    is that very word, which holds at least what is supposed of the value;
//    or it isn't told apart, and nothing is supposed of the word any more;
//  - gets where paths meet: the state is what both had (meet); a loop's head:
//    what the state before it and at every CONTINUE of it have.
// So the suppositions hold at the next step. The walk (one per round) checks
// exactly that, every line of the trace, from suppositions that start too high
// and are only lowered - a loop's body again until it lowers none -; the round
// that lowers none, each line walked once, is the proof.
// Nothing is supposed of a compiler: a word is no pointer here, it is a word
// written with values that are at least something.
//
// A variable a run sets once at most - on one line, or one on each branch of
// an if, in no loop - is a word nothing changes too, from where it is set: a
// pointer the function took, `_12 = mem[64]`. The places relative to it are
// those of the fields of what it points to: `mem[_12 + 64] = _15`, a pointer
// there, at least `_12 + 256` where that was allocated after - and past the
// field itself, which the writes through `mem[_12 + 64] + 32 * i + 32` leave
// as it is. A Bound that has more of such a variable than what it is compared
// with, or meets, has the variable's own Bound in its place (expanded), the
// one set last first: a sum of those set before it.
//
// So is a variable that a loop's body sets once at most at each of its turns,
// `_38 = mem[64]` where each turn takes an object, until that turn ends: every
// read of it is past the line that sets it, in the same turn (settled), so that
// wherever two such variables are read they are of one turn. What is said by
// them - of a field, `mem[_38 + 448]`, of a variable set after - is said within
// the turn; at its end, on the way back to the head or out of the loop, the
// words at their places are forgotten (at the next turn the same text is
// another word), and they are what they are at least in what stays (scoped).
//
// A word of the contract's state is one word too, wherever it is read, when no
// line of the trace may change it: every store is of another place, no call
// may come back to the contract (a STATICCALL doesn't) - the length of an array
// in storage, which the function's copies of it in memory are as long as.
//
// The premise is the memory model's, where a sum is read as the integer it
// is (alg::Top::Memory): the words an address is made of are below 2^64 but
// those the contract is given unchecked (alg::unchecked: a sum with one of
// them says nothing here), so their sums don't wrap. And a value no address
// can be - a constant past 2^48, a selector or a hash's word written at 64 -
// says nothing either.
#include "simplify/array_fills.hpp"
#include "simplify/bounds.hpp"

#include <algorithm>
#include <deque>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>


#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"

namespace pan::simplify {

namespace {

constexpr i64 kMaxConst = i64(1) << 48;  // (past what an address can be: nothing said)
constexpr i64 kMaxCoeff = i64(1) << 20;
constexpr usize kMaxTerms = 24;   // (of a Bound: the others left out - it says less)
constexpr usize kMaxWords = 192;  // (of memory, tracked)
constexpr u32 kMaxRounds = 16;    // (no round without a change by then: nothing is proven)
constexpr u32 kWiden = 6;         // (from this round, this turn of a loop on what goes down goes to nothing)
constexpr u32 kMaxTurns = 64;     // (of a loop, walked again until nothing changes: as kMaxRounds)
constexpr u32 kMaxHops = 48;      // (variables in a row put as their Bounds, in one comparison)

struct Term {
    Value atom;  // a word nothing changes, below 2^64 where it is in an address
    i64 k;       // >= 1
    bool operator==(const Term&) const = default;
};

// at least c + sum(k * atom); not set: nothing has been given yet (the walk's
// supposition before it sees a value: anything holds of no value)
struct Bound {
    bool set = false;
    bool exact = false;  // the word is that sum (mod 2^256), not only at least it
    i64 c = 0;
    SmallVec<Term, 3> terms;

    static Bound none() {
        Bound b;
        b.set = true;
        return b;
    }
    // (the sum of nothing yet)
    static Bound zero() {
        Bound b = none();
        b.exact = true;
        return b;
    }
    bool trivial() const noexcept { return set && !exact && c == 0 && terms.empty(); }
    i64 of(Value atom) const noexcept {
        for (const Term& t : terms)
            if (t.atom == atom) return t.k;
        return 0;
    }
    void add(Value atom, i64 k) {
        for (Term& t : terms)
            if (t.atom == atom) {
                exact = exact && t.k + k <= kMaxCoeff;
                t.k = std::min(kMaxCoeff, t.k + k);
                return;
            }
        exact = exact && k <= kMaxCoeff && terms.size() < kMaxTerms;
        if (terms.size() < kMaxTerms) terms.push_back(Term{atom, std::min(kMaxCoeff, k)});
    }
    void add_scaled(const Bound& b, i64 k) {
        c += b.c > 0 && k > kMaxConst / b.c ? kMaxConst : b.c * k;
        exact = exact && b.exact && c < kMaxConst;
        c = std::min(kMaxConst, c);
        for (const Term& t : b.terms) add(t.atom, t.k * k);
    }
    void drop(Value atom, i64 k) {
        for (usize i = 0; i < terms.size(); ++i)
            if (terms[i].atom == atom) {
                if ((terms[i].k -= k) <= 0) {
                    terms[i] = terms.back();
                    terms.pop_back();
                }
                return;
            }
    }
    // (this >= b for every value of the words they are made of)
    bool covers(const Bound& b) const noexcept {
        if (c < b.c) return false;
        for (const Term& t : b.terms)
            if (of(t.atom) < t.k) return false;
        return true;
    }
    bool operator==(const Bound& o) const noexcept { return exact == o.exact && same_sum(o); }
    bool same_sum(const Bound& o) const noexcept {
        if (set != o.set || c != o.c || terms.size() != o.terms.size()) return false;
        for (const Term& t : terms)
            if (o.of(t.atom) != t.k) return false;
        return true;
    }
};

class LeastValues {
public:
    LeastValues(Value trace, Value entry) : trace_(trace), entry_(entry), exact_(alg::exact_memory()) {}

    std::vector<LeastValue> run() {
        std::vector<LeastValue> out;
        collect(entry_, false);
        collect(trace_, false);
        sets_once();
        turns();
        followed();
        if (vars_.empty() && words_.empty()) return out;
        bool proven = false;
        for (u32 round = 0; round < kMaxRounds && !proven && !gave_up_; ++round) {
            changed_ = false;
            widen_ = round >= kWiden;
            loop_no_ = 0;
            loops_.clear();
            for (Loose& l : loose_) l.read = Bound{};
            for (Word& w : words_) {
                w.read = Bound{};
                w.start = Bound::none();
                w.dead = !exactly(w.range[0], w.start);
                w.end = w.start;
                w.end.c += 32;
            }
            placed_for_ = 0;
            State s;
            here(s);
            (void)walk(entry_, s);
            for (Word& w : words_) {
                w.entry = w.read;
                w.read = w.all = Bound{};
            }
            for (Loose& l : loose_) {
                l.entry = l.read;
                l.read = Bound{};
            }
            tests_.clear();
            started_ = true;
            here(s);
            (void)walk(trace_, s);
            started_ = false;
            proven = !changed_ && !gave_up_;
        }
        if (!proven) return out;
        const auto say = [&](Value key, const Bound& near, u32 scope) {
            if (!near.set) return;
            const Bound b = flat(near);
            const auto least = [](const Bound& x) { return x.c == 0 && x.terms.empty() ? Value() : value_of(x); };
            const LeastValue v{key, least(b), least(near), near.exact ? value_of(near) : Value(), scope != 0};
            if (!v.near.nil() || !v.exact.nil()) out.push_back(v);
        };
        // (the variables in the order they are set)
        std::vector<const Var*> order;
        for (const Var& v : vars_)
            if (!v.other && alg::var_floor_key(v.name)) order.push_back(&v);
        std::sort(order.begin(), order.end(), [](const Var* a, const Var* b) { return a->at < b->at; });
        for (const Var* v : order) say(v->name, v->least, v->scope);
        for (const Word& w : words_) {
            // (a word at a constant place: what it holds at every point of
            // the trace, not only where a line reads it - a walk may read it
            // anywhere: the free word past a join, MemState::meet)
            // (and what the entry lines read of it: the passes walk them too)
            if (!w.dead) say(w.key, meet(w.constant ? w.all : w.read, w.entry), w.scope);
        }
        for (const Loose& l : loose_) say(l.key, meet(l.read, l.entry), l.scope);
        return out;
    }

private:
    // what a word is known to hold at least, by its place in words_ (those
    // nothing is known of aren't there), in order
    struct Held {
        u32 word;
        Bound least;
        bool operator==(const Held& o) const noexcept { return word == o.word && least == o.least; }
    };
    // (one list for the paths that part from where it was made, until one of
    // them changes its own)
    class State {
    public:
        std::span<const Held> all() const noexcept { return p_ ? std::span<const Held>(*p_) : std::span<const Held>{}; }
        std::vector<Held>& own() {
            if (!p_)
                p_ = std::make_shared<std::vector<Held>>();
            else if (p_.use_count() > 1)
                p_ = std::make_shared<std::vector<Held>>(*p_);
            return *p_;
        }
        void clear() noexcept { p_.reset(); }
        bool same(const State& o) const noexcept { return p_ == o.p_; }
        bool operator==(const State& o) const noexcept { return p_ == o.p_ || std::ranges::equal(all(), o.all()); }

    private:
        std::shared_ptr<std::vector<Held>> p_;
    };
    struct Var {
        Value name;
        Bound least{};
        Bound flat{};        // (the same down to the constants and the words given)
        bool other = false;  // (set by a line that isn't an assignment: any word)
        // (given a word the contract is given unchecked, or a sum with one:
        // a sum with it may wrap - alg::unchecked knows the variables of the
        // trace as the run got it, not those the passes made since)
        bool wide = false;
        bool once = false;  // (a run sets it once at most: a word nothing changes)
        // the loop (1 + its place in nest_; 0: the function) in one turn of which
        // it is set, and read after that alone: what is said of it is by the
        // variables of that turn too. turn: that turn sets it once at most, a word
        // nothing changes until the turn ends
        u32 scope = 0;
        bool turn = false;
        bool seen = false, loops = false, unsettled = false;  // (turns')
        u32 at = 0;         // (1 + its place among the variables, in the order of the lines)
        bool followed = false;  // (a place of the trace comes from it)
    };
    struct Word {
        Value key, range;  // MEM(RANGE(P, 32)), RANGE(P, 32)
        bool constant = false;
        bool dead = false;  // (P isn't told exactly: nothing is said of it)
        u32 scope = 0;      // (the innermost loop of whose turn P is: Var::scope)
        Bound start{};      // P
        Bound at{};         // (P by no variable told exactly by others: canon)
        Bound end{};        // P + 32
        Bound read{};       // at least this at every read of the round's walk
        Bound all{};        // at least this at every point of it
        Bound entry{};      // at least this at every read of the entry lines
    };
    // the read of a word at a place told by memory, or by an index: what it is
    // at least at each of the points that read it
    struct Loose {
        Value key;
        u32 scope = 0;
        Bound read{};
        Bound entry{};  // (in the entry lines)
    };
    struct Loop {
        Value id;
        u32 at;  // (1 + its place in nest_)
        State cont, brk;
        bool any_cont = false, any_brk = false;
    };
    // an array a loop fills: where its elements are, told exactly
    struct Array {
        Value range;  // RANGE(the first's place, 32 * count)
        Value count;
        Value write;  // the line of the loop's body that writes one at each turn
        Bound start{}, end{};
        u32 scope = 0;
    };
    // (a State's word: an array of arrays_, being filled, filled)
    static constexpr u32 kFilling = u32(1) << 30, kFilled = u32(1) << 31, kArray = kFilling - 1;
    static constexpr u32 kLoose = u32(1) << 31;  // (reads_: a place in loose_)
    static constexpr u32 kState = S_STORAGE | S_TRANSIENT | S_ACCOUNT;
    static constexpr usize kMaxTests = 64;
    static constexpr usize kMaxLoose = 256;
    // a word as the sum it is, c + sum(k * term), or not (ok): asked once
    struct Sum {
        bool ok = false;
        i64 c = 0;
        std::vector<Term> terms;
    };

    // ---- what there is to prove ----

    // the assignments, the words written and the places of the ranges of the
    // trace; how often a run sets a variable, makes a call
    void collect(Value v, bool in_loop) {
        if (v.is_list()) {
            check_stack();
            for (Value l : v.args()) {
                poll();
                // (the lines after a raw loop's head may run again)
                if (l.is(Op::LABEL)) in_loop = true;
                collect_line(l, in_loop);
            }
        }
    }
    void collect_line(Value l, bool in_loop) {
        if (!l.is_expr()) return;
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF:
                places(l[0]);
                if (l[0].has_flags(F_MEM)) conditions_.push_back(l[0]);
                collect(l[1], in_loop);
                collect(l[2], in_loop);
                return;
            case Op::WHILE: {
                places(l[0]);
                sets(l[3], true);
                if (!fills_at_.contains(l)) {
                    fills_at_.put(l, u32(arrays_.size()));
                    for (const ArrayFill& f : array_fills(l))
                        if (arrays_.size() < kFilling) {
                            arrays_.push_back(Array{mem::make_range(f.start, alg::mul(Value::small(32), f.count)), f.count, f.write, {}, {}});
                            starts_of_.push_back(f.start);
                        }
                    fills_n_.put(l, u32(arrays_.size()) - *fills_at_.find(l));
                }
                collect(l[1], true);
                return;
            }
            case Op::LOOP_PATH: collect(l[0], true); return;
            case Op::SETVAR: set(l, in_loop); return;
            case Op::CONTINUE:
            case Op::GOTO:
            case Op::LABEL:
                if (l.size() > 1) sets(l[1], true);
                return;
            default: break;
        }
        places(l);
        if (l.is(Op::SETMEM, 2))
            if (const Value x = word_of(l[1]); !x.nil()) {
                std::vector<Value>& xs = list_of(written_, l[0]);
                if (xs.empty()) at_.push_back(l[0]);
                xs.push_back(x);
            }
        const EffectSummary& e = summary(l);
        if ((e.writes & kState) && stores_.add(l)) writers_.push_back(l);
        if ((e.writes & S_VARS) && !e.var_writes.nil())
            for (Value n : e.var_writes.args()) {
                Var& v = variable(n);
                v.other = true;
                v.once = false;
            }
        if ((e.writes & S_CALLRES) && !e.call_writes.nil())
            for (Value id : e.call_writes.args()) {
                u32& n = calls_[id];
                n = in_loop ? kMany : std::min(kMany, n + 1);
            }
    }
    void set(Value s, bool again) {
        if (!s.is(Op::SETVAR, 2)) return;
        places(s[1]);
        if (Var& v = variable(s[0]); !v.at) v.at = ++order_;
        list_of(given_, s[0]).push_back(s[1]);
        u32& n = times_[s[0]];
        n = again ? kMany : std::min(kMany, n + 1);
    }
    void sets(Value list, bool again) {
        if (!list.is_list()) return;
        for (Value x : list.args()) set(x, again);
    }
    Var& variable(Value n) {
        bool ins = false;
        u32& k = slot_.slot(n, &ins);
        if (ins) {
            vars_.push_back(Var{n, {}});
            k = u32(vars_.size());
        }
        return vars_[k - 1];
    }
    // the ranges of e, at any depth
    void places(Value e) {
        if (!(e.is_expr() || e.is_list()) || !seen_.add(e)) return;
        check_stack();
        if (e.is(Op::RANGE, 2) && !e[0].is_int()) starts_.push_back(e[0]);
        for (Value a : e.args()) places(a);
    }
    static std::vector<Value>& list_of(std::unordered_map<u64, std::vector<Value>>& m, Value k) { return m[k.raw()]; }

    // the variables a run sets, the calls it makes once at most: on one line
    // in no loop, or on several no path has two of
    void sets_once() {
        bool several = false;
        for (Var& v : vars_) {
            const u32* n = times_.find(v.name);
            v.once = n && *n == 1 && !v.other;
            several = several || (n && *n > 1 && *n < kMany && !v.other);
        }
        calls_.each([&](const Value&, const u32& n) { several = several || (n > 1 && n < kMany); });
        if (!several) return;
        std::unordered_map<u64, u32> n;
        const auto counted = [&](Value x) {
            const u32* k = times_.find(x);
            return k && *k > 1 && *k < kMany;
        };
        most(entry_, n, counted);
        most(trace_, n, counted);
        for (Var& v : vars_)
            if (const u32* t = times_.find(v.name); t && *t > 1 && *t < kMany && !v.other)
                if (const auto it = n.find(v.name.raw()); it != n.end()) v.once = it->second == 1;
        for (const auto& [x, k] : n)
            if (const u32* c = k == 1 ? calls_.find(Value::from_raw(x)) : nullptr; c && *c < kMany) calls_[Value::from_raw(x)] = 1;
    }
    // how often a path of t sets each of the variables counted, makes each call
    // made on several lines, none in a loop
    template <class F>
    void most(Value t, std::unordered_map<u64, u32>& n, const F& counted) {
        if (!t.is_list()) return;
        check_stack();
        for (Value l : t.args()) {
            poll();
            if (l.is(Op::SETVAR, 2)) {
                if (counted(l[0])) ++n[l[0].raw()];
            } else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                std::unordered_map<u64, u32> a, b;
                most(l[1], a, counted);
                most(l[2], b, counted);
                for (const auto& [x, k] : b) {
                    u32& m = a[x];
                    m = std::max(m, k);
                }
                for (const auto& [x, k] : a) n[x] += k;
            } else if (const EffectSummary& e = summary(l); (e.writes & S_CALLRES) && !e.call_writes.nil()) {
                for (Value id : e.call_writes.args())
                    if (const u32* k = calls_.find(id); k && *k > 1 && *k < kMany) ++n[id.raw()];
            }
        }
    }

    // ---- the variables of a loop's turn ----

    // loop a is b, or b is in it (0: the function, every loop is in it)
    bool encloses(u32 a, u32 b) const {
        while (b && b != a) b = nest_[b - 1].outer;
        return b == a;
    }
    // the innermost loop both are in
    u32 common(u32 a, u32 b) const {
        while (!encloses(a, b)) a = nest_[a - 1].outer;
        return a;
    }
    void turns() {
        nested(entry_, 0, false);
        nested(trace_, 0, false);
        if (nest_.empty()) return;
        // set by a turn once at most
        for (u32 k = 1; k <= nest_.size(); ++k) {
            std::unordered_map<u64, u32> n;
            most(nest_[k - 1].line[1], n, [&](Value x) {
                const u32* at = slot_.find(x);
                return at && !vars_[*at - 1].once && vars_[*at - 1].scope == k;
            });
            for (const auto& [x, c] : n)
                if (Var& v = vars_[*slot_.find(Value::from_raw(x)) - 1]; c == 1 && !v.other && !v.loops) v.turn = true;
        }
        std::unordered_set<u64> set;
        std::vector<u64> log;
        (void)settled(entry_, set, log);
        (void)settled(trace_, set, log);
        for (Var& v : vars_)
            if (v.unsettled || v.other || v.once) v.scope = 0, v.turn = false;
        for (Array& a : arrays_) a.scope = scope_of(a.range);
    }
    // the loops of t, which is in the loop `in`, and where each variable is set:
    // a loop's own variables, set where it starts and at each CONTINUE, in a turn
    // of the loop that one is in. (raw: among lines that a jump may run again -
    // past a LABEL)
    void nested(Value t, u32 in, bool raw) {
        if (!t.is_list()) return;
        check_stack();
        const auto set = [&](Value x, u32 at, bool own) {
            if (!x.is(Op::SETVAR, 2)) return;
            Var& v = variable(x[0]);
            v.scope = v.seen ? common(v.scope, at) : at;
            // (on lines of two loops, or by the loop itself: not once a turn)
            v.loops = v.loops || own || (v.seen && v.scope != at);
            v.seen = true;
            v.unsettled = v.unsettled || raw;
        };
        for (Value l : t.args()) {
            poll();
            if (l.is(Op::SETVAR, 2)) {
                set(l, in, false);
            } else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                nested(l[1], in, raw);
                nested(l[2], in, raw);
            } else if (l.is(Op::WHILE, 4)) {
                if (l[3].is_list())
                    for (Value x : l[3].args()) set(x, in, true);
                bool ins = false;
                u32& k = nest_at_.slot(l, &ins);
                // (the same loop at two places: each time its own turns - in the
                // loop both are in)
                if (ins) {
                    nest_.push_back(Nest{l, in});
                    k = u32(nest_.size());
                } else {
                    nest_[k - 1].outer = common(nest_[k - 1].outer, in);
                }
                nested(l[1], u32(k), false);
            } else if (l.is(Op::CONTINUE, 2) || l.is(Op::GOTO, 2) || l.is(Op::LABEL, 2)) {
                // (the loop gone on with: this one, or one it is in)
                u32 k = in;
                while (k && nest_[k - 1].line[2] != l[0]) k = nest_[k - 1].outer;
                if (l[1].is_list())
                    for (Value x : l[1].args()) {
                        set(x, k ? nest_[k - 1].outer : 0, true);
                        if (!k && x.is(Op::SETVAR, 2)) variable(x[0]).unsettled = true;
                    }
                raw = raw || l.is(Op::LABEL);
            } else if (l.is(Op::LABEL)) {
                raw = true;
            } else if (l.is(Op::LOOP_PATH)) {
                nested(l[0], in, true);
            }
        }
    }
    // Walks t with the variables set so far (set; log: in order): one read where
    // the path hasn't set it in this turn of the loop its scope is - before its
    // line, on the path of an if that doesn't have it, past the loop - is
    // unsettled. False: no path goes on.
    bool settled(Value t, std::unordered_set<u64>& set, std::vector<u64>& log) {
        if (!t.is_list()) return true;
        check_stack();
        const auto read = [&](Value e) {
            const EffectSummary& r = summary(e);
            if (!(r.reads & S_VARS)) return;
            if ((r.reads_any & S_VARS) || r.var_reads.nil()) {
                for (Var& v : vars_) v.unsettled = true;
                return;
            }
            for (Value n : r.var_reads.args())
                if (const u32* k = slot_.find(n); k && !set.contains(n.raw())) vars_[*k - 1].unsettled = true;
        };
        const auto add = [&](u64 x) {
            if (set.insert(x).second) log.push_back(x);
        };
        const auto back = [&](usize m) {
            std::vector<u64> r(log.begin() + isize(m), log.end());
            for (u64 x : r) set.erase(x);
            log.resize(m);
            return r;
        };
        const auto sets_of = [&](Value list) {
            if (!list.is_list()) return;
            for (Value x : list.args())
                if (x.is(Op::SETVAR, 2)) read(x[1]);
            for (Value x : list.args())
                if (x.is(Op::SETVAR, 2)) add(x[0].raw());
        };
        for (Value l : t.args()) {
            poll();
            if (!l.is_expr()) continue;
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                read(l[0]);
                const usize m = log.size();
                const bool a = settled(l[1], set, log);
                const std::vector<u64> in_a = back(m);
                const bool b = settled(l[2], set, log);
                if (!a && !b) return false;
                if (a && b) {
                    const std::vector<u64> in_b = back(m);
                    const std::unordered_set<u64> both(in_b.begin(), in_b.end());
                    for (u64 x : in_a)
                        if (both.contains(x)) add(x);
                } else if (a) {
                    (void)back(m);
                    for (u64 x : in_a) add(x);
                }
                continue;
            }
            if (l.is(Op::WHILE, 4)) {
                sets_of(l[3]);
                read(l[0]);
                const usize m = log.size();
                (void)settled(l[1], set, log);
                (void)back(m);
                continue;
            }
            if (l.is(Op::LOOP_PATH)) {
                const usize m = log.size();
                (void)settled(l[0], set, log);
                (void)back(m);
                continue;
            }
            if (l.is(Op::CONTINUE) || l.is(Op::GOTO) || l.is(Op::LABEL)) {
                if (l.size() > 1) sets_of(l[1]);
                if (!l.is(Op::LABEL)) return false;
                continue;
            }
            read(l);
            if (l.is(Op::SETVAR, 2)) add(l[0].raw());
            if (l.is(Op::BREAK) || ends(l)) return false;
        }
        return true;
    }
    // the innermost loop of whose turn a variable e reads is
    u32 scope_of(Value e) const {
        const EffectSummary& r = summary(e);
        u32 k = 0;
        if (!r.var_reads.nil())
            for (Value n : r.var_reads.args())
                if (const u32* at = slot_.find(n); at && encloses(k, vars_[*at - 1].scope)) k = vars_[*at - 1].scope;
        return k;
    }
    // b by no variable of a turn that ends before the loop `scope`'s does (0:
    // before the function): each of them as what it is at least
    Bound scoped(Bound b, u32 scope) const {
        for (u32 n = 0;; ++n) {
            Value x;
            u32 at = 0;
            for (const Term& t : b.terms) {
                const u32* k = t.atom.is_name() ? slot_.find(t.atom) : nullptr;
                if (k && vars_[*k - 1].turn && vars_[*k - 1].at > at && !encloses(vars_[*k - 1].scope, scope)) {
                    x = t.atom;
                    at = vars_[*k - 1].at;
                }
            }
            if (x.nil()) return b;
            if (n == kMaxHops) return flat(b);
            b = expanded(b, x, b.of(x));
            if (!b.set) return b;
        }
    }
    // what holds past a turn of the loop at (1 + its place in nest_)
    State past_turn(const State& s, u32 at) const {
        std::vector<Held> r;
        bool changed = false;
        for (const Held& h : s.all()) {
            const u32 scope = h.word & (kFilling | kFilled) ? arrays_[h.word & kArray].scope : words_[h.word].scope;
            Bound b = scope && encloses(at, scope) ? Bound::none() : scoped(h.least, nest_[at - 1].outer);
            changed = changed || !(b == h.least);
            if (!(b.set && b.trivial())) r.push_back(Held{h.word, std::move(b)});
        }
        if (!changed) return s;
        State out;
        if (!r.empty()) out.own() = std::move(r);
        return out;
    }

    // the variables and the words of memory a place of the trace comes from:
    // those its ranges start at, those the ones so far were given (a bound of
    // another serves no one)
    void followed() {
        std::vector<Value> todo = std::move(starts_);
        MemoSet<Value> seen;
        const auto word = [&](Value e) {
            if (e[0][1] != Value::small(32) || word_.contains(e) || loose_at_.contains(e)) return;
            const Value p = e[0][0];
            const bool constant = p.is_small() && p.small_val() >= 0 && p.small_val() < kMaxConst;
            if (!constant && !pending_place(p)) {
                // (at a place memory tells, or an index: what it reads)
                if (p.is_int() || loose_.size() >= kMaxLoose) return;
                loose_.push_back(Loose{e, scope_of(e)});
                loose_at_.put(e, u32(loose_.size()));
                todo.push_back(p);
                return;
            }
            if (words_.size() >= kMaxWords) return;
            if (constant) constants_.push_back(u32(words_.size()));
            words_.push_back(Word{e, e[0], constant});
            words_.back().scope = scope_of(e);
            word_.put(e, u32(words_.size()));
            if (const auto it = written_.find(e[0].raw()); it != written_.end())
                for (Value x : it->second) todo.push_back(x);
        };
        const Value free = mk(Op::MEM, mem::make_range(Value::small(64), Value::small(32)));
        if (written_.contains(free[0].raw())) word(free);
        const auto follow = [&] {
            while (!todo.empty()) {
                poll();
                const Value x = todo.back();
                todo.pop_back();
                if (x.is_int() || !seen.add(x)) continue;
                if (x.is_name()) {
                    if (const u32* k = slot_.find(x)) vars_[*k - 1].followed = true;
                    if (const auto it = given_.find(x.raw()); it != given_.end())
                        for (Value y : it->second) todo.push_back(y);
                    continue;
                }
                if (!x.is_expr()) continue;
                if (x.is(Op::MEM, 1)) {
                    if (x[0].is(Op::RANGE, 2)) word(x);
                    continue;
                }
                switch (x.op()) {
                    case Op::ADD:
                    case Op::MUL:
                    case Op::MASK_SHL:
                    case Op::MIN:
                    case Op::MAX:
                    case Op::SIZED:
                    case Op::DATA:
                        for (Value a : x.args()) todo.push_back(a);
                        break;
                    default: break;
                }
            }
        };
        follow();
        if (loose_.empty()) return;
        // (a place told by memory: the words that hold places, wherever they
        // are written; an array's element: the lengths its index is tested by)
        for (Value r : at_)
            if (r.is(Op::RANGE, 2) && r[1] == Value::small(32) && std::ranges::any_of(written_[r.raw()], [&](Value x) { return points(x); }))
                word(mk(Op::MEM, r));
        if (!arrays_.empty()) {
            for (const Array& a : arrays_) todo.push_back(a.range[0]);
            for (Value c : conditions_) memory_words(c, word);
        }
        follow();
    }
    // x may be a place: a sum with a variable a place comes from, or a number
    // past the first words
    bool points(Value x) {
        if (x.is_small()) return x.small_val() >= 96 && x.small_val() % 32 == 0;
        const Sum& l = sum(x);
        if (!l.ok) return false;
        for (const Term& t : l.terms)
            if (const u32* k = t.atom.is_name() ? slot_.find(t.atom) : nullptr; k && (vars_[*k - 1].once || vars_[*k - 1].turn)) return true;
        return false;
    }
    template <class F>
    static void memory_words(Value e, F&& word) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return;
        check_stack();
        if (e.is(Op::MEM, 1)) {
            if (e[0].is(Op::RANGE, 2)) word(e);
            return;
        }
        for (Value a : e.args()) memory_words(a, word);
    }
    // p is a sum with positive multiples of words nothing changes - of the
    // calldata and the context, variables a run sets once -, none of them
    // unchecked (calls' results: known to be made once only once the whole
    // trace is seen - left out)
    bool pending_place(Value p) {
        if (p.is_int() || p.has_flags(F_MEM | F_MSIZE)) return false;
        const Sum& l = sum(p);
        if (!l.ok || l.c < 0 || l.terms.empty() || l.terms.size() > kMaxTerms) return false;
        for (const Term& t : l.terms) {
            if (t.atom.is_name() && !t.atom.is_name(NameKind::PARAM)) {
                if (!once(t.atom) || alg::unchecked(t.atom)) return false;
                continue;
            }
            const EffectSummary& s = summary(t.atom);
            if (s.reads_any || (s.reads & ~(S_CALLDATA | S_CTX | kState)) || !state_kept(t.atom) || wide(t.atom)) return false;
        }
        return true;
    }
    // b plus the word e, told exactly: a constant and words nothing changes,
    // none of them wrapping the sum (by what the walks so far said of the
    // variables); false: it isn't
    bool exactly(Value e, Bound& b) {
        const Sum& l = sum(e);
        if (!l.ok || l.c < 0 || l.c + b.c >= kMaxConst) return false;
        for (const Term& t : l.terms) {
            const bool name = t.atom.is_name();
            if (wide(t.atom) || !(name ? set_at(t.atom) || t.atom.is_name(NameKind::PARAM) : fixed(t.atom))) return false;
            const Term m = name ? Term{t.atom, 1} : multiple(t.atom);
            const i64 k = b.of(m.atom);
            // (a term left out, a multiple cut would say less than there is)
            if ((k == 0 && b.terms.size() >= kMaxTerms) || k + m.k * t.k > kMaxCoeff) return false;
            b.add(m.atom, m.k * t.k);
        }
        b.c += l.c;
        return true;
    }

    // ---- the least of a word ----

    bool once(Value n) const {
        const u32* k = slot_.find(n);
        return k && (vars_[*k - 1].once || vars_[*k - 1].turn) && !vars_[*k - 1].other;
    }
    // x is the same word wherever it is evaluated: of the calldata, the
    // context, the results of calls the trace makes once, the state no line of
    // it changes
    bool fixed(Value x) {
        bool ins = false;
        bool& r = fixed_.slot(x, &ins);
        if (ins) r = fixed_of(x);
        return r;
    }
    bool fixed_of(Value x) {
        const EffectSummary& s = summary(x);
        if (s.writes || s.control || s.reads_any || (s.reads & ~(S_CALLDATA | S_CTX | S_CALLRES | kState)) || !state_kept(x)) return false;
        if (s.reads & S_CALLRES) {
            if (s.call_reads.nil()) return false;
            for (Value id : s.call_reads.args()) {
                const u32* n = calls_.find(id);
                if (!n || *n != 1) return false;
            }
        }
        return true;
    }
    // no line of the trace may change what x reads of the state: storage,
    // transient storage, accounts
    bool state_kept(Value x) {
        const EffectSummary& s = summary(x);
        if (!(s.reads & kState) || writers_.empty()) return true;
        bool ins = false;
        bool& r = kept_.slot(x, &ins);
        if (ins) {
            EffectSummary state;
            state.reads = s.reads & kState;
            state.reads_any = s.reads_any & kState;
            state.stor_reads = s.stor_reads;
            state.tr_reads = s.tr_reads;
            r = std::ranges::none_of(writers_, [&](Value l) { return changes(summary(l), state); });
        }
        return r;
    }
    // a sum with x may wrap: x is made of a word given unchecked, and no mask
    // keeps it small (`32 * uint32(cd[36])`)
    bool wide(Value x) {
        bool ins = false;
        u32& r = wide_of_.slot(x, &ins);  // (2 * the epoch it was asked in, 1 more: it is)
        if (ins || (!(r & 1) && r / 2 != wide_epoch_))
            r = 2 * wide_epoch_ + (alg::range_bits(x) > 64 && (alg::unchecked(x, exact_) || of_wide(x)) ? 1 : 0);
        return r & 1;
    }
    // - or of a variable given one (not where it only says the place of a word
    // read, nor in a small word: alg::small_word)
    bool of_wide(Value v) const {
        const auto is_wide = [&](Value n) {
            const u32* k = slot_.find(n);
            return k && (vars_[*k - 1].wide || vars_[*k - 1].other);
        };
        const EffectSummary& s = summary(v);
        bool any = (s.reads_any & S_VARS) != 0;
        if (!s.var_reads.nil())
            for (Value n : s.var_reads.args()) any = any || is_wide(n);
        if (!any) return false;
        MemoSet<Value> seen;
        SmallVec<Value, 16> todo{v};
        while (!todo.empty()) {
            const Value x = todo.back();
            todo.pop_back();
            if (!(x.is_name() || (x.is_expr() && x.has_flags(F_VAR))) || !seen.add(x) || alg::small_word(x)) continue;
            if (x.is_name()) {
                if (is_wide(x)) return true;
                continue;
            }
            switch (x.op()) {
                case Op::MEM:
                case Op::STORAGE:
                case Op::TLOAD:
                case Op::SHA3:
                case Op::CALLDATALOAD:
                case Op::CALLDATA_BYTES:
                case Op::RETURNDATA_BYTES:
                case Op::CODE_BYTES:
                case Op::EXTCODE_BYTES: continue;
                default: break;
            }
            for (Value a : x.args()) todo.push_back(a);
        }
        return false;
    }
    // e as a sum of positive multiples (a constant's part apart)
    const Sum& sum(Value e) {
        bool ins = false;
        u32& at = sum_of_.slot(e, &ins);
        if (!ins) return sums_[at];
        at = u32(sums_.size());
        Sum& r = sums_.emplace_back();
        const alg::Linear l = alg::linear(e);
        if (!l.constant.is_small() || l.constant.small_val() <= -kMaxConst || l.constant.small_val() >= kMaxConst) return r;
        for (const alg::LinTerm& t : l.terms)
            if (!t.coeff.is_small() || t.coeff.small_val() <= 0 || t.coeff.small_val() > kMaxCoeff) return r;
        r.ok = true;
        r.c = l.constant.small_val();
        for (const alg::LinTerm& t : l.terms) r.terms.push_back(Term{t.term, t.coeff.small_val()});
        return r;
    }
    // what the word e is at least, evaluated where the state is s
    Bound least(Value e, const State& s, u32 depth = 0) {
        if (e.is_small()) {
            Bound b = Bound::none();
            if (e.small_val() >= 0 && e.small_val() < kMaxConst) {
                b.c = e.small_val();
                b.exact = true;
            }
            return b;
        }
        if (e.nil() || e.is_int() || depth > 24 || mem::is_bytes(e)) {
            // (bytes read as a word: a read of memory)
            if (!e.is(Op::MEM, 1)) return Bound::none();
        }
        check_stack();
        const Sum& l = sum(e);
        if (!l.ok) return Bound::none();
        for (const Term& t : l.terms)
            if (wide(t.atom)) return Bound::none();
        // (the constant last: x - 32 where x is at least 128 is at least 96)
        Bound r = Bound::zero();
        bool unset = false;
        for (const Term& t : l.terms) {
            const Bound b = least_term(t.atom, s, depth);
            if (!b.set)
                unset = true;
            else
                r.add_scaled(b, t.k);
        }
        if (unset) return Bound{};
        // (what is taken from it: from what the variables are at least)
        for (u32 n = 0; r.c + l.c < 0 && n < kMaxHops; ++n) {
            const Value x = last_set(r, Bound::none());
            if (x.nil()) break;
            r = expanded(r, x, r.of(x));
            if (!r.set) return r;
        }
        r.c += l.c;
        if (r.c < 0) return Bound::none();
        return r;
    }
    // x as a multiple of the word it is made of: a field moved up by s bits,
    // none of them past the word's top, is 2^s times the field - an array's
    // length n and the bytes of its elements, `32 * (n & 7)`, one mask of n for
    // the algebra, are multiples of one word. A mask moved as far as the top
    // bit, `2 * ceil32(n)`, is 2 * ceil32(n), the words of an address being
    // below 2^64; the bound of a pointer moved by ceil32(n) on another path
    // shares it (meet)
    static Term multiple(Value x) {
        if (x.is(Op::MASK_SHL, 4) && x[0].is_small() && x[1].is_small() && x[2].is_small()) {
            const i64 size = x[0].small_val(), off = x[1].small_val(), shl = x[2].small_val(), end = size + off + shl;
            if (size > 0 && off >= 0 && shl > 0 && shl <= 16 && (end < 256 || (end == 256 && off <= 16)))
                return Term{alg::mask(end == 256 ? 256 - off : size, off, 0, x[3]), i64(1) << shl};
        }
        return Term{x, 1};
    }
    Bound least_term(Value x, const State& s, u32 depth) {
        if (x.is_name()) {
            const u32* k = slot_.find(x);
            if (!k || vars_[*k - 1].other) return x.is_name(NameKind::PARAM) ? atom(x) : Bound::none();
            if (once(x)) return atom(x);
            return vars_[*k - 1].least;  // (not set: no value given to it yet)
        }
        if (x.is(Op::MEM, 1)) {
            if (const u32* k = word_.find(x)) return held(s, *k - 1);
            return loose_at_.contains(x) ? at_loose(x, s, depth) : Bound::none();
        }
        if (x.is_expr() && x.has_flags(F_MEM)) {
            // (a length kept in memory, rounded: `ceil32(mem[_12])`)
            const Value y = with_told(x, s, depth);
            return y == x || y.has_flags(F_MEM) ? least_of(x, s, depth) : least(y, s, depth + 1);
        }
        return least_of(x, s, depth);
    }
    // e with the words of memory told exactly here in the place of its reads
    Value with_told(Value e, const State& s, u32 depth) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM) || depth > 24) return e;
        check_stack();
        if (e.is(Op::MEM, 1)) {
            const Bound b = least_term(e, s, depth + 1);
            return b.exact ? value_of(b) : e;
        }
        SmallVec<Value, 8> args;
        for (Value a : e.args()) args.push_back(with_told(a, s, depth + 1));
        if (std::equal(args.begin(), args.end(), e.args().begin())) return e;
        return e.is_list() ? mk_list(args.span()) : alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like_checked(e, args.span());
    }
    Bound least_of(Value x, const State& s, u32 depth) {
        if (fixed(x)) {
            const Term t = multiple(x);
            Bound b = Bound::zero();
            b.terms.push_back(t);
            return b;
        }
        if (!x.is_expr()) return Bound::none();
        switch (x.op()) {
            case Op::MASK_SHL: {
                // the low bits of a word cleared (a length rounded, a
                // pointer aligned), the word moved up: at least the word less
                // those bits - an address's word, below 2^64, has none past
                // what the mask keeps
                if (x.size() != 4 || !x[0].is_small() || !x[1].is_small() || !x[2].is_small()) return Bound::none();
                const i64 size = x[0].small_val(), off = x[1].small_val(), shl = x[2].small_val();
                if (off < 0 || off > 16 || shl < 0 || shl > 16 || size + off < 64) return Bound::none();
                Bound b = least(x[3], s, depth + 1);
                if (!b.set) return b;
                b.exact = false;
                const i64 low = (i64(1) << off) - 1;
                for (u32 n = 0; b.c < low && !b.terms.empty() && n < kMaxHops; ++n) {
                    const Value y = last_set(b, Bound::none());
                    if (y.nil()) break;
                    b = expanded(b, y, b.of(y));
                    if (!b.set) return b;
                }
                if (b.terms.empty())
                    b.c &= ~low;
                else if (b.c >= low)
                    b.c -= low;
                else
                    return Bound::none();
                Bound r = Bound::none();
                r.add_scaled(b, i64(1) << shl);
                return r;
            }
            case Op::MIN: {
                Bound r;
                for (Value a : x.args()) {
                    const Bound b = least(a, s, depth + 1);
                    if (!b.set) return b;
                    r = meet(r, b);
                }
                return r;
            }
            case Op::MAX: {
                Bound r;
                for (Value a : x.args()) {
                    const Bound b = least(a, s, depth + 1);
                    if (!b.set) return b;
                    if (!r.set || covers(b, r)) r = b;
                }
                r.exact = false;
                return r;
            }
            default: return Bound::none();
        }
    }
    static Bound atom(Value x) {
        Bound b = Bound::zero();
        b.terms.push_back(Term{x, 1});
        return b;
    }
    static Value value_of(const Bound& b) {
        SmallVec<Value, 8> sum{Value::small(b.c)};
        for (const Term& t : b.terms) sum.push_back(t.k == 1 ? t.atom : alg::mul(Value::small(t.k), t.atom));
        return alg::add(sum.span());
    }
    // the word a SETMEM of 32 bytes writes; NIL when it isn't one
    static Value word_of(Value v) {
        if (v.nil()) return v;
        if (v.is(Op::SIZED, 2) && v[0] == Value::small(32)) return v[1];
        if (mem::is_bytes(v)) {
            const auto w = mem::as_word(v);
            return w ? *w : Value();
        }
        return v;
    }

    // ---- the variables a run sets once, by what they are at least ----

    // the variable, set last among those b has more of than o; NIL: none
    Value last_set(const Bound& b, const Bound& o) const {
        Value x;
        u32 at = 0;
        for (const Term& t : b.terms)
            if (const u32 a = set_at(t.atom); a > at && t.k > o.of(t.atom)) {
                x = t.atom;
                at = a;
            }
        return x;
    }
    // (0: not one of them)
    u32 set_at(Value x) const {
        if (!x.is_name()) return 0;
        const u32* k = slot_.find(x);
        return k && (vars_[*k - 1].once || vars_[*k - 1].turn) ? vars_[*k - 1].at : 0;
    }
    // b with k of its variable x as what x is at least
    Bound expanded(Bound b, Value x, i64 k) const {
        const Bound& l = vars_[*slot_.find(x) - 1].least;
        if (!l.set) return l;  // (nothing given to it yet)
        b.drop(x, k);
        b.add_scaled(l, k);
        return b;
    }
    static bool any_set(const Bound& b, const LeastValues& l) {
        for (const Term& t : b.terms)
            if (l.set_at(t.atom)) return true;
        return false;
    }
    // b without variables: each as what it is at least, down to the constants
    // and the words given (not set: nothing given to one of them yet)
    Bound flat(Bound b) const {
        SmallVec<Term, 3> vars;
        for (const Term& t : b.terms)
            if (set_at(t.atom)) vars.push_back(t);
        for (const Term& t : vars) {
            const Bound& f = vars_[*slot_.find(t.atom) - 1].flat;
            if (!f.set) return f;
            b.drop(t.atom, t.k);
            b.add_scaled(f, t.k);
        }
        return b;
    }
    // one of b's variables is told exactly
    bool told(const Bound& b) const {
        for (const Term& t : b.terms)
            if (set_at(t.atom) && vars_[*slot_.find(t.atom) - 1].least.exact) return true;
        return false;
    }
    // a >= b, for every value of the words nothing changes
    bool covers(Bound a, Bound b) const {
        if (a.covers(b)) return true;
        // (a variable told exactly is that sum, on either side: `_12 + 32` is
        // 160 where `_12` is 128)
        if (told(a) || told(b)) {
            a = canon(a);
            b = canon(b);
            if (a.covers(b)) return true;
        }
        if (!any_set(b, *this)) {
            a = flat(a);
            return !a.set || a.covers(b);
        }
        for (u32 n = 0; n < kMaxHops; ++n) {
            const Value x = last_set(a, b);
            if (x.nil()) return false;
            // (a variable of b's set after it: nothing it comes to has it)
            for (const Term& t : b.terms)
                if (a.of(t.atom) < t.k && set_at(t.atom) > set_at(x)) return false;
            a = expanded(a, x, a.of(x) - b.of(x));
            if (!a.set || a.covers(b)) return true;
        }
        return false;
    }
    // what holds of a value that is at least a or at least b
    Bound meet(Bound a, Bound b) const {
        if (!b.set || a == b) return a;
        if (!a.set) return b;
        const bool va = any_set(a, *this), vb = any_set(b, *this);
        if (va != vb) {
            (va ? a : b) = flat(va ? a : b);
        } else if (va) {
            const Bound a0 = a, b0 = b;
            for (u32 n = 0; a.set && b.set; ++n) {
                const Value x = last_set(a, b), y = last_set(b, a);
                if (x.nil() && y.nil()) break;
                if (n == kMaxHops) {
                    // (what they share is too far)
                    a = flat(a0);
                    b = flat(b0);
                } else if (y.nil() || (!x.nil() && set_at(x) >= set_at(y))) {
                    a = expanded(a, x, a.of(x) - b.of(x));
                } else {
                    b = expanded(b, y, b.of(y) - a.of(y));
                }
            }
        }
        if (!a.set) return b;
        if (!b.set) return a;
        Bound r = Bound::none();
        r.exact = a.exact && b.exact && a.same_sum(b);
        r.c = std::min(a.c, b.c);
        for (const Term& t : a.terms)
            if (const i64 k = std::min(t.k, b.of(t.atom)); k > 0) r.terms.push_back(Term{t.atom, k});
        return r;
    }

    // ---- the walk ----

    static auto place_of(auto&& all, u32 word) {
        return std::lower_bound(all.begin(), all.end(), word, [](const Held& h, u32 w) { return h.word < w; });
    }
    static Bound held(const State& s, u32 word) {
        const std::span<const Held> all = s.all();
        const auto it = place_of(all, word);
        return it != all.end() && it->word == word ? it->least : Bound::none();
    }
    static void hold(State& s, u32 word, const Bound& b) {
        if (held(s, word) == b) return;
        std::vector<Held>& all = s.own();
        const auto it = place_of(all, word);
        const bool there = it != all.end() && it->word == word;
        if (b.set && b.trivial())
            all.erase(it);
        else if (there)
            it->least = b;
        else
            all.insert(it, Held{word, b});
    }
    void meet_into(State& s, const State& o) const {
        if (s.same(o)) return;
        const std::span<const Held> a = s.all(), b = o.all();
        std::vector<Held> r;
        r.reserve(std::min(a.size(), b.size()));
        for (usize i = 0, j = 0; i < a.size() && j < b.size();) {
            if (a[i].word < b[j].word) {
                ++i;
            } else if (b[j].word < a[i].word) {
                ++j;
            } else {
                const Bound m = meet(a[i].least, b[j].least);
                if (!m.set || !m.trivial()) r.push_back(Held{a[i].word, m});
                ++i, ++j;
            }
        }
        s = State();
        if (!r.empty()) s.own() = std::move(r);
    }
    // the state is s here: every word at a constant place holds that
    void here(const State& s) {
        if (!started_) return;
        for (u32 k : constants_) {
            Word& w = words_[k];
            if (w.all.set && w.all.trivial()) continue;
            const Bound b = scoped(held(s, k), 0);
            if (!(w.all == b)) w.all = meet(w.all, b);
        }
    }
    // the reads of e, evaluated here
    void reads(Value e, const State& s) {
        if ((words_.empty() && loose_.empty()) || !e.has_flags(F_MEM)) return;
        bool ins = false;
        u32& at = reads_of_.slot(e, &ins);
        if (ins) {
            at = u32(reads_.size());
            std::vector<u32>& r = reads_.emplace_back();
            MemoSet<Value> seen;
            SmallVec<Value, 32> todo{e};
            while (!todo.empty()) {
                const Value v = todo.back();
                todo.pop_back();
                if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM) || !seen.add(v)) continue;
                if (v.is(Op::MEM, 1)) {
                    if (const u32* k = word_.find(v))
                        r.push_back(*k - 1);
                    else if (const u32* l = loose_at_.find(v))
                        r.push_back((*l - 1) | kLoose);
                }
                for (Value a : v.args()) todo.push_back(a);
            }
        }
        for (u32 k : reads_[at]) {
            if (k & kLoose) {
                Loose& l = loose_[k & ~kLoose];
                if (!l.read.set || !l.read.trivial()) l.read = meet(l.read, scoped(at_loose(l.key, s, 0), l.scope));
                continue;
            }
            Word& w = words_[k];
            if (!w.read.set || !w.read.trivial()) w.read = meet(w.read, scoped(held(s, k), w.scope));
        }
    }
    // the word read at a place told by memory (a field of what a field points
    // to), where what memory says of it is exact here - or among the elements
    // of an array a loop filled
    Bound at_loose(Value x, const State& s, u32 depth) {
        const Bound at = least(x[0][0], s, depth + 1);
        if (!at.set) return at;
        if (at.exact) {
            Bound r = Bound::none();
            bool any = false;
            each_at(at, [&](u32 k) {
                if (!std::exchange(any, true)) r = held(s, k);
            });
            if (any) return r;
        }
        return element(x[0][0], s);
    }
    // f(k) for each of the words at the place at (told exactly)
    template <class F>
    void each_at(const Bound& at, F&& f) {
        if (placed_for_ != exact_version_) {
            // (a variable is told exactly since, or no more)
            placed_for_ = exact_version_;
            placed_.clear();
            for (Word& w : words_)
                if (!w.dead) {
                    w.at = canon(w.start);
                    placed_[w.at.c].push_back(u32(&w - words_.data()));
                }
        }
        const Bound c = canon(at);
        if (const auto it = placed_.find(c.c); it != placed_.end())
            for (u32 k : it->second)
                if (words_[k].at.same_sum(c)) f(k);
    }
    // b with each of its variables told exactly as the words it is made of: a
    // place reached two ways is one sum
    Bound canon(Bound b) const {
        for (u32 n = 0; n < kMaxHops; ++n) {
            Value x;
            for (const Term& t : b.terms)
                if (set_at(t.atom) && vars_[*slot_.find(t.atom) - 1].least.exact) x = t.atom;
            if (x.nil()) break;
            b = expanded(b, x, b.of(x));
        }
        return b;
    }
    void lowered() {
        changed_ = true;
        ++lowered_;
    }
    void assign(Value n, Value value, const Bound& b) {
        const u32* k = slot_.find(n);
        if (!k) return;
        Var& v = vars_[*k - 1];
        if (v.other) return;
        if (!v.wide && wide(value)) {
            v.wide = true;
            lowered();
            ++wide_epoch_;
        }
        if (!b.set) return;
        Bound m = meet(v.least, scoped(b, v.scope));
        if (!(m == v.least)) {
            if (v.least.set && widen_) m = Bound::none();
            if (m.exact || v.least.exact) ++exact_version_;
            v.least = m;
            lowered();
        }
        if (const Bound f = flat(v.least); !(f == v.flat)) {
            v.flat = f;
            lowered();
        }
    }
    // simultaneous assignments (a loop's setvars, a CONTINUE's)
    void assigns(Value sets, const State& s) {
        if (!sets.is_list()) return;
        std::vector<std::pair<Value, Bound>> all;  // (the SETVAR, what its value is at least)
        for (Value x : sets.args())
            if (x.is(Op::SETVAR, 2)) {
                reads(x[1], s);
                all.push_back({x, followed(x[0]) ? least(x[1], s) : Bound::none()});
            }
        for (const auto& [x, b] : all) assign(x[0], x[1], b);
        for (const auto& [x, b] : all) drop_tests(summary(x));
    }
    bool followed(Value n) const {
        const u32* k = slot_.find(n);
        return k && vars_[*k - 1].followed;
    }
    // (at: at least where it starts; stop: at most where it ends, not set where
    // nothing says; against the bytes of there, from start to end)
    bool apart(Value range, const Bound& at, const Bound& stop, Value there, const Bound& start, const Bound& end) {
        if (there[0].is_small() && there[1].is_small() && range[0].is_small() && range[1].is_small()) {
            const i64 a = range[0].small_val(), n = range[1].small_val(), p = there[0].small_val(), m = there[1].small_val();
            if (a >= 0 && n >= 0 && p >= 0 && m >= 0) return n == 0 || m == 0 || a >= p + m || a + n <= p;
        }
        if (!at.set || covers(at, end)) return true;
        if (stop.set && covers(start, stop)) return true;
        bool ins = false;
        Tri& t = apart_.slot(Key2{range.raw(), there.raw()}, &ins);
        if (ins) t = mem::overlaps(range, there);
        return t == Tri::False;
    }
    // at most where range ends: its start told exactly (at), and its length,
    // one too or at most a constant; not set: nothing says
    Bound stop_of(Value range, const Bound& at, const State& s) {
        if (!at.exact) return Bound{};
        Bound b = at;
        if (const Bound n = least(range[1], s); n.exact) {
            b.add_scaled(n, 1);
            if (b.exact) return b;
            b = at;
        }
        const alg::Range len = alg::range(range[1], alg::Top::Memory);
        if (len.lo.sign() < 0 || !(len.hi < EvmInt(kMaxConst))) return Bound{};
        b.c += i64(len.hi.to_u64().value_or(u64(kMaxConst)));
        return b;
    }
    // a write of range (value NIL: of bytes nothing says); line: the SETMEM
    void write(Value range, Value value, State& s, Value line = Value()) {
        if (words_.empty() && arrays_.empty()) return;
        if (!range.is(Op::RANGE, 2)) {
            s.clear();
            return;
        }
        const bool word = range[1] == Value::small(32);
        const Bound at = least(range[0], s), stop = stop_of(range, at, s);
        // the words at that very place
        SmallVec<u32, 4> same;
        if (word && at.exact)
            each_at(at, [&](u32 k) { same.push_back(k); });
        else if (const u32* k = word ? word_.find(mk(Op::MEM, range)) : nullptr; k && !words_[*k - 1].dead)
            same.push_back(*k - 1);
        std::optional<Bound> given;  // (what the word written is at least)
        const auto written = [&]() -> const Bound& {
            if (!given) {
                const Value x = word ? word_of(value) : Value();
                given = x.nil() ? Bound::none() : least(x, s);
            }
            return *given;
        };
        if (!same.empty()) (void)written();
        std::vector<Held> now;  // (what the arrays' elements are at least from here on)
        SmallVec<u32, 8> gone;
        for (const Held& h : s.all()) {
            if (h.word & (kFilling | kFilled)) {
                const Array& a = arrays_[h.word & kArray];
                if (line.nil() || !(h.word & kFilling) || a.write != line) {
                    if (apart(range, at, stop, a.range, a.start, a.end)) continue;
                    if (!word || !in_step(range[0], a)) {
                        gone.push_back(h.word);
                        continue;
                    }
                }
                const Bound m = meet(h.least, written());
                if (!(m == h.least)) now.push_back(Held{h.word, m});
                continue;
            }
            const Word& w = words_[h.word];
            if (std::find(same.begin(), same.end(), h.word) != same.end() || apart(range, at, stop, w.range, w.start, w.end)) continue;
            gone.push_back(h.word);
        }
        if (!gone.empty())
            std::erase_if(s.own(), [&](const Held& h) { return std::find(gone.begin(), gone.end(), h.word) != gone.end(); });
        for (const Held& h : now) hold(s, h.word, h.least);
        for (u32 k : same) hold(s, k, *given);
    }

    // ---- the arrays loops fill (array_fills.hpp) ----

    // the arrays the WHILE line fills, each told exactly: their places in
    // arrays_, what the loop's turns before (an outer loop's) left of them gone
    SmallVec<u32, 2> filling(Value l, State& s) {
        SmallVec<u32, 2> r;
        if (arrays_.empty()) return r;
        const u32 *first = fills_at_.find(l), *n = fills_n_.find(l);
        for (u32 k = first ? *first : 0, end = k + (n ? *n : 0); k < end; ++k) {
            Array& a = arrays_[k];
            hold(s, kFilled | k, Bound::none());
            a.start = least(starts_of_[k], s);
            const Bound count = least(a.count, s);
            if (!a.start.exact || !count.exact) continue;
            a.end = a.start;
            a.end.add_scaled(count, 32);
            if (!a.end.exact) continue;
            r.push_back(k);
        }
        return r;
    }
    // p is a whole number of words from the array's first element
    bool in_step(Value p, const Array& a) {
        const alg::Linear d = alg::linear(alg::sub(by_words(p), by_words(a.range[0])));
        const auto whole = [](Value k) { return k.is_small() && k.small_val() % 32 == 0; };
        if (!whole(d.constant)) return false;
        for (const alg::LinTerm& t : d.terms)
            if (!whole(t.coeff)) return false;
        return true;
    }
    // what the element at p is at least: p inside an array a loop filled, by
    // the tests of the path (its index, a word, below the number of elements:
    // `start + 32 * index` is then no sum that wraps)
    Bound element(Value p, const State& s) {
        for (const Held& h : s.all()) {
            if (!(h.word & kFilled)) continue;
            const Array& a = arrays_[h.word & kArray];
            if (in_step(p, a) && below(alg::sub(by_words(p), by_words(a.range[0])), a.count)) return h.least;
        }
        return Bound::none();
    }
    // e with each variable told exactly by others, or by words given, as those
    // (`_47 = cd[_param1 + 4]`: the length the index is tested by)
    Value by_words(Value e) {
        if (!(e.is_name() || e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
        if (e.is_name()) {
            if (!set_at(e)) return e;
            const Bound b = canon(atom(e));
            return b.exact ? value_of(b) : e;
        }
        check_stack();
        SmallVec<Value, 8> args;
        for (Value a : e.args()) args.push_back(by_words(a));
        if (std::equal(args.begin(), args.end(), e.args().begin())) return e;
        return e.is_list() ? mk_list(args.span()) : alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like_checked(e, args.span());
    }
    // d, a multiple of 32: d / 32 < n
    bool below(Value d, Value n) {
        const alg::Linear l = alg::linear(d);
        SmallVec<Value, 8> sum{Value::small(l.constant.small_val() / 32)};
        for (const alg::LinTerm& t : l.terms) sum.push_back(alg::mul(Value::small(t.coeff.small_val() / 32), by_words(t.term)));
        n = by_words(n);
        alg::Facts f;
        for (Value c : tests_) f = f.with(c, true);
        return alg::decide_cmp(Op::LT, alg::add(sum.span()), n, alg::Top::Word, &f) == Tri::True;
    }
    // the arrays filled in a that b, by its tests, has none of: whatever is
    // said of their elements holds in b too
    void empty_there(const State& a, State& b) {
        if (arrays_.empty()) return;
        SmallVec<u32, 4> none;
        for (const Held& h : a.all())
            if (h.word & kFilled)
                if (const auto it = place_of(b.all(), h.word); it == b.all().end() || it->word != h.word) none.push_back(h.word);
        if (none.empty()) return;
        alg::Facts f;
        for (Value c : tests_) f = f.with(c, true);
        for (u32 k : none)
            if (alg::decide_cmp(Op::EQ, by_words(arrays_[k & kArray].count), Value::small(0), alg::Top::Word, &f) == Tri::True) hold(b, k, Bound{});
    }
    // the test c holds from here on (its memory read as what is told exactly)
    void holds(Value c, const State& s) {
        if (arrays_.empty() || c.is_int() || c.is_bool()) return;
        const Value x = by_words(with_told(c, s, 0));
        const EffectSummary& e = summary(x);
        if (e.reads_any || (e.reads & ~(S_CALLDATA | S_CTX | S_VARS | S_CALLRES | kState)) || !state_kept(x)) return;
        if (tests_.size() < kMaxTests) tests_.push_back(x);
    }
    // the tests that read what the line sets (its variables, its calls' results)
    void drop_tests(const EffectSummary& w) {
        if (tests_.empty() || !(w.writes & (S_VARS | S_CALLRES))) return;
        std::erase_if(tests_, [&](Value c) { return changes(w, summary(c)); });
    }

    // false: no path goes on past the list
    bool walk(Value t, State& s) {
        if (!t.is_list()) return true;
        check_stack();
        for (Value l : t.args()) {
            poll();
            if (l.is_expr() && !line(l, s)) return false;
        }
        return true;
    }
    void leave(Value id, const State& s, bool cont) {
        for (Loop& l : loops_)
            if (l.id == id) {
                State& to = cont ? l.cont : l.brk;
                bool& any = cont ? l.any_cont : l.any_brk;
                const State past = past_turn(s, l.at);
                if (any)
                    meet_into(to, past);
                else
                    to = past;
                any = true;
            }
    }
    bool line(Value l, State& s) {
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                reads(l[0], s);
                State a = s, b = s;
                std::vector<Value> before = tests_;
                holds(l[0], s);
                const bool ga = walk(l[1], a);
                std::vector<Value> there = std::exchange(tests_, std::move(before));
                if (!arrays_.empty()) holds(alg::iszero(l[0]), s);
                const bool gb = walk(l[2], b);
                if (!ga && !gb) return false;
                if (ga && gb) {
                    // (an array of no elements on the path that doesn't fill it)
                    empty_there(a, b);
                    std::swap(tests_, there);
                    empty_there(b, a);
                    std::erase_if(tests_, [&](Value c) { return std::find(there.begin(), there.end(), c) == there.end(); });
                    meet_into(a, b);
                } else if (ga) {
                    tests_ = std::move(there);
                }
                s = ga ? std::move(a) : std::move(b);
                here(s);
                return true;
            }
            case Op::WHILE: return loop(l, s);
            case Op::CONTINUE:
            case Op::GOTO:
                if (l.size() > 1) assigns(l[1], s);
                leave(l[0], s, true);
                return false;
            case Op::BREAK:
                leave(l[0], s, false);
                return false;
            case Op::LABEL:
                // (a raw loop's head: whatever its GOTOs come back with)
                if (l.size() > 1) assigns(l[1], s);
                s.clear();
                tests_.clear();
                here(s);
                return true;
            case Op::LOOP_PATH: {
                s.clear();
                tests_.clear();
                here(s);
                State in = s;
                (void)walk(l[0], in);
                return true;
            }
            case Op::SETVAR:
                reads(l[1], s);
                assign(l[0], l[1], followed(l[0]) ? least(l[1], s) : Bound::none());
                drop_tests(summary(l));
                return true;
            case Op::SETMEM:
                reads(l, s);
                write(l[0], l[1], s, l);
                here(s);
                return true;
            default: break;
        }
        reads(l, s);
        const EffectSummary& e = summary(l);
        drop_tests(e);
        if (e.writes & S_MEM) {
            if ((e.writes_any & S_MEM) || e.mem_writes.nil())
                s.clear();
            else
                for (Value r : e.mem_writes.args()) write(r, Value(), s);
            here(s);
        }
        return !ends(l);
    }
    // WHILE(cond, body, id, setvars): its body walked again until nothing of
    // it goes down - what comes after it, the next loop first, then starts
    // from what the loop leaves (each round of the whole trace would bring
    // that to one loop more)
    bool loop(Value l, State& s) {
        // (the arrays it fills: where they start, as the loop does)
        const SmallVec<u32, 2> fills = filling(l, s);
        assigns(l[3], s);
        for (u32 k : fills) hold(s, kFilling | k, Bound{});
        const u32 no = loop_no_++, inner = loop_no_;
        if (heads_.size() <= no)
            heads_.push_back(s);
        else
            meet_into(heads_[no], s);
        drop_tests(summary(l));
        const std::vector<Value> outside = tests_;
        const bool outer = widen_;
        State h, b;
        Loop at{};
        bool on = false;
        for (u32 turn = 0;; ++turn) {
            if (turn == kMaxTurns) {
                gave_up_ = true;
                break;
            }
            widen_ = outer || turn >= kWiden;
            const u64 before = lowered_;
            loop_no_ = inner;
            h = heads_[no];
            here(h);
            reads(l[0], h);
            loops_.push_back(Loop{l[2], *nest_at_.find(l), {}, {}, false, false});
            b = h;
            holds(l[0], h);
            on = walk(l[1], b);  // (the body's end without a CONTINUE leaves the loop)
            if (on) b = past_turn(b, *nest_at_.find(l));
            tests_ = outside;
            at = std::move(loops_.back());
            loops_.pop_back();
            if (at.any_cont) {
                State h2 = h;
                meet_into(h2, at.cont);
                if (!(h2 == h)) {
                    // (what went down goes to nothing)
                    if (widen_) std::erase_if(h2.own(), [&](const Held& x) { return !(held(h, x.word) == x.least); });
                    lowered();
                }
                heads_[no] = h2;
                h = std::move(h2);
            }
            if (lowered_ == before || gave_up_) break;
        }
        widen_ = outer;
        s = std::move(h);
        if (!on && !at.any_brk && !arrays_.empty()) holds(alg::iszero(l[0]), s);
        // (its test ended it: they are full)
        for (u32 k : fills) {
            const Bound full = held(s, kFilling | k);
            hold(s, kFilling | k, Bound::none());
            hold(s, kFilled | k, full);
        }
        if (on) meet_into(s, b);
        if (at.any_brk) meet_into(s, at.brk);
        here(s);
        return true;
    }

    static constexpr u32 kMany = 1000;

    Value trace_, entry_;
    bool exact_;
    Memo<Value, u32> slot_, word_;  // 1 + the place in vars_, words_
    std::vector<Var> vars_;
    std::vector<Word> words_;
    std::vector<u32> constants_;  // (the words at a constant place)
    std::unordered_map<i64, std::vector<u32>> placed_;  // the words told exactly, by the constant of where they are
    Memo<Value, u32> calls_;  // a call's id: the lines that make it, 1 where no path has two of them, kMany where one is in a loop
    Memo<Value, u32> times_;  // the lines that set a variable, kMany where one is in a loop
    MemoSet<Value> seen_, stores_;
    std::vector<Value> writers_;  // the lines that write the state, each once
    Memo<Value, bool> fixed_, kept_;
    std::vector<Value> starts_;                                      // of the trace's ranges
    std::vector<Value> at_, conditions_;                             // the ranges words are written at; the tests that read memory
    std::unordered_map<u64, std::vector<Value>> given_, written_;  // the values of a variable, the words written at a range
    Memo<Value, u32> sum_of_, reads_of_;
    std::deque<Sum> sums_;
    std::deque<std::vector<u32>> reads_;
    Memo<Key2, Tri> apart_;
    std::vector<Array> arrays_;
    std::vector<Value> starts_of_;                  // (of each: where its first element is, before the loop)
    Memo<Value, u32> fills_at_, fills_n_;           // a WHILE line: the first of its arrays, their number
    std::vector<Value> tests_;                      // the tests that hold here
    std::vector<Loose> loose_;
    Memo<Value, u32> loose_at_;                     // 1 + the place in loose_
    struct Nest {
        Value line;  // a WHILE
        u32 outer;   // the loop it is in
    };
    std::vector<Nest> nest_;
    Memo<Value, u32> nest_at_;                      // a WHILE: 1 + its place in nest_
    std::vector<State> heads_;
    std::vector<Loop> loops_;
    Memo<Value, u32> wide_of_;
    u32 loop_no_ = 0, order_ = 0, wide_epoch_ = 1;  // (wide_epoch_: a variable was found to be wide since)
    bool changed_ = false, widen_ = false, started_ = false, gave_up_ = false;
    u64 lowered_ = 0;                            // (how often anything went down)
    u32 exact_version_ = 1, placed_for_ = 0;     // (what the variables are told exactly: its number, placed_'s)
};

}  // namespace

std::vector<LeastValue> least_values(Value trace, Value entry_lines) {
    if (!trace.is_list()) return {};
    try {
        return LeastValues(trace, entry_lines).run();
    } catch (const DepthLimit&) {
        return {};  // (a trace too deep for the stack: nothing said)
    }
}

}  // namespace pan::simplify
