// What every call of an internal function has, and every return of one
// (simplify/internals.hpp).
//
// The proof is by induction on the calls and the returns of a run, in the
// order they come. The hypotheses: at each call of a function the words and
// the arguments of its record are at least their numbers, at each return the
// words and the results. Each trace is walked from what its start has - the
// dispatcher's lines, or the record of the function's calls -, a call of an
// internal function leaving what the record of its returns says, and each
// INTERNAL and LEAVE line checked against the record it answers for. What a
// line doesn't prove is dropped and the traces walked again without it, until
// every line proves what is left: a run's first call or return that broke a
// record would be one of a line proven with the ones before it.
//
// The numbers tried come from the code: what the dispatcher's lines leave in
// a word (the least of them over the functions) for that word, and the
// greatest of those for an argument or a result - a pointer a word gave is at
// least it. Nothing says what a word is for.
#include "simplify/internals.hpp"

#include <algorithm>

#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"

namespace pan::simplify {

namespace {

// (the walks of every trace: each drops a hypothesis at least)
constexpr u32 kRounds = 64;

// the classes a record says; the others are a function's own - its variables
// -, or what any call may read or change (the gas, msize, the calldata)
constexpr u32 kClasses = S_MEM | S_STORAGE | S_TRANSIENT | S_ACCOUNT | S_CALLRES | S_LOG;

struct Fn {
    const FunctionInfo* info = nullptr;
    CallFacts facts;     // (internal; a number 0: a hypothesis dropped)
    bool called = false;
    bool calls = false;  // an INTERNAL line in its trace
    u32 nresults = 0;
    std::vector<u32> callees;  // (their places)
};

// The records being proven, and the lines that don't prove them.
class Prover {
public:
    Prover(std::span<const FunctionInfo> functions, std::span<const FunctionInfo> internals) {
        for (const FunctionInfo& f : functions) outer_.push_back(Fn{.info = &f});
        for (const FunctionInfo& f : internals) inner_.push_back(Fn{.info = &f, .facts = {.entry = f.entry_pc}});
    }

    std::vector<CallFacts> run() {
        std::vector<CallFacts> out;
        for (std::vector<Fn>* v : {&outer_, &inner_})
            for (Fn& f : *v) {
                const Value t = f.info->trace;
                if (!t.is_list() || (summary(t).control & C_UNDEFINED)) return out;
                MemoSet<Value> seen;
                f.facts.reads = f.facts.writes = 0;
                if (!effects_of(t, f, seen)) return out;
            }
        // (what a function's own calls read and write is its own)
        for (bool more = true; more;) {
            more = false;
            for (Fn& f : inner_)
                for (const u32 c : f.callees) {
                    const u32 r = f.facts.reads | inner_[c].facts.reads, w = f.facts.writes | inner_[c].facts.writes;
                    more |= r != f.facts.reads || w != f.facts.writes;
                    f.facts.reads = r;
                    f.facts.writes = w;
                }
        }
        candidates();
        if (!prove())
            for (Fn& f : inner_) f.facts.words = f.facts.kept = {}, f.facts.args = f.facts.results = {};
        for (Fn& f : inner_) {
            CallFacts& c = f.facts;
            // (called by no line: nothing to say of its start)
            if (!f.called) c.words = {}, c.args = {};
            const auto dropped = [](const auto& x) { return x.least <= 0; };
            std::erase_if(c.words, dropped);
            std::erase_if(c.args, dropped);
            std::erase_if(c.kept, dropped);
            std::erase_if(c.results, dropped);
            out.push_back(std::move(c));
        }
        return out;
    }

private:
    // the internal function an INTERNAL line calls: its place in inner_
    std::optional<u32> callee(Value l) const {
        if (!l.is(Op::INTERNAL, 3) || !l[0].is_small() || !l[1].is_list() || !l[2].is_list()) return std::nullopt;
        for (u32 i = 0; i < inner_.size(); ++i)
            if (i64(inner_[i].info->entry_pc) == l[0].small_val()) return i;
        return std::nullopt;
    }

    // the classes the lines of t read and write, the functions they call;
    // false: one of a function there is no trace of
    bool effects_of(Value t, Fn& f, MemoSet<Value>& seen) {
        if (!t.is_list() || !seen.add(t)) return true;
        check_stack();
        const auto add = [&](Value v) {
            const EffectSummary& s = summary(v);
            f.facts.reads |= s.reads & kClasses;
            f.facts.writes |= s.writes & kClasses;
        };
        for (const Value l : t.args()) {
            poll();
            if (!l.is_expr()) continue;
            switch (l.op()) {
                case Op::IF:
                case Op::MERGED_IF:
                    add(l[0]);
                    if (!effects_of(l[1], f, seen) || !effects_of(l[2], f, seen)) return false;
                    break;
                case Op::WHILE:
                    add(l[0]);
                    add(l[3]);
                    if (!effects_of(l[1], f, seen)) return false;
                    break;
                case Op::LOOP_PATH:
                    if (!effects_of(l[0], f, seen)) return false;
                    break;
                case Op::INTERNAL: {
                    const std::optional<u32> c = callee(l);
                    if (!c) return false;
                    add(l[1]);
                    f.calls = true;
                    inner_[*c].called = true;
                    if (std::find(f.callees.begin(), f.callees.end(), *c) == f.callees.end()) f.callees.push_back(*c);
                    break;
                }
                case Op::LEAVE:
                    // (the memory it leaves is its caller's to read)
                    add(l[0]);
                    if (l[0].is_list()) f.nresults = std::max(f.nresults, l[0].size());
                    break;
                default: add(l);
            }
        }
        return true;
    }

    // the facts where a function starts
    alg::Facts start(const Fn& f, bool internal) const {
        if (internal) return called_floors(f.facts);
        const Value lines = f.info->entry.entry_lines;
        return lines.is_list() ? floor_walk(alg::Facts{}, lines) : alg::Facts{};
    }

    void candidates() {
        std::vector<CallFacts::Word> words;
        for (const Fn& f : outer_)
            start(f, false).each_newest_first([&](const alg::Fact& x) {
                if (x.kind != alg::FactKind::Floor || !x.a.is_small() || !x.b.is_small()) return true;
                const CallFacts::Word w{u64(x.a.small_val()), x.b.small_val()};
                const auto it = std::find_if(words.begin(), words.end(), [&](const auto& y) { return y.address == w.address; });
                if (it == words.end())
                    words.push_back(w);
                else
                    it->least = std::min(it->least, w.least);
                return true;
            });
        std::sort(words.begin(), words.end(), [](const auto& a, const auto& b) { return a.address < b.address; });
        i64 most = 0;
        for (const CallFacts::Word& w : words) {
            addresses_.push_back(w.address);
            most = std::max(most, w.least);
        }
        if (most == 0) return;
        for (Fn& f : inner_) {
            f.facts.words = f.facts.kept = words;
            for (u32 k = 0; k < f.info->params.size(); ++k) f.facts.args.push_back({k, most});
            for (u32 k = 0; k < f.nresults; ++k) f.facts.results.push_back({k, most});
        }
    }

    bool prove() {
        if (addresses_.empty()) return true;
        for (u32 round = 0; round < kRounds; ++round) {
            broken_.clear();
            for (std::vector<Fn>* v : {&outer_, &inner_})
                for (Fn& f : *v) {
                    self_ = v == &inner_ ? &f : nullptr;
                    if (!self_ && !f.calls) continue;
                    const FloorScope scope(f.info->trace, addresses_, false);
                    (void)lines(start(f, self_ != nullptr), f.info->trace);
                }
            if (broken_.empty()) return true;
            for (i64* n : broken_) *n = 0;
        }
        return false;
    }

    // ---- a walk of a trace ----

    // the word at a, and v as an address, are at least (0: nothing known) -
    // a value made of nothing that has a floor is only what a number says
    static i64 word_least(u64 a, const alg::Facts& f) { return least_value(f.floor_of(a), f); }
    static i64 least(Value v, const alg::Facts& f) {
        if (v.is_int()) return v.is_small() ? std::max<i64>(v.small_val(), 0) : 0;
        return alg::floored(v, f) == v ? 0 : least_value(v, f);
    }

    void check(std::vector<CallFacts::Word>& words, std::vector<CallFacts::Item>& items, Value values, const alg::Facts& f) {
        for (CallFacts::Word& w : words)
            if (w.least > 0 && word_least(w.address, f) < w.least) broken_.push_back(&w.least);
        for (CallFacts::Item& x : items)
            if (x.least > 0 && (x.index >= values.size() || least(values[x.index], f) < x.least)) broken_.push_back(&x.least);
    }

    // the facts after the lines of t, those before them f
    alg::Facts lines(alg::Facts f, Value t) {
        if (!t.is_list()) return f;
        check_stack();
        for (const Value l : t.args()) {
            poll();
            if (l.is_expr()) f = line(f, l);
        }
        return f;
    }

    alg::Facts line(const alg::Facts& f, Value l) {
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                const alg::Facts t = lines(f.with(l[0], true), l[1]), e = lines(f.with(l[0], false), l[2]);
                const bool t_ends = ends(l[1]), e_ends = ends(l[2]);
                if (t_ends != e_ends) return t_ends ? e : t;
                const alg::Facts kept = kept_conditions(f, l);
                return t_ends ? kept : floor_join(kept, f, t, e);
            }
            case Op::WHILE: return loop(f, l);
            case Op::LOOP_PATH:
                (void)lines(alg::Facts{}, l[0]);
                return kept_conditions(f.without_floors(), l);
            case Op::LABEL: return alg::Facts{};  // (a raw loop's head: from where, not known)
            case Op::CONTINUE:
            case Op::BREAK: back(f, l[0], l.size() > 1 ? l[1] : Value()); return f;
            case Op::INTERNAL: {
                Fn& c = inner_[*callee(l)];
                check(c.facts.words, c.facts.args, l[1], f);
                return returned_floors(kept_conditions(floor_transfer(f, l), l), l, c.facts);
            }
            case Op::LEAVE:
                if (self_ && l[0].is_list()) check(self_->facts.kept, self_->facts.results, l[0], f);
                return f;
            default: return kept_conditions(floor_transfer(f, l), l);
        }
    }

    // A loop: the floors none of its paths changes (floor_loop_all's), and, as
    // hypotheses of its own, what the words and its variables are at least
    // where it starts - held at its head when the body, walked from them, gets
    // back there with as much. One that comes back with less is tried again
    // with that (a word far up, its floor past a call in the body the call's
    // alone), a few times, then dropped; the body is walked again.
    struct Head {
        Value id;
        struct Held {
            Value key;  // a word's address, a variable
            i64 least;
        };
        std::vector<Held> held;
        bool broken = false;
        u32 walks = 0;
    };
    static constexpr u32 kLowered = 4;  // (the walks that lower a hypothesis: it is dropped past them)

    alg::Facts loop(const alg::Facts& f, Value l) {
        const alg::Facts always = floor_loop_all(kept_conditions(f, l), l);
        Head h{l[2], {}, false, 0};
        f.each_newest_first([&](const alg::Fact& x) {
            if (x.kind == alg::FactKind::Floor && x.a.is_small())
                if (const i64 n = least_value(x.b, f); n > word_least(u64(x.a.small_val()), always)) h.held.push_back({x.a, n});
            return true;
        });
        if (l[3].is_list())
            for (const Value x : l[3].args())
                if (x.is(Op::SETVAR, 2) && alg::var_floor_key(x[0]) && always.floor_of(x[0]).nil())
                    if (const i64 n = least(x[1], f); n > 0) h.held.push_back({x[0], n});
        for (;;) {
            alg::Facts head = always;
            for (const Head::Held& x : h.held) head = head.with_floor(x.key, Value::small(x.least));
            h.broken = false;
            ++h.walks;
            const usize had = broken_.size();
            heads_.push_back(&h);
            const alg::Facts end = lines(head.with(l[0], true), l[1]);
            if (!ends(l[1])) back(end, l[2], Value());
            heads_.pop_back();
            if (!h.broken) return head;
            // (what its lines didn't prove, asked again of the next walk)
            broken_.resize(had);
            std::erase_if(h.held, [](const Head::Held& x) { return x.least == 0; });
        }
    }

    // a way back to the head of the loop id, or out of it, its variables set
    void back(const alg::Facts& f, Value id, Value sets) {
        for (usize i = heads_.size(); i-- > 0;) {
            Head& h = *heads_[i];
            if (h.id != id) continue;
            for (Head::Held& x : h.held) {
                if (x.least == 0) continue;
                i64 now = 0;
                if (x.key.is_small()) {
                    now = word_least(u64(x.key.small_val()), f);
                } else {
                    Value v = x.key;
                    if (sets.is_list())
                        for (const Value s : sets.args())
                            if (s.is(Op::SETVAR, 2) && s[0] == x.key) v = s[1];
                    now = least(v, f);
                }
                if (now < x.least) {
                    x.least = h.walks < kLowered ? now : 0;
                    h.broken = true;
                }
            }
            return;
        }
    }

    std::vector<Fn> outer_, inner_;
    std::vector<u64> addresses_;
    Fn* self_ = nullptr;          // the internal function whose trace is walked
    std::vector<i64*> broken_;    // the numbers a line didn't prove
    std::vector<Head*> heads_;    // the loops around the line
};

}  // namespace

std::vector<CallFacts> prove_calls(std::span<const FunctionInfo> functions, std::span<const FunctionInfo> internals) {
    if (internals.empty()) return {};
    return Prover(functions, internals).run();
}

}  // namespace pan::simplify
