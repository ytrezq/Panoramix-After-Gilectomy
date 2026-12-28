// The writes of whole slots as the writes of their fields (stores.hpp).
//
// A forward walk of the structured trace with the conditions that hold at
// each line: an if's in its branches (and past it when the other ends), a
// loop's in its body; a condition goes with the first line that may change
// what it reads (simplify/effects.hpp), a loop's lines counted whole at its
// head. They bound the values a write puts at their bits: mem::split_store
// proves the fields disjoint with them, and which of the slot's own bits the
// write keeps.
//
// With them, the words of slots the variables hold - `_6 = stor[S]` -, the
// bits no line since may have written: a field written with the bits a
// variable took of it is the slot's own still (an initializer's `(_6 &
// ~mask) | flags`, the write of the flags its first line made between), the
// line dropped: it writes what is there. So is a field written with the value
// the last write of it put there - the parts of a word rebuilt from what the
// lines just before set.
#include "storage/stores.hpp"

#include <algorithm>
#include <vector>

#include "algebra/facts.hpp"
#include "algebra/masks.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"
#include "storage/held.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

struct Cond {
    Value cond;
    bool holds;
    bool operator==(const Cond&) const = default;
};

// a variable set to bits of a slot, STORAGE(size, off, slot): its bit i the
// slot's bit off + i, where `valid` (the slot's bits) says no line since may
// have written it
struct Word {
    Value variable, slot;
    i64 size, off;
    Word256 valid;
    bool operator==(const Word&) const = default;
};

// the bits [off, off + size) of a slot written with a value, both unchanged
// since
struct Given {
    Value slot, value;
    i64 size, off;
    bool operator==(const Given&) const = default;
};

// what holds at a line
struct State {
    std::vector<Cond> conds;
    std::vector<Word> words;
    std::vector<Given> given;
};

// the bits [off, off + size) of a word
Word256 bits(i64 size, i64 off) {
    const Word256 ones{{~u64(0), ~u64(0), ~u64(0), ~u64(0)}};
    return pan::shl(Word256::of(u64(off)), pan::shr(Word256::of(u64(256 - size)), ones));
}

class Splitter {
public:
    Value walk(Value trace, State& env) {
        if (!trace.is_trace() || !trace.has_flags(F_WRITES)) {
            // (no write in it: what it changes of the conditions all the same)
            kill(env, trace);
            return trace;
        }
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        const std::span<const Value> ls = trace.args();
        for (usize i = 0; i < ls.size(); ++i) {
            const Value l = ls[i];
            poll();
            if (itself(l) && ((!out.empty() && stores(out.back(), l[2])) || (i + 1 < ls.size() && stores(ls[i + 1], l[2])))) {
                changed = true;
                continue;
            }
            if (l.is(Op::STORE, 4)) {
                const SmallVec<Value, 4> parts = whole_store(l) ? split(l, env) : SmallVec<Value, 4>{l};
                bool same = true;
                for (Value p : parts) {
                    if (kept(p, env)) {
                        same = false;
                        continue;
                    }
                    kill(env, p);
                    write(env, p);
                    same = same && p == l;
                    out.push_back(p);
                }
                if (!same) {
                    changed = true;
                    names_in(l[3], unread_);
                }
                continue;
            }
            const Value n = line(l, env);
            changed |= n != l;
            out.push_back(n);
        }
        return changed ? mk_trace(out.span()) : trace;
    }

    // the variables the lines split or dropped read: some are read by none now
    const MemoSet<Value>& unread() const noexcept { return unread_; }

private:
    static void names_in(Value v, MemoSet<Value>& out) {
        const simplify::EffectSummary& s = simplify::summary(v);
        if (!s.var_reads.nil())
            for (Value n : s.var_reads.args()) out.add(n);
    }
    // a STORE in a slot
    static bool stores(Value l, Value slot) { return l.is(Op::STORE, 4) && l[2] == slot; }
    // the word of a slot stored back as it is: nothing written - where the
    // line beside stores in the slot too, a struct of it rebuilt in place
    // (its first field kept), no line for it
    static bool itself(Value l) {
        return l.is(Op::STORE, 4) && is_small(l[0], 256) && is_small(l[1], 0) && l[3] == mk(Op::STORAGE, l[0], l[1], l[2]);
    }
    // a STORE of the whole slot of a value that reads some of its bits, or
    // puts more than one value in it
    static bool whole_store(Value l) {
        return l.is(Op::STORE, 4) && is_small(l[0], 256) && is_small(l[1], 0) && (l[3].is(Op::OR) || l[3].is(Op::AND));
    }
    static SmallVec<Value, 4> split(Value l, const State& env) {
        alg::Facts facts;
        // (the newest: the tests of the values right before the write)
        const usize n = env.conds.size();
        for (usize i = n > kMaxConds ? n - kMaxConds : 0; i < n; ++i) facts = facts.with(env.conds[i].cond, env.conds[i].holds);
        SmallVec<Value, 4> parts = mem::split_store(l, &facts);
        if (short_bytes(parts.span())) return SmallVec<Value, 4>{l};
        return parts;
    }
    // the parts of a short bytes' word - its bit 0, its length in the 7 bits
    // above it, its bytes -: one value, the slot no variable of fields (the
    // reading of it: types.cpp, length_of_bytes)
    static bool short_bytes(std::span<const Value> parts) {
        auto at = [&](i64 size, i64 off) {
            return std::any_of(parts.begin(), parts.end(), [&](Value p) { return is_small(p[0], size) && is_small(p[1], off); });
        };
        return parts.size() > 1 && at(1, 0) && at(7, 1);
    }
    // a STORE of the bits a variable took of the slot, none of them written
    // since: the slot's own; of the value the slot was given there last
    static bool kept(Value l, const State& env) {
        if ((env.words.empty() && env.given.empty()) || !l[0].is_small() || !l[1].is_small()) return false;
        const i64 size = l[0].small_val(), off = l[1].small_val();
        if (size <= 0 || off < 0 || off + size > 256) return false;
        if (std::find(env.given.begin(), env.given.end(), Given{l[2], l[3], size, off}) != env.given.end()) return true;
        Value x = l[3];
        i64 from = 0;
        if (const auto m = alg::as_mask(x); m && m->concrete() && m->ioff() >= 0 && m->ishl() == -m->ioff() && m->isize() == size) {
            from = m->ioff();
            x = m->x;
        } else if (x.is_name()) {
            // (the low bits of the variable)
        } else {
            return false;
        }
        for (const Word& w : env.words)
            if (w.variable == x && w.slot == l[2] && w.off + from == off && from + size <= w.size) {
                const Word256 b = bits(size, off);
                return pan::band(w.valid, b) == b;
            }
        return false;
    }
    static void kill(State& env, Value line) {
        const simplify::EffectSummary& w = simplify::summary(line);
        if (!w.writes) return;
        std::erase_if(env.conds, [&](const Cond& c) { return simplify::changes(w, simplify::summary(c.cond)); });
        std::erase_if(env.given, [&](const Given& x) {
            return simplify::changes(w, simplify::summary(x.value)) ||
                   simplify::changes(w, simplify::summary(mk(Op::STORAGE, small(x.size), small(x.off), x.slot)));
        });
        if (env.words.empty()) return;
        const bool fields = line.is(Op::STORE, 4) && line[0].is_small() && line[1].is_small() && line[0].small_val() > 0 &&
                            line[1].small_val() >= 0 && line[0].small_val() + line[1].small_val() <= 256;
        std::erase_if(env.words, [&](Word& x) {
            // (the slot's bits a line writes: gone, the others the variable's still)
            if (fields && line[2] == x.slot && !simplify::changes(w, simplify::summary(x.slot))) {
                x.valid = pan::band(x.valid, pan::bnot(bits(line[0].small_val(), line[1].small_val())));
                return x.valid.is_zero();
            }
            return simplify::changes(w, simplify::summary(mk(Op::STORAGE, small(256), small(0), x.slot))) ||
                   simplify::changes(w, simplify::summary(x.variable));
        });
    }
    // a STORE made: its bits are its value's, where making it changes neither
    // what the value nor what the slot is read from
    static void write(State& env, Value l) {
        if (!l[0].is_small() || !l[1].is_small()) return;
        const i64 size = l[0].small_val(), off = l[1].small_val();
        if (size <= 0 || off < 0 || off + size > 256) return;
        const simplify::EffectSummary &w = simplify::summary(l), &v = simplify::summary(l[3]);
        if (v.control || (v.reads & (simplify::S_GAS | simplify::S_MSIZE))) return;
        if (simplify::changes(w, v) || simplify::changes(w, simplify::summary(l[2]))) return;
        if (env.given.size() == kMaxGiven) env.given.erase(env.given.begin());
        env.given.push_back(Given{l[2], l[3], size, off});
    }
    // what both paths leave
    static void meet(State& a, const State& b) {
        std::erase_if(a.given, [&](const Given& x) { return std::find(b.given.begin(), b.given.end(), x) == b.given.end(); });
        std::erase_if(a.conds, [&](const Cond& c) { return std::find(b.conds.begin(), b.conds.end(), c) == b.conds.end(); });
        std::erase_if(a.words, [&](Word& x) {
            for (const Word& y : b.words)
                if (y.variable == x.variable && y.slot == x.slot && y.size == x.size && y.off == x.off) {
                    x.valid = pan::band(x.valid, y.valid);
                    return x.valid.is_zero();
                }
            return true;
        });
    }
    Value line(Value l, State& env) {
        if (l.is(Op::IF, 3)) {
            State a = env, b = env;
            a.conds.push_back(Cond{l[0], true});
            b.conds.push_back(Cond{l[0], false});
            const Value t = walk(l[1], a), e = walk(l[2], b);
            if (simplify::ends(l[1])) {
                env = std::move(b);
            } else if (simplify::ends(l[2])) {
                env = std::move(a);
            } else {
                meet(a, b);
                env = std::move(a);
            }
            return made(l, {l[0], t, e});
        }
        if (l.is(Op::WHILE, 4)) {
            kill(env, l);
            State in = env;
            in.conds.push_back(Cond{l[0], true});
            const Value body = walk(l[1], in);
            return made(l, {l[0], body, l[2], l[3]});
        }
        bool nested = l.is(Op::LABEL);
        if (l.is_expr())
            for (Value a : l.args()) nested = nested || a.is_trace();
        if (nested) {
            // (a raw trace's label: the lines after it run again; lines of a
            // kind this walk doesn't know)
            env = State{};
            SmallVec<Value, 8> ops;
            for (Value a : l.args()) {
                State none;
                ops.push_back(a.is_trace() ? walk(a, none) : a);
            }
            return made(l, ops.span());
        }
        kill(env, l);
        if (l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && l[1].is(Op::STORAGE, 3) && l[1][0].is_small() &&
            l[1][1].is_small() && !simplify::changes(simplify::summary(l), simplify::summary(l[1]))) {
            const i64 size = l[1][0].small_val(), off = l[1][1].small_val();
            if (size > 0 && off >= 0 && off + size <= 256) env.words.push_back(Word{l[0], l[1][2], size, off, bits(size, off)});
        }
        return l;
    }
    static Value made(Value l, std::initializer_list<Value> ops) {
        return made(l, std::span<const Value>(ops.begin(), ops.size()));
    }
    static Value made(Value l, std::span<const Value> ops) {
        const Value r = mk_like(l, ops);
        if (r != l) cx().pcs.inherit(r, l);
        return r;
    }
    static constexpr usize kMaxConds = 32, kMaxGiven = 16;
    MemoSet<Value> unread_;
};

}  // namespace

Value split_stores(Value trace) {
    State env;
    Splitter s;
    return without_unread(s.walk(trace, env), s.unread());
}

}  // namespace pan::storage::detail
