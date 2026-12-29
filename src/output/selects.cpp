// (round 12) A number chosen by a flag, read as the choice it is - a pass of
// the ast before the last one's names (output.hpp read_selects), on cx().
//
// Code without a branch chooses with arithmetic: a * (1 - c) + b * c, y + c *
// (x - y), (1 - c) * (x - y) with c a comparison, 0 or 1. The algebra's sums
// spread the flag over their terms, and the text a reader gets is a
// polynomial of `(block.timestamp < _param1)` where the code says max(a, b).
// A sum e a flag c is a factor in is e with 1 for c where c holds, e with 0
// for it where it doesn't: `if c` the one, else the other - each made by the
// algebra, simpler than e since c is gone from it. It is written as the
// branchless select the printer knows, b ^ (c * (a ^ b)): `a if c else b`,
// min(a, b), max(a, b).
//
// Exact: c is 0 or 1 for every value of what it reads (alg::is_bool, or a
// variable every line sets to such a value), e has one value for each of the
// two (c is the same node wherever e has it, and nothing in e moves within a
// line: no gas left, no msize), and a ^ (a ^ b) is b. Not where e holds a
// SafeMath call: the arm that isn't chosen may be the one that fails.
//
// Only where it prints shorter: x + c, a carry, stays the sum it is.
//
// A word where a condition holds, `v = c and x` (the short circuit an if's
// paths made), is `x if c else 0` too where v is read as a word (words).
//
// The simplifier's naming may leave a choice in two lines, `v = c * (a ^ b)`
// and `v ^ b` where it is read: v is the choice then (held).
//
// And the choice code makes with a branch, an if whose two arms set one
// variable and do nothing else, is the same line (read_ifs, one of the ast's
// last passes: two arms set one variable once one_name has joined the copies):
//
//     if not n % 2:            v = 28 if n % 2 else 27
//         v = 27               (min(a, b), max(a, b) where the test orders them)
//     else:
//         v = 28
//
// `v = c or b`, `v = c and b` where an arm is the 1 or the 0 of a truth value,
// the other one evaluated as the if did, where c lets it (no check in it: after
// an `and` it would read as one every path runs); and
// `v = SafeMath.mul(x, y)` where the arm for x = 0 sets what that call gives
// then, 0, without failing (at_zero): an old compiler's library tested its
// operand first.
#include <algorithm>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "analysis/safemath.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "mem/memory.hpp"
#include "output/output.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"

namespace pan::output {

namespace {

constexpr usize kMaxFlags = 6;     // the flags tried in a sum
constexpr usize kMaxParts = 4096;  // the nodes of a sum looked at
constexpr usize kMaxDepth = 8;     // choices within choices
constexpr usize kMaxHeld = 64;     // the variables a choice's product is held in
constexpr usize kMaxChoice = 100;  // the characters of the line of an if that chooses, its indentation with them
constexpr usize kMaxLine = 140;    // of one that is a condition, a call

class Selects {
public:
    explicit Selects(const TraceContext& ctx) : ctx_(ctx) {}

    Value run(Value trace)
    {
        flags_of(trace);
        count_reads(trace);
        for (usize n = 0; n < kMaxHeld; ++n) {
            const Value r = held(trace);
            if (r == trace)
                break;
            trace = r;
            reads_.clear();
            sets_.clear();
            count_reads(trace);
        }
        return words(line(trace));
    }
    // the ifs that choose a word
    Value run_ifs(Value ast)
    {
        flags_of(ast);
        return ifs(ast, 1);
    }

private:
    // ---- the variables that are flags ------------------------------------------------------

    // every value each variable is set to, wherever: a flag where all of them
    // are 0 or 1, the flags among them taken as such
    void flags_of(Value trace)
    {
        std::unordered_map<u64, std::vector<Value>> sets;
        std::unordered_set<u64> others;
        MemoSet<Value> seen;
        const auto walk = [&](auto&& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !seen.add(v))
                return;
            check_stack();
            if (v.is(Op::SETVAR, 2)) {
                sets[v[0].raw()].push_back(v[1]);
            } else if (v.is_expr() && has(v.op(), LINE)) {
                // (a line that sets a variable by itself, not by the SETVARs in it)
                bool within = false;
                for (u32 k = 0; k < v.size(); ++k) {
                    const simplify::Arg a = simplify::arg_kind(v.op(), k);
                    within = within || a == simplify::Arg::Trace || a == simplify::Arg::Setvars;
                }
                const Value w = simplify::summary(v).var_writes;
                if (!within && !w.nil())
                    for (const Value n : w.args())
                        others.insert(n.raw());
            }
            for (const Value a : v.args())
                self(self, a);
        };
        walk(walk, trace);
        for (const auto& [raw, values] : sets)
            if (!others.contains(raw))
                flags_.insert(raw);
        for (bool again = true; again;) {
            again = false;
            for (const auto& [raw, values] : sets)
                if (flags_.contains(raw) && !std::all_of(values.begin(), values.end(), [&](Value v) { return truth(v); })) {
                    flags_.erase(raw);
                    again = true;
                }
        }
    }
    // v is 0 or 1
    bool truth(Value v) const
    {
        if (v.is_name())
            return v.is_name(NameKind::TMP) && flags_.contains(v.raw());
        return alg::is_bool(v);
    }

    // ---- the trace -------------------------------------------------------------------------

    Value line(Value v)
    {
        if (!(v.is_expr() || v.is_list()))
            return v;
        if (const Value* r = memo_.find(v))
            return *r;
        check_stack();
        poll();
        Value r = v;
        if (v.is(Op::ADD))
            r = choice(v, 0);
        else if (v.is(Op::XOR, 2))
            r = named_flag(v);
        else if (v.is(Op::MUL))
            r = without_own_test(v);
        else if (const Value t = tested(v); t != v)
            r = line(t);
        else if (tests(v))
            if (const Value c = under_or(v[0]); c != v[0])
                r = line(with_test(v, c));
        if (r == v) {
            SmallVec<Value, 8> ops;
            bool changed = false;
            for (const Value a : v.args()) {
                const Value b = line(a);
                changed |= b != a;
                ops.push_back(b);
            }
            if (changed) {
                // (a choice that is a number: the operation on it)
                bool number = false;
                for (u32 k = 0; k < v.size(); ++k)
                    number |= ops[k].is_int() && !v[k].is_int();
                r = number && v.is_expr() && alg::is_pure(v.op()) && still(v) ? alg::apply(v.op(), ops.span()) : mk_like(v, ops.span());
                if (v.is_expr() && has(v.op(), LINE))
                    cx().pcs.inherit(r, v);
                if (r.is(Op::MUL))
                    r = without_own_test(r);  // (its test, its other factor read alike now)
            }
        }
        // (`0 if x else x`, x ^ (x != 0) * x: 0 either way)
        if (r.is(Op::XOR, 2) && one_word(r[0], r[1]) && still(r))
            r = Value::small(0);
        if (r.is_trace())
            r = joined(r, v);
        else
            r = by_order(r);
        memo_.put(v, r);
        return r;
    }

    // v tests a difference where its order holds, `(k - x) * (x < k)`: 0
    // exactly where the order doesn't hold - it isn't 0 where it does.
    static Value by_order(Value v)
    {
        if (!tests(v) || !(v[0].is(Op::MUL, 2) || v[0].is(Op::ADD)))
            return v;
        const Value one[] = {v[0]}, first = v[0].is(Op::ADD) ? v[0][0] : v[0];
        const std::span<const Value> terms = v[0].is(Op::ADD) ? v[0].args() : std::span<const Value>(one);
        if (!first.is(Op::MUL))
            return v;
        for (const Value c : first.args()) {
            if (!c.is(Op::LT, 2) && !c.is(Op::GT, 2))
                continue;
            // (the sum of what c multiplies, spread over it or not)
            SmallVec<Value, 8> sum;
            for (const Value t : terms) {
                if (!t.is(Op::MUL) || std::count(t.begin(), t.end(), c) != 1)
                    break;
                SmallVec<Value, 8> rest;
                for (const Value f : t.args())
                    if (f != c)
                        rest.push_back(f);
                sum.push_back(rest.size() == 1 ? rest[0] : alg::mul(rest.span()));
            }
            const Value d = alg::sub(c[0], c[1]), n = alg::add(sum.span());
            if (sum.size() != terms.size() || (n != d && n != alg::neg(d)))
                continue;
            if (v.is(Op::ISZERO))
                return alg::iszero(c);
            if (v.is(Op::BOOL))
                return c;
            return with_test(v, c);
        }
        return v;
    }
    // v, which tests its first operand, testing c
    static Value with_test(Value v, Value c)
    {
        SmallVec<Value, 4> ops;
        ops.push_back(c);
        for (u32 j = 1; j < v.size(); ++j)
            ops.push_back(v[j]);
        const Value r = mk_like(v, ops.span());
        if (has(v.op(), LINE))
            cx().pcs.inherit(r, v);
        return r;
    }
    // v's first operand is a condition, whatever word it is
    static bool tests(Value v) noexcept
    {
        return v.is(Op::ISZERO, 1) || v.is(Op::BOOL, 1) || v.is(Op::IF, 3) || v.is(Op::MERGED_IF, 3) || v.is(Op::REQUIRE) || v.is(Op::ASSERT, 1);
    }

    // A choice in two lines, `v = 0 if c else x` (x * (1 - c)) and `w = v + c *
    // y`, the only one to read v: w chosen in one. (v there is the value just
    // set to it: nothing is between.) t: the trace, its lines read; was: as it was.
    Value joined(Value t, Value was)
    {
        SmallVec<Value, 16> out;
        bool changed = false;
        for (u32 i = 0; i < t.size(); ++i) {
            Value l = t[i];
            if (i + 1 < t.size() && t.size() == was.size() && l.is(Op::SETVAR, 2) && t[i + 1].is(Op::SETVAR, 2) && was[i + 1].is(Op::SETVAR, 2) &&
                was[i + 1][1].is(Op::ADD) && once(l[0])) {
                const Value e = was[i][1], sum = was[i + 1][1];
                if (std::find(sum.begin(), sum.end(), l[0]) != sum.end() && (e.is(Op::ADD) || e.is(Op::MUL))) {
                    const Value whole = alg::add(e, alg::sub(sum, l[0])), one = choice(whole, 0);
                    if (one != whole && !holds(one, l[0]) && width(one) < width(l[1]) + width(t[i + 1][1])) {
                        l = mk(Op::SETVAR, t[i + 1][0], one);
                        cx().pcs.inherit(l, was[i + 1]);
                        changed = true;
                        ++i;
                    }
                }
            }
            out.push_back(l);
        }
        return changed ? mk_trace(out.span()) : t;
    }
    // a variable the ast reads once
    bool once(Value v) const
    {
        const auto n = reads_.find(v.raw());
        return v.is_name(NameKind::TMP) && n != reads_.end() && n->second == 1;
    }
    void count_reads(Value v)
    {
        if (v.is_name(NameKind::TMP)) {
            ++reads_[v.raw()];
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return;
        check_stack();
        if (v.is(Op::SETVAR, 2))
            ++sets_[v[0].raw()];
        for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
            count_reads(v[k]);
    }

    // ---- a choice's product in a variable --------------------------------------------------

    // `v = c * (a ^ b)`, every read of it in `v ^ b`: v made the choice itself,
    // b ^ (c * (a ^ b)), and read alone. The line is the only one to set v, the
    // reads all in the lines after it in its block, none of which changes what
    // b reads or is jumped to: b is there the word it was in v's. The first
    // such variable in v, a line or lines; v itself for none.
    Value held(Value v)
    {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return v;
        check_stack();
        if (v.is_trace())
            for (u32 i = 0; i + 1 < v.size(); ++i)
                if (v[i].is(Op::SETVAR, 2) && v[i][0].is_name(NameKind::TMP) && v[i][1].is(Op::MUL))
                    if (const Value r = held_at(v, i); r != v)
                        return r;
        for (u32 k = 0; k < v.size(); ++k) {
            const bool lines = v.is_trace() ? v[k].is_expr() && has(v[k].op(), LINE)
                                            : v.is_expr() && has(v.op(), LINE) && simplify::arg_kind(v.op(), k) == simplify::Arg::Trace;
            if (!lines)
                continue;
            const Value a = held(v[k]);
            if (a == v[k])
                continue;
            SmallVec<Value, 16> ops;
            for (u32 j = 0; j < v.size(); ++j)
                ops.push_back(j == k ? a : v[j]);
            const Value r = mk_like(v, ops.span());
            if (!v.is_trace())
                cx().pcs.inherit(r, v);
            return r;
        }
        return v;
    }
    // t's line i made the choice, if it may be; t itself for none
    Value held_at(Value t, u32 i)
    {
        const Value name = t[i][0], e = t[i][1];
        const auto reads = reads_.find(name.raw());
        if (reads == reads_.end() || sets_[name.raw()] != 1)
            return t;
        for (const Value f : e.args()) {
            if (!f.is(Op::XOR, 2))
                continue;
            for (const Value b : {f[1], f[0]}) {
                if (!chooses(e, b) || holds(b, name))
                    continue;
                u32 n = 0;
                bool same = true;
                for (u32 k = i + 1; same && k < t.size(); ++k) {
                    n += sided(t[k], name, b);
                    same = !simplify::affects(t[k], b) && !jumped_to(t[k]);
                }
                if (!same || n != reads->second)
                    continue;
                SmallVec<Value, 16> out;
                Memo<Value, Value> memo;
                for (u32 k = 0; k < t.size(); ++k) {
                    Value l = k == i ? mk(Op::SETVAR, name, mk(Op::XOR, b, e)) : k > i ? alone(t[k], name, b, memo) : t[k];
                    if (l != t[k])
                        cx().pcs.inherit(l, t[k]);
                    out.push_back(l);
                }
                return mk_trace(out.span());
            }
        }
        return t;
    }
    // name ^ b, either way round
    static bool side(Value v, Value name, Value b)
    {
        return v.is(Op::XOR, 2) && ((v[0] == name && v[1] == b) || (v[0] == b && v[1] == name));
    }
    static u32 sided(Value v, Value name, Value b)
    {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return 0;
        if (side(v, name, b))
            return 1;
        check_stack();
        u32 n = 0;
        for (const Value a : v.args())
            n += sided(a, name, b);
        return n;
    }
    // v with name for each `name ^ b`
    static Value alone(Value v, Value name, Value b, Memo<Value, Value>& memo)
    {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return v;
        if (side(v, name, b))
            return name;
        if (const Value* r = memo.find(v))
            return *r;
        check_stack();
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (const Value a : v.args()) {
            const Value n = alone(a, name, b, memo);
            changed |= n != a;
            ops.push_back(n);
        }
        const Value r = changed ? mk_like(v, ops.span()) : v;
        if (changed && v.is_expr() && has(v.op(), LINE))
            cx().pcs.inherit(r, v);
        memo.put(v, r);
        return r;
    }
    static bool jumped_to(Value v)
    {
        if (!(v.is_expr() || v.is_list()))
            return false;
        check_stack();
        return v.is(Op::LABEL) || std::any_of(v.begin(), v.end(), [](Value a) { return (a.is_trace() || (a.is_expr() && has(a.op(), LINE))) && jumped_to(a); });
    }

    // x where c says that x isn't 0, however it is written; NIL for another test
    static Value own_test(Value c)
    {
        const Value zero = Value::small(0);
        if (c.is(Op::BOOL, 1) || (c.is(Op::GT, 2) && c[1] == zero))
            return c[0];
        if (c.is(Op::LT, 2) && c[0] == zero)
            return c[1];
        if (c.is(Op::ISZERO, 1) && c[0].is(Op::ISZERO, 1))
            return c[0][0];
        if (c.is(Op::ISZERO, 1) && c[0].is(Op::EQ, 2) && (c[0][0] == zero || c[0][1] == zero))
            return c[0][c[0][0] == zero ? 1 : 0];
        return Value();
    }
    // one word: a select's two sides in either order
    static bool one_word(Value a, Value b)
    {
        return a == b || (a.is(Op::XOR, 2) && b.is(Op::XOR, 2) && a[0] == b[1] && a[1] == b[0]);
    }
    // x times the test of x: x (0 where the test is 0, as x is there)
    Value without_own_test(Value v)
    {
        for (u32 k = 0; k < v.size(); ++k) {
            const Value x = own_test(v[k]);
            if (x.nil() || std::none_of(v.begin(), v.end(), [&](Value f) { return one_word(f, x); }))
                continue;
            SmallVec<Value, 8> rest;
            for (u32 j = 0; j < v.size(); ++j)
                if (j != k)
                    rest.push_back(v[j]);
            return line(rest.size() == 1 ? rest[0] : mk(Op::MUL, rest.span()));
        }
        return v;
    }

    // A branchless select, b ^ (c * (a ^ b)), whose zero test the algebra
    // wrote as the two sides' difference, `c * (a ^ b) - b`, or as their
    // equality: x ^ y is 0 exactly where x - y is, where x == y. v: a test, a
    // line that tests.
    Value tested(Value v)
    {
        if (v.is(Op::EQ, 2)) {
            for (u32 k = 0; k < 2; ++k)
                if (chooses(v[k], v[1 - k]))
                    return alg::iszero(mk(Op::XOR, v[1 - k], v[k]));
            const Value t = shared_flag(v[0], v[1]);
            return t.nil() ? v : t;
        }
        if (!tests(v) || !v[0].is(Op::ADD, 2))
            return v;
        for (const bool taken : {false, true})
            for (u32 k = 0; k < 2; ++k) {
                // (p - y, or y - p)
                const Value p = taken ? alg::neg(v[0][k]) : v[0][k], y = taken ? v[0][1 - k] : alg::neg(v[0][1 - k]);
                if (!chooses(p, y))
                    continue;
                return with_test(v, mk(Op::XOR, y, p));
            }
        return v;
    }

    // `x or b != p` with b a truth value: where p is none the test holds,
    // whatever x is - so x may take p for the flag it is where it counts
    // (c00803's `(_5 ^ (_param2 ^ _param3 * (1 ^ _param2))) << 96 or (not _6)
    // != _param3`: `1 if _param3 else _param2`). c: a condition, any word.
    Value under_or(Value c) const
    {
        if (!c.is(Op::OR) && !c.is(Op::LOR))
            return c;
        check_stack();
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (const Value o : c.args()) {
            ops.push_back(under_or(o));
            changed |= ops.back() != o;
        }
        for (u32 k = 0; k < ops.size(); ++k) {
            const Value p = flag_or(ops[k]);
            if (p.nil())
                continue;
            Memo<Value, Value> memo;
            for (u32 j = 0; j < ops.size(); ++j)
                if (j != k) {
                    const Value o = by_flag(ops[j], p, memo);
                    changed |= o != ops[j];
                    ops[j] = o;
                }
        }
        return changed ? mk_like(c, ops.span()) : c;
    }
    // the word p that is a truth value or c holds; NIL
    Value flag_or(Value c) const
    {
        if (c.is(Op::OR) || c.is(Op::LOR)) {
            check_stack();
            for (const Value o : c.args())
                if (const Value p = flag_or(o); !p.nil())
                    return p;
            return Value();
        }
        const Value e = c.is(Op::ISZERO, 1) && c[0].is(Op::EQ, 2) ? c[0] : c.is(Op::XOR, 2) ? c : Value();
        if (e.nil())
            return Value();
        for (u32 k = 0; k < 2; ++k)
            if (truth(e[k]) && !e[k].is_int() && !e[1 - k].is_int() && !truth(e[1 - k]))
                return e[1 - k];
        return Value();
    }
    // e with bool(p) for p where it steers a branchless select
    static Value by_flag(Value e, Value p, Memo<Value, Value>& memo)
    {
        if (!e.is_expr())
            return e;
        if (const Value* r = memo.find(e))
            return *r;
        check_stack();
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (const Value a : e.args()) {
            ops.push_back(by_flag(a, p, memo));
            changed |= ops.back() != a;
        }
        if (e.is(Op::XOR, 2))
            for (u32 k = 0; k < 2; ++k) {
                const Value b = ops[k], m = ops[1 - k];
                if (!m.is(Op::MUL, 2))
                    continue;
                for (u32 j = 0; j < 2; ++j)
                    if (const Value f = m[1 - j]; m[j] == p && (f == b || (f.is(Op::XOR, 2) && (f[0] == b || f[1] == b)))) {
                        const Value r = mk(Op::XOR, b, mk(Op::MUL, mk(Op::BOOL, p), f));
                        memo.put(e, r);
                        return r;
                    }
            }
        const Value r = changed ? mk_like(e, ops.span()) : e;
        memo.put(e, r);
        return r;
    }
    // Two products by one flag c, equal where c is 0 or what it multiplies is:
    // `-q * c == c`, which the algebra makes of the zero test of (q + 1) * c -
    // a quotient rounded up, 0 where its dividend is -, that test again; NIL
    // where they have none.
    Value shared_flag(Value a, Value b) const
    {
        // (e without the factor c; NIL where it isn't one)
        const auto over = [](Value e, Value c) {
            if (e == c)
                return Value::small(1);
            if (!e.is(Op::MUL) || std::count(e.begin(), e.end(), c) != 1)
                return Value();
            SmallVec<Value, 8> rest;
            for (const Value f : e.args())
                if (f != c)
                    rest.push_back(f);
            return rest.size() == 1 ? rest[0] : alg::mul(rest.span());
        };
        if (!still(a) || !still(b))
            return Value();
        const Value one[] = {a};
        for (const Value c : a.is(Op::MUL) ? a.args() : std::span<const Value>(one)) {
            if (c.is_int() || !truth(c))
                continue;
            const Value x = over(a, c), y = over(b, c);
            if (x.nil() || y.nil())
                continue;
            Value d = alg::sub(x, y);
            if (d.is_int())
                continue;
            // (the way round that starts with what is added)
            const Value first = d.is(Op::ADD) ? d[d[0].is_int() ? 1 : 0] : d;
            if (first.is(Op::MUL) && first[0].is_int() && EvmInt(first[0]).to_signed().sign() < 0)
                d = alg::neg(d);
            return mk(Op::ISZERO, mk(Op::MUL, d, c));
        }
        return Value();
    }
    // p is c * (a ^ y), c truth values
    bool chooses(Value p, Value y) const
    {
        if (!p.is(Op::MUL) || p.size() < 2)
            return false;
        u32 sides = 0;
        for (const Value f : p.args())
            if (f.is(Op::XOR, 2) && (f[0] == y || f[1] == y))
                ++sides;
            else if (!truth(f))
                return false;
        return sides == 1;
    }

    // b ^ (c * (a ^ b)) of a variable c that is a flag: bool(c), which the
    // printer takes for one
    Value named_flag(Value v)
    {
        for (u32 k = 0; k < 2; ++k) {
            const Value b = v[k], m = v[1 - k];
            if (!m.is(Op::MUL, 2))
                continue;
            for (u32 j = 0; j < 2; ++j) {
                const Value c = m[j], f = m[1 - j];
                if (c.is_name() && truth(c) && (f == b || (f.is(Op::XOR, 2) && (f[0] == b || f[1] == b))))
                    return line(mk(Op::XOR, b, mk(Op::MUL, mk(Op::BOOL, c), f)));
            }
        }
        return v;
    }

    // ---- a word where a condition holds ------------------------------------------------------

    // `v = c and x`, the short circuit the paths of an if made (x where c isn't
    // 0, else that 0), x a word and not a flag, v read as one: `x if c else 0`,
    // as the products by a flag are. Not where only v's truth is read - the
    // conjunction it is -, nor where x may fail: the product evaluates it. The
    // same word: c * x with c a truth value is x or 0.
    Value words(Value trace)
    {
        words_.clear();
        read_as_words(trace, false);
        return with_words(trace);
    }
    // the variables v reads where more than their truth counts (test: v's own
    // truth alone does)
    void read_as_words(Value v, bool test)
    {
        if (v.is_name(NameKind::TMP)) {
            if (!test)
                words_.insert(v.raw());
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return;
        check_stack();
        poll();
        const bool condition = v.is(Op::IF) || v.is(Op::MERGED_IF) || v.is(Op::WHILE) || v.is(Op::REQUIRE) || v.is(Op::ASSERT);
        const bool circuit = v.is(Op::LAND) || v.is(Op::LOR);
        for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
            read_as_words(v[k], v.is(Op::ISZERO) || v.is(Op::BOOL) || (condition && k == 0) || (circuit && (test || (v.is(Op::LAND) && k + 1 < v.size()))));
    }
    Value with_words(Value v)
    {
        if (!(v.is_expr() || v.is_list()))
            return v;
        check_stack();
        SmallVec<Value, 8> ops;
        bool changed = false;
        const bool set = v.is(Op::SETVAR, 2) && words_.contains(v[0].raw());
        for (u32 k = 0; k < v.size(); ++k) {
            const Value a = v[k];
            Value n = a;
            if ((set && k == 1) || (v.is(Op::STORE) && k + 1 == v.size()))
                n = word_if(a);
            else if (a.is_trace() || v.is_trace())
                n = with_words(a);  // (the lines of a line, a trace's)
            changed |= n != a;
            ops.push_back(n);
        }
        if (!changed)
            return v;
        const Value r = v.is_trace() ? mk_trace(ops.span()) : mk_like(v, ops.span());
        if (v.is_expr())
            cx().pcs.inherit(r, v);
        return r;
    }
    // c and x as c * x, v where it isn't one
    Value word_if(Value v) const
    {
        if (!v.is(Op::LAND, 2) || v[1].is_int() || v[1].is_name(NameKind::LOOP) || truth(v[1]) || !still(v[1]) || v[1].is(Op::LAND) || v[1].is(Op::LOR))
            return v;
        const Value c = alg::is_bool(v[0]) ? v[0] : mk(Op::BOOL, v[0]);
        return mk(Op::MUL, c, v[1]);
    }

    // ---- the ifs that choose a word ------------------------------------------------------------

    Value ifs(Value v, u32 depth)
    {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return v;
        check_stack();
        poll();
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (const Value a : v.args()) {
            // (the lines of a list, the lists of a line)
            const Value n = a.is_trace() ? ifs(a, depth + 1) : v.is_trace() ? ifs(a, depth) : a;
            changed |= n != a;
            ops.push_back(n);
        }
        Value r = !changed ? v : v.is_trace() ? mk_trace(ops.span()) : mk_like(v, ops.span());
        if (r.is(Op::IF, 3) || r.is(Op::MERGED_IF, 3))
            if (const Value l = one_line(r, depth); !l.nil())
                r = l;
        if (r != v && v.is_expr())
            cx().pcs.inherit(r, v);
        return r;
    }
    // `v = ...` for the if l, NIL where it does more than set one variable, or
    // the line would be long
    Value one_line(Value l, u32 depth) const
    {
        for (const u32 k : {1u, 2u})
            if (!l[k].is_trace() || l[k].size() != 1 || !l[k][0].is(Op::SETVAR, 2) || !l[k][0][0].is_name(NameKind::TMP))
                return Value();
        const Value v = l[1][0][0], x = l[1][0][1], y = l[2][0][1];
        // (some bytes of memory or of the calldata: no word)
        if (l[2][0][0] != v || mem::is_bytes(x) || mem::is_bytes(y))
            return Value();
        const auto short_line = [&](Value e, usize most) {
            return !e.nil() && print_exp(e, ctx_).size() + print_exp(v, ctx_).size() + 3 + 4 * usize(depth) <= most;
        };
        for (const Value e : {circuit(l[0], x, y), whole_arm(l[0], x, y)})
            if (short_line(e, kMaxLine))
                return mk(Op::SETVAR, v, e);
        if (const Value e = by_test(l[0], x, y); short_line(e, kMaxChoice))
            return mk(Op::SETVAR, v, e);
        return Value();
    }
    static bool is_bit(Value v, i64 b) noexcept { return v.is_small() && v.small_val() == b; }
    // c's truth as a word
    Value bit(Value c) const { return truth(c) ? c : alg::to_bool(c); }
    // `c or b`, `c and b` for an if whose arms are truth values, one of them 1 or 0
    Value circuit(Value c, Value x, Value y) const
    {
        const auto flag = [&](Value v) { return is_bit(v, 0) || is_bit(v, 1) || truth(v); };
        // (a check after an `and` or an `or` reads as one that every path runs)
        MemoSet<Value> seen;
        if (!flag(x) || !flag(y) || x == y || fails(x, seen) || fails(y, seen))
            return Value();
        if (is_bit(x, 1))
            return is_bit(y, 0) ? bit(c) : mk(Op::LOR, bit(c), y);
        if (is_bit(y, 1))
            return is_bit(x, 0) ? alg::iszero(c) : mk(Op::LOR, alg::iszero(c), x);
        if (is_bit(x, 0))
            return mk(Op::LAND, alg::iszero(c), y);
        if (is_bit(y, 0))
            return mk(Op::LAND, bit(c), x);
        return Value();
    }
    // the arm where the word tested isn't 0, where it gives what the other arm
    // does where it is
    Value whole_arm(Value c, Value x, Value y) const
    {
        bool set = true;  // (c holds where the word isn't 0)
        for (;;) {
            if (c.is(Op::BOOL, 1)) {
                c = c[0];
            } else if (c.is(Op::ISZERO, 1)) {
                c = c[0];
                set = !set;
            } else if ((c.is(Op::GT, 2) && is_bit(c[1], 0)) || (c.is(Op::LT, 2) && is_bit(c[0], 0))) {
                c = c[c.is(Op::GT) ? 0 : 1];
            } else {
                break;
            }
        }
        const Value arm = set ? x : y, other = set ? y : x;
        MemoSet<Value> seen;
        if (c.is_int() || !fails(arm, seen))
            return Value();  // (a / b where b isn't 0, 0 else, says more than a / b)
        Memo<Value, Value> memo;
        const Value r = at_zero(arm, c, memo);
        return !r.nil() && r == other ? arm : Value();
    }
    static bool fails(Value e, MemoSet<Value>& seen)
    {
        if (!e.is_expr() || !seen.add(e))
            return false;
        check_stack();
        return e.is(Op::SAFEMATH) || std::any_of(e.begin(), e.end(), [&](Value a) { return fails(a, seen); });
    }
    // e where the word x is 0, a call of the contract's checked arithmetic as
    // what its function returns for that 0; NIL where a check may fail then, or
    // where something is divided by it
    Value at_zero(Value e, Value x, Memo<Value, Value>& memo) const
    {
        if (e == x)
            return Value::small(0);
        if (!e.is_expr())
            return e;
        if (const Value* r = memo.find(e))
            return *r;
        check_stack();
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (const Value a : e.args()) {
            const Value n = at_zero(a, x, memo);
            if (n.nil() && !a.nil())
                return Value();
            changed |= n != a;
            ops.push_back(n);
        }
        Value r = e;
        if (e.is(Op::SAFEMATH)) {
            r = returned(ops.span());
            if (r.nil())
                return r;
        } else if (changed) {
            if ((e.is(Op::DIV, 2) || e.is(Op::SDIV, 2) || e.is(Op::MOD, 2) || e.is(Op::SMOD, 2)) && ops[1].is_int() && ops[1] != e[1])
                return Value();
            r = alg::apply(e.op(), ops.span());
        }
        memo.put(e, r);
        return r;
    }
    // what a call of the contract's checked arithmetic returns, one of its
    // operands the number 0; NIL where a check of it isn't known to pass
    Value returned(std::span<const Value> call) const
    {
        const SafeMathTable* t = ctx_.safemath;
        if (!t || call.size() < 3 || !call[0].is_small() || call[0].small_val() < 0 || usize(call[0].small_val()) >= t->fns.size())
            return Value();
        if (!is_bit(call[1], 0) && !is_bit(call[2], 0))
            return Value();
        const SafeMathTable::Fn& f = t->fns[usize(call[0].small_val())];
        if (f.params != 2)
            return Value();
        for (const SafeMathTable::Check& c : f.checks)
            if (!is_bit(filled(c.cond, call[1], call[2]), 0))
                return Value();
        return filled(f.result, call[1], call[2]);
    }
    // a function's expression, its parameters these words
    static Value filled(Value e, Value a, Value b)
    {
        if (e.is_name(NameKind::SAFEMATH_PARAM))
            return e.name_id() == 0 ? a : b;
        if (!e.is_expr())
            return e;
        check_stack();
        SmallVec<Value, 8> ops;
        for (const Value x : e.args())
            ops.push_back(filled(x, a, b));
        // (a / 0 is the EVM's 0; `p and 0`: nothing in a check does more than read)
        if (e.is(Op::LAND, 2) && is_bit(ops[1], 0))
            return ops[1];
        return alg::apply(e.op(), ops.span());
    }
    // `x if c else y`, min(x, y), max(x, y): nothing in the arms may fail - both
    // are evaluated -, none is a choice itself, and it prints as the choice
    Value by_test(Value c, Value x, Value y) const
    {
        if (!still(x) || !still(y) || chooses_in(x) || chooses_in(y) || chooses_in(c) || (simplify::summary(c).reads & (simplify::S_GAS | simplify::S_MSIZE)))
            return Value();
        // (`b if c else a`, not `a if not c else b`)
        while (c.is(Op::ISZERO, 1)) {
            c = c[0];
            std::swap(x, y);
        }
        const Value b = bit(c);
        if (is_bit(y, 0) || is_bit(x, 0)) {
            const Value v = is_bit(y, 0) ? x : y;
            return v.is_int() || truth(v) ? Value() : mk(Op::MUL, is_bit(y, 0) ? b : alg::iszero(b), v);
        }
        const Value e = alg::bxor(y, alg::mul(b, alg::bxor(x, y)));
        const auto p = choice_of(e, ctx_.safemath);
        if (!p || !p->abs.nil())
            return Value();
        const auto prints = [](Value arm, Value v) { return arm.nil() ? v.is_int() : arm == v; };
        return p->minmax || (prints(p->a, x) && prints(p->b, y) && p->conds.size() == 1 && p->conds[0] == b) ? e : Value();
    }
    // a choice in v prints as `a if c else b`
    bool chooses_in(Value v) const
    {
        if (!v.is_expr())
            return false;
        check_stack();
        if (v.is(Op::XOR, 2))
            if (const auto p = choice_of(v, ctx_.safemath); p && p->abs.nil() && !p->minmax)
                return true;
        if (v.is(Op::MUL) && std::any_of(v.begin(), v.end(), [&](Value f) { return truth(f); }))
            return true;
        return std::any_of(v.begin(), v.end(), [&](Value a) { return chooses_in(a); });
    }

    // ---- a sum's choices ---------------------------------------------------------------------

    u32 width(Value e)
    {
        if (const u32* w = widths_.find(e))
            return *w;
        const u32 w = u32(std::min<usize>(print_exp(e, ctx_).size(), 1u << 20));
        widths_.put(e, w);
        return w;
    }
    // the flags among the factors of e's terms (a sum's within a product too),
    // and whether e may be read at all
    bool flags_in(Value e, bool factor, std::vector<Value>& out, usize& parts)
    {
        if (++parts > kMaxParts)
            return false;
        check_stack();
        if (e.is_int())
            return true;
        if (truth(e)) {
            if (factor && std::find(out.begin(), out.end(), e) == out.end())
                out.push_back(e);
            return true;
        }
        if (e.is(Op::ADD) || e.is(Op::MUL))
            for (const Value a : e.args())
                if (!flags_in(a, true, out, parts))
                    return false;
        return true;
    }
    // e may fail (a SafeMath call), or reads what moves within a line
    static bool moves(Value e, MemoSet<Value>& seen)
    {
        if (e.is_leaf())
            return e.op() == Op::GAS || e.op() == Op::MSIZE;
        if (!(e.is_expr() || e.is_list()) || !seen.add(e))
            return false;
        check_stack();
        if (e.is(Op::SAFEMATH))
            return true;
        return std::any_of(e.begin(), e.end(), [&](Value a) { return moves(a, seen); });
    }
    // e may be written without a part of it: nothing in it fails, or moves
    static bool still(Value e)
    {
        MemoSet<Value> seen;
        return !moves(e, seen);
    }
    static bool holds(Value e, Value x)
    {
        if (e == x)
            return true;
        if (!(e.is_expr() || e.is_list()))
            return false;
        check_stack();
        return std::any_of(e.begin(), e.end(), [&](Value a) { return holds(a, x); });
    }

    // e where the flag c is the bit b
    Value with(Value e, Value c, Value not_c, i64 b, Memo<Value, Value>& memo)
    {
        if (e == c)
            return Value::small(b);
        if (e == not_c)
            return Value::small(1 - b);
        if (!e.is_expr())
            return e;
        if (const Value* r = memo.find(e))
            return *r;
        check_stack();
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (const Value a : e.args()) {
            const Value n = with(a, c, not_c, b, memo);
            changed |= n != a;
            ops.push_back(n);
        }
        const Value r = changed ? alg::apply(e.op(), ops.span()) : e;
        memo.put(e, r);
        return r;
    }
    // c is an order of the arms a and b: one of them is the greater
    static bool orders(Value c, Value a, Value b)
    {
        while (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1))
            c = c[0];
        const bool order = c.is(Op::LT, 2) || c.is(Op::GT, 2) || c.is(Op::LE, 2) || c.is(Op::GE, 2);
        return order && ((c[0] == a && c[1] == b) || (c[0] == b && c[1] == a));
    }

    Value choice(Value e, u32 depth)
    {
        if (depth > kMaxDepth || !e.is(Op::ADD))
            return e;
        std::vector<Value> flags;
        usize parts = 0;
        if (!flags_in(e, false, flags, parts) || flags.empty())
            return e;
        MemoSet<Value> seen;
        if (moves(e, seen))
            return e;
        // (`max(a, b) << 64`: the shift spread over the terms)
        if (u32 bits = 0; depth == 0)
            if (const Value inner = moved_back(e, bits); !inner.nil())
                if (const Value r = choice(inner, 1); r != inner)
                    return mk(Op::MUL, EvmInt::pow2(bits).value(), r);
        // (a flag another reads: after it - gone with it where it decides it)
        std::stable_sort(flags.begin(), flags.end(), [](Value a, Value b) { return a != b && holds(a, b) && !holds(b, a); });
        if (flags.size() > kMaxFlags)
            flags.resize(kMaxFlags);
        Value best, best_c, on, off;
        u32 least = width(e);
        for (const Value c : flags) {
            const Value not_c = alg::iszero(c);
            Memo<Value, Value> m1, m0;
            const Value a = with(e, c, not_c, 1, m1), b = with(e, c, not_c, 0, m0);
            // (one arm 0 where c is 0: the product by c it is)
            if (b.is_int() && b.is_small() && b.small_val() == 0)
                continue;
            if (a == b) {
                if (width(a) < least) {
                    least = width(a);
                    best = a;
                    best_c = Value();
                }
                continue;
            }
            const u32 w = orders(c, a, b) ? width(a) + width(b) + 7 : width(a) + width(b) + width(c) + 10;
            if (w < least) {
                least = w;
                best = e;
                best_c = c;
                on = a;
                off = b;
            }
        }
        if (best.nil())
            return e;
        if (best_c.nil())
            return line(best);
        const Value c = best_c.is_name() ? mk(Op::BOOL, best_c) : line(best_c);
        const Value a = line_at(on, depth + 1), b = line_at(off, depth + 1);
        // (0 if c else b: b ^ (b * c))
        const bool zero = a.is_int() && a.is_small() && a.small_val() == 0;
        return mk(Op::XOR, b, mk(Op::MUL, c, zero ? b : mk(Op::XOR, a, b)));
    }
    Value line_at(Value v, u32 depth)
    {
        if (v.is(Op::ADD))
            if (const Value r = choice(v, depth); r != v)
                return r;
        return line(v);
    }
    // e, a sum moved left by s bits as its terms are, moved back: e is 2^s
    // times it (checked: the same normal form); NIL where it isn't one
    static Value moved_back(Value e, u32& s)
    {
        s = alg::low_zero_bits(e);
        if (s < 8 || s > 255)
            return Value();
        const Value two_s = EvmInt::pow2(s).value();
        SmallVec<Value, 8> ts;
        for (const Value t : e.args()) {
            if (t.is(Op::MASK_SHL, 4) && t[2].is_small() && t[1].is_small() && t[1].small_val() + t[2].small_val() >= i64(s)) {
                ts.push_back(alg::mask(t[0], t[1], Value::small(t[2].small_val() - i64(s)), t[3]));
                continue;
            }
            const bool product = t.is(Op::MUL) && t[0].is_int();
            if (!product && !t.is_int())
                return Value();
            SmallVec<Value, 8> fs;
            fs.push_back(((product ? EvmInt(t[0]) : EvmInt(t)) >> s).value());
            for (u32 k = product ? 1 : t.size(); k < t.size(); ++k)
                fs.push_back(t[k]);
            ts.push_back(alg::mul(fs.span()));
        }
        const Value r = alg::add(ts.span());
        return r.is(Op::ADD) && alg::mul(two_s, r) == e ? r : Value();
    }

    const TraceContext& ctx_;
    std::unordered_set<u64> flags_;
    std::unordered_map<u64, u32> reads_, sets_;  // (a variable -> its reads, the lines that set it)
    std::unordered_set<u64> words_;  // (those read as a word somewhere)
    Memo<Value, Value> memo_;
    Memo<Value, u32> widths_;
};

}  // namespace

Value read_selects(Value trace, const TraceContext& ctx)
{
    if (!trace.is_trace())
        return trace;
    return Selects(ctx).run(trace);
}

Value read_ifs(Value ast, const TraceContext& ctx) { return ast.is_trace() ? Selects(ctx).run_ifs(ast) : ast; }

}  // namespace pan::output
