// (r12) What a loop that copies checked words leaves in memory: see filled.hpp.
#include "simplify/filled.hpp"

#include <optional>

#include "algebra/construct.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/smallvec.hpp"
#include "loops/loops.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

// v (a line, a list) has a CONTINUE of the loop id
bool continues(Value v, Value id) {
    if (v.is(Op::CONTINUE) && v.size() > 0 && v[0] == id) return true;
    if (!(v.is_list() || v.is_expr()) || !v.has_flags(F_LOOPCTL)) return false;
    check_stack();
    for (Value a : v.args())
        if (continues(a, id)) return true;
    return false;
}

namespace {

// the path of a loop's body that goes on to its CONTINUE, through the checks
// on the way (ifs one of whose branches ends the run): its one write of
// memory, the next values of the loop's variables, what the checks say - each
// with the names set on the way read as what they were set to
struct GoingOn {
    Value id;
    Value range, bytes, next;
    SmallVec<Value, 4> names, values;
    SmallVec<Value, 4> tests;

    Value at(Value e) const { return names.empty() ? e : substitute(e, names.span(), values.span()); }

    bool follow(Value list) {
        for (u32 depth = 0; depth < 64 && list.is_list(); ++depth) {
            Value on;
            for (u32 i = 0; i < list.size(); ++i) {
                const Value x = list[i];
                const bool last = i + 1 == list.size();
                if (x.is(Op::SETVAR, 2)) {
                    // (read before the loop's write, or not from memory)
                    const Value v = at(x[1]);
                    if (!x[0].is_name(NameKind::TMP) || summary(v).control || v.has_flags(F_MSIZE) ||
                        (v.has_flags(F_MEM) && !range.nil()))
                        return false;
                    set(x[0], v);
                } else if (x.is(Op::SETMEM, 2)) {
                    if (!range.nil()) return false;
                    range = at(x[0]);
                    bytes = at(x[1]);
                } else if (x.is(Op::CONTINUE, 2) && x[0] == id) {
                    next = at(x[1]);
                    return last && !range.nil();
                } else if (last && (x.is(Op::IF, 3) || x.is(Op::MERGED_IF, 3))) {
                    const bool t = ends(x[1]) && !continues(x[1], id), e = ends(x[2]) && !continues(x[2], id);
                    if (t == e) return false;
                    const Value c = at(x[0]);
                    tests.push_back(t ? alg::iszero(c) : c);
                    on = t ? x[2] : x[1];
                } else {
                    return false;
                }
            }
            if (on.nil()) return false;
            list = on;
        }
        return false;
    }

    // the word written as the word it was taken from: itself, or the one a
    // check says it is (`require w == address(w)`, then address(w))
    Value source() const {
        const auto taken = [](Value w) {
            return w.is(Op::CALLDATALOAD, 1) ||
                   (w.is(Op::MEM, 1) && w[0].is(Op::RANGE, 2) && w[0][1] == Value::small(32));
        };
        const std::optional<Value> w = mem::as_word(bytes);
        if (!w) return Value();
        if (taken(*w)) return *w;
        for (Value t : tests)
            if (t.is(Op::EQ, 2))
                for (u32 s = 0; s < 2; ++s)
                    if (t[s] == *w && taken(t[1 - s])) return t[1 - s];
        return Value();
    }

private:
    void set(Value name, Value v) {
        for (usize i = 0; i < names.size(); ++i)
            if (names[i] == name) {
                values[i] = v;
                return;
            }
        names.push_back(name);
        values.push_back(v);
    }
};

// what every CONTINUE of the loop id in v adds to the variable n, a number:
// false when one adds something else
bool moves_by(Value v, Value id, Value n, std::optional<i64>& by) {
    if (v.is(Op::CONTINUE, 2) && v[0] == id) {
        Value next = n;
        const Value sets = v[1];
        for (Value x : sets.args())
            if (x.is(Op::SETVAR, 2) && x[0] == n) next = x[1];
        const std::optional<Value> d = alg::const_diff(next, n);
        if (!d || !d->is_small() || (by && *by != d->small_val())) return false;
        by = d->small_val();
        return true;
    }
    if (!(v.is_list() || v.is_expr()) || !v.has_flags(F_LOOPCTL)) return true;
    check_stack();
    for (Value a : v.args())
        if (!moves_by(a, id, n, by)) return false;
    return true;
}

bool reads_name(const EffectSummary& s, Value n) {
    if (!(s.reads & S_VARS)) return false;
    if ((s.reads_any & S_VARS) || s.var_reads.nil()) return true;
    for (Value x : s.var_reads.args())
        if (x == n) return true;
    return false;
}

}  // namespace

std::optional<i64> moved_by(Value loop, Value n) {
    std::optional<i64> by;
    return moves_by(loop[1], loop[2], n, by) ? by : std::nullopt;
}

namespace {

mem::MemWrite read_filled(Value loop, const alg::Facts* facts) {
    const mem::MemWrite none{Value(), Value()};
    if (!loop.is(Op::WHILE, 4) || !loop[1].is_list() || !loop[3].is_list()) return none;
    const loops::LoopSummary& ls = loops::summary(loop);
    // (left by its condition alone, what it writes placed)
    if (ls.breaks || ls.continues_outer || !ls.ind || !(ls.cont_effects.writes & S_MEM) ||
        (ls.cont_effects.writes & ~(S_MEM | S_VARS | S_GAS | S_MSIZE)))
        return none;
    GoingOn on;
    on.id = loop[2];
    if (!on.follow(loop[1])) return none;
    const Value word = on.source();
    if (word.nil() || !on.range.is(Op::RANGE, 2) || on.range[1] != Value::small(32)) return none;
    const Value body = mk_list({mk(Op::SETMEM, on.range, mem::sized(32, word)), mk(Op::CONTINUE, loop[2], on.next)});
    const Value plain = mk(Op::WHILE, loop[0], body, loop[2], loop[3]);
    // (a name the body sets and reads as an earlier iteration left it: not a
    // variable of the loop without the lines that set it)
    if (!ls.written.nil()) {
        const EffectSummary& s = summary(plain);
        const Value starts = loop[3];
        for (Value n : ls.written.args()) {
            bool own = false;
            for (Value x : starts.args()) own = own || (x.is(Op::SETVAR, 2) && x[0] == n);
            if (!own && reads_name(s, n)) return none;
        }
    }
    const Value lines = loops::loop_to_setmem(plain, {}, facts);
    if (!lines.is_list() || lines.size() == 0) return none;
    const Value w = lines[lines.size() - 1];
    if (!w.is(Op::SETMEM, 2) || !w[0].is(Op::RANGE, 2)) return none;
    // (as the rounds write it in a line: ceil32(32 * n) bytes are 32 * n)
    return mem::MemWrite{simplify_exp(w[0]), simplify_exp(w[1])};
}

// (asked again at every walk, and by the ones a loop around it is verified with)
struct FilledMemo final : ModuleState {
    struct Write {
        Value range, value;
    };
    Memo<Key2, Write> of;  // (by the loop and the facts' identity)
    void clear_caches() override { of.clear(); }
};

}  // namespace

mem::MemWrite filled_words(Value loop, const alg::Facts* facts) {
    const Key2 key{loop.raw(), facts ? facts->identity() : 0};
    if (const FilledMemo::Write* w = cx().state<FilledMemo>().of.find(key)) return mem::MemWrite{w->range, w->value};
    const mem::MemWrite w = read_filled(loop, facts);
    cx().state<FilledMemo>().of.put(key, FilledMemo::Write{w.range, w.value});
    return w;
}

void in_step(Value loop, std::vector<InStep>& out) {
    if (!loop.is(Op::WHILE, 4) || !loop[3].is_list()) return;
    const loops::LoopSummary& ls = loops::summary(loop);
    if (!ls.stepped.is_list() || ls.stepped.size() < 2) return;
    struct Moved {
        Value name, start;
        i64 by;
    };
    SmallVec<Moved, 8> moved;
    const Value starts = loop[3], stepped = ls.stepped;
    for (Value n : stepped.args()) {
        const std::optional<i64> by = moved_by(loop, n);
        if (!by || *by == 0) continue;
        Value start;
        for (Value x : starts.args())
            if (x.is(Op::SETVAR, 2) && x[0] == n) start = x[1];
        if (start.nil() || start.has_flags(F_MEM | F_MSIZE)) continue;
        const EffectSummary& s = summary(start);
        bool kept = !changes(ls.effects, s);
        if (!ls.written.nil())
            for (Value w : ls.written.args()) kept = kept && !reads_name(s, w);
        if (kept) moved.push_back({n, start, *by});
        if (moved.size() == 8) break;
    }
    const Moved* index = nullptr;
    for (const Moved& m : moved)
        if (m.by == 1 && (!index || (ls.ind && ls.ind->var == m.name))) index = &m;
    if (!index) return;
    Value below;
    if (constexpr i64 kMost = i64(1) << 61; index->start.is_small() && index->start.small_val() >= 0 && index->start.small_val() < kMost)
        below = mk(Op::LT, index->name, Value::small(kMost + index->start.small_val()));
    for (const Moved& m : moved)
        if (m.name != index->name)
            out.push_back({m.name, alg::add(m.start, alg::mul(Value::small(m.by), alg::sub(index->name, index->start))), below});
}

}  // namespace pan::simplify
