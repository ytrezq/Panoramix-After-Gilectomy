// An if whose one arm is the other where it runs (round 12; T23's fast paths):
//
//   if e: (if e >= 78: revert); v = 10**e        else: v = 1
//   if x < 307: v = x**2                         else: (if x >= 2^128: revert); v = x**2
//
// - the arm of the values a compiler (or its author) computes apart, a number
// where the general form gives that number, a check left out where it can't
// fail. An arm written with what the if's condition says where the *other* arm
// runs: a test it decides decided (its lines in the test's place), the word it
// says is a number (`x == k`, `not x`) that number; if both arms so written are
// the same lines, the arm does there what the other does: the arm is the if,
// whatever the condition - one form for every value, the text's as the source
// has it.
//
// Not where the number makes a divisor 0: `if not x: v = 0 else: v = y / x` is `y
// / x` for the EVM (a division by zero is 0), but the test is what the code says
// of it.
//
// (r12, T15) And writes of as many words as the condition says there are:
//
//   if n: mem[p len 32 * n] = v      ->   mem[p len 32 * n] = v
//
// - a new array's zeroes, its copy: no byte where n is 0, whatever the
// condition; what they write is then written on every path, and known where
// the paths meet. An if that does something else too stays whole: an
// allocation's (the pointer moved, the length written, the bytes copied) reads
// as one thing, and the memory pass knows its two arms as they are. But for the
// storage's: `if not n: end = 0 else: stor[s len n] = v; end = n` is the second arm.
//
// Exact: the arms' lines change nothing the condition reads (each term of it
// reads the same wherever it is in them), every rewrite holds wherever the
// condition does, and equal lines run the same from the same state. The
// condition is an expression: evaluating it does nothing (where it is a read of
// memory and msize is read, the if stays: Conds::kept_read).
#include "core/off66.hpp"  // TEMP66
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

#include <algorithm>
#include <optional>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "simplify/effects.hpp"

namespace pan::simplify {

namespace {

Value small(i64 x) { return Value::small(x); }

// (what an arm may be to be compared: a few short lines)
constexpr u32 kMaxLines = 8;
constexpr u32 kMaxNodes = 600;
// (a variable no trace has)
constexpr u64 kNoName = 0xfffffffe;

// lines that only compute: variables set, checks before them (a branch that
// fails). An arm that writes memory is a copy's, a buffer's: the code's own
// two ways to fill it, the text's too. (Not one that stores as many slots as
// something says: the elements of an array, none of them and all of them.)
bool computes(Value arm) {
    for (Value l : arm.args()) {
        if (l.is(Op::SETVAR, 2)) continue;
        if (l.is(Op::STORE_RANGE, 3) && !l[1].is_int() && !off66('a')) continue;  // TEMP66
        if (!l.is(Op::IF, 3)) return false;
        const bool t = ends(l[1]), e = ends(l[2]);
        if (t == e || !computes(t ? l[2] : l[1])) return false;
    }
    return true;
}

// the last line of an arm whose checks are passed: its last line, or in the
// branch of its last line (a check's, the rest of the arm in it) that goes on
Value last_line(Value arm) {
    for (int depth = 0; depth < 16; ++depth) {
        if (!arm.is_list() || arm.size() == 0) return Value();
        const Value l = arm[arm.size() - 1];
        if (!l.is(Op::IF, 3)) return l;
        const bool t = ends(l[1]), e = ends(l[2]);
        if (t == e) return l;
        const Value on = t ? l[2] : l[1];
        if (on.size() == 0) return l;
        arm = on;
    }
    return Value();
}

// the two arms may be the same lines: they end alike
bool alike(Value a, Value b) {
    const Value x = last_line(a), y = last_line(b);
    if (x.nil() || y.nil() || !x.is_expr() || !y.is_expr() || x.op() != y.op() || x.size() != y.size()) return false;
    switch (x.op()) {
        case Op::SETVAR: return x[0] == y[0];
        case Op::IF:
        case Op::WHILE:
        case Op::CONTINUE:
        case Op::GOTO:
        case Op::LABEL: return false;
        default: return true;
    }
}

// What the condition says where it holds (or not): facts, and the word it
// says is a number
struct Known {
    alg::Facts facts;
    Value word, number;  // NIL: none
    Value same;          // the word as the low bytes of the 32 it ends; NIL: none
    Value read;          // the word as a read of memory where the arms start; NIL: none
};
// k < 32 bytes of a call's data (or its return data) at a constant place, as
// the low bytes of the word that ends with them: `ext_call.return_data[31 len
// 1]` is `uint8(ext_call.return_data[0])`
Value low_bytes(Value w) {
    const bool rd = w.is(Op::RETURNDATA_BYTES, 3), cd = w.is(Op::CALLDATA_BYTES, 2);
    if (!rd && !cd) return Value();
    const Value at = w[rd ? 1 : 0], n = w[rd ? 2 : 1];
    if (!at.is_small() || !n.is_small() || n.small_val() < 1 || n.small_val() > 31 || at.small_val() < 32 - n.small_val())
        return Value();
    const Value from = small(at.small_val() + n.small_val() - 32);
    const Value word = rd ? mk(Op::RETURNDATA_BYTES, w[0], from, small(32)) : mk(Op::CALLDATALOAD, from);
    return alg::mask(8 * n.small_val(), 0, 0, word);
}
Known known(Value cond, bool holds) {
    Known k;
    k.facts = alg::Facts().with(cond, holds);
    Value c = cond;
    for (;;) {
        if (c.is(Op::ISZERO, 1)) {
            holds = !holds;
            c = c[0];
        } else if (c.is(Op::BOOL, 1)) {
            c = c[0];
        } else {
            break;
        }
    }
    if (c.is(Op::EQ, 2)) {
        if (!holds || c[0].is_int() == c[1].is_int()) return k;
        k.word = c[0].is_int() ? c[1] : c[0];
        k.number = c[0].is_int() ? c[0] : c[1];
    } else if (!holds && !alg::is_bool(c)) {
        k.word = c;
        k.number = small(0);
    } else if (c.is_expr() && c.size() == 2) {
        // (no more than 0: `0 >= n`, not `n > 0`)
        const Value zero = small(0);
        const bool none = holds ? (c.is(Op::GE) && c[0] == zero) || (c.is(Op::LE) && c[1] == zero)
                                : (c.is(Op::LT) && c[0] == zero) || (c.is(Op::GT) && c[1] == zero);
        if (none) {
            k.word = c[0] == zero ? c[1] : c[0];
            k.number = zero;
        }
    }
    if (!k.word.nil()) k.same = low_bytes(k.word);
    return k;
}

// lines written with what k says
class Written {
public:
    explicit Written(const Known& k) : k_(k) {}

    // the arm's lines, in out; false where one keeps it from being compared
    // (a loop, a division by the number 0)
    bool lines(Value arm, SmallVec<Value, 32>& out) {
        check_stack();
        for (Value l : arm.args()) {
            poll();
            if (!out.empty() && ends(out.back())) return true;
            if (l.is(Op::IF, 3)) {
                Value c = k_.word.nil() ? l[0] : simplify_word(number_in(l[0]));
                if (!c.is_int())
                    if (const Tri t = alg::eval_bool(c, &k_.facts); alg::decided(t)) c = small(t == Tri::True ? 1 : 0);
                if (divides_) return false;
                if (c.is_int()) {
                    if (!lines(c == small(0) ? l[2] : l[1], out)) return false;
                    continue;
                }
                SmallVec<Value, 32> t, e;
                if (!lines(l[1], t) || !lines(l[2], e)) return false;
                out.push_back(mk(Op::IF, c, mk_trace(t.span()), mk_trace(e.span())));
                continue;
            }
            if (!l.is_expr() || l.has_flags(F_LOOPCTL)) return false;
            const Value r = k_.word.nil() ? l : simplify_line(number_in(l));
            if (divides_) return false;
            if (r.nil()) continue;
            out.push_back(r);
            // (the word's place written: a read of it is another word)
            if (!read_gone_ && !k_.read.nil() && affects(r, k_.read)) {
                read_gone_ = true;
                memo_ = Memo<Value, Value>();
            }
        }
        return true;
    }

private:
    Value number_in(Value e) {
        if (e == k_.word || (!k_.same.nil() && e == k_.same) || (!read_gone_ && !k_.read.nil() && e == k_.read)) return k_.number;
        if (!(e.is_expr() || e.is_list())) return e;
        if (const Value* r = memo_.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value x = number_in(a);
            changed |= x != a;
            args.push_back(x);
        }
        Value r = e;
        if (changed) {
            const u32 by = e.is(Op::ADDMOD) || e.is(Op::MULMOD) ? 2 : 1;
            if ((e.is(Op::DIV) || e.is(Op::SDIV) || e.is(Op::MOD) || e.is(Op::SMOD) || by == 2) && args[by] == small(0) &&
                e[by] != small(0))
                divides_ = true;
            r = alg::is_pure(e.op()) && e.is_expr() ? alg::apply(e.op(), args.span()) : mk_like_checked(e, args.span());
        }
        memo_.put(e, r);
        return r;
    }

    const Known& k_;
    Memo<Value, Value> memo_;
    bool divides_ = false, read_gone_ = false;
};

}  // namespace

namespace {

// a write of a range as long as something says
bool ranged_write(Value l) {
    if (l.is(Op::SETMEM, 2)) return l[0].is(Op::RANGE, 2) && !l[0][1].is_int();
    return l.is(Op::STORE_RANGE, 3) && !l[1].is_int();
}
Value out_of_guard(Value cond, Value arm, bool runs) {
    if (arm.size() > kMaxLines || exp_size(arm, kMaxNodes) >= kMaxNodes || affects(arm, cond)) return Value();
    for (Value l : arm.args())
        if (!ranged_write(l)) return Value();
    // (where the condition doesn't hold, all of them empty)
    const Known empty = known(cond, !runs);
    SmallVec<Value, 32> lines;
    if (empty.word.nil() || !Written(empty).lines(arm, lines) || !lines.empty()) return Value();
    return arm;
}

// Two arms that end the run. Where the condition says that a word is a number,
// the longer one does what the shorter one does there: it is the if,
//
//   n = mem[q]
//   if 0 >= n: revert A   else: mem[p len ceil32(n)] = ...; revert B
//
// - the way past an older encoder's copy when there is nothing to copy, its loop's
// first test before the loop. before: the line before the if, the word read
Value ended_alike(Value cond, Value t, Value e, Value before) {
    for (const bool holds : {true, false}) {
        const Value less = holds ? t : e, more = holds ? e : t;
        if (less.size() >= more.size() && less.size() != 1) continue;
        Known k = known(cond, holds);
        if (k.word.nil()) continue;
        if (before.is(Op::SETVAR, 2) && before[1].is(Op::MEM, 1)) {
            if (before[0] == k.word) {
                k.read = before[1];
            } else if (before[1] == k.word) {
                k.read = before[1];
                k.word = before[0];
            }
        }
        // (a word of the state: until a line of the arm may change it)
        if (summary(k.word).reads & (S_MEM | S_MSIZE | S_STORAGE | S_TRANSIENT | S_ACCOUNT)) {
            k.read = k.word;
            k.word = Value::name(NameKind::TMP, kNoName);
        }
        SmallVec<Value, 32> a, b;
        if (!Written(k).lines(less, a) || !Written(k).lines(more, b) || a.empty()) continue;
        const Value last = a.back();
        if (!last.is(Op::REVERT, 1) && !last.is(Op::RETURN, 1)) continue;
        if (mk_trace(a.span()) == mk_trace(b.span())) return more;
    }
    return Value();
}

}  // namespace

// the variables the arm sets to a value it computes, theirs to keep (met_tmps)
void met_in(Value arm) {
    for (Value l : arm.args()) {
        if (l.is(Op::IF, 3)) {
            met_in(l[1]);
            met_in(l[2]);
        } else if (l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && l[1].is_expr() && alg::is_pure(l[1].op()) && !alg::is_bool(l[1])) {
            std::vector<u32>& met = run_flags().met_tmps;
            const auto it = std::lower_bound(met.begin(), met.end(), l[0].name_id());
            if (it == met.end() || *it != l[0].name_id()) met.insert(it, l[0].name_id());
        }
    }
}

Value agreeing_arms(Value cond, Value t, Value e, Value before) {
    if (!t.is_list() || !e.is_list()) return Value();
    if (t.size() == 0 || e.size() == 0) return out_of_guard(cond, t.size() ? t : e, t.size() != 0);
    if (t.size() > kMaxLines || e.size() > kMaxLines) return Value();
    if (ends(t) && ends(e)) {
        if (affects(t, cond) || affects(e, cond) || exp_size(t, kMaxNodes) >= kMaxNodes || exp_size(e, kMaxNodes) >= kMaxNodes) return Value();
        return ended_alike(cond, t, e, before);
    }
    if (!alike(t, e) || !computes(t) || !computes(e)) return Value();
    if (affects(t, cond) || affects(e, cond)) return Value();
    if (exp_size(t, kMaxNodes) >= kMaxNodes || exp_size(e, kMaxNodes) >= kMaxNodes) return Value();
    // (kept: the arm that is the if; the other runs where the condition says)
    for (const bool holds : {true, false}) {
        const Known k = known(cond, holds);
        SmallVec<Value, 32> a, b;
        if (!Written(k).lines(t, a) || !Written(k).lines(e, b)) continue;
        if (mk_trace(a.span()) != mk_trace(b.span())) continue;
        const Value r = holds ? e : t;
        met_in(r);
        return r;
    }
    return Value();
}

}  // namespace pan::simplify
