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
// lines just before set, one of them alone, a mask that keeps the field's bits
// or not. A variable that holds the word with some fields
// cleared - `_2 = stor[S] & M` - has them 0 whatever was written since: a
// value of its bits is written as its runs, the slot's own dropped, the
// cleared ones a number; or-ed with others, those only.
#include "storage/stores.hpp"

#include <algorithm>
#include <vector>

#include "algebra/construct.hpp"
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

// a variable set to bits of a slot, some of them cleared by a constant: its
// bit i the slot's bit i + shift where `own` has it (no line since may have
// written that one), 0 where `zero` does
struct Word {
    Value variable, slot;
    i64 shift;
    Word256 own, zero;
    bool operator==(const Word&) const = default;
};

// the bits [off, off + size) of a slot written with a value, both unchanged
// since (the value without the masks that keep these bits: Splitter::low)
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

// the bits [off, off + size) of a word, those of them it has
Word256 bits(i64 size, i64 off) {
    const i64 lo = std::clamp<i64>(off, 0, 256), hi = std::clamp<i64>(off + size, lo, 256);
    const Word256 ones{{~u64(0), ~u64(0), ~u64(0), ~u64(0)}};
    return hi == lo ? Word256{} : pan::shl(Word256::of(u64(lo)), pan::shr(Word256::of(u64(256 - (hi - lo))), ones));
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
                usize same = 0;
                for (Value p : parts)
                    for (Value r : runs(p, env)) {
                        kill(env, r);
                        write(env, r);
                        same += r == l;
                        out.push_back(r);
                    }
                if (same != 1) {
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
    // the word of a slot, or a field of it, stored back as it is: nothing
    // written - where the line beside stores in the slot too, a struct of it
    // rebuilt in place (the fields it keeps), no line for it
    static bool itself(Value l) { return l.is(Op::STORE, 4) && l[3] == mk(Op::STORAGE, l[0], l[1], l[2]); }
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
        SmallVec<Value, 4> parts =
            mem::split_store(l, &facts, [](Value read, Value slot) { return simplify::storage_may_alias(read, slot) == Tri::False; });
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
    // A value as bits of another, each moved by as much: its bit i is x's bit
    // i - moved where `left` has i, 0 elsewhere - a mask of x, x and-ed with a
    // constant, several masks of x or-ed (a field between them cleared).
    struct Bits {
        Value x;
        i64 moved = 0;
        Word256 left;
    };
    static Bits bits_of(Value v) {
        check_stack();
        const Bits all{v, 0, bits(256, 0)};
        if (const auto [x, c] = and_constant(v); !x.nil()) {
            Bits b = bits_of(x);
            b.left = pan::band(b.left, c);
            return b;
        }
        if (const auto m = alg::as_mask(v)) {
            if (!m->concrete() || m->isize() <= 0 || m->ioff() < 0 || m->lo() < 0) return all;
            return Bits{m->x, m->ishl(), bits(m->isize(), m->lo())};
        }
        if (v.is(Op::OR)) {
            Bits b = bits_of(v[0]);
            for (Value t : v.args()) {
                const Bits o = bits_of(t);
                if (o.x != b.x || o.moved != b.moved) return all;
                b.left = pan::bor(b.left, o.left);
            }
            return b;
        }
        return all;
    }
    // the bits [off, off + 256) of a word, those before its first ones 0
    static Word256 moved(const Word256& w, i64 off) {
        if (off <= -256 || off >= 256) return Word256{};
        return off < 0 ? pan::shl(Word256::of(u64(-off)), w) : pan::shr(Word256::of(u64(off)), w);
    }
    // what is known of a variable's bits
    static const Word* word_in(const State& env, Value variable) {
        const auto it = std::find_if(env.words.begin(), env.words.end(), [&](const Word& w) { return w.variable == variable; });
        return it != env.words.end() ? &*it : nullptr;
    }
    // a value or-ed of several without those that are 0: bits a variable has
    // cleared
    static Value without_cleared(Value v, const State& env) {
        if (!v.is(Op::OR)) return v;
        SmallVec<Value, 8> rest;
        for (Value t : v.args()) {
            const Bits b = bits_of(t);
            const Word* w = b.x.is_name() ? word_in(env, b.x) : nullptr;
            const Word256 of = moved(b.left, b.moved);
            if (!w || pan::band(w->zero, of) != of) rest.push_back(t);
        }
        if (rest.size() == v.size()) return v;
        Value r = small(0);
        for (Value t : rest) r = alg::bor(r, t);
        return r;
    }
    // The lines of a STORE: none for the value the slot was given there last,
    // nor for the bits a variable took of it that no line wrote since - the
    // slot's own -; beside those, the bits the variable has cleared, a
    // number, the others as they are: a line for each run of them, the lowest
    // first (none of them reads the slot). Another slot's word - `a[i] = _1`,
    // _1 an address read elsewhere - is one value.
    // the value of a STORE of `size` bits, those it takes: without a mask that
    // keeps them, the same field
    static Value low(Value v, i64 size) {
        while (const auto m = alg::as_mask(v)) {
            if (!m->concrete() || m->ioff() != 0 || m->lo() != 0 || m->isize() < size) break;
            v = m->x;
        }
        return v;
    }
    // the bits [off, off + size) of the slot are the value's low ones: a line
    // before wrote them, or a wider field they are in, and nothing since
    static bool there(const State& env, Value slot, i64 size, i64 off, Value v) {
        const Value x = low(v, size);
        return std::any_of(env.given.begin(), env.given.end(), [&](const Given& g) {
            if (g.slot != slot || g.off > off || g.off + g.size < off + size) return false;
            if (g.off == off) return low(g.value, size) == x;
            return low(alg::mask(size, off - g.off, g.off - off, g.value), size) == x;
        });
    }
    static SmallVec<Value, 4> runs(Value l, const State& env) {
        SmallVec<Value, 4> one{l};
        if ((env.words.empty() && env.given.empty()) || !l[0].is_small() || !l[1].is_small()) return one;
        const i64 size = l[0].small_val(), off = l[1].small_val();
        if (size <= 0 || off < 0 || off + size > 256) return one;
        if (there(env, l[2], size, off, l[3])) return {};
        const Value v = without_cleared(l[3], env);
        auto store = [&](i64 n, i64 at, Value x) {
            const Value r = mk(Op::STORE, small(n), small(at), l[2], x);
            if (r != l) cx().pcs.inherit(r, l);
            return r;
        };
        if (v != l[3]) one = SmallVec<Value, 4>{store(size, off, v)};
        // (its low bits, those a STORE takes; the bits of a mask as wide)
        Value x = v;
        i64 from = 0;
        if (const auto m = alg::as_mask(v)) {
            if (!m->concrete() || m->ioff() < 0 || m->lo() != 0 || m->isize() != size) return one;
            from = m->ioff();
            x = m->x;
        }
        const Word* w = x.is_name() ? word_in(env, x) : nullptr;
        if (!w || from + size > 256) return one;
        enum class Bit : u8 { Own, Cleared, Other };
        auto bit = [&](i64 i) {
            const Word256 b = bits(1, i);
            if (w->slot == l[2] && i + w->shift == off + i - from && !pan::band(w->own, b).is_zero()) return Bit::Own;
            return pan::band(w->zero, b).is_zero() ? Bit::Other : Bit::Cleared;
        };
        SmallVec<Value, 4> res;
        bool own = false;
        for (i64 i = from; i < from + size;) {
            const Bit k = bit(i);
            i64 end = i + 1;
            while (end < from + size && bit(end) == k) ++end;
            if (k == Bit::Cleared && end - i == size) return SmallVec<Value, 4>{store(size, off, small(0))};
            own = own || k == Bit::Own;
            if (k != Bit::Own)
                res.push_back(store(end - i, off + i - from, k == Bit::Cleared ? small(0) : alg::mask(end - i, i, -i, x)));
            i = end;
        }
        if (!own) return one;
        // (each line finds the slot again: none changes what it is read from)
        if (res.size() > 1 && simplify::changes(simplify::summary(l), simplify::summary(l[2]))) return one;
        return res;
    }
    // what a variable set to e holds of a slot: bits of it, those a constant
    // leaves; nullopt: nothing
    static std::optional<Word> word_of(Value variable, Value e) {
        const Bits b = bits_of(e);
        if (!b.x.is(Op::STORAGE, 3) || !b.x[0].is_small() || !b.x[1].is_small()) return std::nullopt;
        const i64 size = b.x[0].small_val(), off = b.x[1].small_val();
        if (size <= 0 || off < 0 || off + size > 256) return std::nullopt;
        const Word256 own = pan::band(b.left, bits(size, b.moved));
        return Word{variable, b.x[2], off - b.moved, own, pan::bnot(own)};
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
            if (simplify::changes(w, simplify::summary(x.variable))) return true;
            // (the slot's bits a line writes: its own no more, the others still)
            if (fields && line[2] == x.slot && !simplify::changes(w, simplify::summary(x.slot)))
                x.own = pan::band(x.own, pan::bnot(bits(line[0].small_val(), line[1].small_val() - x.shift)));
            else if (simplify::changes(w, simplify::summary(mk(Op::STORAGE, small(256), small(0), x.slot))))
                x.own = Word256{};
            return x.own.is_zero() && x.zero.is_zero();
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
        env.given.push_back(Given{l[2], low(l[3], size), size, off});
    }
    // what both paths leave
    static void meet(State& a, const State& b) {
        std::erase_if(a.given, [&](const Given& x) { return std::find(b.given.begin(), b.given.end(), x) == b.given.end(); });
        std::erase_if(a.conds, [&](const Cond& c) { return std::find(b.conds.begin(), b.conds.end(), c) == b.conds.end(); });
        std::erase_if(a.words, [&](Word& x) {
            const Word* y = word_in(b, x.variable);
            if (!y) return true;
            x.own = y->slot == x.slot && y->shift == x.shift ? pan::band(x.own, y->own) : Word256{};
            x.zero = pan::band(x.zero, y->zero);
            return x.own.is_zero() && x.zero.is_zero();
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
        if (l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && l[1].has_flags(F_STORAGE) &&
            !simplify::changes(simplify::summary(l), simplify::summary(l[1])))
            if (const auto w = word_of(l[0], l[1])) env.words.push_back(*w);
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
