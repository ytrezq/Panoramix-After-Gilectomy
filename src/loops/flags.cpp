// A loop's test held in a flag, read at its head (round 12, T20): the code
// tests `while (a != 0 && b >= c[a])` once before the loop and once at the end
// of each iteration, for the next one's values; the two tests joined in a
// variable, the text said
//
//   f = C(x0); while f: ...; f = C(x'); x = x'          (x0, x' the values the
//                                                        variables start with,
//                                                        and go on with)
//
// - the loop tests C(x) at its head: `while C(x)`. C is read off one of the
// values given to f - the values the variables have next, x', in it made the
// variables again (one stepping by a number: a step back) - and is kept only
// where, for the values the loop starts with and for those each CONTINUE goes
// on with, it is the value f was given (the same normal form; before the loop,
// with what the path knows: a part of the test the code left out where it
// holds already).
//
// The same runs: f is given its value by a line of the list the loop (the
// CONTINUE) is in, nothing between the two setting f or changing what the
// value reads; at the head, C(x) reads the same state with the variables at
// those values. The flag is read by nothing else (cleanup_vars drops its
// lines).
//
// The test may read a word of memory that the lines before the loop wrote (a
// local's: `while mem[p]`, the flag first set to what was stored there): the two
// are compared with those writes in the words they read. And a part of it
// that another variable holds (`_11 = _10 and s + 1 < n`, _10 set just before)
// is read as what that one was given.
//
// A word the test reads, not the test itself - the slot of `while stor[_11]: ...;
// _11 = <the slot of s + 2>; s = s + 1` -, is read at the head the same way, its
// value there (word_before). So is a bound that is the same number each time - the
// length of an array of one element, `_89 = 1; while s < _89: ...; _89 = 1` -: the
// number, by which the loop's trips are counted.
#include "loops/loops.hpp"

#include <algorithm>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "loops/internal.hpp"
#include "simplify/effects.hpp"
#include "simplify/simplify.hpp"

namespace pan::loops {

using namespace detail;

namespace {

Value small(i64 x) { return Value::small(x); }

// the truth value a line gives the flag f: a SETVAR's; an if's whose
// branches each give it one, one of them a number - the test and (or) the
// other's; NIL: another line
Value given(Value l, Value f) {
    if (l.is(Op::SETVAR, 2)) return l[0] == f ? alg::to_bool(l[1]) : Value();
    if (!l.is(Op::IF, 3) || !l[1].is_list() || !l[2].is_list() || l[1].size() != 1 || l[2].size() != 1) return Value();
    const Value a = given(l[1][0], f), b = given(l[2][0], f);
    if (a.nil() || b.nil()) return Value();
    const Value c = alg::to_bool(l[0]), n = alg::iszero(l[0]);
    if (b == small(0)) return alg::band(c, a);
    if (b == small(1)) return alg::bor(n, a);
    if (a == small(0)) return alg::band(n, b);
    if (a == small(1)) return alg::bor(c, b);
    return Value();
}

// e with each word of k < 32 bytes of the call's data, a call's return data or
// memory as the first k bytes of the 32 at their place (`byte(0, w)` and the
// byte w starts with): for a comparison
Value from_whole_words(Value e) {
    if (!e.is_expr()) return e;
    const bool cd = e.is(Op::CALLDATA_BYTES, 2), rd = e.is(Op::RETURNDATA_BYTES, 3), m = e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2);
    if (cd || rd || m) {
        const Value n = cd ? e[1] : rd ? e[2] : e[0][1];
        if (!n.is_small() || n.small_val() < 1 || n.small_val() > 31) return e;
        const Value at = cd ? e[0] : rd ? e[1] : e[0][0], word = small(32);
        const Value w = cd ? mk(Op::CALLDATALOAD, at) : rd ? mk(Op::RETURNDATA_BYTES, e[0], at, word) : mk(Op::MEM, mem::make_range(at, word));
        const i64 bits = 8 * n.small_val();
        return alg::mask(bits, 256 - bits, bits - 256, w);
    }
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value x = from_whole_words(a);
        changed |= x != a;
        args.push_back(x);
    }
    if (!changed || !alg::is_pure(e.op())) return e;
    return alg::apply(e.op(), args.span());
}

}  // namespace

bool detail::same_truth(Value a, Value b) {
    if (a == b) return true;
    const Value x = alg::iszero(a), y = alg::iszero(b);
    if (simplify::simplify_exp(x) == simplify::simplify_exp(y)) return true;
    const Value p = from_whole_words(x), q = from_whole_words(y);
    return (p != x || q != y) && simplify::simplify_exp(p) == simplify::simplify_exp(q);
}

detail::Undone::Undone(Value setvars, Value but) {
    for (Value x : setvars.args()) {
        const Value v = x[0], e = x[1];
        if (e.is_int() || e == v || v == but) continue;
        if (const auto d = alg::const_diff(e, v)) {
            back_.add(v, alg::sub(v, *d));
            continue;
        }
        // (a name of its own meanwhile: no step undone in it)
        const Value mark = Value::name(NameKind::LOOP, kMark + u32(from_.size()));
        from_.push_back(e);
        marks_.push_back(mark);
        unmark_.add(mark, v);
    }
}

Value detail::Undone::operator()(Value e) {
    e = marked(e);
    if (!back_.empty()) e = back_(e);
    return unmark_.empty() ? e : unmark_(e);
}

Value detail::Undone::marked(Value e) {
    for (usize i = 0; i < from_.size(); ++i) {
        if (e == from_[i]) return marks_[i];
        // (bits of the word x whose x >> k the variable goes on with: bits
        // of that one, k below)
        const auto f = alg::as_mask(from_[i]), m = alg::as_mask(e);
        if (f && m && f->concrete() && m->concrete() && f->x == m->x && f->ishl() == -f->ioff() && f->ioff() > 0 &&
            f->isize() + f->ioff() == 256 && m->ioff() >= f->ioff())
            return alg::mask(m->isize(), m->ioff() - f->ioff(), m->ishl() + f->ioff(), marks_[i]);
        // (bits of a field of a slot: bits of the field)
        const Value x = from_[i];
        if (x.is(Op::STORAGE, 3) && e.is(Op::STORAGE, 3) && x[2] == e[2] && x[0].is_small() && x[1].is_small() && e[0].is_small() &&
            e[1].is_small() && e[1].small_val() >= x[1].small_val() &&
            e[1].small_val() + e[0].small_val() <= x[1].small_val() + x[0].small_val())
            return alg::mask(e[0].small_val(), e[1].small_val() - x[1].small_val(), 0, marks_[i]);
    }
    if (!(e.is_expr() || e.is_list()) || from_.empty()) return e;
    // (the truth of bits of a word is that of the bits moved to its end:
    // `x >> 1` where the text has `x & ~1`)
    if (e.is(Op::BOOL, 1) || e.is(Op::ISZERO, 1))
        if (const auto m = alg::as_mask(e[0]); m && m->concrete() && m->ioff() > 0 && m->ishl() != -m->ioff() && m->ioff() + m->isize() + m->ishl() <= 256) {
            const Value x = marked(alg::mask(m->isize(), m->ioff(), -m->ioff(), m->x));
            return e.is(Op::BOOL) ? alg::to_bool(x) : alg::iszero(x);
        }
    if (const Value* r = memo_.find(e)) return *r;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value x = marked(a);
        changed |= x != a;
        args.push_back(x);
    }
    const Value r = !changed ? e : e.is_expr() && alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like(e, args.span());
    memo_.put(e, r);
    return r;
}

namespace {

// the line gives f a truth value as it is: 0 or 1
bool truth_line(Value l, Value f) {
    if (l.is(Op::SETVAR, 2)) return l[0] == f && (alg::is_bool(l[1]) || l[1] == small(0) || l[1] == small(1));
    return l.is(Op::IF, 3) && l[1].is_list() && l[2].is_list() && l[1].size() == 1 && l[2].size() == 1 && truth_line(l[1][0], f) &&
           truth_line(l[2][0], f);
}
// v with the truth of n - what n was given, val - where v asks for it (any: n
// is a truth value itself)
Value truth_in(Value v, Value n, Value val, bool any) {
    if (v.is(Op::BOOL, 1) && v[0] == n) return val;
    if (v.is(Op::ISZERO, 1) && v[0] == n) return alg::iszero(val);
    if (any && v == n) return val;
    if (!v.is_expr() || !reads_name(v, n)) return v;
    check_stack();
    SmallVec<Value, 8> args;
    for (Value a : v.args()) args.push_back(truth_in(a, n, val, any));
    return alg::is_pure(v.op()) ? alg::apply(v.op(), args.span()) : mk_like(v, args.span());
}

// what gives the flag its value before lines[at] (a loop, a CONTINUE): one of
// the few lines before it, nothing after it in the way - the parts of it that
// variables set just before hold read as what those were given (depth: how
// many such steps)
struct Given {
    Value value;  // NIL: none
    usize at = 0;
};
// (the same for a word: the line that sets the variable, its value as it is)
Given word_before(std::span<const Value> lines, usize at, Value f) {
    constexpr usize kMaxBetween = 8;
    for (usize k = at; k-- > 0 && at - k <= kMaxBetween;) {
        const Value l = lines[k];
        if (l.is(Op::SETVAR, 2) && l[0] == f) {
            if (simplify::summary(l[1]).reads & (simplify::S_GAS | simplify::S_MSIZE)) return {};
            for (usize j = k + 1; j < at; ++j)
                if (simplify::affects(lines[j], l[1]) || reads_name(lines[j], f)) return {};
            return Given{l[1], k};
        }
        if (sets_name(l, f) || !line_falls_through(l)) return {};
    }
    return {};
}
Given given_before(std::span<const Value> lines, usize at, Value f, int depth = 0) {
    constexpr usize kMaxBetween = 8;
    for (usize k = at; k-- > 0 && at - k <= kMaxBetween;) {
        if (Value v = given(lines[k], f); !v.nil()) {
            if (depth < 3) {
                const simplify::EffectSummary& s = simplify::summary(v);
                if (!s.var_reads.nil())
                    for (Value n : s.var_reads.args()) {
                        if (!n.is_name(NameKind::TMP) || n == f) continue;
                        const Given g = given_before(lines, k, n, depth + 1);
                        if (g.value.nil()) continue;
                        const Value r = truth_in(v, n, g.value, truth_line(lines[g.at], n));
                        if (!reads_name(r, n)) v = r;
                    }
            }
            for (usize j = k + 1; j < at; ++j)
                if (simplify::affects(lines[j], v) || reads_name(lines[j], f)) return {};
            return Given{v, k};
        }
        const Value l = lines[k];
        if (sets_name(l, f) || !line_falls_through(l)) return {};
    }
    return {};
}

// e with the words of memory that st knows in the place of their reads
Value with_memory(Value e, const mem::MemState& st) {
    if (!e.is_expr() || !e.has_flags(F_MEM)) return e;
    if (e.is(Op::MEM, 1)) {
        if (!e[0].is(Op::RANGE, 2)) return e;
        const auto r = st.read(e[0]);
        const auto w = r ? mem::as_word(*r) : std::nullopt;
        return w && !w->has_flags(F_MEM) ? *w : e;
    }
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value x = with_memory(a, st);
        changed |= x != a;
        args.push_back(x);
    }
    if (!changed) return e;
    return alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like(e, args.span());
}

class FlagWalk final : public LoopWalk {
private:
    bool loop(SmallVec<Value, 32>& lines, usize i, const alg::Facts& facts, const Around* up) override {
        const Value w = lines[i];
        if (!w[1].is_list() || !w[3].is_list()) return false;
        // the test: a variable of the trace, or its negation
        Value f = w[0];
        bool holds = true;
        while (f.is(Op::BOOL, 1) || f.is(Op::ISZERO, 1)) {
            holds ^= f.is(Op::ISZERO, 1);
            f = f[0];
        }
        word_ = !f.is_name(NameKind::TMP);
        if (word_) {
            // (or a test that reads one an iteration sets, for the next one's
            // values: the slot of `while stor[_11]: ...; _11 = <the slot of s + 1>`)
            const simplify::EffectSummary& s = simplify::summary(w[0]);
            f = Value();
            if (!s.var_reads.nil() && !(s.reads_any & simplify::S_VARS))
                for (Value n : s.var_reads.args())
                    if (f.nil() && n.is_name(NameKind::TMP) && sets_name_in_body(w, n)) f = n;
            if (f.nil()) return false;
        }
        const Value sv = w[3];
        for (Value x : sv.args())
            if (!x.is(Op::SETVAR, 2) || reads_name(x[1], f)) return false;
        SmallVec<Value, 8> names;
        setvar_names(sv, names);
        for (Value x : sv.args())
            if (reads_any(x[1], names.span())) return false;
        const Given start = before(lines.span(), i, f);
        if (start.value.nil()) return false;
        // each CONTINUE's
        tests_.clear();
        if (!continues(w[1], w[2], f) || tests_.empty()) return false;
        // (read by the test alone)
        if (reads_name(without_, f) || sets_name(without_, f)) return false;
        const std::span<const Value> fs(&f, 1);
        for (usize k = i + 1; k < lines.size(); ++k)
            if (reads_one(lines[k], fs)) return false;
        if (read_outside(fs, lines, i, up)) return false;
        // C, off one of them
        SmallVec<Value, 4> tried;
        auto good = [&](Value c) {
            if ((c.is_int() && !word_) || c.nil() || std::find(tried.begin(), tried.end(), c) != tried.end()) return false;
            tried.push_back(c);
            // (what an iteration sets isn't there at the first head)
            if (reads_name(c, f)) return false;
            for (Value l : simplify::summary(c).var_reads.nil() ? std::span<const Value>() : simplify::summary(c).var_reads.args())
                if (std::find(names.begin(), names.end(), l) == names.end() && sets_name_in_body(w, l)) return false;
            if (simplify::summary(c).reads_any & simplify::S_VARS) return false;
            for (const Test& t : tests_)
                if (!same(at(c, names.span(), t.setvars), t.value)) return false;
            const Value first = at(c, names.span(), sv);
            if (word_) return same(first, start.value);
            if (same_truth(first, start.value) || same_truth(alg::decide(first, &facts), alg::decide(start.value, &facts))) return true;
            if (!first.has_flags(F_MEM) && !start.value.has_flags(F_MEM)) return false;
            // (the words the lines before the loop wrote)
            SmallVec<Lines, 8> before;
            for (const Around* o = up; o && !o->loop() && before.size() < 7; o = o->up)
                before.push_back(Lines{nullptr, o->lines->span().subspan(0, o->at)});
            for (usize k = 0; k + 1 < before.size(); ++k) before[k].up = &before[k + 1];
            const Lines own{before.empty() ? nullptr : &before[0], lines.span().subspan(0, i)};
            const mem::MemState st = written_before(own, &facts);
            const Value x = with_memory(first, st), y = with_memory(start.value, st);
            return same_truth(x, y) || same_truth(alg::decide(x, &facts), alg::decide(y, &facts));
        };
        Value test;
        for (const Test& t : tests_) {
            Undone u(t.setvars);
            if (const Value c = u(t.value); good(c)) {
                test = c;
                break;
            }
        }
        if (test.nil()) {
            Undone u(sv);
            if (const Value c = u(start.value); good(c)) test = c;
        }
        if (test.nil()) return false;
        if (word_) {
            Subst given;
            given.add(f, test);
            test = given(w[0]);
            if (!simplify::summary(test).pure()) return false;
        }
        const Value r = mk(Op::WHILE, holds || word_ ? test : alg::iszero(test), without_, w[2], sv);
        cx().pcs.inherit(r, w);
        lines[i] = r;
        // (the line before the loop is dead now, as those of the iterations:
        // out, so that this loop isn't looked at again)
        SmallVec<Value, 32> out;
        for (usize k = 0; k < lines.size(); ++k)
            if (k != start.at) out.push_back(lines[k]);
        lines = out;
        next_ = i - 1;
        return true;
    }

    // what each CONTINUE of `id` in list goes on with: the flag's value, the
    // variables'; `without_` the list without the flag's lines. False where
    // one has no such value.
    struct Test {
        Value value, setvars;
    };
    bool continues(Value list, Value id, Value f) {
        check_stack();
        SmallVec<Value, 32> out;
        SmallVec<usize, 4> gone;
        for (usize k = 0; k < list.size(); ++k) {
            const Value l = list[u32(k)];
            if (!has_jump_to(l, id)) {
                out.push_back(l);
                continue;
            }
            if (l.is(Op::CONTINUE, 2)) {
                const Given g = before(list.args(), k, f);
                if (g.value.nil()) return false;
                tests_.push_back(Test{g.value, l[1]});
                gone.push_back(g.at);
                out.push_back(l);
                continue;
            }
            if (!l.is(Op::IF, 3)) return false;
            Value arm[2];
            for (u32 s = 0; s < 2; ++s) {
                if (!continues(l[s + 1], id, f)) return false;
                arm[s] = without_;
            }
            const Value r = mk(Op::IF, l[0], arm[0], arm[1]);
            cx().pcs.inherit(r, l);
            out.push_back(r);
        }
        SmallVec<Value, 32> kept;
        for (usize k = 0; k < out.size(); ++k)
            if (std::find(gone.begin(), gone.end(), k) == gone.end()) kept.push_back(out[k]);
        without_ = mk_trace(kept.span());
        return true;
    }

    // what f is given before lines[at], two such the same: truth values, or words
    Given before(std::span<const Value> lines, usize at, Value f) const { return word_ ? word_before(lines, at, f) : given_before(lines, at, f); }
    bool same(Value a, Value b) const {
        return word_ ? a == b || simplify::simplify_exp(a) == simplify::simplify_exp(b) : same_truth(a, b);
    }

    bool word_ = false;  // (f a word the test reads, not the test)
    std::vector<Test> tests_;
    Value without_;
};

}  // namespace

Value flag_tests(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    return FlagWalk().trace(trace);
}

}  // namespace pan::loops
