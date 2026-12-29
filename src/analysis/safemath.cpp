// SafeMath (safemath.hpp; python safemath.py; asm safemath.s): the checked
// arithmetic of the asts as calls of the contract's SafeMath functions.
//
// Python's algorithm on the IR: in each block of lines (a trace, an IF's
// branch, a WHILE's body), a run of checks (as_check) followed - past lines
// that can't fail and change nothing the checks read (SETVAR SETMEM STORE
// SET LOGn, and a loop of such lines that lot 6's induction proves ends: a
// copy loop where another build has MCOPY) - by a line that uses the result
// of the arithmetic they check (match_check over its candidates: where every
// run of the line evaluates them, not in the second operand of an `and` or an
// `or`) is rewritten: the checks out, the result
// SAFEMATH(n, a, b...) in that line and the next ones until one changes
// what it reads (lot 7's affects). An IF one branch of which only fails is
// read as the check and the other branch's lines after it (python's folder
// flattens them so). Each site's checks are abstracted over the params a, b
// - and proven: the result and the conditions put back together are the
// originals for every value (alg::same_value: the same normal form), never
// a sample of values; what isn't proven keeps its checks and arithmetic -
// the sites with the same operation and checks are one function of the
// table, its messages parameters where the sites' differ.
#include "analysis/safemath.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <format>
#include <functional>
#include <memory_resource>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "decompile.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/compare.hpp"
#include "algebra/identity.hpp"
#include "algebra/linear.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/order.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "loops/loops.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::safemath {

namespace {

using Table = SafeMathTable;
using Arith = Table::Arith;
using FailKind = Table::Fail;

constexpr u32 ERROR_SELECTOR = 0x08c379a0;  // Error(string)
constexpr u32 PANIC_SELECTOR = 0x4e487b71;  // Panic(uint256)
constexpr u32 PANIC_OVERFLOW = 0x11;
constexpr u32 PANIC_DIVISION = 0x12;

Value param(u32 k) { return Value::name(NameKind::SAFEMATH_PARAM, k); }

std::optional<i64> small_of(Value v) noexcept
{
    if (v.is_small())
        return v.small_val();
    return std::nullopt;
}

std::span<const Value> lines_of(Value t) noexcept { return t.is_list() ? t.args() : std::span<const Value>{}; }

bool empty_trace(Value t) noexcept { return t.is_list() && t.size() == 0; }

// a per-job vector of values (the budget's memory)
using Values = std::pmr::vector<Value>;
Values values() { return Values(cx().budget.resource()); }

// operand k of the line l is a block of lines (an if's branch, a loop's body)
bool block_at(Value l, u32 k) { return l.is_expr() && simplify::arg_kind(l.op(), k) == simplify::Arg::Trace; }

// ---- how a check fails (python failure) ----------------------------------------------

struct Failure {
    FailKind kind = FailKind::Revert;
    u32 panic = 0;
    u32 reason = 0;  // Invalid: the INVALID's reason
    Value line;      // the halting line
    Value data;      // a REVERT's data (None: none); NIL for an INVALID
};

// a word element of a DATA (SIZED(32, n) or n): its value, when a small int
std::optional<i64> word_int(Value e) noexcept
{
    if (e.is(Op::SIZED, 2) && e[0] == Value::small(32))
        e = e[1];
    return small_of(e);
}

// python data_bytes: the bytes of a constant element of a DATA
bool data_bytes(Value e, std::vector<u8>& out)
{
    if (e.is_bytes()) {
        const auto b = e.bytes();
        out.insert(out.end(), b.begin(), b.end());
        return true;
    }
    i64 n = 32;
    Value v = e;
    if (e.is(Op::SIZED, 2)) {
        const auto s = small_of(e[0]);
        if (!s || *s < 0 || *s > 32)
            return false;
        n = *s;
        v = e[1];
        if (v.is_bytes()) {
            if (i64(v.size()) != n)
                return false;
            const auto b = v.bytes();
            out.insert(out.end(), b.begin(), b.end());
            return true;
        }
    }
    if (!v.is_int())
        return false;
    const EvmInt x(v);
    if (x.sign() < 0)
        return false;
    if (n < 32 && x >= (EvmInt(Value::small(1)) << u64(8 * n)))
        return false;
    if (n == 32 && x >= (EvmInt(Value::small(1)) << 256))
        return false;
    u8 w[32];
    x.to_be32(w);
    out.insert(out.end(), w + 32 - n, w + 32);
    return true;
}

// python pretty_text's test: printable ASCII (\n \r \t too), a letter or a digit
bool is_text(std::span<const u8> b) noexcept
{
    if (b.empty())
        return false;
    bool alnum = false;
    for (const u8 c : b) {
        if (!((c >= 0x20 && c < 0x7f) || c == '\n' || c == '\r' || c == '\t'))
            return false;
        alnum |= (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    return alnum;
}

// the selector word of a DATA's first element: SIZED(4, sel)
std::optional<u32> selector_of(Value e) noexcept
{
    if (!e.is(Op::SIZED, 2) || e[0] != Value::small(4))
        return std::nullopt;
    const auto s = small_of(e[1]);
    if (!s || *s < 0 || *s > i64(0xffffffff))
        return std::nullopt;
    return u32(*s);
}

// python failure() of one halting line
std::optional<Failure> failure_of_line(Value l)
{
    if (l.is(Op::INVALID)) {
        Failure f;
        f.kind = FailKind::Invalid;
        f.line = l;
        f.reason = l.size() > 0 && l[0].is_small() ? u32(l[0].small_val()) : 0;
        return f;
    }
    if (!l.is(Op::REVERT, 1))
        return std::nullopt;
    const Value d = l[0];
    Failure f;
    f.line = l;
    f.data = d;
    if (d.is_none() || (d.is(Op::DATA) && d.size() == 0)) {
        f.kind = FailKind::Revert;
        return f;
    }
    if (!d.is(Op::DATA) || d.size() < 2)
        return std::nullopt;
    const auto sel = selector_of(d[0]);
    if (!sel)
        return std::nullopt;
    if (*sel == PANIC_SELECTOR && d.size() == 2) {
        const auto code = word_int(d[1]);
        if (!code || *code < 0 || *code > i64(0xffffffff))
            return std::nullopt;
        f.kind = FailKind::Panic;
        f.panic = u32(*code);
        return f;
    }
    if (*sel == ERROR_SELECTOR && d.size() >= 3 && word_int(d[1]) == 32) {
        // the string: its length, then its bytes - what follows them in the
        // last word (memory the compiler didn't zero) isn't part of it
        const auto len = word_int(d[2]);
        if (!len || *len <= 0 || *len > i64(1) << 20)
            return std::nullopt;
        std::vector<u8> b;
        for (u32 k = 3; k < d.size() && i64(b.size()) < *len; ++k)
            if (!data_bytes(d[k], b))
                return std::nullopt;
        if (i64(b.size()) < *len || !is_text(std::span<const u8>(b.data(), usize(*len))))
            return std::nullopt;
        f.kind = FailKind::Error;
        return f;
    }
    return std::nullopt;
}

// d is exactly the ABI encoding of Error(string) of a text: the selector, 32,
// the length, the string's bytes, zeroes to the end of its last word and
// nothing after - what `revert with 'text'` says. A revert that copies the
// string alone returns what memory held past it (a call's arguments written
// there before, say): that is part of its data, which then isn't this
bool exact_error(Value d)
{
    if (!d.is(Op::DATA) || d.size() < 3 || selector_of(d[0]) != ERROR_SELECTOR || word_int(d[1]) != 32)
        return false;
    const auto len = word_int(d[2]);
    if (!len || *len <= 0 || *len > i64(1) << 20)
        return false;
    const usize n = usize(*len), padded = (n + 31) / 32 * 32;
    std::vector<u8> b;
    for (u32 k = 3; k < d.size(); ++k)
        if (!data_bytes(d[k], b) || b.size() > padded)
            return false;
    if (b.size() != padded)
        return false;
    for (usize k = n; k < padded; ++k)
        if (b[k])
            return false;
    return is_text(std::span<const u8>(b.data(), n));
}

// two failures no call can tell apart: the same revert data (none and an
// empty DATA alike), the same panic, or both INVALID (no data, every gas
// spent - its reason and pc aren't seen)
bool alike(const Failure& f, const Failure& g) noexcept
{
    if (f.kind != g.kind)
        return false;
    switch (f.kind) {
        case FailKind::Invalid:
            return true;
        case FailKind::Panic:
            return f.panic == g.panic;
        case FailKind::Revert: {
            const auto empty = [](Value d) { return d.is_none() || (d.is(Op::DATA) && d.size() == 0); };
            return f.data == g.data || (empty(f.data) && empty(g.data));
        }
        case FailKind::Error:
            return f.data == g.data;
    }
    return false;
}

// python failure(body): a branch that only fails
std::optional<Failure> failure_of(Value branch)
{
    const auto ls = lines_of(branch);
    if (ls.size() != 1)
        return std::nullopt;
    return failure_of_line(ls[0]);
}

// ---- the checks of an ast -------------------------------------------------------------

struct Check {
    Value cond;  // fails where it's nonzero
    Failure fail;
};

// a line that fails where its condition holds, all it does then (python
// is_check, and the folded forms: REQUIRE, ASSERT, IF(c, [], [F]))
std::optional<Check> as_check(Value l)
{
    if (l.is(Op::IF, 3)) {
        if (empty_trace(l[2]))
            if (const auto f = failure_of(l[1]))
                return Check{l[0], *f};
        if (empty_trace(l[1]))
            if (const auto f = failure_of(l[2]))
                return Check{alg::iszero(l[0]), *f};
        return std::nullopt;
    }
    if (l.is(Op::REQUIRE)) {
        const Value data = l.size() > 1 ? l[1] : Value::none();
        const auto f = failure_of_line(mk(Op::REVERT, data));
        if (!f)
            return std::nullopt;
        return Check{alg::iszero(l[0]), *f};
    }
    if (l.is(Op::ASSERT, 1)) {
        Failure f;
        f.kind = FailKind::Invalid;
        f.reason = u32(InvalidReason::ASSERT_FAIL);
        f.line = mk(Op::INVALID, Value::small(i64(InvalidReason::ASSERT_FAIL)), Value::small(0));
        return Check{alg::iszero(l[0]), f};
    }
    return std::nullopt;
}

// ---- python match_check ---------------------------------------------------------------

struct Match {
    Arith op = Arith::Add;
    Value a, b;  // b NIL for inc / dec
    bool operator==(const Match&) const = default;
};

Value sum_of(std::span<const Value> terms)
{
    if (terms.empty())
        return Value::small(0);
    if (terms.size() == 1)
        return terms[0];
    return alg::add(terms);
}

Value product_of(std::span<const Value> terms)
{
    if (terms.size() == 1)
        return terms[0];
    return alg::mul(terms);
}

// what a term of a sum subtracts, if it's subtracted (python _negated)
std::optional<Value> negated(Value t)
{
    if (t.is_int()) {
        const EvmInt x(t);
        if (x.sign() < 0)
            return (-x).value();
        return std::nullopt;
    }
    if (t.is(Op::MUL) && t.size() >= 2 && t[0].is_int()) {
        const EvmInt k(t[0]);
        if (k.sign() >= 0)
            return std::nullopt;
        if (k == -1)
            return t.size() == 2 ? t[1] : product_of(t.args().subspan(1));
        SmallVec<Value, 4> f;
        f.push_back((-k).value());
        for (u32 i = 1; i < t.size(); ++i)
            f.push_back(t[i]);
        return alg::mul(f.span());
    }
    return std::nullopt;
}

bool is_cmp(Value c, Op op, Value x, Value y) noexcept { return c.is(op, 2) && c[0] == x && c[1] == y; }

// what cond tests to be 0 (python zero_test)
Value zero_test(Value cond) noexcept
{
    const Value zero = Value::small(0);
    if (cond.is(Op::ISZERO, 1))
        return cond[0];
    if ((cond.is(Op::EQ, 2) || cond.is(Op::LE, 2)) && cond[1] == zero)
        return cond[0];
    if (cond.is(Op::EQ, 2) && cond[0] == zero)
        return cond[1];
    return NIL;
}

// ~b as the algebra may write it (python _complement)
SmallVec<Value, 3> complements(Value b)
{
    SmallVec<Value, 3> r;
    r.push_back(alg::bnot(b));
    const Value nb = alg::add(Value::small(-1), alg::neg(b));
    if (nb != r[0])
        r.push_back(nb);
    return r;
}

bool fails_overflow(const Failure& f) noexcept { return f.kind == FailKind::Panic && f.panic == PANIC_OVERFLOW; }

std::optional<Match> match_check(Value cond, const Failure& fail, Value res)
{
    const Value zero = Value::small(0), minus1 = Value::small(-1);
    if ((res.is(Op::MUL) || res.is(Op::ADD)) && res.size() >= 2) {
        // a * b: divided by a, it's b (where a isn't 0) - a and b as the
        // condition has them (a may be a product of several factors of res,
        // res a product the algebra distributed over a sum): ne = ISZERO(EQ(res
        // / a, b)) (either side), alone or with a's test of not being 0 (a,
        // BOOL(a)); res is a * b
        {
            SmallVec<Value, 2> parts;
            if (cond.is(Op::AND, 2)) {
                parts.push_back(cond[0]);
                parts.push_back(cond[1]);
            } else {
                parts.push_back(cond);
            }
            for (usize k = 0; k < parts.size(); ++k) {
                const Value ne = parts[k];
                if (!ne.is(Op::ISZERO, 1) || !ne[0].is(Op::EQ, 2))
                    continue;
                for (int side = 0; side < 2; ++side) {
                    const Value q = ne[0][side], b = ne[0][1 - side];
                    if (!q.is(Op::DIV, 2) || q[0] != res)
                        continue;
                    const Value a = q[1];
                    if (parts.size() == 2) {
                        const Value other = parts[1 - k];
                        if (!(other == a || other == alg::to_bool(a) || (other.is(Op::BOOL, 1) && other[0] == a)))
                            continue;
                    }
                    // (proven a * b: the same normal form)
                    if (alg::same_value(alg::mul(a, b), res))
                        return Match{Arith::Mul, a, b};
                }
            }
        }
    }
    if (res.is(Op::ADD) && res.size() >= 2) {
        const auto terms = res.args();
        SmallVec<Value, 4> neg, pos;
        for (const Value t : terms) {
            if (const auto n = negated(t))
                neg.push_back(*n);
            else
                pos.push_back(t);
        }
        if (!neg.empty()) {
            const Value a = sum_of(pos.span()), b = sum_of(neg.span());
            // a - b: b compared with a (OpenZeppelin's require(b <= a)), or
            // a - b with a (ds-math's require((z = x - y) <= x))
            if (is_cmp(cond, Op::GT, b, a) || is_cmp(cond, Op::LT, a, b) || is_cmp(cond, Op::GT, res, a) ||
                is_cmp(cond, Op::LT, a, res))
                return Match{Arith::Sub, a, b};
            // a - b with a, where the algebra moved a constant between them
            // (x - (y - 1) is 1 + x - y): a the term compared, b what makes res
            const auto term = [&](Value x) {
                return !x.is_int() && std::find(terms.begin(), terms.end(), x) != terms.end();
            };
            if (cond.is(Op::GT, 2) && cond[0] == res && term(cond[1]))
                return Match{Arith::Sub, cond[1], alg::sub(cond[1], res)};
            if (cond.is(Op::LT, 2) && cond[1] == res && term(cond[0]))
                return Match{Arith::Sub, cond[0], alg::sub(cond[0], res)};
            // solidity's a - 1 since 0.8: a isn't 0
            if (b == Value::small(1) && fails_overflow(fail) &&
                (cond == alg::iszero(a) || is_cmp(cond, Op::EQ, a, zero) || is_cmp(cond, Op::EQ, zero, a)))
                return Match{Arith::Dec, a, NIL};
            // (else an addition of a difference: x + (y - z), the sum checked)
        }
        for (usize i = 0; i < terms.size(); ++i) {
            const Value a = terms[i];
            SmallVec<Value, 4> others;
            for (usize k = 0; k < terms.size(); ++k)
                if (k != i)
                    others.push_back(terms[k]);
            const Value b = sum_of(others.span());
            // a + b: the sum compared with a (require(c >= a))
            if (is_cmp(cond, Op::LT, res, a) || is_cmp(cond, Op::LE, res, a) || is_cmp(cond, Op::GT, a, res) ||
                is_cmp(cond, Op::GE, a, res))
                return Match{Arith::Add, a, b};
            // a compared with ~b, the most b can be added to
            for (const Value nb : complements(b))
                if (is_cmp(cond, Op::GT, a, nb) || is_cmp(cond, Op::LT, nb, a))
                    return Match{Arith::Add, a, b};
            // solidity's a + 1 since 0.8: a isn't the largest word
            if (b == Value::small(1) && fails_overflow(fail)) {
                const Value max = alg::bnot(zero);
                if (is_cmp(cond, Op::EQ, a, minus1) || is_cmp(cond, Op::EQ, minus1, a) || is_cmp(cond, Op::EQ, a, max) ||
                    is_cmp(cond, Op::EQ, max, a))
                    return Match{Arith::Inc, a, NIL};
            }
        }
        return std::nullopt;
    }
    if (res.is(Op::MUL) && res.size() >= 2) {
        const auto terms = res.args();
        for (usize i = 0; i < terms.size(); ++i) {
            const Value a = terms[i];
            SmallVec<Value, 4> others;
            for (usize k = 0; k < terms.size(); ++k)
                if (k != i)
                    others.push_back(terms[k]);
            const Value b = product_of(others.span());
            const Value q = alg::div(res, a);
            for (const Value ne : {alg::iszero(alg::cmp(Op::EQ, q, b)), alg::iszero(alg::cmp(Op::EQ, b, q))}) {
                if (cond == ne || cond == alg::band(a, ne) || cond == alg::band(ne, a))
                    return Match{Arith::Mul, a, b};
                if (cond.is(Op::AND, 2) && ((cond[0] == a && cond[1] == ne) || (cond[0] == ne && cond[1] == a)))
                    return Match{Arith::Mul, a, b};
            }
            // b compared with the most a can be multiplied by, where a isn't 0
            for (const Value most : {alg::div(minus1, a), alg::div(alg::bnot(zero), a)})
                for (const Value gt : {alg::cmp(Op::GT, b, most), alg::cmp(Op::LT, most, b)}) {
                    if (cond == alg::band(a, gt) || cond == alg::band(gt, a))
                        return Match{Arith::Mul, a, b};
                    if (cond.is(Op::AND, 2) && ((cond[0] == a && cond[1] == gt) || (cond[0] == gt && cond[1] == a)))
                        return Match{Arith::Mul, a, b};
                }
        }
        return std::nullopt;
    }
    if ((res.is(Op::DIV, 2) || res.is(Op::MOD, 2))) {
        // a / b: b isn't 0
        if (zero_test(cond) == res[1])
            return Match{res.is(Op::DIV) ? Arith::Div : Arith::Mod, res[0], res[1]};
        return std::nullopt;
    }
    return std::nullopt;
}

// ---- the abstraction over a, b ---------------------------------------------------------

// what fns[n] returns, over its params (python RESULTS)
Value result_of(Arith op)
{
    const Value a = param(0), b = param(1);
    switch (op) {
        case Arith::Add:
        case Arith::SAdd: return alg::add(a, b);
        case Arith::Sub:
        case Arith::SSub: return alg::sub(a, b);
        case Arith::Mul:
        case Arith::SMul: return alg::mul(a, b);
        case Arith::Div: return alg::div(a, b);
        case Arith::Mod: return alg::mod(a, b);
        case Arith::Inc: return alg::add(Value::small(1), a);
        case Arith::Dec: return alg::add(Value::small(-1), a);
    }
    return NIL;
}

u32 params_of(Arith op) noexcept { return op == Arith::Inc || op == Arith::Dec ? 1 : 2; }

// python abstract: the condition as the function's - res its result, a and b its params
class Abstract {
public:
    Abstract(Value res, const Match& m) : res_(res), m_(m), result_(result_of(m.op)) {}
    Value operator()(Value v)
    {
        const Value r = sub(v);
        return alg::normalize(r);
    }

private:
    Value sub(Value v)
    {
        check_stack();
        if (v == res_)
            return result_;
        if (v == m_.a)
            return param(0);
        if (!m_.b.nil() && v == m_.b)
            return param(1);
        if (!v.is_expr())
            return v;
        if (const Value* r = memo_.find(v))
            return *r;
        SmallVec<Value, 8> args;
        bool changed = false;
        for (const Value a : v.args()) {
            const Value na = sub(a);
            changed |= na != a;
            args.push_back(na);
        }
        const Value r = changed ? mk_like(v, args.span()) : v;
        memo_.put(v, r);
        return r;
    }
    Value res_;
    Match m_;
    Value result_;
    Memo<Value, Value> memo_;
};

// the params put back: a function's expression at a site
class Concrete {
public:
    Concrete(Value a, Value b) : a_(a), b_(b) {}
    Value operator()(Value v) { return alg::normalize(sub(v)); }

private:
    Value sub(Value v)
    {
        check_stack();
        if (v == param(0))
            return a_;
        if (v == param(1))
            return b_.nil() ? v : b_;
        if (!v.is_expr())
            return v;
        SmallVec<Value, 8> args;
        bool changed = false;
        for (const Value x : v.args()) {
            const Value nx = sub(x);
            changed |= nx != x;
            args.push_back(nx);
        }
        return changed ? mk_like(v, args.span()) : v;
    }
    Value a_, b_;
};

// v reads nothing but the params and constants: pure operations of them
bool only_params(Value v)
{
    check_stack();
    if (v.is_int() || v.is_bool() || v.is_none())
        return true;
    if (v.is_name())
        return v.is_name(NameKind::SAFEMATH_PARAM) && v.name_id() < 2;
    if (!v.is_expr() || !alg::is_pure(v.op()))
        return false;
    for (const Value a : v.args())
        if (!only_params(a))
            return false;
    return true;
}

// whether exp divides by d somewhere (python divides)
bool divides(Value d, Value exp)
{
    check_stack();
    if ((exp.is(Op::DIV, 2) || exp.is(Op::MOD, 2)) && exp[1] == d)
        return true;
    for (const Value c : exp.children())
        if (divides(d, c))
            return true;
    return false;
}

// ---- what a check of the params says (r12) ----------------------------------------------

// The conditions of the params a, b that hold exactly where op's result is
// not the integers' (the sum or the product past 2^256 - 1, the difference
// below 0; a quotient, a remainder: where b is 0) - the ways compilers and
// libraries write that one test, each true for the same a and b:
//  - a sum, s = a + b mod 2^256: where it wrapped, s = a + b - 2^256 < a (b is
//    below 2^256), else s >= a - and the same against b; a is past ~b =
//    2^256 - 1 - b exactly where a + b > 2^256 - 1;
//  - a difference, d = a - b mod 2^256: where b > a, d = 2^256 + a - b > a, else
//    d <= a;
//  - a product, p = a * b mod 2^256, for a not 0: where nothing wrapped p / a
//    is b, else p / a < 2^256 / a <= b; b is past (2^256 - 1) / a (rounded
//    down) exactly where a * b > 2^256 - 1. For a = 0 nothing wraps and p / a is
//    0, the EVM's division by 0: `b != p / a` alone says more than the product
//    wrapped - the a != 0 is part of the test (either operand's in a's place).
// So a site whose check is one of them at its operands - its own form, or
// what a number made of it (10^9 * y checked as `y != 10^9 * y / 10^9`, the
// 10^9 != 0 folded away; x + 31 as x > 2^256 - 32), or both operands the
// same value (x * x) - calls a function that says it for every a and b, and
// two functions of one operation that say it in two ways, failing alike,
// are one.
class ExactConds {
public:
    ExactConds()
    {
        const Value zero = Value::small(0), minus1 = Value::small(-1), a = param(0), b = param(1);
        const auto put = [&](Arith o, Value c) {
            const Value n = alg::normalize(c);
            std::vector<Value>& f = forms_[usize(o)];
            if (std::find(f.begin(), f.end(), n) == f.end())
                f.push_back(n);
        };
        // x > y, written both ways
        const auto above = [&](Arith o, Value x, Value y) {
            put(o, mk(Op::GT, x, y));
            put(o, mk(Op::LT, y, x));
        };
        // (the first of each: the form of a function no site gives one)
        const Value sum = alg::add(a, b), diff = alg::sub(a, b), prod = alg::mul(a, b);
        const std::pair<Value, Value> orders[] = {{a, b}, {b, a}};
        for (const auto& [x, y] : orders) {
            above(Arith::Add, x, sum);
            above(Arith::Add, x, alg::bnot(y));
            above(Arith::Add, x, alg::add(minus1, alg::neg(y)));
        }
        put(Arith::Sub, mk(Op::LT, a, b));
        above(Arith::Sub, b, a);
        above(Arith::Sub, diff, a);
        for (const auto& [x, y] : orders) {
            const Value q = alg::div(prod, x), most = alg::div(minus1, x);
            const Value tests[] = {alg::iszero(mk(Op::EQ, y, q)), alg::iszero(mk(Op::EQ, q, y)), mk(Op::GT, y, most),
                                   mk(Op::LT, most, y)};
            for (const Value t : tests) {
                put(Arith::Mul, mk(Op::AND, t, alg::to_bool(x)));
                put(Arith::Mul, mk(Op::AND, alg::to_bool(x), t));
            }
        }
        for (const Arith o : {Arith::Div, Arith::Mod}) {
            put(o, alg::iszero(b));
            put(o, mk(Op::EQ, b, zero));
            put(o, mk(Op::EQ, zero, b));
            put(o, mk(Op::LE, b, zero));
        }
        put(Arith::Inc, mk(Op::EQ, a, minus1));
        put(Arith::Inc, mk(Op::EQ, minus1, a));
        put(Arith::Dec, alg::iszero(a));
        put(Arith::Dec, mk(Op::EQ, a, zero));
        // (the signed ones': place_signed's proof)
        const auto both = [](Value x, Value y) { return alg::band(x, y); };
        const Value up = alg::cmp(Op::SGE, b, zero), down = alg::cmp(Op::SLT, b, zero), least = EvmInt::pow2(255).value();
        put(Arith::SAdd, alg::bor(both(up, alg::cmp(Op::SLT, sum, a)), both(down, alg::cmp(Op::SGE, sum, a))));
        put(Arith::SSub, alg::bor(both(up, alg::cmp(Op::SGT, diff, a)), both(down, alg::cmp(Op::SLT, diff, a))));
        put(Arith::SMul, alg::bor(both(alg::to_bool(a), alg::iszero(alg::cmp(Op::EQ, b, alg::sdiv(prod, a)))),
                                  both(alg::cmp(Op::EQ, b, least), alg::cmp(Op::SLT, a, zero))));
        // b != a * b / a alone, either way: says it where a isn't 0
        const Value q = alg::div(prod, a);
        unguarded_[0] = alg::normalize(alg::iszero(mk(Op::EQ, b, q)));
        unguarded_[1] = alg::normalize(alg::iszero(mk(Op::EQ, q, b)));
        square_[0] = alg::normalize(alg::iszero(mk(Op::EQ, a, q)));
        square_[1] = alg::normalize(alg::iszero(mk(Op::EQ, q, a)));
    }
    std::span<const Value> of(Arith op) const noexcept { return forms_[usize(op)]; }
    bool holds(Arith op, Value cond) const noexcept
    {
        const std::vector<Value>& f = forms_[usize(op)];
        return std::find(f.begin(), f.end(), cond) != f.end();
    }
    // a product's check without its a != 0
    bool unguarded(Value cond) const noexcept { return cond == unguarded_[0] || cond == unguarded_[1]; }
    // x * x's, `x != x * x / x`, which its two operands, one value, read as
    // of a alone (a != a * b / a): that of a product, b != a * b / a, there
    std::optional<Value> of_square(Value cond) const
    {
        return cond == square_[0] || cond == square_[1] ? std::optional<Value>(unguarded_[0]) : std::nullopt;
    }

private:
    std::vector<Value> forms_[10];
    Value unguarded_[2], square_[2];
};

// ---- the sites -------------------------------------------------------------------------

struct KeyCheck {
    Value cond;  // abstract
    FailKind kind = FailKind::Revert;
    u32 panic = 0, reason = 0;
    bool exact = false;  // cond holds exactly where the operation wraps, for every a and b (ExactConds)
    bool operator==(const KeyCheck&) const = default;
};

// two checks of one operation that fail alike in the same runs: the same
// condition, or each exactly where the operation wraps
bool same_check(const KeyCheck& x, const KeyCheck& y) noexcept
{
    return x.kind == y.kind && x.panic == y.panic && x.reason == y.reason && ((x.exact && y.exact) || x.cond == y.cond);
}
bool same_checks(std::span<const KeyCheck> x, std::span<const KeyCheck> y) noexcept
{
    return std::equal(x.begin(), x.end(), y.begin(), y.end(), same_check);
}

// How far a site's function says what it does for every a and b. A site's
// checks are proven at its operands (call(): the function's conditions at a
// and b are the site's for every value of what a and b are made of); the
// function printed in `def SafeMath:` reads as what it does for any a and
// b, though, and made from some sites it would say what holds of their
// operands only:
enum class Shape : u8 {
    Free,      // distinct operands, neither a number: its checks, the function's
    Constant,  // an operand a number, both params in its checks: they may say
               // what holds of that number (a * b / a != b, the a != 0 it made
               // true folded away)
    Same,      // both operands the same value: which of them is a, which b, the
               // checks can't tell (x * x: mul(a, b) failing where a * b / a != a)
    Vanished,  // a param the operation's failure depends on gone from its checks,
               // a number folded in (x + (2^256 - 1) checked as x > 0: add(a, b)
               // failing for every a > 0; 2^96 * x as x != address(x))
};

struct Site {
    Arith op = Arith::Add;
    std::vector<KeyCheck> key;
    std::vector<Failure> fails;
    Value a, b;
    Shape shape = Shape::Free;
    std::vector<Value> conds;  // the checks' conditions at the site
    std::vector<Value> lines;  // the check lines (a second pass knows them by these)
    // every check says exactly that the operation wraps, at every a and b
    // (ExactConds): the site's function is its operation's, however written
    bool exact() const noexcept
    {
        return !key.empty() && std::all_of(key.begin(), key.end(), [](const KeyCheck& k) { return k.exact; });
    }
};

// a function of the table: its operation and its checks
struct FnKey {
    Arith op = Arith::Add;
    std::vector<KeyCheck> checks;
};

bool mentions_name(Value v, Value name)
{
    check_stack();
    if (v == name)
        return true;
    if (!v.is_expr())
        return false;
    for (const Value c : v.args())
        if (mentions_name(c, name))
            return true;
    return false;
}

Shape shape_of(Arith op, Value a, Value b, std::span<const KeyCheck> key)
{
    if (params_of(op) == 1)
        return Shape::Free;
    if (a == b)
        return Shape::Same;
    bool p0 = false, p1 = false;
    for (const KeyCheck& k : key) {
        p0 = p0 || mentions_name(k.cond, param(0));
        p1 = p1 || mentions_name(k.cond, param(1));
    }
    // (whether a sum, a difference, a product fails depends on both operands;
    // a quotient, a remainder on the divisor)
    const bool both = op != Arith::Div && op != Arith::Mod;
    if (!p1 || (both && !p0))
        return Shape::Vanished;
    if (a.is_int() || b.is_int())
        return Shape::Constant;
    return Shape::Free;
}

// f's condition at a and b is the site's - proven as call() proves a site's
// (the same normal form), both through the local rules of the expressions
// first (simplify_exp: the same values; the function's `b != a * b / a and a`
// at a = 10^9 is `(...) & 1` to the algebra, the site's condition the
// comparison)
bool says(Concrete& back, Value f, Value cond)
{
    const Value mine = back(f);
    return alg::same_value(mine, cond) || alg::same_value(simplify::simplify_exp(mine), simplify::simplify_exp(cond));
}

// The first of keys whose function, called with s's operands, checks what s
// checks: the same failures, each condition at a and b s's own (says), or
// both exact.
std::optional<usize> join_of(const Site& s, std::span<const FnKey> keys)
{
    std::optional<Concrete> back;
    for (usize k = 0; k < keys.size(); ++k) {
        const FnKey& f = keys[k];
        if (f.op != s.op || f.checks.size() != s.key.size())
            continue;
        bool ok = true;
        for (usize c = 0; c < f.checks.size() && ok; ++c) {
            const KeyCheck &x = f.checks[c], &y = s.key[c];
            ok = x.kind == y.kind && x.panic == y.panic && x.reason == y.reason;
        }
        if (!ok)
            continue;
        if (!back)
            back.emplace(s.a, s.b);
        for (usize c = 0; c < f.checks.size() && ok; ++c)
            ok = (f.checks[c].exact && s.key[c].exact) || says(*back, f.checks[c].cond, s.conds[c]);
        if (ok)
            return k;
    }
    return std::nullopt;
}

bool power_of_two(Value v)
{
    if (!v.is_int())
        return false;
    const EvmInt n = EvmInt(v).word();
    return !n.is_zero() && n == EvmInt::pow2(n.bit_length() - 1);
}

// The checks of s that say exactly that its operation wraps marked so: of
// its own form (ExactConds::holds), or proven one of the forms at its
// operands (says) - a number folded into it, both operands one value -, the
// key's condition then that form.
void mark_exact(Site& s, const ExactConds& exact)
{
    std::optional<Concrete> back;
    for (usize c = 0; c < s.key.size(); ++c) {
        KeyCheck& k = s.key[c];
        if (s.shape == Shape::Same && s.op == Arith::Mul)
            if (const auto of = exact.of_square(k.cond))
                k.cond = *of;
        k.exact = exact.holds(s.op, k.cond);
        if (k.exact || (s.shape == Shape::Free && !exact.unguarded(k.cond)))
            continue;
        // (by a power of two the test is one of the other factor's width -
        // `x == address(x)` before `x << 96`, a cast's, an ABI's -: a
        // product's only where it fails as an overflow)
        if (s.op == Arith::Mul && !fails_overflow(s.fails[c]) && (power_of_two(s.a) || power_of_two(s.b)))
            continue;
        if (!back)
            back.emplace(s.a, s.b);
        for (const Value f : exact.of(s.op))
            if (says(*back, f, s.conds[c])) {
                k.cond = f;
                k.exact = true;
                break;
            }
    }
    // (a check after one that says the same fails in no run: a library's,
    // then the compiler's of the same operation)
    bool one = false;
    for (usize c = 0; c < s.key.size();) {
        if (s.key[c].exact && one) {
            const auto drop = [&](auto& v) { v.erase(v.begin() + isize(c)); };
            drop(s.key);
            drop(s.fails);
            drop(s.conds);
            drop(s.lines);
            continue;
        }
        one = one || s.key[c].exact;
        ++c;
    }
}

// What a second pass of the rewrite leaves as it is (rewrite()): a Same or
// Vanished site no function of the first pass's Free sites takes (strict),
// and the checks failing with a message of a function only one function of
// the contract calls, at one or two places - its message the require of that
// function, shown there (keep: their lines).
struct Policy {
    std::vector<FnKey> free;
    bool strict = false;
    MemoSet<Value> keep;
};

// The caps only narrow the search, they never change what a rewrite
// means: every call made is proven the same way (call(): the result and
// each check, abstracted then made concrete again, the same expressions), and
// what a cap leaves out keeps its plain arithmetic and its checks as they
// were. A cap hit is counted (Rewriter::capped_*) and logged at debug level.
//
// A group of checks is this many at most: a library's, then the compiler's
// of the same operation (python tried every run of consecutive checks as a
// group, the longest first: cubic in a run's length - 2000 asserts in a
// row). A run longer than this is tried by groups of this many at most, as
// a group that isn't a whole run is (convert): it may keep checks python
// would have made a call of.
constexpr usize kMaxGroup = 8;
// The lines from its first use the call is put in (python: until one
// changes what the result reads), at most: the lines past keep the plain
// arithmetic - the same value, nothing having changed what it reads, and
// the checks having passed at the first use.
constexpr usize kMaxUses = 512;
// The checks of other operations a group's call may be put past, at most
// (they fail as the group's checks do: see convert); past them the
// group's checks stay as they are.
constexpr usize kMaxPassed = 8;
// The next checks a check whose result is used nowhere else may wait for
// (convert_ahead: their calls made first, its own put in their operands),
// at most.
constexpr usize kMaxAhead = 3;

// a isn't 0 where all of these hold: by its range, by one of them
bool nonzero_by(Value a, std::span<const Value> known)
{
    if (alg::range(a).lo.sign() > 0)
        return true;
    const Value zero = alg::iszero(a);
    Value simple;
    // (x - y where x > y or x < y is known)
    Value x, y;
    if (a.is(Op::ADD, 2))
        for (u32 k = 0; k < 2; ++k)
            if (const auto n = negated(a[k]); n && !a[1 - k].is_int())
                x = a[1 - k], y = *n;
    for (usize k = known.size(); k-- > 0;) {
        const Value c = known[k];
        if (c.is(Op::AND)) {
            if (nonzero_by(a, c.args()))
                return true;
            continue;
        }
        if (c == a || c == alg::to_bool(a))
            return true;
        if (!x.nil() && (c.is(Op::GT, 2) || c.is(Op::LT, 2) || c.is(Op::SGT, 2) || c.is(Op::SLT, 2)) &&
            ((c[0] == x && c[1] == y) || (c[0] == y && c[1] == x)))
            return true;
        for (const alg::CondBound& b : alg::cond_bounds(c))
            if (b.x == a && b.range().lo.sign() > 0)
                return true;
        if (simple.nil())
            simple = simplify::simplify_exp(zero);
        if (simplify::simplify_exp(alg::iszero(c)) == simple)
            return true;
    }
    return false;
}

// the sites whose calls v has (their numbers, before Finish)
void site_ids(Value v, MemoSet<Value>& seen, std::vector<u32>& out)
{
    check_stack();
    if ((!v.is_expr() && !v.is_list()) || !seen.add(v))
        return;
    if (v.is(Op::SAFEMATH) && v.size() > 0 && v[0].is_small())
        out.push_back(u32(v[0].small_val()));
    for (const Value c : v.children())
        site_ids(c, seen, out);
}

// The rewrite of the asts (python block / inside / _convert / _call / _uses):
// each distinct trace once, each line's check and failure once (memoized).
class Rewriter {
public:
    explicit Rewriter(const ExactConds& exact, const Policy* policy = nullptr) : policy_(policy), exact_(exact) {}

    std::vector<Site> sites;
    // the times a cap narrowed the search: a run of checks longer than a
    // group, a use past kMaxUses lines, more than kMaxPassed checks before
    // a use (diagnostics: see the caps)
    usize capped_groups = 0, capped_uses = 0, capped_passes = 0;

    Value ast(Value trace) { return block(trace); }

private:
    const Policy* policy_;
    const ExactConds& exact_;

    // python failure() of a branch (one line that only fails), memoized
    std::optional<Failure> failure_of_cached(Value branch)
    {
        const auto ls = lines_of(branch);
        if (ls.size() != 1 || !ls[0].is_expr())
            return std::nullopt;
        const Value l = ls[0];
        if (const u32* k = fail_ix_.find(l))
            return *k ? std::optional<Failure>(fails_[*k - 1]) : std::nullopt;
        u32 k = 0;
        if (const auto f = failure_of_line(l)) {
            fails_.push_back(*f);
            k = u32(fails_.size());
        }
        fail_ix_.put(l, k);
        return k ? std::optional<Failure>(fails_[k - 1]) : std::nullopt;
    }

    // as_check, memoized (with the branches' failures)
    const Check* check_of(Value l)
    {
        if (!l.is_expr())
            return nullptr;
        if (const u32* k = check_ix_.find(l))
            return *k ? &checks_[*k - 1] : nullptr;
        std::optional<Check> c;
        if (l.is(Op::IF, 3)) {
            if (empty_trace(l[2]))
                if (const auto f = failure_of_cached(l[1]))
                    c = Check{l[0], *f};
            if (!c && empty_trace(l[1]))
                if (const auto f = failure_of_cached(l[2]))
                    c = Check{alg::iszero(l[0]), *f};
        } else if (l.is(Op::REQUIRE) || l.is(Op::ASSERT, 1)) {
            c = as_check(l);
        }
        u32 k = 0;
        if (c) {
            checks_.push_back(*c);
            k = u32(checks_.size());
        }
        check_ix_.put(l, k);
        return k ? &checks_[k - 1] : nullptr;
    }

    // python's folder flattening of an IF one branch of which only fails: the
    // check, then the other branch's lines
    void flatten_into(Values& out, Value trace)
    {
        check_stack();
        for (const Value l : lines_of(trace)) {
            poll();
            if (l.is(Op::IF, 3) && !empty_trace(l[1]) && !empty_trace(l[2])) {
                const bool t_fails = failure_of_cached(l[1]).has_value(), f_fails = failure_of_cached(l[2]).has_value();
                if (t_fails != f_fails) {
                    const Value none = mk_trace({});
                    const Value c = t_fails ? mk(Op::IF, l[0], l[1], none) : mk(Op::IF, l[0], none, l[2]);
                    cx().pcs.inherit(c, l);
                    out.push_back(c);
                    flatten_into(out, t_fails ? l[2] : l[1]);
                    continue;
                }
            }
            out.push_back(l);
        }
    }

    Value block(Value trace)
    {
        check_stack();
        if (!trace.is_list())
            return trace;
        if (const Value* r = blocks_.find(trace))
            return *r;
        Values lines = values();
        flatten_into(lines, trace);
        Values out = values();
        // the calls every run evaluated on the lines before i: their checks
        // passed, they can't fail again (their operands the same: a call is
        // put only where nothing changed what its result reads)
        MemoSet<Value> passed;
        bool changed = false;
        usize i = 0;
        while (i < lines.size()) {
            poll();
            if (check_of(lines[i]))
                if (auto rest = convert_ahead(lines, i, passed, 0)) {
                    lines.resize(i);
                    lines.insert(lines.end(), rest->begin(), rest->end());
                    changed = true;
                    continue;
                }
            const Value nl = inside(lines[i]);
            changed |= nl != lines[i];
            out.push_back(nl);
            mark_passed(now_of(lines[i]), passed);
            ++i;
        }
        const Value r = changed ? mk_trace(std::span<const Value>(out.data(), out.size())) : trace;
        blocks_.put(trace, r);
        return r;
    }

    // python inside: the checked arithmetic of a line's branches
    Value inside(Value l)
    {
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            const Value t = block(l[1]), f = block(l[2]);
            if (t == l[1] && f == l[2])
                return l;
            const Value ops[] = {l[0], t, f};
            const Value r = mk_like(l, ops);
            cx().pcs.inherit(r, l);
            return r;
        }
        if (l.is(Op::WHILE, 4)) {
            const Value body = block(l[1]);
            if (body == l[1])
                return l;
            const Value ops[] = {l[0], body, l[2], l[3]};
            const Value r = mk_like(l, ops);
            cx().pcs.inherit(r, l);
            return r;
        }
        return l;
    }

    // what a line evaluates at once (python _convert's now): an if's
    // condition, not a loop's (run again, the checks aren't)
    static Value now_of(Value l) noexcept
    {
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3) || l.is(Op::REQUIRE) || l.is(Op::ASSERT, 1))
            return l[0];
        if (l.is(Op::WHILE) || l.is(Op::LOOP_PATH))
            return NIL;
        return l;
    }

    // what can't fail nor change what a check reads unless it says so
    bool transparent(Value l)
    {
        switch (l.op()) {
            case Op::SETVAR:
            case Op::SETMEM:
            case Op::SET:
            case Op::STORE:
            case Op::STORE_RANGE:
            case Op::LOG0:
            case Op::LOG1:
            case Op::LOG2:
            case Op::LOG3:
            case Op::LOG4:
                return !contains_safemath(l);
            default:
                return false;
        }
    }

    // A loop that can't fail and ends, the same as the lines it runs: every
    // line of its body (any depth) transparent, an IF of conditions that
    // can't fail and of such branches, a CONTINUE or BREAK of it or of a
    // loop in it, a nested loop of the same kind - and its induction's trips
    // proven (lot 6: the loop is left by its condition after that many
    // iterations, sooner by a BREAK, for every value of what its start and
    // bound are made of: no counter wraps). A loop that may not end (a bound
    // past what its counter reaches without wrapping) stays a line the
    // checks don't move past: a run that fails for gas there would revert
    // with the checks' data once they're after it.
    bool transparent_loop(Value w, SmallVec<Value, 8>& ids)
    {
        if (!w.is(Op::WHILE, 4) || !w[1].is_list() || contains_safemath(w) || !simplify::summary(w[0]).pure())
            return false;
        const auto ind = loops::induction(w);
        if (!ind || ind->trips.nil())
            return false;
        ids.push_back(w[2]);
        const bool ok = transparent_body(w[1], ids);
        ids.pop_back();
        return ok;
    }
    bool transparent_body(Value trace, SmallVec<Value, 8>& ids)
    {
        check_stack();
        for (const Value l : lines_of(trace)) {
            poll();
            if (!l.is_expr())
                return false;
            switch (l.op()) {
                case Op::CONTINUE:
                case Op::BREAK:
                    if (std::find(ids.begin(), ids.end(), l[0]) == ids.end())
                        return false;
                    continue;
                case Op::IF:
                case Op::MERGED_IF:
                    if (l.size() != 3 || !simplify::summary(l[0]).pure() || !transparent_body(l[1], ids) ||
                        !transparent_body(l[2], ids))
                        return false;
                    continue;
                case Op::WHILE:
                    if (!transparent_loop(l, ids))
                        return false;
                    continue;
                default:
                    if (!transparent(l))
                        return false;
                    continue;
            }
        }
        return true;
    }
    bool passable(Value l)
    {
        if (transparent(l))
            return true;
        SmallVec<Value, 8> ids;
        return transparent_loop(l, ids);
    }

    bool contains_safemath(Value v)
    {
        check_stack();
        if (v.is(Op::SAFEMATH))
            return true;
        if (!v.is_expr() && !v.is_list())
            return false;
        if (const u8* m = has_sm_.find(v))
            return *m == 2;
        bool r = false;
        for (const Value c : v.children())
            if (contains_safemath(c)) {
                r = true;
                break;
            }
        has_sm_.put(v, r ? 2 : 1);
        return r;
    }

    // whether the text evaluates operand k of v in some of the runs that
    // evaluate v only: the operands after the first of an `and` or an `or` -
    // LAND, LOR (lot 7's short_circuits makes `if not x: v = 0 else: v = y` v
    // = x and y), FAND, FOR, and the bitwise AND and OR, which the text
    // prints as `and` and `or` where only their truth counts (`x and y` for
    // the AND of two comparisons, `not x and not y` for the zero test of an
    // OR: lot 10's printer, python's and_op / or_op), run as python runs them.
    // A call first evaluated there would run its checks on those runs only:
    // Maple's convertToExitAssets, solidity's checked shares * (a - b),
    // printed `if shares and SafeMath.sub2(a, b) != (shares * a - shares * b)
    // / shares: revert`, returned 0 where the code fails with Panic(0x11),
    // shares being 0 (and ListaStakeManager's skipDelegateOrNot: `_1 = x and
    // SafeMath.sub(a, b) <= x`, x being 0)
public:
    static bool lazy_operand(Value v, u32 k) noexcept
    {
        switch (v.op()) {
            case Op::LAND:
            case Op::LOR:
            case Op::FAND:
            case Op::FOR:
            case Op::AND:
            case Op::OR:
                return k > 0;
            default:
                return false;
        }
    }

private:
    // a call's gas, which the trace evaluates and the text never does: no
    // use there is a call's first (where the call is also in the call's
    // value or arguments, the text evaluates it there)
    static bool gas_operand(Value v, u32 k) noexcept
    {
        return k == 1 && (v.is(Op::CALL) || v.is(Op::CALLCODE) || v.is(Op::DELEGATECALL) || v.is(Op::STATICCALL));
    }

    static bool bitwise(Value v) noexcept { return v.is(Op::AND) || v.is(Op::OR); }

    // python candidates: the results of arithmetic in exp, the outer ones
    // first (each once) - but a * b / a, which only a check of a * b computes;
    // and (not python's) only where the text's evaluation of exp always gets
    // to (not in a lazy_operand, nor a call's gas) - hoisting: in the lazy
    // operands of a bitwise AND, OR too
    static void candidates(Value exp, Values& out, MemoSet<Value>& seen, bool hoisting = false)
    {
        check_stack();
        if ((!exp.is_expr() && !exp.is_list()) || !seen.add(exp))
            return;
        const bool arith = exp.is(Op::ADD) || exp.is(Op::MUL) || exp.is(Op::DIV, 2) || exp.is(Op::MOD, 2);
        const bool mul_div = exp.is(Op::DIV, 2) && exp[0].is(Op::MUL) &&
                             std::find(exp[0].args().begin(), exp[0].args().end(), exp[1]) != exp[0].args().end();
        if (arith && !mul_div)
            out.push_back(exp);
        for (u32 k = 0; k < exp.size(); ++k)
            if (!gas_operand(exp, k) && (!lazy_operand(exp, k) || (hoisting && bitwise(exp))))
                candidates(exp[k], out, seen, hoisting);
    }

    // whether v holds x (any depth)
    static bool holds(Value v, Value x, MemoSet<Value>& seen)
    {
        check_stack();
        if (v == x)
            return true;
        if ((!v.is_expr() && !v.is_list()) || !seen.add(v))
            return false;
        for (const Value c : v.children())
            if (holds(c, x, seen))
                return true;
        return false;
    }

    // (not python's) exp with the bitwise ANDs and ORs on the way to res
    // turned so that the text evaluates res in every run of exp: the operand
    // holding it put first, the others after it in their order. The trace
    // evaluates every operand of an AND, an OR (its value the same in any
    // order), the text's `and`, `or` then skip only operands that can't fail
    // - those it passes hold no SafeMath call: Maple's convertToExitAssets
    // `if SafeMath.sub2(a, b) != (shares * a - shares * b) / shares and
    // shares:`. NIL when res is only in an operand the trace skips too (LAND,
    // LOR) or the text never evaluates (a call's gas).
    Value hoist(Value exp, Value res)
    {
        check_stack();
        if (exp == res)
            return exp;
        if (!exp.is_expr())
            return NIL;
        for (u32 k = 0; k < exp.size(); ++k) {
            if (gas_operand(exp, k) || (lazy_operand(exp, k) && !bitwise(exp)))
                continue;
            MemoSet<Value> seen;
            if (!holds(exp[k], res, seen))
                continue;
            const Value h = hoist(exp[k], res);
            if (h.nil())
                continue;
            SmallVec<Value, 8> ops;
            if (lazy_operand(exp, k)) {
                for (u32 p = 0; p < k; ++p)
                    if (contains_safemath(exp[p]))
                        return NIL;
                ops.push_back(h);
                for (u32 p = 0; p < exp.size(); ++p)
                    if (p != k)
                        ops.push_back(exp[p]);
            } else {
                for (u32 p = 0; p < exp.size(); ++p)
                    ops.push_back(p == k ? h : exp[p]);
            }
            const Value r = mk_like(exp, ops.span());
            cx().pcs.inherit(r, exp);
            return r;
        }
        return NIL;
    }

    // the line l with now (now_of's part of it) in place
    static Value with_now(Value l, Value now)
    {
        if (now_of(l) == l)
            return now;
        SmallVec<Value, 4> ops;
        for (u32 k = 0; k < l.size(); ++k)
            ops.push_back(k == 0 ? now : l[k]);
        const Value r = mk_like(l, ops.span());
        cx().pcs.inherit(r, l);
        return r;
    }

    // python _of: the operation all the checks are of, if res is its result
    static std::optional<Match> of(std::span<const Check> checks, Value res)
    {
        const Check& last = checks.back();
        const auto m = match_check(last.cond, last.fail, res);
        if (!m)
            return std::nullopt;
        for (usize k = 0; k + 1 < checks.size(); ++k) {
            const Check& c = checks[k];
            // of it as well, followed only by the compiler's checks
            bool later_compiler = true;
            for (usize j = k + 1; j < checks.size(); ++j)
                later_compiler &= checks[j].fail.kind == FailKind::Invalid || checks[j].fail.kind == FailKind::Panic;
            if (later_compiler && match_check(c.cond, c.fail, res) == m)
                continue;
            // the compiler's check of a division a later one makes by a param
            const Value d = zero_test(c.cond);
            const bool div_fail = c.fail.kind == FailKind::Invalid ||
                                  (c.fail.kind == FailKind::Panic && c.fail.panic == PANIC_DIVISION);
            if (!d.nil() && div_fail) {
                Abstract ab(res, *m);
                const Value ad = ab(d);
                if (ad == param(0) || ad == param(1)) {
                    bool found = false;
                    for (usize j = k + 1; j < checks.size() && !found; ++j) {
                        Abstract abj(res, *m);
                        found = divides(ad, abj(checks[j].cond));
                    }
                    if (found)
                        continue;
                }
            }
            return std::nullopt;
        }
        return m;
    }

    // a check fails as every check of the group does
    static bool fails_alike(const Check& c, std::span<const Check> group) noexcept
    {
        for (const Check& g : group)
            if (!alike(c.fail, g.fail))
                return false;
        return true;
    }

    // python _convert: the lines from i on, the checks there made a call
    // where the result is first used. Between the group and that use:
    //  - python's lines past a whole run of checks: lines that can't fail
    //    and don't change what the checks read (transparent) - what they
    //    write is undone when a check fails, the checks see the same values;
    //  - (not python's) the checks of other operations that fail as each of
    //    the group's does, kMaxPassed at most: the group's checks then run
    //    after them, a different order no call can tell (one of them
    //    failing, the call fails the same way: solc >= 0.8's Panic(0x11)
    //    of an add then of a mul, the sum and product used together).
    // (hoisting, not python's: the uses also in an operand of a bitwise AND,
    // OR the text may skip, that operand turned first - hoist)
    std::optional<Values> convert(const Values& lines, usize i, const MemoSet<Value>& evaluated, bool hoisting)
    {
        // the run of checks from i, as far as a group reaches
        std::vector<Check> run;
        usize end = i;
        while (end < lines.size() && run.size() <= kMaxGroup)
            if (const Check* c = check_of(lines[end])) {
                run.push_back(*c);
                ++end;
            } else {
                break;
            }
        // (a run longer than a group: its groups of kMaxGroup checks at most)
        const bool longer = run.size() > kMaxGroup;
        capped_groups += longer;
        // (the most checks first: a library's, then the compiler's of it)
        for (usize e = std::min(end, i + kMaxGroup); e > i; --e) {
            const std::span<const Check> checks(run.data(), e - i);
            usize passed = 0;
            for (usize j = e; j < lines.size(); ++j) {
                poll();
                const Value line = lines[j];
                const Value now = now_of(line);
                if (!now.nil()) {
                    Values cands = values();
                    MemoSet<Value> seen;
                    candidates(now, cands, seen, hoisting);
                    for (const Value res : cands)
                        if (const auto m = of(checks, res)) {
                            if (!hoisting) {
                                if (auto r = call(lines, e, j, checks, res, *m, evaluated))
                                    return r;
                                continue;
                            }
                            // (a use the text evaluates in every run as it is: tried without)
                            const Value h = hoist(now, res);
                            if (h.nil() || h == now)
                                continue;
                            Values alt = values();
                            alt.assign(lines.begin(), lines.end());
                            alt[j] = with_now(line, h);
                            if (auto r = call(alt, e, j, checks, res, *m, evaluated))
                                return r;
                        }
                }
                if (const Check* c = check_of(line)) {
                    if (!fails_alike(*c, checks))
                        break;
                    if (++passed > kMaxPassed) {
                        ++capped_passes;
                        break;
                    }
                    continue;
                }
                if (!passable(line))
                    break;
                // (nor what the data they revert with reads: the call evaluates
                // it where it is - memory past a message the revert copies)
                bool changes = false;
                for (const Check& c : checks)
                    changes = changes || simplify::affects(line, c.cond) ||
                              (c.fail.data.is_expr() && simplify::affects(line, c.fail.data));
                if (changes)
                    break;
            }
        }
        return std::nullopt;
    }

    // (not python's) convert, the uses the text evaluates in every run as
    // they are first. Else, the check at i's result read only by the next
    // check (solidity's checked x * (a - b): a - b's check, then the
    // product's, `x and a - b > max / x`, whose second operand the text may
    // skip, the product distributed where it's used): the next checks made
    // their call first (SafeMath.mul(x, a - b)) and the check at i tried
    // again on the lines they made, its call put where it's now read, the
    // other call's operand (SafeMath.mul(x, SafeMath.sub(a, b))) - only where
    // every check of the calls made first fails as the one at i does
    // (Panic(0x11) all): the calls were made in the other order than their
    // checks ran, and the sites' order (Event's key) tells only the order of
    // failures that differ; the check at i and the next ones are adjacent,
    // no other failure was between them. Else, the uses in an operand of a
    // bitwise AND, OR the text may skip, that operand turned first (hoist).
    std::optional<Values> convert_ahead(const Values& lines, usize i, const MemoSet<Value>& passed, usize depth)
    {
        if (auto rest = convert(lines, i, passed, false))
            return rest;
        const Check* c = check_of(lines[i]);
        const usize k = i + 1;
        const Check* next = c && depth < kMaxAhead && k < lines.size() ? check_of(lines[k]) : nullptr;
        if (next && alike(next->fail, c->fail)) {
            const Failure fail = c->fail;
            const usize made = sites.size();
            if (auto rest = convert_ahead(lines, k, passed, depth + 1)) {
                bool all_alike = true;
                for (usize s = made; s < sites.size(); ++s)
                    for (const Failure& f : sites[s].fails)
                        all_alike = all_alike && alike(f, fail);
                if (all_alike) {
                    Values ahead = values();
                    ahead.assign(lines.begin(), lines.begin() + isize(k));
                    ahead.insert(ahead.end(), rest->begin(), rest->end());
                    if (auto r = convert(ahead, i, passed, false))
                        return r;
                    if (auto r = convert(ahead, i, passed, true))
                        return r;
                }
            }
            sites.erase(sites.begin() + isize(made), sites.end());
        }
        return convert(lines, i, passed, true);
    }

    // python _call: the site recorded (its checks abstracted, proven: the
    // function's result and conditions at a and b are the site's for every
    // value - alg::same_value; what isn't proven keeps its checks), the lines
    // from e on with the call where the result is used
    std::optional<Values> call(const Values& lines, usize e, usize j, std::span<const Check> checks, Value res,
                               const Match& m, const MemoSet<Value>& passed)
    {
        Site s;
        s.op = m.op;
        s.a = m.a;
        s.b = params_of(m.op) == 2 ? m.b : NIL;
        Abstract ab(res, m);
        Concrete back(s.a, s.b);
        const Value result = result_of(m.op);
        if (!alg::same_value(back(result), res))
            return std::nullopt;
        for (const Check& c : checks) {
            const Value cond = ab(c.cond);
            if (!only_params(cond) || !alg::same_value(back(cond), c.cond))
                return std::nullopt;
            s.key.push_back(KeyCheck{cond, c.fail.kind, c.fail.panic, c.fail.reason});
            s.fails.push_back(c.fail);
            s.conds.push_back(c.cond);
        }
        s.shape = shape_of(s.op, s.a, s.b, s.key);
        s.lines.assign(lines.begin() + isize(e - checks.size()), lines.begin() + isize(e));
        mark_exact(s, exact_);
        if (!allowed(s, lines, e - checks.size(), e))
            return std::nullopt;
        const u32 id = u32(sites.size());
        sites.push_back(std::move(s));
        // the call (its site's number until the table is made)
        SmallVec<Value, 3> ops;
        ops.push_back(Value::small(id));
        ops.push_back(m.a);
        if (params_of(m.op) == 2)
            ops.push_back(m.b);
        const Value call = mk(Op::SAFEMATH, ops.span());
        Values out = values();
        out.assign(lines.begin() + isize(e), lines.begin() + isize(j));
        uses(lines, j, res, call, out);
        // the checks run where the call is first evaluated: a run that fails
        // must fail as before (the lines from the passed ones to the use)
        if (!ordered(std::span<const Value>(out.data(), j - e + 1), passed, id)) {
            sites.pop_back();
            return std::nullopt;
        }
        return out;
    }

    // a second pass: what the first said to leave as it is (the site's checks
    // on lines [from, to))
    bool allowed(const Site& s, const Values& lines, usize from, usize to) const
    {
        if (!policy_)
            return true;
        if (policy_->strict && (s.shape == Shape::Same || s.shape == Shape::Vanished) && !s.exact() &&
            !join_of(s, policy_->free))
            return false;
        for (usize k = from; k < to; ++k)
            if (policy_->keep.contains(lines[k]))
                return false;
        return true;
    }


    // ---- the checks left, made calls where they stand (r12) ------------------------------
    //
    // convert puts a call where the result is first used, which it can't
    // always reach: a call or a store the checks read past between the check
    // and the use, the use in a branch, after an `and`, a check that fails
    // another way on the way (the division's of `a * b / c`), the operands
    // written otherwise once an earlier check's call stands in the check
    // (`x != (p - q) * x / SafeMath.sub(p, q) and p != q`). Such a check stayed,
    // its arithmetic written out in it - a product's twice - and again
    // wherever the result is read. It is made its operation's call where it
    // stands, the result in a variable:
    //     if b != a * b / a and a:
    //         revert with Panic(17)
    //     ...                                  _v = SafeMath.mul(a, b)
    //     x = a * b / c                        ...
    //                                          x = _v / c
    // Exact: the call checks at the same place, in the same state, what the
    // line checked (ExactConds: the two conditions hold for the same a and
    // b, the operands' own calls evaluated before as they were), and fails
    // with the same data; past it _v is the word the operation gives there,
    // read only where every path has passed the line (the lines after it in
    // its block, their branches and bodies) and nothing on the way may have
    // changed what the result is made of (lot 7's affects): the word the
    // expression would give there. Only where something reads the result
    // after it: a check whose result nothing reads stays the check it is.
    // (The last check of a block first: the operands of a later operation
    // are then the results of the earlier ones, whole - a difference is no
    // term of the product the algebra distributed over it.)

    // the operation a check is of: its operands as the check has them (the
    // calls standing in them kept), its result as plain arithmetic
    struct Form {
        Arith op = Arith::Add;
        Value a, b;  // b NIL: an increment, a decrement
        Value res;
        bool bare = false;  // a product's, without its a != 0: only where the path says so
    };

    // v with each SafeMath call read as the arithmetic it gives where its
    // checks pass (what it is wherever its value is used), in normal form
    Value arith(Value v)
    {
        if (!v.is_expr())
            return v;
        if (const Value* r = arith_.find(v))
            return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (const Value a : v.args()) {
            const Value p = arith(a);
            changed |= p != a;
            args.push_back(p);
        }
        Value r = v;
        if (v.is(Op::SAFEMATH) && v.size() >= 2) {
            const usize id = usize(v[0].small_val());
            Concrete at(args[1], v.size() > 2 ? args[2] : NIL);
            r = id < sites.size() ? at(result_of(sites[id].op)) : v;
        } else if (changed) {
            r = alg::is_pure(v.op()) ? alg::apply(v.op(), args.span()) : mk_like(v, args.span());
        } else if (alg::is_pure(v.op())) {
            // (lot 9's forms stand in sums, products in the order of the reads they were)
            r = alg::normalize(v);
        }
        arith_.put(v, r);
        return r;
    }
    // the same with the variables that are one word of the run (words_)
    // read as that word: a copy, `_122 = _4`, or a value the code computed
    // once for a check and once for its use - what two expressions are
    // compared by
    Value plain(Value v)
    {
        return words_.empty() ? arith(v) : opened(arith(v));
    }
    Value opened(Value v)
    {
        if (v.is_name(NameKind::TMP)) {
            const auto w = words_.find(v.name_id());
            return w == words_.end() ? v : w->second;
        }
        if (!v.is_expr() || !v.has_flags(F_VAR))
            return v;
        if (const Value* r = plain_.find(v))
            return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (const Value a : v.args()) {
            const Value p = opened(a);
            changed |= p != a;
            args.push_back(p);
        }
        const Value r = !changed ? v : alg::is_pure(v.op()) ? alg::apply(v.op(), args.span()) : mk_like(v, args.span());
        plain_.put(v, r);
        return r;
    }

    // The variables that are the word of an expression wherever they are read:
    // set to it - by one line, or by several to the same one out of any loop -,
    // and no line that may run between it and a read changes what it is made
    // of. So where two lines read `_22`, `_8 * x` and the checks between them
    // `stor5 * x`, they read one word: what plain() compares.
    //
    // Exact: v set at line d (the first of its lines) to e, f = e with the words
    // it reads written in it (each is its own where e reads it). At a read of v
    // at p, v is what f was at d; f evaluated at p is that too where no line
    // run between d and p changes what f reads. The lines run between them are
    // those the text has between them - structured code only goes on, or around
    // a loop -, the whole of a loop that p is in and d isn't. Where d is in a
    // loop, only where each read is past it in the block it is in, or in a block
    // of a later line of it: d is run before the read in the same iteration.
    //
    // Deep: the words read from memory too, and the variables that hold one
    // value for a time. `_209 = mem[_724 + 96]`, then `_211 = mem[_724 + 96]`,
    // the memory written after it: w set at c to f, v at d, past c, to f too,
    // and nothing run between them changes what f is made of - v is w, wherever
    // v is read: neither is set again, in a loop not in the same iteration.
    class Words {
    public:
        // (entry: the lines run before the trace)
        Words(Rewriter& r, Value trace, Value entry, bool deep) : r_(r), deep_(deep)
        {
            for (const Value l : lines_of(entry))
                if (const Value w = simplify::summary(l).var_writes; !w.nil())
                    for (const Value n : w.args())
                        vars_[n.raw()].early = true;
            Sets all;
            ok_ = walk(trace, all);
            peak_ = std::move(all.peak);
        }
        void put(std::unordered_map<u32, Value>& out)
        {
            if (!ok_)
                return;
            for (const u32 id : order_)
                (void)word(id, out);
        }
        // the variables that hold an earlier one's value (deep)
        std::unordered_map<u32, Value> twins;
        // a word is one because it is looked for deep
        bool more = false;

    private:
        static constexpr u32 kMaxLines = 200000;
        static constexpr usize kMaxWriters = 64;  // (deep: those looked at for one word)
        static constexpr u32 kState = simplify::S_STORAGE | simplify::S_TRANSIENT | simplify::S_ACCOUNT;
        // (what no line changes, and what the lines' summaries tell apart)
        static constexpr u32 kKept = kState | simplify::S_CTX | simplify::S_CALLDATA | simplify::S_CALLRES | simplify::S_VARS;

        // a variable, or a call's result: where it is set, and read
        struct Var {
            Value value;
            u32 first = 0, block_end = 0;  // the line of its first SETVAR, that one's block (its number)
            bool one = true;               // SETVARs alone set it, to one expression
            bool loop = false;             // one of them in a loop
            bool early = false;            // read before it is set, or set before the trace
            bool within = true;            // every read past the first SETVAR, in its block or a line's of it
            u32 last = 0;                  // the last read
            std::vector<u32> loops;        // the loops a read is in and the first SETVAR isn't
            std::vector<u32> sets;         // the lines that set it
            std::vector<u32> in;           // the loops around the first (deep)
            u8 state = 0;                  // word(): 1 being asked, 2 no word, 3 a word
        };
        // how many times a path sets each variable: those that get past the
        // lines so far, and any path (one that ends in them too)
        struct Sets {
            std::unordered_map<u64, u32> past, peak;
            void one(u64 v)
            {
                u32 &n = past[v], &p = peak[v];
                p = std::max(p, ++n);
            }
            void then(const Sets& next)
            {
                for (const auto& [id, n] : next.peak) {
                    u32& p = peak[id];
                    const auto it = past.find(id);
                    p = std::max(p, n + (it == past.end() ? 0 : it->second));
                }
                for (const auto& [id, n] : next.past)
                    past[id] += n;
            }
        };

        bool walk(Value trace, Sets& s)
        {
            check_stack();
            const u32 block = u32(blocks_.size());
            blocks_.push_back(0);
            open_.push_back(block);
            for (const Value l : trace.args()) {
                poll();
                if (++at_ > kMaxLines)
                    return false;
                if (!l.is_expr())
                    continue;
                // (what it reads itself, then what it sets)
                for (u32 k = l.is(Op::SETVAR, 2) ? 1 : 0; k < l.size(); ++k)
                    if (!block_at(l, k) && !l.is(Op::WHILE))
                        reads(l[k]);
                if (l.is(Op::SETVAR, 2)) {
                    set(l);
                    s.one(l[0].raw());
                    continue;
                }
                const bool loop = l.is(Op::WHILE) || l.is(Op::LOOP_PATH);
                if (loop) {
                    // (its start values, set before it)
                    if (l.is(Op::WHILE, 4))
                        lists(l[3], s);
                    loops_.push_back(Loop{at_, 0});
                    in_.push_back(u32(loops_.size() - 1));
                    if (l.is(Op::WHILE))
                        reads(l[0]);
                }
                bool blocks = false;
                Sets arms;  // (one of its blocks run: the most of them)
                for (u32 k = 0; k < l.size(); ++k) {
                    if (!block_at(l, k)) {
                        if (!l.is(Op::WHILE) && l[k].is_list())
                            lists(l[k], s);  // (a loop's next values)
                        continue;
                    }
                    blocks = true;
                    Sets a;
                    if (!walk(l[k], a))
                        return false;
                    for (const auto& [id, n] : a.peak)
                        arms.peak[id] = std::max(arms.peak[id], n);
                    if (!simplify::ends(l[k]))
                        for (const auto& [id, n] : a.past)
                            arms.past[id] = std::max(arms.past[id], n);
                }
                if (loop) {
                    loops_[in_.back()].end = at_ + 1;
                    in_.pop_back();
                }
                if (blocks) {
                    s.then(arms);
                    continue;
                }
                const simplify::EffectSummary& e = simplify::summary(l);
                if (e.writes_any & (simplify::S_VARS | simplify::S_CALLRES))
                    return false;
                if (!e.var_writes.nil() && !l.is(Op::CONTINUE))
                    for (const Value n : e.var_writes.args()) {
                        Var& v = vars_[n.raw()];
                        v.one = false;
                        v.loop = v.loop || !in_.empty();
                        v.sets.push_back(at_);
                        s.one(n.raw());
                    }
                if (!e.call_writes.nil())
                    for (const Value id : e.call_writes.args())
                        calls_[id.raw()].push_back(at_);
                if (e.writes & state())
                    writers_.emplace_back(at_, l);
            }
            blocks_[block] = at_ + 1;
            open_.pop_back();
            return true;
        }
        void lists(Value list, Sets& s)
        {
            if (list.is_list())
                for (const Value x : list.args())
                    if (x.is(Op::SETVAR, 2)) {
                        reads(x[1]);
                        Var& v = vars_[x[0].raw()];
                        v.one = false;
                        v.loop = v.loop || !in_.empty();
                        v.sets.push_back(at_);
                        s.one(x[0].raw());
                    }
        }
        void set(Value l)
        {
            Var& v = vars_[l[0].raw()];
            if (v.sets.empty()) {
                v.first = at_;
                v.block_end = open_.back();
                v.value = l[1];
                if (deep_)
                    v.in = in_;
                if (l[0].is_name(NameKind::TMP))
                    order_.push_back(l[0].name_id());
            }
            v.one = v.one && v.value == l[1];
            v.loop = v.loop || !in_.empty();
            v.sets.push_back(at_);
        }
        void reads(Value e)
        {
            if (e.is_name()) {
                read(vars_[e.raw()]);
                return;
            }
            if ((!e.is_expr() && !e.is_list()) || !e.has_flags(F_VAR))
                return;
            check_stack();
            for (u32 k = e.is(Op::SETVAR, 2) ? 1 : 0; k < e.size(); ++k)
                if (!block_at(e, k))
                    reads(e[k]);
        }
        void read(Var& v)
        {
            if (v.sets.empty()) {
                v.early = true;
                return;
            }
            v.last = at_;
            v.within = v.within && std::find(open_.begin(), open_.end(), v.block_end) != open_.end();
            for (const u32 k : in_)
                if (loops_[k].start > v.first) {
                    if (v.loops.empty() || v.loops.back() != k)
                        v.loops.push_back(k);
                    break;
                }
        }

        bool word(u32 id, std::unordered_map<u32, Value>& out)
        {
            const auto it = vars_.find(Value::name(NameKind::TMP, id).raw());
            if (it == vars_.end())
                return false;
            Var& v = it->second;
            if (v.state)
                return v.state == 3;
            v.state = 2;
            if (!v.one || v.early || v.value.nil() || (v.loop && (v.sets.size() != 1 || !v.within)))
                return false;
            v.state = 1;
            check_stack();
            v.state = made(v, id, out) ? 3 : 2;
            return v.state == 3;
        }
        bool made(const Var& v, u32 id, std::unordered_map<u32, Value>& out)
        {
            const u32 kept = kKept | state();
            const simplify::EffectSummary& e = simplify::summary(v.value);
            if ((e.reads & ~kept) || (e.reads_any & (simplify::S_CALLRES | simplify::S_VARS)))
                return false;
            if (!e.var_reads.nil())
                for (const Value n : e.var_reads.args())
                    if (n.is_name(NameKind::TMP))
                        (void)word(n.name_id(), out);
            const Value f = r_.opened(r_.arith(v.value));
            const simplify::EffectSummary& s = simplify::summary(f);
            if ((s.reads & ~kept) || (s.reads_any & (simplify::S_CALLRES | simplify::S_VARS)))
                return false;
            if (deep_ && (s.reads & state())) {
                const Value w = twin(v, f, s);
                same_[f.raw()].push_back(id);
                if (!w.nil()) {
                    const auto its = out.find(w.name_id());
                    twins.emplace(id, w);
                    out[id] = its == out.end() ? w : its->second;
                    more = true;
                    return true;
                }
            }
            // the lines that may run from the first to the last
            u32 last = v.last;
            for (const u32 k : v.loops)
                last = std::max(last, loops_[k].end);
            const auto between = [&](const std::vector<u32>& at) {
                const auto k = std::upper_bound(at.begin(), at.end(), v.first);
                return k != at.end() && *k < last;
            };
            if (!s.call_reads.nil())
                for (const Value c : s.call_reads.args())
                    if (const auto at = calls_.find(c.raw()); at != calls_.end() && between(at->second))
                        return false;
            if (!s.var_reads.nil())
                for (const Value n : s.var_reads.args()) {
                    if (n.is_name(NameKind::PARAM))
                        continue;
                    if (!n.is_name(NameKind::TMP) && !n.is_name(NameKind::LOOP))
                        return false;
                    const auto at = vars_.find(n.raw());
                    if (at == vars_.end() || !between(at->second.sets))
                        continue;
                    // (set by one line of each path, before v's then)
                    const auto most = peak_.find(n.raw());
                    if (v.loop || at->second.loop || at->second.early || most == peak_.end() || most->second != 1)
                        return false;
                }
            if ((s.reads & state()) && !kept_between(f, v.first, last))
                return false;
            more = more || (deep_ && (s.reads & simplify::S_MEM));
            out[id] = f;
            return true;
        }
        u32 state() const noexcept { return deep_ ? kState | simplify::S_MEM : kState; }
        // no line past `from` and before `to` changes the state f reads
        bool kept_between(Value f, u32 from, u32 to) const
        {
            auto k = std::upper_bound(writers_.begin(), writers_.end(), from, [](u32 a, const auto& w) { return a < w.first; });
            for (usize n = 0; k != writers_.end() && k->first < to; ++k)
                if ((deep_ && ++n > kMaxWriters) || simplify::affects(k->second, f))
                    return false;
            return true;
        }
        // the variable set before v is to the word f (s: what it reads) that is
        // still f where v is set to it, NIL for none
        Value twin(const Var& v, Value f, const simplify::EffectSummary& s) const
        {
            const auto it = same_.find(f.raw());
            if (it == same_.end())
                return NIL;
            usize tries = 4;
            for (usize k = it->second.size(); k-- > 0 && tries; --tries) {
                const Value name = Value::name(NameKind::TMP, it->second[k]);
                const Var& w = vars_.at(name.raw());
                // (w's in a loop: in this iteration of it)
                if (w.sets.back() >= v.first || (w.loop && v.first >= blocks_[w.block_end]))
                    continue;
                u32 to = v.sets.back();
                for (const u32 l : v.in)
                    if (loops_[l].start > w.first)
                        to = std::max(to, loops_[l].end);
                const auto between = [&](const std::vector<u32>& at) {
                    const auto n = std::upper_bound(at.begin(), at.end(), w.first);
                    return n != at.end() && *n < to;
                };
                const auto changed = [&](Value reads, const auto& sets) {
                    return !reads.nil() && std::any_of(reads.begin(), reads.end(), [&](Value n) {
                        const auto at = sets.find(n.raw());
                        return at != sets.end() && between(sets_of(at->second));
                    });
                };
                if (!changed(s.call_reads, calls_) && !changed(s.var_reads, vars_) && kept_between(f, w.first, to))
                    return name;
            }
            return NIL;
        }
        static const std::vector<u32>& sets_of(const std::vector<u32>& at) noexcept { return at; }
        static const std::vector<u32>& sets_of(const Var& v) noexcept { return v.sets; }

        struct Loop {
            u32 start = 0, end = 0;
        };
        Rewriter& r_;
        std::unordered_map<u64, Var> vars_;
        std::unordered_map<u64, u32> peak_;
        std::unordered_map<u64, std::vector<u32>> calls_;  // (a call -> the lines that make it)
        std::vector<std::pair<u32, Value>> writers_;       // the lines that may change the state
        std::vector<u32> blocks_, open_;                   // each block's end; those around the line
        std::vector<Loop> loops_;
        std::vector<u32> in_;     // the loops around the line, outermost first
        std::vector<u32> order_;  // the variables, as they are first set
        std::unordered_map<u64, std::vector<u32>> same_;  // (deep: a word -> the variables set to it so far)
        u32 at_ = 0;              // the line, counted from 1
        bool ok_ = false, deep_ = false;
    };

    // The display gives one name to a word it reads at several places, whatever
    // else had it between: `_6 = stor218` before a store and after it. Each
    // value of a name - the reads that see one set of the lines that set it -
    // is given a name of its own here (split), for the words above and the
    // reads of a check's variables to be told apart, and its first name back
    // at the end (join).
    //
    // Exact: a read sees the set of the last line that ran of those setting
    // the name; the lines a read may see are of one value, the values apart:
    // where the paths of an if meet, a name set on both is both's once it is
    // read; at the head of a loop a name it sets has the value from before the
    // loop or from the end of an iteration (each CONTINUE's), past the loop
    // the head's or a BREAK's, once it is read there - a name each iteration
    // sets before it reads it is one value of the iteration. And back: no line
    // in between reads an operand past another set of its name (set_before:
    // `origin`), a call stands where its check read its.
    class Apart {
    public:
        Apart(Value trace, Value entry, u32 from) : next_(from)
        {
            MemoSet<Value> seen;
            count(trace);
            for (const Value l : lines_of(entry))
                names_in(l, seen);
            std::erase_if(sets_, [&](const auto& p) { return p.second < 2 || fixed_.contains(p.first); });
        }
        Value split(Value trace)
        {
            if (sets_.empty())
                return trace;
            (void)walk(trace);
            write_ = true;
            defs_ = 0;
            env_.clear();
            log_.clear();
            return walk(trace);
        }
        Value join(Value v)
        {
            if (origin_.empty())
                return v;
            if (v.is_name()) {
                const auto it = origin_.find(v.raw());
                return it == origin_.end() ? v : it->second;
            }
            if ((!v.is_expr() && !v.is_list()) || !v.has_flags(F_VAR))
                return v;
            if (const Value* r = back_.find(v))
                return *r;
            check_stack();
            const Value r = with(v, [&](Value a) { return join(a); });
            back_.put(v, r);
            return r;
        }
        // the name x is of
        Value origin(Value x) const
        {
            const auto it = origin_.find(x.raw());
            return it == origin_.end() ? x : it->second;
        }

    private:
        // v with each operand through f
        template <class F>
        static Value with(Value v, F&& f)
        {
            SmallVec<Value, 8> ops;
            bool changed = false;
            for (const Value a : v.args()) {
                const Value b = f(a);
                changed |= b != a;
                ops.push_back(b);
            }
            if (!changed)
                return v;
            const Value r = v.is_expr() && alg::is_pure(v.op()) ? alg::apply(v.op(), ops.span()) : mk_like(v, ops.span());
            cx().pcs.inherit(r, v);
            return r;
        }
        void names_in(Value v, MemoSet<Value>& seen)
        {
            if (v.is_name()) {
                fixed_.insert(v.raw());
                return;
            }
            if ((!v.is_expr() && !v.is_list()) || !seen.add(v))
                return;
            check_stack();
            for (const Value a : v.args())
                names_in(a, seen);
        }
        // the SETVARs of each name; those another line sets too are left as they are
        void count(Value trace)
        {
            check_stack();
            for (const Value l : trace.args()) {
                poll();
                if (!l.is_expr())
                    continue;
                if (l.is(Op::SETVAR, 2)) {
                    if (l[0].is_name(NameKind::TMP))
                        ++sets_[l[0].raw()];
                    continue;
                }
                bool blocks = false;
                for (u32 k = 0; k < l.size(); ++k)
                    if (block_at(l, k)) {
                        blocks = true;
                        count(l[k]);
                    } else if (const Value list = l[k]; list.is_list()) {
                        for (const Value x : list.args())
                            if (x.is(Op::SETVAR, 2))
                                fixed_.insert(x[0].raw());
                    }
                if (!blocks)
                    if (const Value w = simplify::summary(l).var_writes; !w.nil())
                        for (const Value n : w.args())
                            fixed_.insert(n.raw());
            }
        }
        bool apart(Value x) const { return x.is_name(NameKind::TMP) && sets_.contains(x.raw()); }

        // ---- the values: a set each, those a read may see one ----
        u32 made(std::initializer_list<u32> from = {})
        {
            const u32 d = defs_++;
            if (!write_) {
                of_.push_back(d);
                from_.emplace_back();
                seen_.push_back(0);
                for (const u32 a : from)
                    source(d, a);
            }
            return d;
        }
        u32 find(u32 d)
        {
            while (of_[d] != d)
                d = of_[d] = of_[of_[d]];
            return d;
        }
        // where d is the name's value, it may be the one a is
        void source(u32 d, u32 a)
        {
            if (write_ || a == kNone)
                return;
            if (!seen_[d]) {
                from_[d].push_back(a);
                return;
            }
            of_[find(a)] = find(d);
            see(a);
        }
        // a read sees d: one value with those it may be
        void see(u32 d)
        {
            std::vector<u32> todo{d};
            while (!todo.empty()) {
                const u32 x = todo.back();
                todo.pop_back();
                if (std::exchange(seen_[x], 1))
                    continue;
                for (const u32 a : std::exchange(from_[x], {})) {
                    of_[find(a)] = find(x);
                    todo.push_back(a);
                }
            }
        }
        Value name_of(Value x, u32 d)
        {
            const u64 k = u64(find(d));
            if (const auto it = names_.find(k); it != names_.end())
                return it->second;
            Value n = x;
            if (!first_.insert(x.raw()).second) {
                n = Value::name(NameKind::TMP, next_++);
                origin_.emplace(n.raw(), x);
            }
            names_.emplace(k, n);
            return n;
        }
        void put(Value x, u32 d)
        {
            const auto [it, fresh] = env_.try_emplace(x.raw(), d);
            log_.push_back(Change{x, fresh ? kNone : it->second});
            it->second = d;
        }
        Value read(Value v)
        {
            if (v.is_name()) {
                if (!apart(v))
                    return v;
                const auto it = env_.find(v.raw());
                if (it == env_.end() || it->second == kNone)
                    return v;
                if (!write_) {
                    see(it->second);
                    return v;
                }
                return name_of(v, it->second);
            }
            if ((!v.is_expr() && !v.is_list()) || !v.has_flags(F_VAR))
                return v;
            check_stack();
            const Value r = with(v, [&](Value a) { return read(a); });
            if (r != v)
                back_.put(r, v);
            return r;
        }

        // the names set in t, each once
        void sets_in(Value t, std::vector<Value>& out, std::unordered_set<u64>& seen)
        {
            check_stack();
            for (const Value l : t.args()) {
                if (l.is(Op::SETVAR, 2) && apart(l[0]) && seen.insert(l[0].raw()).second)
                    out.push_back(l[0]);
                if (l.is_expr())
                    for (u32 k = 0; k < l.size(); ++k)
                        if (block_at(l, k))
                            sets_in(l[k], out, seen);
            }
        }
        Value walk(Value trace)
        {
            check_stack();
            Values out = values();
            bool changed = false;
            for (const Value l : trace.args()) {
                poll();
                const Value n = l.is_expr() ? line(l) : l;
                changed |= n != l;
                out.push_back(n);
            }
            return changed ? mk_trace(std::span<const Value>(out.data(), out.size())) : trace;
        }
        Value line(Value l)
        {
            if (l.is(Op::SETVAR, 2)) {
                const Value e = read(l[1]);
                Value x = l[0];
                if (apart(x)) {
                    const auto held = pinned_.find(x.raw());
                    const u32 d = held != pinned_.end() ? held->second : made();
                    put(x, d);
                    if (write_)
                        x = name_of(x, d);
                }
                if (x == l[0] && e == l[1])
                    return l;
                const Value r = mk(Op::SETVAR, x, e);
                cx().pcs.inherit(r, l);
                return r;
            }
            bool blocks = false;
            for (u32 k = 0; k < l.size(); ++k)
                blocks = blocks || block_at(l, k);
            if (!blocks) {
                if (l.is(Op::CONTINUE) || l.is(Op::BREAK))
                    leaves(l);
                return read(l);
            }
            if (l.is(Op::WHILE, 4))
                return loop(l);
            SmallVec<Value, 8> ops;
            const auto rebuilt = [&] {
                if (std::equal(ops.begin(), ops.end(), l.begin(), l.end()))
                    return l;
                const Value r = mk_like(l, ops.span());
                cx().pcs.inherit(r, l);
                return r;
            };
            if (!l.is(Op::IF, 3) && !l.is(Op::MERGED_IF, 3)) {
                // (another line of blocks: one value of each name it sets, before it and after)
                std::vector<Value> in;
                std::unordered_set<u64> seen;
                for (u32 k = 0; k < l.size(); ++k)
                    if (block_at(l, k))
                        sets_in(l[k], in, seen);
                std::vector<Value> mine;
                for (const Value x : in) {
                    const auto it = env_.find(x.raw());
                    const u32 was = it == env_.end() ? kNone : it->second;
                    if (pinned_.contains(x.raw()))
                        continue;
                    const u32 d = made({was});
                    if (!write_)
                        see(d);
                    pinned_.emplace(x.raw(), d);
                    mine.push_back(x);
                    put(x, d);
                }
                for (u32 k = 0; k < l.size(); ++k)
                    ops.push_back(block_at(l, k) ? walk(l[k]) : read(l[k]));
                for (const Value x : mine) {
                    put(x, pinned_.at(x.raw()));
                    pinned_.erase(x.raw());
                }
                return rebuilt();
            }
            ops.push_back(read(l[0]));
            std::vector<std::pair<Value, u32>> ends[2];  // what each arm set last
            bool past[2];
            for (const u32 k : {1u, 2u}) {
                const usize mark = log_.size();
                ops.push_back(walk(l[k]));
                past[k - 1] = !simplify::ends(l[k]);
                std::unordered_set<u64> seen;
                for (usize c = mark; c < log_.size(); ++c)
                    if (seen.insert(log_[c].name.raw()).second)
                        ends[k - 1].emplace_back(log_[c].name, env_.at(log_[c].name.raw()));
                while (log_.size() > mark) {
                    env_[log_.back().name.raw()] = log_.back().was;
                    log_.pop_back();
                }
            }
            if (past[0] != past[1]) {
                for (const auto& [x, d] : ends[past[0] ? 0 : 1])
                    put(x, d);
                return rebuilt();
            }
            if (!past[0])
                return rebuilt();
            std::unordered_map<u64, u32> other;
            for (const auto& [x, d] : ends[1])
                other.emplace(x.raw(), d);
            const auto at = [&](Value x) {
                const auto it = env_.find(x.raw());
                return it == env_.end() ? kNone : it->second;
            };
            const auto meet = [&](Value x, u32 a, u32 b) { put(x, a == b || b == kNone ? a : a == kNone ? b : made({a, b})); };
            for (const auto& [x, a] : ends[0]) {
                const auto it = other.find(x.raw());
                meet(x, a, it == other.end() ? at(x) : it->second);
                if (it != other.end())
                    it->second = kSeen;
            }
            for (const auto& [x, b] : ends[1])
                if (other.at(x.raw()) != kSeen)
                    meet(x, at(x), b);
            return rebuilt();
        }

        // ---- a loop: WHILE(cond, body, id, starts) ----
        struct Around {
            Value id;
            std::vector<Value> names;       // those its body sets
            std::vector<u32> head, past;    // their values at its head, past it
        };
        Value loop(Value l)
        {
            const Value starts = read(l[3]);  // (before the first iteration)
            Around a;
            a.id = l[2];
            std::unordered_set<u64> seen;
            sets_in(l[1], a.names, seen);
            for (const Value x : a.names) {
                const auto it = env_.find(x.raw());
                a.head.push_back(made({it == env_.end() ? kNone : it->second}));
                a.past.push_back(made({a.head.back()}));
            }
            for (usize k = 0; k < a.names.size(); ++k)
                put(a.names[k], a.head[k]);
            const Value cond = read(l[0]);
            around_.push_back(&a);
            const Value body = walk(l[1]);
            around_.pop_back();
            if (!simplify::ends(l[1]))
                for (usize k = 0; k < a.names.size(); ++k) {
                    const u32 end = env_.at(a.names[k].raw());
                    source(a.head[k], end);
                    source(a.past[k], end);
                }
            for (usize k = 0; k < a.names.size(); ++k)
                put(a.names[k], a.past[k]);
            if (cond == l[0] && body == l[1] && starts == l[3])
                return l;
            const Value r = mk_like(l, std::array{cond, body, l[2], starts});
            cx().pcs.inherit(r, l);
            return r;
        }
        // a CONTINUE to the head of its loop, a BREAK past it: the values there
        void leaves(Value l)
        {
            for (usize k = around_.size(); k-- > 0;) {
                const Around& a = *around_[k];
                if (a.id != l[0])
                    continue;
                for (usize n = 0; n < a.names.size(); ++n)
                    source(l.is(Op::CONTINUE) ? a.head[n] : a.past[n], env_.at(a.names[n].raw()));
                return;
            }
        }

        static constexpr u32 kNone = ~u32(0), kSeen = kNone - 1;
        struct Change {
            Value name;
            u32 was;
        };
        std::unordered_map<u64, u32> sets_;  // (a name apart -> its SETVARs)
        std::unordered_set<u64> fixed_, first_;
        bool write_ = false;
        u32 defs_ = 0, next_;
        std::vector<u32> of_;                     // the values: a union of sets
        std::vector<SmallVec<u32, 2>> from_;      // what a value may be another's, until it is read
        std::vector<u8> seen_;                    // (a read sees it)
        std::vector<Around*> around_;             // the loops around the line
        std::unordered_map<u64, u32> env_;        // a name -> its set here
        std::vector<Change> log_;
        std::unordered_map<u64, u32> pinned_;     // in another line of blocks: the names it sets
        std::unordered_map<u64, Value> names_, origin_;
        Memo<Value, Value> back_;
    };

    // v is a word shifted right, all of its bits
    static bool shifts_right(Value v)
    {
        return v.is(Op::MASK_SHL, 4) && v[0].is_small() && v[1].is_small() && v[2].is_small() && v[1].small_val() > 0 &&
               v[2].small_val() == -v[1].small_val() && v[0].small_val() + v[1].small_val() == 256;
    }

    // v is the low bits of a word, not all of them
    static bool low_bits(Value v)
    {
        return v.is(Op::MASK_SHL, 4) && v[0].is_small() && v[0].small_val() > 0 && v[0].small_val() < 256 && v[1] == Value::small(0) && v[2] == Value::small(0);
    }

    // t is nonzero exactly where a (plain) is
    static bool nonzero_test(Value t, Value a)
    {
        // (a field in its place, `field << 66`: no bit of it moved out)
        const auto bare = [](Value x) {
            if (x.is(Op::BOOL, 1))
                x = x[0];
            if (x.is(Op::MUL, 2) && power_of_two(x[0]) && alg::word_bits(x[1]) + EvmInt(x[0]).word().bit_length() <= 257)
                x = x[1];
            return x;
        };
        if (bare(t) == bare(a))
            return true;
        const Value zt = simplify::simplify_exp(alg::iszero(t));
        if (alg::same_value(zt, simplify::simplify_exp(alg::iszero(a))))
            return true;
        // (the bits of a word from n on, `x >> 128`, or its first bytes in
        // memory, tested by the rest: `x == uint128(x)`)
        Value x;
        i64 n = 0;
        if (shifts_right(a)) {
            x = a[3];
            n = a[1].small_val();
        } else if (a.is(Op::MEM, 1) && a[0].is(Op::RANGE, 2) && a[0][1].is_small() && a[0][1].small_val() > 0 && a[0][1].small_val() < 32) {
            x = mk(Op::MEM, mk(Op::RANGE, a[0][0], Value::small(32)));
            n = 256 - 8 * a[0][1].small_val();
        }
        return !x.nil() && alg::same_value(zt, simplify::simplify_exp(alg::cmp(Op::EQ, x, alg::mask(Value::small(n), Value::small(0), Value::small(0), x))));
    }

    // what is added to x, b: no term of b takes from x's (sign 1: x + b, as
    // someone adding writes it), or b taken away: none of b's terms is in x
    // (sign -1: x - b)
    static bool written_apart(Value x, Value b, int sign)
    {
        const alg::Linear lx = alg::linear(x), lb = alg::linear(b);
        const auto apart = [&](const EvmInt& p, const EvmInt& q) { return p.sign() * q.sign() * sign >= 0; };
        if (!apart(lx.constant_int(), lb.constant_int()))
            return false;
        for (usize i = 0; i < lb.terms.size(); ++i)
            if (!apart(EvmInt(lx.coeff_of(lb.terms[i].term)), lb.coeff_int(i)))
                return false;
        return true;
    }
    // v reads as something added: no term of it taken away
    static bool positive(Value v)
    {
        const alg::Linear l = alg::linear(v);
        if (l.constant_int().sign() < 0)
            return false;
        for (usize i = 0; i < l.terms.size(); ++i)
            if (l.coeff_int(i).sign() < 0)
                return false;
        return !l.terms.empty() || l.constant_int().sign() > 0;
    }

    // b (plain), x - y, with the variables that stand in them
    Value as_written(Value x, Value y, Value b)
    {
        const Value w = alg::sub(arith(x), arith(y));
        return w != b && plain(w) == b && (positive(w) || !positive(b)) ? w : b;
    }
    // b (plain; as_written: w), what the sum v adds (sign 1) or takes away
    // (-1), as v has it: the calls standing in those terms kept
    Value standing(Value v, Value w, Value b, int sign)
    {
        if (!contains_safemath(v))
            return w;
        const auto terms = [](Value e) {
            const alg::Linear l = alg::linear(e);
            return l.terms.size() + (l.constant_int().sign() != 0);
        };
        const Value one[] = {v};
        SmallVec<Value, 8> in;
        Value rest = b;
        for (const Value t : v.is(Op::ADD) ? v.args() : std::span<const Value>(one)) {
            const Value u = sign > 0 ? t : alg::neg(t), less = alg::sub(rest, plain(u));
            if (terms(less) < terms(rest)) {
                in.push_back(u);
                rest = less;
            }
        }
        if (in.empty() || rest != Value::small(0))
            return w;
        const Value r = alg::add(in.span());
        return plain(r) == b ? r : w;
    }

    // what the sum v adds (sign 1) or takes away (-1), its terms in the order
    // v has them: `a - b`, as the lines around write it
    static Value in_order(Value w, Value v, int sign)
    {
        if (!w.is(Op::ADD) || !v.is(Op::ADD))
            return w;
        std::vector<std::pair<isize, Value>> ts;
        for (const Value t : w.args())
            ts.emplace_back(t.is_int() ? -1 : std::find(v.begin(), v.end(), sign > 0 ? t : alg::neg(t)) - v.begin(), t);
        std::stable_sort(ts.begin(), ts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        SmallVec<Value, 8> ops;
        for (const auto& [at, t] : ts)
            ops.push_back(t);
        return mk(Op::ADD, ops.span());
    }

    // the operations cond (a check's condition, or one of the parts of its
    // or) may be of, the likelier first
    void forms_of(Value cond, const Failure& fail, SmallVec<Form, 4>& out)
    {
        const Value minus1 = Value::small(-1);
        // a product: b != a * b / a, or b > (2^256 - 1) / a, where a isn't 0
        const auto product = [&](Value t, Value nz) {
            const auto found = [&](Value a, Value b, Value res) {
                const Value pa = plain(a);
                if (!nz.nil() && !nonzero_test(plain(nz), pa))
                    return false;
                out.push_back(Form{Arith::Mul, a, b, res, nz.nil() && !(alg::range(pa).lo.sign() > 0)});
                return true;
            };
            if (t.is(Op::ISZERO, 1) && t[0].is(Op::EQ, 2)) {
                for (int side = 0; side < 2; ++side) {
                    const Value q = t[0][side], b = t[0][1 - side];
                    // (2^k * b divided back, as the algebra writes it: the low 256 - k
                    // bits of b, which are b exactly where 2^k * b is a word)
                    if (fails_overflow(fail) && low_bits(q)) {
                        const Value pb = plain(b), a = EvmInt::pow2(u64(256 - q[0].small_val())).value();
                        if (alg::same_value(plain(q), alg::mask(q[0], q[1], q[2], pb)) && found(a, b, alg::mul(a, pb)))
                            return true;
                        continue;
                    }
                    // (by 2^k: a shift - a field's width where it fails otherwise)
                    const bool shift = fails_overflow(fail) && shifts_right(q);
                    if (!q.is(Op::DIV, 2) && !shift)
                        continue;
                    const Value a = shift ? EvmInt::pow2(u64(q[1].small_val())).value() : q[1], res = plain(q[shift ? 3 : 0]);
                    if (alg::same_value(alg::mul(plain(a), plain(b)), res) && found(a, b, res))
                        return true;
                }
            }
            Value b, most;
            if (t.is(Op::GT, 2)) {
                b = t[0];
                most = t[1];
            } else if (t.is(Op::LT, 2)) {
                b = t[1];
                most = t[0];
            }
            if (!b.nil() && !nz.nil() && most.is(Op::DIV, 2) && most[0].is_int() && EvmInt(most[0]).word() == word_max())
                return found(most[1], b, alg::mul(plain(most[1]), plain(b)));
            return false;
        };
        if (cond.is(Op::AND, 2)) {
            // (both parts truth values: the bits of a word a and of a test
            // are 1 where the test holds and a is odd, not where a isn't 0)
            if (alg::is_bool(cond[0]) && alg::is_bool(cond[1]) && !product(cond[0], cond[1]))
                (void)product(cond[1], cond[0]);
            return;
        }
        if (product(cond, NIL))
            return;
        // a sum, a difference: x > y
        Value x, y;
        if (cond.is(Op::GT, 2)) {
            x = cond[0];
            y = cond[1];
        } else if (cond.is(Op::LT, 2)) {
            x = cond[1];
            y = cond[0];
        }
        const bool panics = fails_overflow(fail);
        if (x.nil()) {
            if (!panics)
                return;
            if (const Value z = zero_test(cond); !z.nil())
                out.push_back(Form{Arith::Dec, z, NIL, alg::add(minus1, plain(z))});
            else if (cond.is(Op::EQ, 2))
                for (int side = 0; side < 2; ++side)
                    if (cond[side].is_int() && EvmInt(cond[side]).word() == word_max())
                        out.push_back(Form{Arith::Inc, cond[1 - side], NIL, alg::add(Value::small(1), plain(cond[1 - side]))});
            return;
        }
        const Value px = plain(x), py = plain(y);
        const auto arithmetic = [](Value v) { return v.is(Op::ADD) || v.is(Op::MUL); };
        const auto form = [&](Arith op, Value a, Value b, Value res) {
            if (arithmetic(res))
                out.push_back(Form{op, a, b, res});
        };
        if (y.is(Op::NOT, 1)) {  // x > ~b
            form(Arith::Add, x, y[0], alg::add(px, plain(y[0])));
            return;
        }
        if (py.is_int()) {
            // x > c: c = ~k (k added), or (2^256 - 1) / k rounded down, for
            // one k (below 2^127 no two have the same quotient)
            const EvmInt c = EvmInt(py).word();
            if (c.bit_length() == 256)
                form(Arith::Add, x, (word_max() - c).value(), alg::add(px, (word_max() - c).value()));
            else if (panics && c.bit_length() > 129) {
                const EvmInt k = floordiv(word_max(), c);
                if (floordiv(word_max(), k) == c)
                    form(Arith::Mul, k.value(), x, alg::mul(k.value(), px));
            }
        } else if (const Value b = alg::sub(minus1, py); positive(b)) {  // x > -b - 1
            form(Arith::Add, x, as_written(minus1, y, b), alg::add(px, b));
            return;
        }
        // x > x + b: the sum; y - b > y: the difference
        const Value b = alg::sub(py, px);
        if (positive(b)) {
            const bool adds = written_apart(px, b, 1), subs = written_apart(py, b, -1);
            const Value w = as_written(y, x, b);
            if (subs || !adds)
                form(Arith::Sub, y, in_order(standing(x, w, b, -1), x, -1), px);
            if (adds || !subs)
                form(Arith::Add, x, in_order(standing(y, w, b, 1), y, 1), py);
            return;
        }
        // x > y: y - x (a compiler's: a require's says more than that the
        // difference is one). Where the difference b is one of two words itself
        // (`amount - fee`), it may be what is taken from y, x their difference,
        // or what is added to x, y their sum: b = y - x mod 2^256 is past y
        // exactly where x is, and the integer x + b is y + 2^256 there, y
        // elsewhere - one check of three operations. So where x has y's terms
        // and b's taken away, y has x's and b's, and stands written out: a
        // variable, a call is an operand.
        if (!panics)
            return;
        const auto written_out = [](Value v) { return !v.is_name() && !v.is(Op::SAFEMATH); };
        if (!b.is_int()) {
            const Value w = as_written(y, x, b);
            if (written_out(x) && written_apart(py, b, -1))
                form(Arith::Sub, y, in_order(standing(x, w, b, -1), x, -1), px);
            else if (written_out(y) && written_apart(px, b, 1))
                form(Arith::Add, x, in_order(standing(y, w, b, 1), y, 1), py);
        }
        form(Arith::Sub, y, x, b);
    }

    // The reads of a result past its check: res (plain) as name, where every
    // SafeMath call standing in the read has been evaluated - it is one the
    // check's line evaluates (calls), or checks the operation the line checks
    // (raw: res with the variables standing in it as they are - what is left
    // to compare by once a line changed what those words are made of)
    struct Read {
        Value res, raw, name;
        Arith op = Arith::Add;
        const Failure* fail = nullptr;
        SmallVec<Value, 4> calls;
    };
    // what the result is by, past the lines since the check: open, res -
    // nothing changed what it is made of; raw, r.raw; also, res with a word of
    // it read by the variable a line set to it before another changed it
    // (`_105 = stor5`, a call, then `a * _105`); gone: the calls of r.calls
    // whose operands were changed since (a bit each), another word by now
    struct Stands {
        bool open = true, raw = true;
        SmallVec<Value, 2> also;
        u32 gone = 0;
        bool any() const noexcept { return open || raw || !also.empty(); }
        bool operator==(const Stands& o) const
        {
            return open == o.open && raw == o.raw && gone == o.gone && also.size() == o.also.size() &&
                   std::equal(also.begin(), also.end(), o.also.begin());
        }
        // both ways to a line
        void meet(const Stands& o)
        {
            open = open && o.open;
            raw = raw && o.raw;
            gone |= o.gone;
            SmallVec<Value, 2> both;
            for (const Value v : also)
                if (std::find(o.also.begin(), o.also.end(), v) != o.also.end())
                    both.push_back(v);
            also = both;
        }
    };
    static Stands past(Value l, const Read& r, const Stands& s)
    {
        if (l.is(Op::LABEL))
            return none();  // (the lines after it run again, past what they change)
        Stands n;
        n.gone = s.gone;
        for (usize k = 0; k < r.calls.size() && k < 32; ++k)
            if (simplify::affects(l, r.calls[k]))
                n.gone |= u32(1) << k;
        n.open = s.open && !simplify::affects(l, r.res);
        n.raw = s.raw && !simplify::affects(l, r.raw);
        for (const Value v : s.also)
            if (!simplify::affects(l, v))
                n.also.push_back(v);
        return n;
    }
    struct Found {
        u32 n = 0;                  // the reads found
        usize budget = kMaxReach;   // the lines still looked at
        Stands by;                  // what the result is by
        bool word = true;           // each read found was where res still stood
        Memo<Value, Value> memo;    // named()'s, for this by
        SmallVec<Value, 4> others;  // the calls in a read left as it is, that the check's line doesn't evaluate
        void turn(const Stands& s)
        {
            if (!(s == by)) {
                by = s;
                memo = {};
            }
        }
        void found()
        {
            ++n;
            word = word && by.open;
        }
    };
    Value raw_of(Arith op, Value a, Value b)
    {
        Concrete at(arith(a), b.nil() ? NIL : arith(b));
        return at(result_of(op));
    }
    // the word the read v gives, to compare with r's
    bool is_result(Value v, const Read& r, const Stands& by)
    {
        if ((by.open && plain(v) == r.res) || (by.raw && arith(v) == r.raw))
            return true;
        return !by.also.empty() && std::find(by.also.begin(), by.also.end(), plain(v)) != by.also.end();
    }
    void calls_in(Value v, SmallVec<Value, 4>& out)
    {
        check_stack();
        if (!contains_safemath(v))
            return;
        for (const Value c : v.children())
            calls_in(c, out);
        if (v.is(Op::SAFEMATH) && std::find(out.begin(), out.end(), v) == out.end())
            out.push_back(v);
    }
    bool may_be_result(Value v) const noexcept
    {
        // (a variable the code computed the operation in before it checked it)
        if (v.is_name(NameKind::TMP))
            return words_.contains(v.name_id());
        switch (v.is_expr() ? v.op() : Op::STOP) {
            case Op::ADD:
            case Op::MUL:
            case Op::DIV:
            case Op::MOD:
            case Op::SAFEMATH:
                return true;
            case Op::MASK_SHL:
                // (2 * (n % 128): the field moved up)
                return v.size() == 4 && v[2].is_small() && v[2].small_val() > 0;
            default:
                return false;
        }
    }
    bool reads_result(Value v, const Read& r, Found& f)
    {
        const Stands& by = f.by;
        if (!may_be_result(v) || !is_result(v, r, by))
            return false;
        SmallVec<Value, 4> in;
        calls_in(v, in);
        bool all = true;
        for (const Value k : in) {
            if (const usize at = usize(std::find(r.calls.begin(), r.calls.end(), k) - r.calls.begin()); at < r.calls.size()) {
                if (at >= 32 || by.gone >> at & 1)
                    return false;
                continue;
            }
            const usize id = usize(k[0].small_val());
            if (k == v && id < sites.size() && sites[id].op == r.op && sites[id].exact() && fails_as(sites[id].fails, *r.fail))
                continue;
            all = false;
            if (f.others.size() < 4 && std::find(f.others.begin(), f.others.end(), k) == f.others.end())
                f.others.push_back(k);
        }
        return all;
    }
    // whether the line l (not its blocks) may hold the result: the words in
    // each line that are one, looked for once
    bool line_holds(Value l, const Read& r, const Stands& by)
    {
        const u32* at = held_ix_.find(l);
        if (!at) {
            std::vector<u64> in;
            MemoSet<Value> seen;
            const auto put = [&](Value v) {
                const Value a = arith(v), b = plain(v);
                in.push_back(a.raw());
                if (b != a)
                    in.push_back(b.raw());
            };
            const auto look = [&](auto&& self, Value v) -> void {
                if (v.is_name() && may_be_result(v))
                    put(v);
                if ((!v.is_expr() && !v.is_list()) || !seen.add(v))
                    return;
                check_stack();
                if (may_be_result(v))
                    put(v);
                // (what a sum in a longer one is looked for by: its terms)
                if (v.is(Op::ADD) && v.size() <= 32)
                    for (const Value t : v.args()) {
                        put(t);
                        put(alg::neg(t));
                    }
                if (moved(v)) {
                    put(alg::sub(v[0], v[1]));
                    put(alg::sub(v[1], v[0]));
                }
                if (SmallVec<Value, 8> flags; v.is(Op::MUL))
                    if (const Value x = without_flags(v, flags); !x.nil()) {
                        put(x);
                        put(alg::neg(x));
                    }
                for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
                    if (!block_at(v, k))
                        self(self, v[k]);
            };
            look(look, l);
            std::sort(in.begin(), in.end());
            in.erase(std::unique(in.begin(), in.end()), in.end());
            held_.push_back(std::move(in));
            held_ix_.put(l, u32(held_.size() - 1));
            at = held_ix_.find(l);
        }
        const std::vector<u64>& in = held_[*at];
        const auto has = [&](Value v) { return std::binary_search(in.begin(), in.end(), v.raw()); };
        // (a product's number may be a part of the sum's: in_sum)
        const bool product = r.op == Arith::Mul || r.op == Arith::SMul;
        const auto whole = [&](Value x) {
            return has(x) || (x.is(Op::ADD) && std::all_of(x.begin(), x.end(), [&](Value t) { return (product && t.is_int()) || has(t); }));
        };
        return (by.open && whole(r.res)) || (by.raw && whole(r.raw)) || std::any_of(by.also.begin(), by.also.end(), whole);
    }
    // v may be the zero test of a product, one of its terms moved across the
    // comparison by the algebra: `x * x - x * y + y == x` for (x - 1) * (x - y),
    // as p == q exactly where p - q is 0 mod 2^256
    bool moved(Value v)
    {
        return v.is(Op::EQ, 2) && (v[0].is(Op::ADD) || v[1].is(Op::ADD)) && !contains_safemath(v);
    }
    bool is_zero_of(Value v, const Read& r, const Stands& by)
    {
        if ((r.op != Arith::Mul && r.op != Arith::SMul) || !moved(v))
            return false;
        return is_result(alg::sub(v[0], v[1]), r, by) || is_result(alg::sub(v[1], v[0]), r, by);
    }
    // the sum v, longer than the result r is, with the result added (taken
    // away) in it: v less its terms, more (less) its name - the same word;
    // NIL where they aren't all in v. A product's number may be a part of v's
    // (`2 * n + 4` past the check of 2 * (n + 1): it and 2 more)
    Value in_sum(Value v, const Read& r, const Stands& by)
    {
        if (!v.is(Op::ADD) || v.size() > 32)
            return NIL;
        // (what it is by, and how v's terms are compared with it)
        struct As {
            Value res;
            bool opens;
        };
        SmallVec<As, 4> is;
        if (by.open)
            is.push_back(As{r.res, true});
        if (by.raw && !(by.open && r.raw == r.res))
            is.push_back(As{r.raw, false});
        for (const Value a : by.also)
            is.push_back(As{a, true});
        const bool product = r.op == Arith::Mul || r.op == Arith::SMul;
        for (const auto& [res, opens] : is)
            for (const bool added : {true, false}) {
                const Value k = res.is(Op::ADD) && res[0].is_int() ? res[0] : NIL;
                const bool part = product && added && !k.nil() && v[0].is_int() && EvmInt(k).sign() > 0 && EvmInt(v[0]) > EvmInt(k);
                if (!res.is(Op::ADD) || v.size() + part <= res.size())
                    continue;
                SmallVec<char, 32> taken;
                for (u32 n = 0; n < v.size(); ++n)
                    taken.push_back(0);
                const bool all = std::all_of(res.begin(), res.end(), [&](Value t) {
                    if (part && t == k)
                        return true;
                    const Value want = added ? t : alg::neg(t);
                    for (u32 n = 0; n < v.size(); ++n)
                        if (!taken[n] && !contains_safemath(v[n]) && (opens ? plain(v[n]) : arith(v[n])) == want) {
                            taken[n] = 1;
                            return true;
                        }
                    return false;
                });
                if (!all)
                    continue;
                SmallVec<Value, 8> rest;
                rest.push_back(added ? r.name : alg::neg(r.name));
                for (u32 n = 0; n < v.size(); ++n)
                    if (!taken[n])
                        rest.push_back(part && n == 0 ? alg::sub(v[0], k) : v[n]);
                return alg::add(rest.span());
            }
        return NIL;
    }
    // The result by truth values c: `10**11 * c * x` past the check of 10**11 *
    // x is c * r - the algebra spreads a flag over a sum's terms -, or less: c *
    // -r. NIL where v isn't it.
    Value by_flags(Value v, const Read& r, const Stands& by)
    {
        SmallVec<Value, 8> flags;
        const Value x = without_flags(v, flags);
        if (x.nil())
            return NIL;
        for (const bool less : {false, true}) {
            if (!is_result(less ? alg::neg(x) : x, r, by))
                continue;
            flags.push_back(less ? alg::neg(r.name) : r.name);
            return alg::mul(flags.span());
        }
        return NIL;
    }
    // the product v but its truth values, those in flags; NIL where it has none
    Value without_flags(Value v, SmallVec<Value, 8>& flags)
    {
        if (!v.is(Op::MUL) || v.size() < 3 || v.size() > 8)
            return NIL;
        SmallVec<Value, 8> rest;
        for (const Value f : v.args()) {
            const bool flag = !f.is_int() && alg::is_bool(f);
            if (!flag && contains_safemath(f))
                return NIL;
            (flag ? flags : rest).push_back(f);
        }
        return flags.empty() || rest.size() < 2 ? NIL : alg::mul(rest.span());
    }
    // v (an expression, a line but its blocks) with the result read as its name
    Value named(Value v, const Read& r, Found& f)
    {
        if (reads_result(v, r, f)) {
            f.found();
            if (v.is_name())
                left_.insert(v.name_id());
            return r.name;
        }
        if (!v.is_expr() && !v.is_list())
            return v;
        if (const Value* m = f.memo.find(v))
            return *m;
        check_stack();
        if (is_zero_of(v, r, f.by)) {
            f.found();
            const Value zero = alg::iszero(r.name);
            f.memo.put(v, zero);
            return zero;
        }
        if (const Value w = in_sum(v, r, f.by); !w.nil()) {
            f.found();
            const Value all = named(w, r, f);  // (its other terms)
            f.memo.put(v, all);
            return all;
        }
        if (const Value w = by_flags(v, r, f.by); !w.nil()) {
            f.found();
            const Value all = named(w, r, f);  // (what the flags read)
            f.memo.put(v, all);
            return all;
        }
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (u32 k = 0; k < v.size(); ++k) {
            // (an assignment's name isn't read; a block is its lines': below)
            const Value c = v[k];
            const Value nc = block_at(v, k) || (v.is(Op::SETVAR, 2) && k == 0) ? c : named(c, r, f);
            changed |= nc != c;
            ops.push_back(nc);
        }
        Value res = v;
        if (changed) {
            // (`not` of a test that is a zero test now)
            const bool twice = v.is(Op::ISZERO, 1) && ops[0].is(Op::ISZERO, 1);
            res = twice ? alg::to_bool(ops[0][0]) : mk_like(v, ops.span());
            cx().pcs.inherit(res, v);
        }
        f.memo.put(v, res);
        return res;
    }
    // the name of r, read at the places found, is the word r.res there
    // (Words): what an earlier check compares its result with
    void named_word(const Read& r, const Found& f)
    {
        if (f.n && f.word)
            words_.emplace(r.name.name_id(), r.res);
    }
    // lines[from..) with the result read as its name, up to the line that may
    // change what it is made of (what that one reads before it does, read so
    // too), past it where a variable holds the word it was made of; what it
    // is by at the end of the lines in f, nothing where the search stopped
    void name_reads(Values& lines, usize from, const Read& r, Found& f)
    {
        for (usize k = from; k < lines.size(); ++k) {
            poll();
            const Value l = lines[k];
            if (!l.is_expr())
                continue;
            if (f.budget == 0) {
                f.turn(none());
                return;
            }
            --f.budget;
            const bool branches = l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3), loop = l.is(Op::WHILE) || l.is(Op::LOOP_PATH);
            Stands next = past(l, r, f.by);
            Value nl = l;
            if (loop) {
                // (its start values, read once, before it)
                if (l.is(Op::WHILE, 4))
                    if (const Value start = named(l[3], r, f); start != l[3]) {
                        nl = mk_like(l, std::array{l[0], l[1], l[2], start});
                        cx().pcs.inherit(nl, l);
                        lines[k] = nl;
                    }
                // (what an iteration changes, the next one reads)
                f.turn(next);
                if (!next.any())
                    return;
            }
            if (line_holds(nl, r, f.by))
                nl = named(nl, r, f);
            if (branches || loop) {
                const Stands was = f.by;
                next = was;
                SmallVec<Value, 4> ops;
                for (u32 b = 0; b < nl.size(); ++b) {
                    const Value c = nl[b];
                    if (!block_at(nl, b)) {
                        ops.push_back(c);
                        continue;
                    }
                    Values in = values();
                    in.assign(c.begin(), c.end());
                    f.turn(was);
                    name_reads(in, 0, r, f);
                    // (a branch that ends doesn't get past the if)
                    if (!simplify::ends(c))
                        next.meet(f.by);
                    ops.push_back(std::equal(in.begin(), in.end(), c.begin(), c.end())
                                      ? c
                                      : mk_trace(std::span<const Value>(in.data(), in.size())));
                }
                const Value made = mk_like(nl, ops.span());
                if (made != nl)
                    cx().pcs.inherit(made, l);
                nl = made;
            } else if (f.by.open && next.open) {
                held_by(l, r, next);
            }
            lines[k] = nl;
            f.turn(next);
            if (!next.any())
                return;
        }
    }
    static Stands none()
    {
        Stands s;
        s.open = s.raw = false;
        return s;
    }
    // the line l sets a variable to a word of the result that a later line may
    // change, the result still made of it here: past that line the result is
    // the operation on the variable
    void held_by(Value l, const Read& r, Stands& s)
    {
        if (!l.is(Op::SETVAR, 2) || !l[0].is_name(NameKind::TMP) || !l[1].is_expr() || contains_safemath(l[1]) || s.also.size() >= 4)
            return;
        const Value e = plain(l[1]);
        if (!e.is_expr() || !e.has_flags(F_MEM | F_STORAGE | F_STATE) || simplify::affects(l, e))
            return;
        Memo<Value, Value> memo;
        const Value held = replace_in(r.res, e, l[0], memo);
        if (held != r.res)
            s.also.push_back(alg::normalize(held));
    }
    // the first quotient, remainder by b (plain) after lines[from) that the
    // check's line could give: nothing since it changes its operands - its
    // dividend as that line may read it: a variable set since is not set there
    // yet, the word it is stands there too
    Value divided_by(std::span<const Value> lines, usize from, Value b, simplify::EffectSummary& since, usize& budget)
    {
        for (usize k = from; k < lines.size(); ++k) {
            poll();
            const Value l = lines[k];
            if (!l.is_expr())
                continue;
            if (budget == 0)
                return NIL;
            --budget;
            Value found;
            MemoSet<Value> seen;
            const auto look = [&](auto&& self, Value v) -> void {
                if (!found.nil() || (!v.is_expr() && !v.is_list()) || !seen.add(v))
                    return;
                check_stack();
                if ((v.is(Op::DIV, 2) || v.is(Op::MOD, 2)) && plain(v[1]) == b && !contains_safemath(v[0]) &&
                    !simplify::affects(since, plain(v))) {
                    found = simplify::affects(since, v[0]) ? mk(v.op(), plain(v[0]), v[1]) : v;
                    return;
                }
                for (u32 b = 0; b < v.size(); ++b)
                    if (!block_at(v, b))
                        self(self, v[b]);
            };
            if (!l.is(Op::WHILE) && !l.is(Op::LOOP_PATH)) {
                look(look, l);
                if (!found.nil())
                    return found;
                if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3))
                    for (const u32 t : {1u, 2u}) {
                        simplify::EffectSummary in = since;
                        const Value c = l[t];
                        if (const Value v = divided_by(c.args(), 0, b, in, budget); !v.nil())
                            return v;
                    }
            }
            since = simplify::combine(since, simplify::summary(l), true);
            if (simplify::affects(since, b))
                return NIL;
        }
        return NIL;
    }

    // (the lines a result's reads are looked for in, at most: past them they
    // keep the plain arithmetic, the same value)
    static constexpr usize kMaxReach = 2048;

    // The condition of lines[i], a check, with the variables in it that it
    // alone reads - `v = b == a * b / a or not a`, `if not v: revert`; `q = a
    // * b / a`, `if b != q and a: revert`: a long condition named, or its
    // quotient -, each set on a line just before, nothing between that could
    // change its value or fail before it: their values in it, their lines
    // (own). (How often each variable is read: counted once per function,
    // the calls placed since read none of these.)
    static constexpr usize kMaxGuard = 6;
    static constexpr u32 kMaxWays = 8;           // the ifs within one another a word is looked for in
    static constexpr u32 kMaxWaysTried = 4096;   // the words, in a function
    Value opened_guard(const Values& lines, usize i, Value cond, SmallVec<usize, 2>& own)
    {
        // (the reads of the condition and of the lines opened so far)
        std::unordered_map<u32, u32> here;
        count_reads(cond, here);
        for (int tries = 0; tries < 3; ++tries) {
            Value v;
            const auto look = [&](auto&& self, Value e, u32 depth) -> void {
                if (!v.nil() || depth > 4)
                    return;
                if (e.is_name(NameKind::TMP)) {
                    const auto n = guards_.find(e.name_id());
                    if (n != guards_.end() && n->second == here[e.name_id()] && !kept(e))
                        v = e;
                    return;
                }
                if (e.is_expr() && !e.is(Op::SAFEMATH))
                    for (const Value a : e.args())
                        self(self, a, depth + 1);
            };
            look(look, cond, 0);
            if (v.nil())
                break;
            const usize j = set_before(lines, i, v);
            if (j == i)
                break;
            // (what it is set to, or the variable that holds the same)
            const auto twin = twins_.find(v.name_id());
            const Value e = twin == twins_.end() ? lines[j][1] : twin->second;
            Memo<Value, Value> memo;
            cond = with_value(cond, v, e, memo);
            count_reads(e, here);
            own.push_back(j);
        }
        return cond;
    }
    // the line that sets v before lines[i], as opened_guard says; i for none
    usize set_before(const Values& lines, usize i, Value v)
    {
        for (usize j = i; j-- > 0 && i - j <= kMaxGuard;) {
            const Value l = lines[j];
            if (!l.is(Op::SETVAR, 2))
                return i;
            if (l[0] != v)
                continue;
            const Value e = l[1];
            for (usize k = j + 1; k < i; ++k)
                if (simplify::affects(lines[k], e) || (contains_safemath(e) && contains_safemath(lines[k])) ||
                    reads_name(e, apart_->origin(lines[k][0])))
                    return i;
            return j;
        }
        return i;
    }
    // e reads x, or a value apart that is x's
    bool reads_name(Value e, Value x) const
    {
        if (e.is_name())
            return apart_->origin(e) == x;
        if (!e.is_expr() || !e.has_flags(F_VAR))
            return false;
        check_stack();
        return std::any_of(e.begin(), e.end(), [&](Value a) { return reads_name(a, x); });
    }
    static Value with_value(Value e, Value v, Value to, Memo<Value, Value>& memo)
    {
        if (e == v)
            return to;
        if (!e.is_expr() || !e.has_flags(F_VAR))
            return e;
        if (const Value* r = memo.find(e))
            return *r;
        check_stack();
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (const Value a : e.args()) {
            const Value b = with_value(a, v, to, memo);
            changed |= b != a;
            ops.push_back(b);
        }
        const Value r = !changed ? e : alg::is_pure(e.op()) ? alg::apply(e.op(), ops.span()) : mk_like(e, ops.span());
        memo.put(e, r);
        return r;
    }
    // The variables that what a call fails with reads (a message's bytes in
    // memory, `mem[_153 + 101 len 31]`): its site has it, and no line of the
    // trace, until the call is given it (Finish) - their lines stay.
    void keep_names(const Site& site)
    {
        const auto look = [&](auto&& self, Value v) -> void {
            if (v.is_name(NameKind::TMP)) {
                kept_.insert(apart_->origin(v).name_id());
                return;
            }
            if ((!v.is_expr() && !v.is_list()) || !v.has_flags(F_VAR))
                return;
            check_stack();
            for (const Value a : v.args())
                self(self, a);
        };
        for (const Failure& f : site.fails)
            if (!f.data.nil())
                look(look, f.data);
    }
    bool kept(Value name) const { return kept_.contains(apart_->origin(name).name_id()); }
    // how many times the trace reads each variable
    void count_reads(Value v, std::unordered_map<u32, u32>& reads)
    {
        if (v.is_name(NameKind::TMP)) {
            ++reads[v.name_id()];
            return;
        }
        if ((!v.is_expr() && !v.is_list()) || !v.has_flags(F_VAR))
            return;
        check_stack();
        for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
            count_reads(v[k], reads);
    }
    bool same_order(const SmallVec<Value, 4>& evaluated, const SmallVec<Value, 4>& parts, usize p, const Failure& fail)
    {
        const auto fails = [&](Value k) -> const std::vector<Failure>& { return sites[usize(k[0].small_val())].fails; };
        SmallVec<Value, 4> all;
        for (usize k = 0; k < parts.size(); ++k)
            if (k != p)
                calls_in(parts[k], all);
        for (const Value k : all)
            if (std::find(evaluated.begin(), evaluated.end(), k) == evaluated.end() && !fails_as(fails(k), fail))
                return false;
        for (const Value k : evaluated)
            if (std::find(all.begin(), all.end(), k) == all.end())
                all.push_back(k);
        for (usize x = 0; x < all.size(); ++x)
            for (usize y = x + 1; y < all.size(); ++y) {
                MemoSet<Value> s1, s2;
                if (holds(all[x], all[y], s1) || holds(all[y], all[x], s2))
                    continue;
                for (const Failure& f : fails(all[y]))
                    if (!fails_as(fails(all[x]), f))
                        return false;
            }
        return true;
    }
    static bool fails_as(std::span<const Failure> fs, const Failure& fail) noexcept
    {
        return std::all_of(fs.begin(), fs.end(), [&](const Failure& f) { return alike(f, fail); });
    }
    // another part than p compares the result res (plain)
    bool bounded(const SmallVec<Value, 4>& parts, usize p, Value res)
    {
        for (usize k = 0; k < parts.size(); ++k) {
            const Value c = parts[k];
            if (k == p || !c.is_expr() || c.size() != 2)
                continue;
            switch (c.op()) {
                case Op::LT:
                case Op::GT:
                case Op::LE:
                case Op::GE:
                    if (plain(c[0]) == res || plain(c[1]) == res)
                        return true;
                    break;
                default:
                    break;
            }
        }
        return false;
    }

    // the greatest word v may be
    EvmInt most(Value v) { return alg::range(plain(v)).hi; }

    // One of the calls the check's part evaluates that is its form's own
    // operation, at its operands (`x > SafeMath.add(1, x)`: a sum checked for
    // each of its two terms): past the call it can't hold.
    // (Failing as the call does: another failure - `require(a + b >= b,
    // 'overflow balance')` after the compiler's own check of a + b - fails
    // in no run either, but is a line of the code.)
    Value own_call(const Form& f, const SmallVec<Value, 4>& evaluated, const Failure& fail)
    {
        for (const Value k : evaluated) {
            const Site& s = sites[usize(k[0].small_val())];
            if (s.op != f.op || !s.exact() || k.size() != (f.b.nil() ? 2u : 3u) || !fails_as(s.fails, fail))
                continue;
            const Value a = plain(k[1]), b = f.b.nil() ? NIL : plain(k[2]), fa = plain(f.a), fb = f.b.nil() ? NIL : plain(f.b);
            const bool turns = f.op == Arith::Add || f.op == Arith::Mul;
            if ((a == fa && b == fb) || (turns && a == fb && b == fa))
                return k;
        }
        return NIL;
    }

    // lines[i], a check, made its operation's call, the result named where it
    // is read after it - i then the line that names it; false where none of
    // its forms has a read
    bool place(Values& lines, usize& i)
    {
        const Check* c = check_of(lines[i]);
        if (!c || (policy_ && policy_->keep.contains(lines[i])))
            return false;
        const Failure fail = c->fail;
        // (a panic that says neither an overflow nor a division by 0: an
        // allocation's, an index's)
        if (fail.kind == FailKind::Panic && fail.panic != PANIC_OVERFLOW && fail.panic != PANIC_DIVISION)
            return false;
        // (a condition that reads variables of its own: through them)
        SmallVec<usize, 2> own;
        const Value cond = opened_guard(lines, i, c->cond, own);
        // (the condition, or the parts of its `or`: each fails on its own, all
        // with the same data)
        SmallVec<Value, 4> parts;
        if (cond.is(Op::OR))
            for (const Value p : cond.args())
                parts.push_back(p);
        else
            parts.push_back(cond);
        if (parts.size() > 8)
            return false;
        usize never = parts.size();  // (one that never holds, its result read by no line)
        for (usize p = 0; p < parts.size(); ++p) {
            // the calls it evaluates run first now, then this part's failure,
            // then the calls of the other parts: as they did where those of
            // the others fail as the line does, and of two calls, neither in
            // the other, both fail alike
            SmallVec<Value, 4> evaluated;
            calls_in(parts[p], evaluated);
            if (!same_order(evaluated, parts, p, fail))
                continue;
            SmallVec<Form, 4> forms;
            forms_of(parts[p], fail, forms);
            if (const Value b = zero_test(parts[p]); !b.nil() && fail.kind == FailKind::Panic && fail.panic == PANIC_DIVISION) {
                simplify::EffectSummary since;
                usize budget = kMaxReach;
                if (const Value q = divided_by(std::span<const Value>(lines.data(), lines.size()), i + 1, plain(b), since, budget);
                    !q.nil())
                    forms.push_back(Form{q.is(Op::DIV) ? Arith::Div : Arith::Mod, q[0], b, plain(q)});
            }
            for (const Form& f : forms) {
                // (`x + n < x or x + n > 2^64 - 1`: what bounds a place in
                // memory, one check of the sum, not an addition's)
                if (parts.size() > 1 && bounded(parts, p, f.res))
                    continue;
                if (f.bare && !nonzero_by(plain(f.a), known_at(lines, i)))
                    continue;
                // (a product by 1, `x / x != 1 and x`: the line never fails)
                if (f.op == Arith::Mul && parts.size() == 1 && evaluated.empty() && (plain(f.a) == Value::small(1) || plain(f.b) == Value::small(1))) {
                    SmallVec<usize, 8> gone;
                    gone.push_back(i);
                    for (const usize k : own)
                        gone.push_back(k);
                    without(lines, i, gone);
                    return true;
                }
                // (nor one below 2^256 whatever its operands are: a field's, `2 *
                // bool(x)`, x / 604800 * 604800. A message is the source's own.)
                if (never == parts.size() && f.op == Arith::Mul && evaluated.empty() && fail.kind != FailKind::Error &&
                    (parts.size() == 1 || own.empty()) && most(f.a) * most(f.b) <= word_max())
                    never = p;
                Read r;
                r.res = f.res;
                r.raw = raw_of(f.op, f.a, f.b);
                r.op = f.op;
                r.fail = &fail;
                calls_in(f.a, r.calls);
                if (!f.b.nil())
                    calls_in(f.b, r.calls);
                // (every call the check evaluated is still evaluated there, or
                // ran before: it can't fail here)
                for (const Value k : evaluated)
                    if (std::find(r.calls.begin(), r.calls.end(), k) == r.calls.end() && has_run(lines, i, k))
                        r.calls.push_back(k);
                const Value had = own_call(f, evaluated, fail);
                if (!had.nil()) {
                    if (parts.size() > 1)
                        continue;
                    r.calls = SmallVec<Value, 4>{};
                    calls_in(had, r.calls);
                }
                if (!std::all_of(evaluated.begin(), evaluated.end(), [&](Value k) {
                        return std::find(r.calls.begin(), r.calls.end(), k) != r.calls.end();
                    }))
                    continue;
                // (a word every way to a line has is named already: every_way)
                const Value next = i + 1 < lines.size() ? lines[i + 1] : NIL;
                const bool way = !next.nil() && next.is(Op::SETVAR, 2) && way_names_.contains(next[0].raw()) && plain(next[1]) == f.res;
                r.name = way ? next[0] : Value::name(NameKind::TMP, next_name_);
                Values after = values();
                after.assign(lines.begin() + isize(i) + (way ? 2 : 1), lines.end());
                Value a = f.a, b = f.b;
                if (!way) {
                    Found found;
                    name_reads(after, 0, r, found);
                    // (a call standing in a read that this line doesn't evaluate:
                    // where it ran before the line, on every way to it, it gives
                    // there the word it gave and fails in no run - and is what the
                    // check's own operand is)
                    const usize had_calls = r.calls.size();
                    for (const Value k : found.others)
                        if (r.calls.size() < 32 && has_run(lines, i, k)) {
                            r.calls.push_back(k);
                            for (Value* const v : {&a, &b})
                                if (!v->nil() && !contains_safemath(*v) && plain(k) == plain(*v))
                                    *v = k;
                        }
                    if (r.calls.size() != had_calls) {
                        after.assign(lines.begin() + isize(i) + 1, lines.end());
                        found = {};
                        name_reads(after, 0, r, found);
                    }
                    if (found.n == 0)
                        continue;
                    ++next_name_;
                    named_word(r, found);
                }
                if (!had.nil()) {
                    const Value set = mk(Op::SETVAR, r.name, had);
                    cx().pcs.inherit(set, lines[i]);
                    lines.resize(i);
                    std::sort(own.begin(), own.end());
                    for (usize k = own.size(); k-- > 0; --i)
                        lines.erase(lines.begin() + isize(own[k]));
                    lines.push_back(set);
                    lines.insert(lines.end(), after.begin(), after.end());
                    return true;
                }
                Site s;
                s.op = f.op;
                s.a = arith(f.a);
                s.b = f.b.nil() ? NIL : arith(f.b);
                s.key.push_back(KeyCheck{exact_.of(f.op)[0], fail.kind, fail.panic, fail.reason, true});
                s.fails.push_back(fail);
                s.conds.push_back(arith(parts[p]));
                s.shape = shape_of(s.op, s.a, s.b, s.key);
                s.lines.push_back(lines[i]);
                const u32 id = u32(sites.size());
                keep_names(s);
                sites.push_back(std::move(s));
                SmallVec<Value, 3> ops;
                ops.push_back(Value::small(id));
                ops.push_back(a);
                if (!b.nil())
                    ops.push_back(b);
                const Value set = mk(Op::SETVAR, r.name, mk(Op::SAFEMATH, ops.span()));
                const Value line = lines[i];
                cx().pcs.inherit(set, line);
                lines.resize(i);
                std::sort(own.begin(), own.end());
                for (usize k = own.size(); k-- > 0; --i)
                    lines.erase(lines.begin() + isize(own[k]));
                lines.push_back(set);
                if (parts.size() > 1)  // (the other parts of its or: a check of their own)
                    lines.push_back(check_with(line, all_but(parts, p), fail));
                lines.insert(lines.end(), after.begin(), after.end());
                return true;
            }
        }
        if (never < parts.size()) {
            if (parts.size() > 1) {
                lines[i] = check_with(lines[i], all_but(parts, never), fail);
                return true;
            }
            SmallVec<usize, 8> gone;
            gone.push_back(i);
            for (const usize k : own)
                gone.push_back(k);
            without(lines, i, gone);
            return true;
        }
        return parts.size() > 1 && own.empty() && calls_first(lines, i, cond, fail);
    }
    // the parts of an `or` but one
    static Value all_but(const SmallVec<Value, 4>& parts, usize p)
    {
        SmallVec<Value, 4> rest;
        for (usize k = 0; k < parts.size(); ++k)
            if (k != p)
                rest.push_back(parts[k]);
        return rest.size() == 1 ? rest[0] : alg::bor(rest.span());
    }
    // the check line failing where cond holds, as it fails
    static Value check_with(Value line, Value cond, const Failure& fail)
    {
        const Value ok = line.is(Op::IF) ? NIL : alg::iszero(cond);
        const Value kept = line.is(Op::REQUIRE) ? (line.size() > 1 ? mk(Op::REQUIRE, ok, line[1]) : mk(Op::REQUIRE, ok))
                           : line.is(Op::ASSERT, 1) ? mk(Op::ASSERT, ok)
                                                    : mk(Op::IF, cond, mk_trace({fail.line}), mk_trace({}));
        cx().pcs.inherit(kept, line);
        return kept;
    }

    // A check of several parts with calls that fail otherwise than it does
    // (`require SafeMath.mul(c, d) and (a == a * b / b or not b)`: a product
    // over a denominator that is checked another way). They run first, in
    // their order, whichever part fails: each is given a line of its own
    // before the check, the word it gives read by its name from there. The
    // parts left fail alike, in any order, and one of them is made its
    // operation's call (place) - where none is, the lines stay as they were.
    bool calls_first(Values& lines, usize& i, Value cond, const Failure& fail)
    {
        SmallVec<Value, 4> all, calls;
        calls_in(cond, all);
        const auto alike_too = [&](Value k) { return fails_as(sites[usize(k[0].small_val())].fails, fail); };
        if (std::all_of(all.begin(), all.end(), alike_too))
            return false;
        for (const Value k : all)
            if (std::none_of(all.begin(), all.end(), [&](Value x) {
                    MemoSet<Value> seen;
                    return x != k && holds(x, k, seen);
                }))
                calls.push_back(k);
        const u32 names = next_name_;
        Values made = values(), after = values();
        made.assign(lines.begin(), lines.begin() + isize(i));
        after.assign(lines.begin() + isize(i) + 1, lines.end());
        for (const Value k : calls) {
            const Site& s = sites[usize(k[0].small_val())];
            Read r;
            r.res = plain(k);
            r.raw = arith(k);
            r.name = Value::name(NameKind::TMP, next_name_++);
            r.op = s.op;
            r.fail = &s.fails[0];
            calls_in(k, r.calls);
            Found found;
            name_reads(after, 0, r, found);
            Memo<Value, Value> memo;
            cond = replace_in(cond, k, r.name, memo);
            const Value set = mk(Op::SETVAR, r.name, k);
            cx().pcs.inherit(set, lines[i]);
            made.push_back(set);
        }
        usize at = made.size();
        if (!contains_safemath(cond)) {
            made.push_back(check_with(lines[i], cond, fail));
            made.insert(made.end(), after.begin(), after.end());
            if (place(made, at)) {
                lines = std::move(made);
                i = at;
                return true;
            }
        }
        next_name_ = names;
        return false;
    }

    // ---- signed operations (r12) ---------------------------------------------------------
    //
    // A compiler checks the sum, the difference, the product of two's
    // complement words by their signs, in one condition or in a line for each
    // case, all failing alike:
    //     if b >=' 0 and a >' MAX - b: ...      if b >=' 0 and a + b <' a or b <' 0 and a + b >=' a: ...
    //     if b <' 0 and a <' MIN - b: ...
    // The lines together fail where the operation has no such word, for every
    // a and b:
    //  - a + b: with b >=' 0 it can only pass MAX, iff a >' MAX - b (no wrap:
    //    MAX - b is a word), and the word is then a + b - 2^256, below a; it is
    //    not below a otherwise. With b <' 0 it can only pass MIN, iff a <' MIN -
    //    b, the word a + b + 2^256, above a, below it otherwise.
    //  - a - b: the same with -b: b >=' 0: iff a <' MIN + b, iff a - b >' a; b
    //    <' 0: iff a >' MAX + b, iff a - b <=' a (never equal: b isn't 0).
    //  - a * b by cases: a, b >' 0: iff a > MAX / b; a >' 0 >' b: iff b <' MIN
    //    /' a, the quotient rounded up (to 0) and b whole; b >' 0 >' a: iff a <'
    //    MIN /' b; both below 0: iff a <' MAX /' b, rounded up again.
    //  - a * b by its quotient: w the product's word, p the product. p a
    //    word: w = p, w /' a is b (a not 0), and b = MIN with a <' 0 would make
    //    p 2^255 or more. p no word: |w - p| >= 2^256, and w /' a = b would
    //    make it below |a| - but for w = MIN, a = -1, whose quotient the
    //    machine gives as MIN: b = MIN, a <' 0, the other part.
    // A case the path rules out, simplified away before this - a >' 0 known -,
    // is false there by what is known (known_false). And 0 + b, a - 0: no
    // case of theirs holds, the lines go.

    // one part of a condition's `or`: the tests of its `and`, each written one
    // way (x <' y, x >=' y), sorted
    using Tests = SmallVec<Value, 4>;
    bool tests_of(Value c, Tests& out)
    {
        while (c.is(Op::BOOL, 1) && alg::is_bool(c[0]))
            c = c[0];
        if (c.is(Op::AND)) {
            for (const Value a : c.args())
                if (!alg::is_bool(a) || !tests_of(a, out))
                    return false;
            return true;
        }
        const auto put = [&](Value v) {
            if (std::find(out.begin(), out.end(), v) == out.end())
                out.push_back(v);
        };
        const auto turned = [&](Op op, bool swap) {
            const Value x = plain(c[0]), y = plain(c[1]);
            put(swap ? mk(op, y, x) : mk(op, x, y));
        };
        switch (c.is_expr() ? c.op() : Op::STOP) {
            case Op::SLT: turned(Op::SLT, false); break;
            case Op::SGT: turned(Op::SLT, true); break;
            case Op::SGE: turned(Op::SGE, false); break;
            case Op::SLE: turned(Op::SGE, true); break;
            case Op::LT: turned(Op::LT, false); break;
            case Op::GT: turned(Op::LT, true); break;
            case Op::EQ: turned(Op::EQ, compare(plain(c[0]), plain(c[1])) > 0); break;
            default:
                if (c.is(Op::ISZERO, 1) && c[0].is(Op::EQ, 2)) {
                    const Value x = plain(c[0][0]), y = plain(c[0][1]);
                    put(mk(Op::ISZERO, compare(x, y) > 0 ? mk(Op::EQ, y, x) : mk(Op::EQ, x, y)));
                } else {
                    put(plain(c));
                }
        }
        return out.size() <= 6;
    }
    static void sorted(Tests& t)
    {
        std::sort(t.begin(), t.end(), [](Value x, Value y) { return compare(x, y) < 0; });
    }
    static bool same_tests(const Tests& x, const Tests& y)
    {
        return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin());
    }
    bool parts_of(Value cond, std::vector<Tests>& out)
    {
        const Value one[] = {cond};
        for (const Value p : cond.is(Op::OR) ? cond.args() : std::span<const Value>(one)) {
            Tests t;
            if (!tests_of(p, t))
                return false;
            sorted(t);
            out.push_back(std::move(t));
        }
        return true;
    }

    // the cases of op at a and b, one way of writing them each: those a
    // constant decides left out; false where one always holds
    bool cases_of(Arith op, u32 way, Value a, Value b, std::vector<Tests>& out)
    {
        const Value zero = Value::small(0), least = EvmInt::pow2(255).value(), most = (EvmInt::pow2(255) - EvmInt(1)).value();
        const auto cmp = [](Op o, Value x, Value y) { return alg::cmp(o, x, y); };
        const Value up = cmp(Op::SGE, b, zero), down = cmp(Op::SLT, b, zero);
        std::vector<SmallVec<Value, 3>> cs;
        if (op == Arith::SAdd) {
            const Value r = alg::add(a, b);
            if (way == 0)
                cs = {{up, cmp(Op::SGT, a, alg::sub(most, b))}, {down, cmp(Op::SLT, a, alg::sub(least, b))}};
            else
                cs = {{up, cmp(Op::SLT, r, a)}, {down, cmp(Op::SGE, r, a)}};
        } else if (op == Arith::SSub) {
            const Value r = alg::sub(a, b);
            if (way == 0)
                cs = {{up, cmp(Op::SLT, a, alg::add(least, b))}, {down, cmp(Op::SGT, a, alg::add(most, b))}};
            else
                cs = {{up, cmp(Op::SGT, r, a)}, {down, way == 1 ? cmp(Op::SLT, r, a) : cmp(Op::SLE, r, a)}};
        } else if (way == 0) {
            const Value ap = cmp(Op::SGT, a, zero), an = cmp(Op::SLT, a, zero), bp = cmp(Op::SGT, b, zero);
            cs = {{ap, bp, cmp(Op::GT, a, alg::div(most, b))},
                  {ap, down, cmp(Op::SLT, b, alg::sdiv(least, a))},
                  {an, bp, cmp(Op::SLT, a, alg::sdiv(least, b))},
                  {an, down, cmp(Op::SLT, a, alg::sdiv(most, b))}};
        } else {
            cs = {{alg::to_bool(a), alg::iszero(cmp(Op::EQ, b, alg::sdiv(alg::mul(a, b), a)))}, {cmp(Op::EQ, b, least), cmp(Op::SLT, a, zero)}};
        }
        for (const auto& c : cs) {
            Tests t;
            bool never = false;
            for (const Value v : c) {
                if (v.is_int()) {
                    never = never || (v.is_small() && v.small_val() == 0);
                    continue;
                }
                if (!tests_of(v, t))
                    return false;
            }
            if (never)
                continue;
            if (t.empty())
                return false;
            sorted(t);
            out.push_back(std::move(t));
        }
        return true;
    }

    // the operands a check of a signed operation may have, as it has them
    struct Signed {
        Arith op;
        Value a, b;
    };
    void signed_forms(Value cond, SmallVec<Signed, 8>& out)
    {
        const auto add = [&](Arith op, Value a, Value b) {
            if (std::none_of(out.begin(), out.end(), [&](const Signed& s) { return s.op == op && s.a == a && s.b == b; }) && out.size() < 24)
                out.push_back(Signed{op, a, b});
        };
        const Value zero = Value::small(0), least = EvmInt::pow2(255).value(), most = (EvmInt::pow2(255) - EvmInt(1)).value();
        const Value one[] = {cond};
        for (const Value p : cond.is(Op::OR) ? cond.args() : std::span<const Value>(one)) {
            const Value alone[] = {p};
            const std::span<const Value> ts = p.is(Op::AND) ? p.args() : std::span<const Value>(alone);
            SmallVec<Value, 2> signs;
            // (`b <' 0`, `0 >' b`)
            for (const Value t : ts)
                if (t.is(Op::SGE, 2) || t.is(Op::SLT, 2) || t.is(Op::SGT, 2) || t.is(Op::SLE, 2))
                    for (int side = 0; side < 2; ++side)
                        if (t[side] == zero && t[1 - side] != zero)
                            signs.push_back(t[1 - side]);
            for (const Value t : ts) {
                if (t.is(Op::ISZERO, 1) && t[0].is(Op::EQ, 2)) {
                    for (int side = 0; side < 2; ++side)
                        if (const Value q = t[0][side]; q.is(Op::SDIV, 2))
                            add(Arith::SMul, q[1], t[0][1 - side]);
                    continue;
                }
                if (!t.is_expr() || t.size() != 2)
                    continue;
                const bool strict = t.is(Op::SLT) || t.is(Op::SGT) || t.is(Op::SGE) || t.is(Op::SLE);
                if (!strict && !t.is(Op::GT) && !t.is(Op::LT))
                    continue;
                for (int side = 0; side < 2; ++side) {
                    const Value u = t[side], v = t[1 - side];
                    if ((v.is(Op::SDIV, 2) || v.is(Op::DIV, 2)) && v[0].is_int()) {
                        add(Arith::SMul, u, v[1]);
                        add(Arith::SMul, v[1], u);
                        continue;
                    }
                    if (!strict)
                        continue;
                    for (const Value b : signs)
                        if (u != b || v != zero) {
                            add(Arith::SAdd, u, b);
                            add(Arith::SSub, u, b);
                        }
                    // (a number: its sign's test gone)
                    if (signs.empty()) {
                        const Value d = alg::sub(plain(v), plain(u));
                        if (d.is_int()) {
                            add(Arith::SAdd, u, d);
                            add(Arith::SSub, u, alg::neg(d));
                        }
                        if (v.is_int()) {
                            add(Arith::SAdd, u, alg::sub(most, v));
                            add(Arith::SAdd, u, alg::sub(least, v));
                            add(Arith::SSub, u, alg::sub(v, least));
                            add(Arith::SSub, u, alg::sub(v, most));
                        }
                    }
                }
            }
        }
    }

    // The checks that end at lines[i] - it, those before it that fail alike -
    // made the call of the signed operation they are the cases of, as place
    // does for one check; false where they are none's, or nothing reads its result.
    bool place_signed(Values& lines, usize& i)
    {
        const Check* c = check_of(lines[i]);
        if (!c || !fails_overflow(c->fail) || (policy_ && policy_->keep.contains(lines[i])))
            return false;
        const Failure fail = c->fail;
        SmallVec<usize, 2> own;
        const Value cond = opened_guard(lines, i, c->cond, own);
        SmallVec<Signed, 8> forms;
        signed_forms(cond, forms);
        if (forms.empty())
            return false;
        std::vector<Tests> first;
        if (!parts_of(cond, first))
            return false;
        for (const Signed& f : forms) {
            for (u32 way = 0; way < (f.op == Arith::SSub ? 3u : 2u); ++way) {
                std::vector<Tests> cases;
                if (!cases_of(f.op, way, plain(f.a), plain(f.b), cases))
                    continue;
                std::vector<char> seen(cases.size());
                const auto of_these = [&](const std::vector<Tests>& ps) {
                    for (const Tests& t : ps) {
                        const auto it = std::find_if(cases.begin(), cases.end(), [&](const Tests& x) { return same_tests(x, t); });
                        if (it == cases.end())
                            return false;
                        seen[usize(it - cases.begin())] = 1;
                    }
                    return true;
                };
                if (!of_these(first))
                    continue;
                // (the lines that go: it, the variables it alone reads, the
                // checks of the other cases before it - between them lines
                // that set variables, what a check reads not among them)
                SmallVec<usize, 8> gone;
                gone.push_back(i);
                for (const usize k : own)
                    gone.push_back(k);
                SmallVec<Value, 4> evaluated;
                calls_in(cond, evaluated);
                usize checks = 1;
                for (usize k = i; k-- > 0 && i - k <= kMaxGuard + 3 && checks < 4;) {
                    const Check* q = check_of(lines[k]);
                    if (!q) {
                        if (lines[k].is(Op::SETVAR, 2) && !contains_safemath(lines[k]))
                            continue;
                        break;
                    }
                    std::vector<Tests> ps;
                    bool kept = alike(q->fail, fail) && !(policy_ && policy_->keep.contains(lines[k])) && parts_of(q->cond, ps);
                    for (usize m = k + 1; m < i && kept; ++m)
                        kept = std::find(gone.begin(), gone.end(), m) != gone.end() || !simplify::affects(lines[m], q->cond);
                    const std::vector<char> was = seen;
                    if (!kept || !of_these(ps)) {
                        seen = was;
                        break;
                    }
                    calls_in(q->cond, evaluated);
                    gone.push_back(k);
                    ++checks;
                }
                // (a case that is missing: false by the path, or whenever none of those met holds)
                bool whole = true;
                for (usize k = 0; k < cases.size() && whole; ++k)
                    whole = seen[k] || known_false(cases[k], lines, i);
                if (!whole)
                    continue;
                if (signed_call(lines, i, gone, f, fail, evaluated))
                    return true;
            }
        }
        return false;
    }
    bool signed_call(Values& lines, usize& i, SmallVec<usize, 8>& gone, const Signed& f, const Failure& fail,
                     const SmallVec<Value, 4>& evaluated)
    {
        const Value pa = plain(f.a), pb = plain(f.b), zero = Value::small(0);
        if (evaluated.size() > 1)
            for (const Value k : evaluated)
                for (const Failure& x : sites[usize(k[0].small_val())].fails)
                    if (!alike(x, fail))
                        return false;
        if (evaluated.empty() && f.op != Arith::SMul && (pb == zero || (f.op == Arith::SAdd && pa == zero))) {
            // (0 + b, a + 0, a - 0: the lines never fail)
            without(lines, i, gone);
            return true;
        }
        Read r;
        r.op = f.op;
        r.fail = &fail;
        r.res = f.op == Arith::SAdd ? alg::add(pa, pb) : f.op == Arith::SSub ? alg::sub(pa, pb) : alg::mul(pa, pb);
        if (!r.res.is(Op::ADD) && !r.res.is(Op::MUL))
            return false;
        r.raw = raw_of(f.op, f.a, f.b);
        calls_in(f.a, r.calls);
        calls_in(f.b, r.calls);
        if (!std::all_of(evaluated.begin(), evaluated.end(),
                         [&](Value k) { return std::find(r.calls.begin(), r.calls.end(), k) != r.calls.end(); }))
            return false;
        r.name = Value::name(NameKind::TMP, next_name_);
        Values after = values();
        after.assign(lines.begin() + isize(i) + 1, lines.end());
        Found found;
        name_reads(after, 0, r, found);
        if (found.n == 0)
            return false;
        ++next_name_;
        named_word(r, found);
        Site s;
        s.op = f.op;
        s.a = arith(f.a);
        s.b = arith(f.b);
        s.key.push_back(KeyCheck{exact_.of(f.op)[0], fail.kind, fail.panic, fail.reason, true});
        s.fails.push_back(fail);
        Concrete at(s.a, s.b);
        s.conds.push_back(at(s.key[0].cond));
        s.shape = shape_of(s.op, s.a, s.b, s.key);
        s.lines.push_back(lines[i]);
        const u32 id = u32(sites.size());
        keep_names(s);
        sites.push_back(std::move(s));
        const Value set = mk(Op::SETVAR, r.name, mk(Op::SAFEMATH, Value::small(id), f.a, f.b));
        cx().pcs.inherit(set, lines[i]);
        lines.resize(i + 1);
        without(lines, i, gone);
        lines.push_back(set);
        lines.insert(lines.end(), after.begin(), after.end());
        return true;
    }
    // lines[gone] taken out, i then where the last of them stood
    static void without(Values& lines, usize& i, SmallVec<usize, 8>& gone)
    {
        std::sort(gone.begin(), gone.end());
        for (usize k = gone.size(); k-- > 0;)
            lines.erase(lines.begin() + isize(gone[k]));
        i -= gone.size() - 1;
    }

    // Where the block being read stands: the lines around it, up to the one
    // that holds it, and the arm it is.
    struct Frame {
        const Values* lines;
        usize at;
        Value cond;  // what holds in the arm (NIL: a loop's body)
    };
    std::vector<Frame> frames_;
    bool asked_ = false;  // (the path was: what was made holds on it only)
    u32 ways_ = 0;        // (the words every_way still looks for in this function)
    std::unordered_set<u64> way_names_;  // (the names it gave)
    bool way_word_ = true;               // (each read of the last was where its word still stood)
    // one of these tests is false before lines[at]
    bool known_false(const Tests& tests, const Values& lines, usize at)
    {
        alg::Facts facts;
        for (const Value c : known_at(lines, at))
            facts = facts.with_cond(c);
        return std::any_of(tests.begin(), tests.end(), [&](Value t) { return alg::eval_bool(t, &facts) == Tri::False; });
    }
    // the call k ran before lines[at] on every way there, and nothing since
    // changed what it reads: here it gives the word it gave. (Or a call of its
    // site on other variables that are the same words, `f(_24, _25)` and
    // `f(_4, _5)`: while nothing changes what those words are made of.)
    bool has_run(const Values& lines, usize at, Value k)
    {
        asked_ = true;
        usize budget = 256;
        std::optional<bool> ran;
        const Value w = plain(k);
        bool word = true;
        const auto runs = [&](Value v) { return evaluates(v, k) || (word && evaluates_word(v, k[0], w)); };
        const auto look = [&](const Values& ls, usize to) {
            for (usize j = to; j-- > 0 && !ran;) {
                const Value l = ls[j];
                if (!l.is_expr())
                    continue;
                const Check* c = check_of(l);
                word = word && (c || !simplify::affects(l, w));
                if (!budget-- || (!c && simplify::affects(l, k)))
                    ran = false;
                else if (runs(c ? c->cond : l))
                    ran = true;
            }
        };
        look(lines, at);
        for (usize n = frames_.size(); n-- > 0 && !ran;) {
            const Frame& f = frames_[n];
            if (f.cond.nil())
                break;  // (a loop's body: what an iteration changes isn't looked at)
            if (runs(f.cond))
                ran = true;
            else
                look(*f.lines, f.at);
        }
        return ran.value_or(false);
    }
    // v evaluates at once a call of the site that gives the word w (plain)
    bool evaluates_word(Value v, Value site, Value w)
    {
        if (!contains_safemath(v))
            return false;
        if (v.is(Op::SAFEMATH) && v[0] == site && plain(v) == w)
            return true;
        check_stack();
        for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
            if (!lazy_operand(v, k) && !gas_operand(v, k) && evaluates_word(v[k], site, w))
                return true;
        return false;
    }
    // what holds before lines[at], the oldest first: the conditions of the
    // arms around it and the checks passed, those nothing since may have changed
    std::vector<Value> known_at(const Values& lines, usize at)
    {
        asked_ = true;
        std::vector<Value> found;  // (the newest first)
        usize budget = 256;
        simplify::EffectSummary since;  // (of the lines from there to lines[at])
        // (a condition as it stands, and by the words of its variables)
        const auto say = [&](Value c, bool not_) {
            const Value w = plain(c);
            if (!simplify::affects(since, c))
                found.push_back(not_ ? alg::iszero(c) : c);
            if (w != c && !simplify::affects(since, w))
                found.push_back(not_ ? alg::iszero(w) : w);
        };
        // (a quotient, a remainder that ran, its check with it: what it
        // divides by isn't 0)
        const auto ran = [&](Value v) {
            SmallVec<Value, 4> calls;
            calls_in(v, calls);
            for (const Value k : calls) {
                const Site& s = sites[usize(k[0].small_val())];
                if ((s.op == Arith::Div || s.op == Arith::Mod) && s.exact() && k.size() == 3 && evaluates(v, k))
                    say(k[2], false);
            }
        };
        const auto passed = [&](const Values& ls, usize to) {
            // (from the line back: the lines met change what those before say)
            for (usize k = to; k-- > 0 && budget;) {
                --budget;
                const Value l = ls[k];
                if (!l.is_expr())
                    continue;
                if (const Check* c = check_of(l)) {
                    say(c->cond, true);
                    ran(c->cond);
                    continue;
                }
                // (an if one arm of which ends, `if not x: return 0`: past
                // it the other's condition held, before that arm's lines)
                const bool branches = l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3);
                const bool t = branches && simplify::ends(l[1]), f = branches && simplify::ends(l[2]);
                if (simplify::summary(l).writes && !(t != f && empty_trace(l[t ? 2 : 1])))
                    since = simplify::combine(since, simplify::summary(l), true);
                if (t != f)
                    say(l[0], t);
                ran(l);
            }
        };
        passed(lines, at);
        for (usize k = frames_.size(); k-- > 0 && budget;) {
            const Frame& f = frames_[k];
            if (f.cond.nil())
                break;  // (a loop's body: what an iteration changes isn't looked at)
            say(f.cond, false);
            ran(f.cond);
            passed(*f.lines, f.at);
        }
        std::reverse(found.begin(), found.end());
        return found;
    }

    // the blocks of a line, each through f
    template <class F>
    static Value with_blocks(Value l, F&& f)
    {
        if (!l.is_expr())
            return l;
        bool any = false;
        for (u32 k = 0; k < l.size(); ++k)
            any = any || block_at(l, k);
        if (!any)
            return l;
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (u32 k = 0; k < l.size(); ++k) {
            const Value c = l[k], nc = block_at(l, k) ? f(c) : c;
            changed |= nc != c;
            ops.push_back(nc);
        }
        if (!changed)
            return l;
        const Value r = mk_like(l, ops.span());
        cx().pcs.inherit(r, l);
        return r;
    }

    // ---- a result every way to a line has ---------------------------------------------
    //
    // `if c: check; .. a * b .. else: check; ..`, then a * b: each arm that gets
    // past the if has checked the product read there, and where nothing in an arm
    // reads it its check has no result to be the call's (c00127: exp * (exp - 1),
    // in the second and the third term of a compounded interest). The word gets
    // one name, set on each way where the check stands, read in the arm from
    // there and past the if.
    //
    // Exact: `v = a * b` put after a check fails in no run and changes nothing;
    // what the word is made of is the same from there to the arm's end (on_ways),
    // and past the if up to each read (name_reads). A call a line of the arm
    // evaluates is set before it where nothing else can fail in that line first.

    Values flat(Value t)
    {
        Values out = values();
        flatten_into(out, t);
        return out;
    }
    // the word w's as the line l makes it - what its check checks, a call it
    // evaluates -; NIL where it makes none
    Value made_at(Value l, const Read& w)
    {
        if (const Check* c = check_of(l)) {
            const Value cond = c->cond;
            const Failure fail = c->fail;
            if (!alike(fail, *w.fail))
                return NIL;
            SmallVec<Form, 4> forms;
            forms_of(cond, fail, forms);
            for (const Form& f : forms)
                if (f.op == w.op && f.res == w.res)
                    return raw_of(f.op, f.a, f.b);
            return NIL;
        }
        if (!contains_safemath(l))
            return NIL;
        SmallVec<Value, 4> calls;
        calls_in(l, calls);
        for (const Value k : calls) {
            const Site& s = sites[usize(k[0].small_val())];
            if (s.op == w.op && s.exact() && fails_as(s.fails, *w.fail) && plain(k) == w.res && evaluates(l, k))
                return k;
        }
        return NIL;
    }
    // both arms of the if l that get to its end are of w's ways
    bool ways_of(Value l, const Read& w, u32 depth)
    {
        if (!l.is(Op::IF, 3) || check_of(l))
            return false;
        const bool a = simplify::ends(l[1]), b = simplify::ends(l[2]);
        return !(a && b) && (a || on_ways(l[1], w, depth)) && (b || on_ways(l[2], w, depth));
    }
    // every way through the lines t to their end makes w, what it is made of the
    // same from there on
    bool on_ways(Value t, const Read& w, u32 depth)
    {
        check_stack();
        if (depth > kMaxWays)
            return false;
        const Values ls = flat(t);
        for (usize j = ls.size(); j-- > 0;) {
            poll();
            const Value l = ls[j];
            if (ways_of(l, w, depth + 1))
                return true;
            if (!l.is_expr() || simplify::affects(l, w.res))
                return false;
            if (!made_at(l, w).nil())
                return true;
        }
        return false;
    }
    // t with w's name set on each of those ways, and read from there
    Value with_ways(Value t, const Read& w, u32 depth)
    {
        check_stack();
        const Values ls = flat(t);
        for (usize j = ls.size(); j-- > 0;) {
            const Value l = ls[j];
            Values out = values();
            if (ways_of(l, w, depth + 1)) {
                out.assign(ls.begin(), ls.begin() + isize(j));
                out.push_back(with_arms(l, w, depth + 1));
            } else {
                const Value m = made_at(l, w);
                if (m.nil())
                    continue;
                out.assign(ls.begin(), ls.begin() + isize(j));
                const Value set = mk(Op::SETVAR, w.name, m);
                cx().pcs.inherit(set, l);
                if (m.is(Op::SAFEMATH) && runs_first(l, m)) {
                    Memo<Value, Value> memo;
                    out.push_back(set);
                    out.push_back(replace_in(l, m, w.name, memo));
                } else {
                    out.push_back(l);
                    out.push_back(set);
                }
            }
            Values rest = values();
            rest.assign(ls.begin() + isize(j) + 1, ls.end());
            Found found;
            name_reads(rest, 0, w, found);
            way_word_ = way_word_ && found.word;
            out.insert(out.end(), rest.begin(), rest.end());
            return mk_trace(std::span<const Value>(out.data(), out.size()));
        }
        return t;
    }
    Value with_arms(Value l, const Read& w, u32 depth)
    {
        const auto arm = [&](Value t) { return simplify::ends(t) ? t : with_ways(t, w, depth); };
        const Value r = mk(Op::IF, l[0], arm(l[1]), arm(l[2]));
        cx().pcs.inherit(r, l);
        return r;
    }
    // a word an arm of the if lines[k] checks, read past it: named on each way;
    // false for none
    bool name_ways(Values& lines, usize k)
    {
        const Value l = lines[k];
        for (u32 a = 1; a < 3; ++a) {
            if (simplify::ends(l[a]))
                continue;
            const Values arm = flat(l[a]);
            for (usize j = arm.size(); j-- > 0 && ways_;) {
                const Check* c = check_of(arm[j]);
                if (!c || (policy_ && policy_->keep.contains(arm[j])))
                    continue;
                const Value cond = c->cond;
                const Failure fail = c->fail;
                if (fail.kind == FailKind::Panic && fail.panic != PANIC_OVERFLOW)
                    continue;
                SmallVec<Form, 4> forms;
                forms_of(cond, fail, forms);
                for (const Form& f : forms) {
                    if (!ways_)
                        return false;
                    --ways_;
                    Read w;
                    w.res = f.res;
                    w.raw = raw_of(f.op, f.a, f.b);
                    w.op = f.op;
                    w.fail = &fail;
                    w.name = Value::name(NameKind::TMP, next_name_);
                    Values after = values();
                    after.assign(lines.begin() + isize(k) + 1, lines.end());
                    Found found;
                    name_reads(after, 0, w, found);
                    if (found.n == 0 || !ways_of(l, w, 0))
                        continue;
                    ++next_name_;
                    way_names_.insert(w.name.raw());
                    way_word_ = found.word;
                    lines[k] = with_arms(l, w, 0);
                    lines.resize(k + 1);
                    lines.insert(lines.end(), after.begin(), after.end());
                    // (what the checks after it compare their operands with: named_word)
                    if (way_word_) {
                        words_.emplace(w.name.name_id(), w.res);
                        held_ix_ = {};
                        held_.clear();
                    }
                    return true;
                }
            }
        }
        return false;
    }
    Value every_way(Value trace)
    {
        check_stack();
        Values lines = flat(trace);
        bool changed = false;
        for (usize k = 0; k < lines.size(); ++k) {
            poll();
            if (lines[k].is(Op::IF, 3) && !check_of(lines[k])) {
                if (lines[k][1].size() && lines[k][2].size())
                    changed |= past_arms(lines, k);
                for (u32 n = 0; n < 8 && lines[k].is(Op::IF, 3) && !(simplify::ends(lines[k][1]) && simplify::ends(lines[k][2])) && name_ways(lines, k); ++n)
                    changed = true;
            }
            const Value l = with_blocks(lines[k], [&](Value t) { return every_way(t); });
            changed |= l != lines[k];
            lines[k] = l;
        }
        return changed ? mk_trace(std::span<const Value>(lines.data(), lines.size())) : trace;
    }

    // The checks both arms of lines[k], an if, end with - the last lines of
    // each, or before variables set there that change nothing they read, by
    // their names or by what those are - written once, past it: every path has
    // passed them, and nothing it ran since can fail, or be seen when they do
    // (`if c: ..; check else: check`, the product read after the if). False
    // for none.
    bool past_arms(Values& lines, usize k)
    {
        const Value l = lines[k];
        SmallVec<u32, 8> at[2];
        for (u32 a = 0; a < 2; ++a) {
            const Value t = l[1 + a];
            for (u32 j = t.size(); j-- > 0 && at[a].size() < 8;) {
                if (contains_safemath(t[j]))
                    break;
                const Check* c = check_of(t[j]);
                if (!c && !t[j].is(Op::SETVAR, 2))
                    break;
                if (!c)
                    continue;
                const Value cond = c->cond, data = c->fail.data, plainly = plain(cond);
                bool same = true;
                for (u32 i = j + 1; same && i < t.size(); ++i)
                    if (t[i].is(Op::SETVAR, 2)) {
                        const Value name = apart_->origin(t[i][0]);
                        same = !simplify::affects(t[i], t[j]) && !simplify::affects(t[i], plainly) && !reads_name(cond, name) &&
                               (data.nil() || !reads_name(data, name));
                    }
                if (!same)
                    break;
                at[a].push_back(j);
            }
        }
        usize n = 0;
        while (n < at[0].size() && n < at[1].size() && l[1][at[0][n]] == l[2][at[1][n]])
            ++n;
        if (!n)
            return false;
        Value arms[2];
        for (u32 a = 0; a < 2; ++a) {
            const Value t = l[1 + a];
            SmallVec<Value, 16> kept;
            for (u32 j = 0; j < t.size(); ++j)
                if (std::find(at[a].begin(), at[a].begin() + isize(n), j) == at[a].begin() + isize(n))
                    kept.push_back(t[j]);
            arms[a] = mk_trace(kept.span());
        }
        const bool none = !arms[0].size() && !arms[1].size();
        if (none && contains_safemath(l[0]))
            return false;
        SmallVec<Value, 8> moved;
        for (usize j = n; j-- > 0;)
            moved.push_back(l[1][at[0][j]]);
        if (none) {
            lines[k] = moved[0];
        } else {
            lines[k] = arms[0].size() ? mk(Op::IF, l[0], arms[0], arms[1]) : mk(Op::IF, alg::iszero(l[0]), arms[1], arms[0]);
            cx().pcs.inherit(lines[k], l);
        }
        lines.insert(lines.begin() + isize(k) + 1, moved.begin() + (none ? 1 : 0), moved.end());
        return true;
    }

    Value place_block(Value trace)
    {
        check_stack();
        if (const Value* r = placed_.find(trace))
            return *r;
        Values lines = values();
        flatten_into(lines, trace);
        bool changed = false;
        const bool asked = std::exchange(asked_, false);
        for (usize k = 0; k < lines.size(); ++k) {
            const Value l = lines[k];
            const bool branches = l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3);
            u32 arm = 0;
            frames_.push_back(Frame{&lines, k, NIL});
            const Value n = with_blocks(l, [&](Value t) {
                frames_.back().cond = !branches ? NIL : arm == 0 ? l[0] : alg::iszero(l[0]);
                ++arm;
                return place_block(t);
            });
            frames_.pop_back();
            changed |= n != l;
            lines[k] = n;
            if (n.is(Op::IF, 3) && past_arms(lines, k))
                changed = true;
        }
        for (usize i = lines.size(); i-- > 0;) {
            poll();
            if (place_signed(lines, i)) {
                changed = true;
                continue;
            }
            // (a check of several operations: one at a time)
            for (u32 k = 0; k < 8 && place(lines, i); ++k) {
                changed = true;
                if (i + 1 >= lines.size() || !check_of(lines[i + 1]))
                    break;
                ++i;
            }
        }
        const Value r = changed ? mk_trace(std::span<const Value>(lines.data(), lines.size())) : trace;
        // (what the path said holds on it: the same lines elsewhere are read again)
        if (!asked_)
            placed_.put(trace, r);
        asked_ = asked_ || asked;
        return r;
    }

    // ---- a name placed that one line reads (r12) ---------------------------------------
    //
    // Where the line after `_v = SafeMath.f(a, b)` is the only one to read _v,
    // once, in every run and before anything that could fail another way, the
    // call is written there: `x = SafeMath.div(SafeMath.mul(a, b), c)` - the
    // form convert gives, now that the check it stopped at stands in the
    // line too. Not where the line would print long.

    void count_names(Value trace, MemoSet<Value>& seen)
    {
        check_stack();
        if (!seen.add(trace))
            return;
        for (const Value l : lines_of(trace)) {
            const auto count = [&](auto&& self, Value v) -> void {
                if (v.is_name(NameKind::TMP)) {
                    if (v.name_id() >= first_name_)
                        ++reads_[v.name_id()];
                    return;
                }
                if ((!v.is_expr() && !v.is_list()) || !v.has_flags(F_VAR))
                    return;
                check_stack();
                for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
                    if (block_at(v, k))
                        count_names(v[k], seen);
                    else
                        self(self, v[k]);
            };
            count(count, l);
        }
    }
    // v evaluates x at once, in the text too: not in a lazy_operand, nor a call's gas
    static bool evaluates(Value v, Value x)
    {
        if (v == x)
            return true;
        if (!v.is_expr())
            return false;
        check_stack();
        for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
            if (!lazy_operand(v, k) && !gas_operand(v, k) && evaluates(v[k], x))
                return true;
        return false;
    }
    // the call first evaluated in line (its checks' only place there): nothing
    // that may fail another way runs before it
    bool runs_first(Value line, Value call)
    {
        std::vector<Event> evs;
        MemoSet<Value> seen, none;
        SmallVec<u32, 8> path;
        if (!events_of(now_of(line), false, 0, path, none, seen, evs))
            return false;
        if (const Check* c = check_of(line))
            evs.push_back(Event{0, 0, {}, true, &c->fail, 1});
        const auto it = std::find_if(evs.begin(), evs.end(), [&](const Event& e) { return !e.root && at_path(now_of(line), e.path) == call; });
        if (it == evs.end())
            return false;
        const auto within = [&](const Event& e) {
            return !e.root && e.path.size() >= it->path.size() && std::equal(it->path.begin(), it->path.end(), e.path.begin());
        };
        for (const Event& e : evs) {
            if (within(e))
                continue;
            for (const Event& y : evs)
                if (within(y) && !alike_events(e, y) && !before(y, e, std::span<const Value>(&line, 1)))
                    return false;
        }
        return true;
    }
    static Value at_path(Value v, const SmallVec<u32, 8>& path)
    {
        for (const u32 k : path)
            v = v[k];
        return v;
    }
    Value fold_block(Value trace, u32 depth)
    {
        check_stack();
        if (const Value* r = folded_.find(trace))
            return *r;
        Values lines = values();
        lines.assign(trace.begin(), trace.end());
        bool changed = false;
        for (Value& l : lines) {
            const Value n = with_blocks(l, [&](Value t) { return fold_block(t, depth + 1); });
            changed |= n != l;
            l = n;
        }
        Values out = values();
        for (usize i = 0; i < lines.size(); ++i) {
            poll();
            const Value l = lines[i];
            const bool mine = l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && l[0].name_id() >= first_name_ &&
                              l[1].is(Op::SAFEMATH);
            if (mine && i + 1 < lines.size() && lines[i + 1].is_expr()) {
                const auto it = reads_.find(l[0].name_id());
                const Value next = lines[i + 1], now = now_of(next);
                if (it != reads_.end() && it->second == 1 && !kept_.contains(l[0].name_id()) && !now.nil() && evaluates(now, l[0])) {
                    Memo<Value, Value> memo;
                    const Value there = replace_in(now, l[0], l[1], memo);
                    const Value merged = with_now(next, there);
                    if (!simplify::prints_long(std::span<const Value>(&there, 1), depth, kFoldMargin) && runs_first(merged, l[1])) {
                        lines[i + 1] = merged;
                        changed = true;
                        continue;
                    }
                }
            }
            out.push_back(l);
        }
        const Value r = changed ? mk_trace(std::span<const Value>(out.data(), out.size())) : trace;
        folded_.put(trace, r);
        return r;
    }
    // (a line is folded into up to 240 - this many characters)
    static constexpr u32 kFoldMargin = 100;

public:
    // the names the calls placed are given: from this id on (none of the
    // contract's), numbered again by the caller
    void names_from(u32 id) { first_name_ = next_name_ = id; }
    u32 first_name() const noexcept { return first_name_; }
    u32 next_name() const noexcept { return next_name_; }

    // the checks left of a function's ast, made calls where they stand
    // (entry: the lines run before it)
    Value placed(Value trace, Value entry)
    {
        const u32 before = next_name_;
        const usize first_site = sites.size();
        Apart apart(trace, entry, first_name_ + kApart);
        apart_ = &apart;
        kept_.clear();
        {
            MemoSet<Value> seen;
            std::vector<u32> ids;
            site_ids(trace, seen, ids);
            for (const u32 id : ids)
                if (id < sites.size())
                    keep_names(sites[id]);
        }
        const Value in = apart.split(trace);
        guards_.clear();
        count_reads(in, guards_);
        // (the variables are the function's own: what is known of them, and of
        // its lines by them)
        words_in(in, entry);
        placed_ = {};
        held_ix_ = {};
        held_.clear();
        left_.clear();
        ways_ = kMaxWaysTried;
        way_names_.clear();
        const Value ways = every_way(in);
        if (ways != in) {
            guards_.clear();
            count_reads(ways, guards_);
        }
        Value out = without_left(place_block(ways));
        // (the checks no read was found of: once more, by the words read from
        // memory too - Words)
        if (leaves_check(out) && words_in(out, entry, true)) {
            placed_ = {};
            held_ix_ = {};
            held_.clear();
            left_.clear();
            ways_ = kMaxWaysTried;
            guards_.clear();
            count_reads(out, guards_);
            if (const Value more = every_way(out); more != out) {
                out = more;
                guards_.clear();
                count_reads(out, guards_);
            }
            out = without_left(place_block(out));
        }
        words_in(NIL, NIL);
        apart_ = nullptr;
        if (out == in && next_name_ == before)
            return trace;
        const Value t = apart.join(out);
        // (the sites made: what they fail with reads variables too, a message's
        // bytes in memory)
        for (usize k = first_site; k < sites.size(); ++k) {
            Site& s = sites[k];
            for (Value* v : {&s.a, &s.b})
                *v = apart.join(*v);
            for (Failure& f : s.fails) {
                f.line = apart.join(f.line);
                f.data = apart.join(f.data);
            }
            for (Value& c : s.conds)
                c = apart.join(c);
            // (its lines as they were split: a second pass meets them so)
        }
        reads_.clear();
        MemoSet<Value> seen;
        count_names(t, seen);
        folded_ = {};
        return fold_block(t, 0);
    }
    // a line of the trace is an operation's check, by its failure or by what
    // it compares
    bool leaves_check(Value trace)
    {
        check_stack();
        for (const Value l : lines_of(trace)) {
            poll();
            const Check* c = check_of(l);
            if (!c) {
                for (u32 k = 0; k < l.size(); ++k)
                    if (l.is_expr() && block_at(l, k) && leaves_check(l[k]))
                        return true;
                continue;
            }
            const Value cond = c->cond;
            const Failure fail = c->fail;
            if (fails_overflow(fail))
                return true;
            if (fail.kind == FailKind::Panic)
                continue;
            const Value one[] = {cond};
            for (const Value p : cond.is(Op::OR) ? cond.args() : std::span<const Value>(one)) {
                SmallVec<Form, 4> forms;
                forms_of(p, fail, forms);
                if (!forms.empty())
                    return true;
            }
        }
        return false;
    }
    // the words of a function's variables, what word() reads them as (NIL:
    // none); whether looking for them deep gave one
    bool words_in(Value trace, Value entry, bool deep = false)
    {
        words_.clear();
        twins_.clear();
        plain_ = {};
        if (trace.nil())
            return false;
        Words words(*this, trace, entry, deep);
        words.put(words_);
        twins_ = std::move(words.twins);
        return words.more;
    }
    Value word(Value v) { return plain(v); }
    // the trace without the lines that set the variables whose reads are a
    // call's result now, where nothing reads them any more
    Value without_left(Value trace)
    {
        if (left_.empty())
            return trace;
        std::unordered_map<u32, u32> reads;
        count_reads(trace, reads);
        std::erase_if(left_, [&](u32 id) { return reads.contains(id) || kept(Value::name(NameKind::TMP, id)); });
        if (left_.empty())
            return trace;
        const auto without = [&](auto&& self, Value t) -> Value {
            check_stack();
            Values out = values();
            bool changed = false;
            for (const Value l : t.args()) {
                if (l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && left_.contains(l[0].name_id()) && !contains_safemath(l[1])) {
                    changed = true;
                    continue;
                }
                const Value n = with_blocks(l, [&](Value b) { return self(self, b); });
                changed |= n != l;
                out.push_back(n);
            }
            return changed ? mk_trace(std::span<const Value>(out.data(), out.size())) : t;
        };
        return without(without, trace);
    }

private:
    Memo<Value, Value> arith_, plain_, placed_, folded_;
    static constexpr u32 kApart = 1u << 28;  // (the names Apart makes, past every other)
    const Apart* apart_ = nullptr;
    std::unordered_map<u32, Value> words_;  // (a variable -> the word it is: Words)
    std::unordered_map<u32, Value> twins_;  // (a variable -> an earlier one that holds the same)
    std::unordered_set<u32> left_;          // (those a call's result was read by before)
    std::unordered_set<u32> kept_;          // (those a failure's data reads: keep_names)
    Memo<Value, u32> held_ix_;             // a line -> its results in held_
    std::vector<std::vector<u64>> held_;   // sorted
    std::unordered_map<u32, u32> reads_, guards_;  // (a variable -> its reads)
    u32 first_name_ = 0, next_name_ = 0;

    // ---- the order of the failures -------------------------------------------------------
    //
    // An event: a way a run of the lines may stop - a call's checks, where the
    // call is first evaluated (not past: its checks passed), or a check's own
    // failure. Its key: where its checks were in the original (the sites are
    // made in the order of their checks; a check left as it is, after the site
    // being made). Two events that fail alike may run in any order; two that
    // don't must run as the original did, in the trace machine and in the
    // printed text alike - which evaluate a call's operands before its checks,
    // its a before its b, a check's condition before its failure, the lines in
    // order (the operands of other operations: an order the text may print
    // otherwise, as the algebra sorts them).
    struct Event {
        u64 key = 0;
        usize line = 0;
        SmallVec<u32, 8> path;  // where in the line's evaluated part
        bool root = false;      // the check line's own failure: after its condition
        const Failure* fails = nullptr;
        usize nfails = 0;
    };

    // the calls v evaluated first (operands first, the machine's order) that
    // may fail there; false when one's first evaluation depends on a condition
    // (a lazy_operand: the second operand of an `and`, an `or`): a call there
    // runs on some paths only
    bool events_of(Value v, bool lazy_ctx, usize line, SmallVec<u32, 8>& path, const MemoSet<Value>& passed,
                   MemoSet<Value>& seen, std::vector<Event>& out)
    {
        check_stack();
        if (!v.is_expr() || !contains_safemath(v))
            return true;
        for (u32 k = 0; k < v.size(); ++k) {
            path.push_back(k);
            const bool ok = events_of(v[k], lazy_ctx || lazy_operand(v, k), line, path, passed, seen, out);
            path.pop_back();
            if (!ok)
                return false;
        }
        if (v.is(Op::SAFEMATH) && !passed.contains(v) && !seen.contains(v)) {
            if (lazy_ctx)
                return false;
            seen.add(v);
            const usize id = usize(v[0].small_val());
            if (id >= sites.size())
                return false;
            out.push_back(Event{id, line, path, false, sites[id].fails.data(), sites[id].fails.size()});
        }
        return true;
    }

    static bool alike_events(const Event& e, const Event& f) noexcept
    {
        for (usize a = 0; a < e.nfails; ++a)
            for (usize b = 0; b < f.nfails; ++b)
                if (!alike(e.fails[a], f.fails[b]))
                    return false;
        return true;
    }

    // e runs before f in every run, the machine's and the text's
    static bool before(const Event& e, const Event& f, std::span<const Value> region)
    {
        if (e.line != f.line)
            return e.line < f.line;
        if (e.root || f.root)
            return f.root && !e.root;
        usize d = 0;
        while (d < e.path.size() && d < f.path.size() && e.path[d] == f.path[d])
            ++d;
        if (d == f.path.size())
            return d < e.path.size();  // e among f's operands
        if (d == e.path.size())
            return false;  // f among e's
        Value n = now_of(region[e.line]);
        for (usize k = 0; k < d; ++k)
            n = n[e.path[k]];
        return n.is(Op::SAFEMATH) && e.path[d] < f.path[d];
    }

    // the region's runs stop as the original's: of two events that don't fail
    // alike, the one whose checks came first (the lower key) runs first
    bool ordered(std::span<const Value> region, const MemoSet<Value>& passed, u64 site)
    {
        std::vector<Event> evs;
        MemoSet<Value> seen;
        for (usize l = 0; l < region.size(); ++l) {
            poll();
            SmallVec<u32, 8> path;
            if (!events_of(now_of(region[l]), false, l, path, passed, seen, evs))
                return false;
            if (const Check* c = check_of(region[l]))
                evs.push_back(Event{site + 1 + l, l, {}, true, &c->fail, 1});
        }
        for (const Event& x : evs)
            for (const Event& y : evs)
                if (x.key < y.key && !alike_events(x, y) && !before(x, y, region))
                    return false;
        return true;
    }

    // the calls v evaluates in every run (not in a lazy_operand: the second
    // operand of an `and`, an `or`)
    void mark_passed(Value v, MemoSet<Value>& passed)
    {
        check_stack();
        if (!v.is_expr() || !contains_safemath(v))
            return;
        for (u32 k = 0; k < v.size(); ++k)
            if (!lazy_operand(v, k))
                mark_passed(v[k], passed);
        if (v.is(Op::SAFEMATH))
            passed.add(v);
    }

    // python _uses: the lines from j on with the call in place of the result,
    // until one changes what it reads - in that one, where it's read before
    // (a write's value, an if's condition); not in a loop that changes it.
    // (r6 47) Past line j's evaluation of the call - every run evaluates it
    // there -: in a line after it, or in a branch of an if j is, that
    // doesn't evaluate the call at once itself, not in a lazy_operand, where
    // the text would print a call whose checks look skipped where the
    // line's left operand stops it (`require x and SafeMath.add(a, b)` in
    // `if SafeMath.add(a, b):`) - they ran, the result is the plain
    // arithmetic's (`require x and a + b`); a line that evaluates it at once
    // before has it everywhere, as python's - but (r12) in a select one arm of
    // which has a call and the other would get one: plain, it prints as the
    // `min(a, b)` it is (two calls, that may revert in the other order, as
    // its arithmetic: output's as_select)
    void uses(const Values& lines, usize j, Value res, Value call, Values& out)
    {
        // (first: line j's own operands; later: what runs past them)
        Memo<Value, Value> first_memo, later_memo, memo_after;
        usize at = j;
        auto replace = [&](Value v) {
            const bool first = at == j, block = v.is(Op::IF, 3) || v.is(Op::MERGED_IF, 3) || v.is(Op::WHILE);
            Memo<Value, Value>& memo = first ? first_memo : later_memo;
            if (!block)
                return first || eager_in(v, res) ? replace_in(v, res, call, memo, !first)
                                                 : replace_after(v, res, call, later_memo, memo_after);
            // (an if, a loop: its own operands as the line evaluates them,
            // the lines of its branches or body each as above)
            const bool eager = first || eager_in(v, res);
            SmallVec<Value, 8> ops;
            bool changed = false;
            for (const Value c : v.children()) {
                const Value nc = c.is_list() ? replace_after(c, res, call, later_memo, memo_after)
                                 : eager     ? replace_in(c, res, call, memo, !first)
                                             : replace_after(c, res, call, later_memo, memo_after);
                changed |= nc != c;
                ops.push_back(nc);
            }
            if (!changed)
                return v;
            const Value nl = mk_like(v, ops.span());
            cx().pcs.inherit(nl, v);
            return nl;
        };
        for (usize k = j; k < lines.size(); ++k) {
            at = k;
            poll();
            const Value line = lines[k];
            if (k - j >= kMaxUses) {
                ++capped_uses;
                out.insert(out.end(), lines.begin() + isize(k), lines.end());
                return;
            }
            const bool changes = simplify::affects(line, res);
            if (changes && (line.is(Op::WHILE) || line.is(Op::LOOP_PATH))) {
                out.insert(out.end(), lines.begin() + isize(k), lines.end());
                return;
            }
            if (changes && (line.is(Op::IF, 3) || line.is(Op::MERGED_IF, 3))) {
                const Value ops[] = {replace(line[0]), line[1], line[2]};
                const Value nl = mk_like(line, ops);
                cx().pcs.inherit(nl, line);
                out.push_back(nl);
                out.insert(out.end(), lines.begin() + isize(k) + 1, lines.end());
                return;
            }
            out.push_back(replace(line));
            if (changes) {
                out.insert(out.end(), lines.begin() + isize(k) + 1, lines.end());
                return;
            }
        }
    }

    // the two values the select v is one of, b ^ c * (a ^ b): b and a (NIL:
    // no such one)
    static std::pair<Value, Value> arms_of(Value v)
    {
        if (v.is(Op::XOR, 2))
            for (u32 i = 0; i < 2; ++i) {
                const Value b = v[i], m = v[1 - i];
                if (!m.is(Op::MUL))
                    continue;
                for (const Value x : m.args())
                    if (x.is(Op::XOR, 2) && (x[0] == b || x[1] == b))
                        return {b, x[0] == b ? x[1] : x[0]};
            }
        return {};
    }

    // v with old read as with (later: past a line that evaluated it - a select
    // that would have a call in both arms left as it is)
    Value replace_in(Value v, Value old, Value with, Memo<Value, Value>& memo, bool later = false)
    {
        check_stack();
        if (v == old)
            return with;
        if (!v.is_expr() && !v.is_list())
            return v;
        if (const Value* r = memo.find(v))
            return *r;
        SmallVec<Value, 8> args;
        bool changed = false;
        for (const Value a : v.children()) {
            const Value na = replace_in(a, old, with, memo, later);
            changed |= na != a;
            args.push_back(na);
        }
        Value r = v;
        if (changed) {
            r = mk_like(v, args.span());
            const auto [b, a] = later ? arms_of(r) : std::pair<Value, Value>{};
            if (!b.nil() && contains_safemath(a) && contains_safemath(b))
                r = v;
            else
                cx().pcs.inherit(r, v);
        }
        memo.put(v, r);
        return r;
    }

    // (r6 47) the line v evaluates x at once: not in a lazy_operand, not in
    // its branches or body (the traces in it: their lines' own)
    static bool eager_in(Value v, Value x)
    {
        check_stack();
        if (v == x)
            return true;
        if (!v.is_expr())
            return false;
        u32 k = 0;
        for (const Value c : v.children()) {
            if (!lazy_operand(v, k) && eager_in(c, x))
                return true;
            ++k;
        }
        return false;
    }
    // v (a line or a trace past the call's evaluation) with the call in place
    // of the result where it is evaluated at once - each line of a trace in
    // it that evaluates it at once itself everywhere (replace_in) - and the
    // result as it is in the lazy operands (memo: replace_in's; after: this)
    Value replace_after(Value v, Value old, Value with, Memo<Value, Value>& memo, Memo<Value, Value>& after)
    {
        check_stack();
        if (v == old)
            return with;
        if (!v.is_expr() && !v.is_list())
            return v;
        if (const Value* r = after.find(v))
            return *r;
        SmallVec<Value, 8> args;
        bool changed = false;
        u32 k = 0;
        for (const Value a : v.children()) {
            Value na = a;
            if (v.is_list())
                na = eager_in(a, old) ? replace_in(a, old, with, memo, true) : replace_after(a, old, with, memo, after);
            else if (!lazy_operand(v, k))
                na = replace_after(a, old, with, memo, after);
            ++k;
            changed |= na != a;
            args.push_back(na);
        }
        Value r = v;
        if (changed) {
            r = mk_like(v, args.span());
            cx().pcs.inherit(r, v);
        }
        after.put(v, r);
        return r;
    }

    Memo<Value, u32> fail_ix_, check_ix_;  // a line -> 1 + its index in fails_ / checks_, 0: none
    std::deque<Failure> fails_;
    std::deque<Check> checks_;
    Memo<Value, Value> blocks_;  // a trace -> its block
    Memo<Value, u8> has_sm_;     // contains_safemath
};

// ---- the table -------------------------------------------------------------------------

// ---- a product's check without its a != 0 (r12) -----------------------------------------
//
// `b != a * b / a` says that a * b wraps where a isn't 0, and for a = 0 fails
// where b isn't: made of a site whose path knows a isn't 0 - the bytecode's
// own `a != 0` dropped there by the simplifier (a division by a, or a test of
// it, comes before) -, the function printed would be false for a = 0, which no
// checked product fails on. Where every path to the site's calls proves its a
// isn't 0, the check with its a != 0 is the same one there, and says it for
// every a and b: the site's key takes it. Elsewhere it stays: what the
// bytecode checks, a = 0 included.
//
// The proof, on the asts as rewritten: a walk of each with the conditions
// that hold (the ifs' and the checks' on the way, those of the SafeMath calls
// every run has evaluated), each dropped by a line that may change what it
// reads (lot 7's affects); a isn't 0 by its range, or by one of them.
class NonZero {
public:
    NonZero(std::vector<Site>& sites, const ExactConds& exact) : sites_(sites), wanted_(sites.size(), 0)
    {
        for (usize k = 0; k < sites.size(); ++k)
            for (const KeyCheck& c : sites[k].key)
                if (!c.exact && sites[k].op == Arith::Mul && exact.unguarded(c.cond)) {
                    wanted_[k] = 1;
                    any_ = true;
                }
    }
    bool any() const noexcept { return any_; }
    // (open: a word with the variables in it written out, Rewriter::plain)
    void walk(Value trace, const std::function<Value(Value)>& open)
    {
        std::vector<Value> known;
        open_ = &open;
        lines(trace, known);
        open_ = nullptr;
    }
    // the keys of the sites proven, with their a != 0
    void guard(const ExactConds& exact)
    {
        for (usize k = 0; k < sites_.size(); ++k)
            if (wanted_[k] == 2 && !failed_)
                for (KeyCheck& c : sites_[k].key)
                    if (!c.exact && exact.unguarded(c.cond)) {
                        c.cond = exact.of(Arith::Mul)[0];
                        c.exact = true;
                    }
    }

private:
    static constexpr usize kMaxKnown = 128, kMaxLines = 400000;

    void lines(Value trace, std::vector<Value>& known)
    {
        check_stack();
        for (const Value l : lines_of(trace)) {
            poll();
            if (++seen_ > kMaxLines) {
                failed_ = true;
                return;
            }
            if (!l.is_expr())
                continue;
            const bool branches = l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3);
            const bool loop = l.is(Op::WHILE) || l.is(Op::LOOP_PATH);
            if (loop) {
                // (a head any iteration may come to)
                forget(l, known);
                for (u32 k = 0; k < l.size(); ++k)
                    if (block_at(l, k)) {
                        std::vector<Value> in = known;
                        if (l.is(Op::WHILE))
                            learn(l[0], in);
                        lines(l[k], in);
                    } else {
                        calls(l[k], known, false);
                    }
                continue;
            }
            for (u32 k = 0; k < l.size(); ++k)
                if (!block_at(l, k))
                    calls(l[k], known, true);
            if (branches) {
                std::vector<Value> t = known, f = known;
                learn(l[0], t);
                learn(alg::iszero(l[0]), f);
                lines(l[1], t);
                lines(l[2], f);
                const bool te = simplify::ends(l[1]), fe = simplify::ends(l[2]);
                if (te != fe) {
                    // (past it: the branch that goes on)
                    known = te ? std::move(f) : std::move(t);
                    continue;
                }
                forget(l, known);
                continue;
            }
            forget(l, known);
            if (l.is(Op::REQUIRE) || l.is(Op::ASSERT, 1))
                learn(l[0], known);
        }
    }
    static void forget(Value l, std::vector<Value>& known)
    {
        std::erase_if(known, [&](Value c) { return simplify::affects(l, c); });
    }
    void learn(Value cond, std::vector<Value>& known) const
    {
        if (cond.is(Op::AND)) {
            for (const Value c : cond.args())
                learn(c, known);
            return;
        }
        if (cond.is_int())
            return;
        const auto put = [&](Value c) {
            if (known.size() >= kMaxKnown)
                known.erase(known.begin());
            known.push_back(c);
        };
        put(cond);
        if (const Value c = (*open_)(cond); c != cond && !c.is_int())
            put(c);
    }
    // the calls v evaluates: a wanted site's a proven not 0 or not, what the
    // checks they passed say (sure: where every run evaluates them) known
    void calls(Value v, std::vector<Value>& known, bool sure)
    {
        if (!v.is_expr() && !v.is_list())
            return;
        check_stack();
        for (u32 k = 0; k < v.size(); ++k)
            calls(v[k], known, sure && !Rewriter::lazy_operand(v, k));
        if (!v.is(Op::SAFEMATH))
            return;
        const usize id = usize(v[0].small_val());
        if (id >= sites_.size())
            return;
        const Site& s = sites_[id];
        if (wanted_[id] == 1 || wanted_[id] == 2) {
            // (its a as the site was found, or as the call has it now: a variable
            // that a checked sum was set to reads as the sum's own since)
            bool ok = nonzero_by(s.a, known) || nonzero_by((*open_)(s.a), known);
            if (!ok && v.size() > 1 && v[1] != s.a)
                ok = nonzero_by(v[1], known) || nonzero_by((*open_)(v[1]), known);
            wanted_[id] = ok ? 2 : 3;
            if (ok && sure)
                learn(alg::to_bool(s.a), known);
        }
        if (sure)
            for (const Value c : s.conds)
                learn(alg::iszero(c), known);
    }
    std::vector<Site>& sites_;
    const std::function<Value(Value)>* open_ = nullptr;
    std::vector<u8> wanted_;  // 1: wanted, 2: proven at each call seen, 3: not at one
    bool any_ = false, failed_ = false;
    usize seen_ = 0;
};

// the distinct functions of the Free sites, in the order they're found
std::vector<FnKey> free_keys(const std::vector<Site>& sites)
{
    std::vector<FnKey> out;
    for (const Site& s : sites) {
        if (s.shape != Shape::Free)
            continue;
        if (std::none_of(out.begin(), out.end(), [&](const FnKey& f) { return f.op == s.op && same_checks(f.checks, s.key); }))
            out.push_back(FnKey{s.op, s.key});
    }
    return out;
}

// The sites' functions (python rewrite's keys): a Free site's its checks'
// (the same checks, the same function); any other site's the first Free
// one it joins (join_of), else its own - a number's checks, those of a Same
// or Vanished site the second pass couldn't leave (as before: proven at its
// operands). In the order their first site is found.
struct Keys {
    std::vector<FnKey> keys;
    std::vector<u32> key_of;  // per site
};

Keys assign_keys(const std::vector<Site>& sites)
{
    const std::vector<FnKey> free = free_keys(sites);
    Keys r;
    r.key_of.resize(sites.size());
    std::vector<u32> placed(free.size(), UINT32_MAX);
    for (u32 s = 0; s < sites.size(); ++s) {
        const Site& site = sites[s];
        std::optional<usize> f;
        if (site.shape == Shape::Free) {
            for (usize k = 0; k < free.size() && !f; ++k)
                if (free[k].op == site.op && same_checks(free[k].checks, site.key))
                    f = k;
        } else {
            f = join_of(site, free);
        }
        if (f) {
            if (placed[*f] == UINT32_MAX) {
                placed[*f] = u32(r.keys.size());
                r.keys.push_back(free[*f]);
            }
            r.key_of[s] = placed[*f];
            continue;
        }
        u32 k = 0;
        for (; k < r.keys.size(); ++k)
            if (r.keys[k].op == site.op && same_checks(r.keys[k].checks, site.key))
                break;
        if (k == r.keys.size())
            r.keys.push_back(FnKey{site.op, site.key});
        r.key_of[s] = k;
    }
    return r;
}

// The sites' functions (python rewrite's keys, names, varying): fn_of[site].
void make_table(const std::vector<Site>& sites, const Keys& ks, Table& table, std::vector<u32>& fn_of,
                std::vector<std::vector<Value>>& site_data)
{
    // the distinct functions, in the order they're found
    struct Key {
        Arith op;
        const std::vector<KeyCheck>* checks;
        std::vector<u32> sites;
    };
    std::vector<Key> keys;
    for (const FnKey& f : ks.keys)
        keys.push_back(Key{f.op, &f.checks, {}});
    const std::vector<u32>& key_of = ks.key_of;
    for (u32 s = 0; s < sites.size(); ++s)
        keys[key_of[s]].sites.push_back(s);
    // the block's order: by op, then as found; numbered per op
    std::vector<u32> fn_of_key(keys.size());
    for (const Arith op : {Arith::Add, Arith::Sub, Arith::Mul, Arith::Div, Arith::Mod, Arith::Inc, Arith::Dec, Arith::SAdd,
                           Arith::SSub, Arith::SMul}) {
        u32 n = 0;
        for (u32 k = 0; k < keys.size(); ++k) {
            if (keys[k].op != op)
                continue;
            const Key& key = keys[k];
            const Site& first = sites[key.sites[0]];
            Table::Fn fn;
            fn.op = op;
            fn.number = ++n;
            fn.params = params_of(op);
            fn.result = result_of(op);
            for (usize c = 0; c < key.checks->size(); ++c) {
                const KeyCheck& kc = (*key.checks)[c];
                Table::Check ch;
                ch.cond = kc.cond;
                ch.kind = kc.kind;
                ch.panic = kc.panic;
                // a message parameter where the sites revert with other data
                bool varying = false;
                if (kc.kind == FailKind::Error || kc.kind == FailKind::Panic)
                    for (const u32 s : key.sites)
                        varying = varying || sites[s].fails[c].data != first.fails[c].data;
                // (data that isn't exactly the message's encoding - what memory
                // held past the string - is each call's: printed with it, where its
                // expression means what it does at the site)
                if (kc.kind == FailKind::Error && !exact_error(first.fails[c].data))
                    varying = true;
                if (varying)
                    ch.message = fn.messages++;
                else
                    ch.fail = first.fails[c].line;
                fn.checks.push_back(ch);
            }
            fn_of_key[k] = u32(table.fns.size());
            table.fns.push_back(std::move(fn));
        }
    }
    fn_of.resize(sites.size());
    site_data.assign(sites.size(), {});
    for (u32 s = 0; s < sites.size(); ++s) {
        fn_of[s] = fn_of_key[key_of[s]];
        const Table::Fn& fn = table.fns[fn_of[s]];
        for (usize c = 0; c < fn.checks.size(); ++c)
            if (fn.checks[c].message)
                site_data[s].push_back(sites[s].fails[c].data);
    }
}

// the sites' calls as the table's: SAFEMATH(site, a, b) -> SAFEMATH(n, a, b, d...)
class Finish {
public:
    Finish(const std::vector<u32>& fn_of, const std::vector<std::vector<Value>>& data) : fn_of_(fn_of), data_(data) {}
    Value operator()(Value v)
    {
        check_stack();
        if (!v.is_expr() && !v.is_list())
            return v;
        if (!has_safemath(v))
            return v;
        if (const Value* r = memo_.find(v))
            return *r;
        SmallVec<Value, 8> args;
        bool changed = false;
        for (const Value a : v.children()) {
            const Value na = (*this)(a);
            changed |= na != a;
            args.push_back(na);
        }
        Value r = v;
        if (v.is(Op::SAFEMATH)) {
            const u32 site = u32(args[0].small_val());
            SmallVec<Value, 6> ops;
            ops.push_back(Value::small(fn_of_[site]));
            for (usize k = 1; k < args.size(); ++k)
                ops.push_back(args[k]);
            for (const Value d : data_[site])
                ops.push_back(d);
            r = mk(Op::SAFEMATH, ops.span());
        } else if (changed) {
            r = mk_like(v, args.span());
            cx().pcs.inherit(r, v);
        }
        memo_.put(v, r);
        return r;
    }

private:
    bool has_safemath(Value v)
    {
        check_stack();
        if (v.is(Op::SAFEMATH))
            return true;
        if (const u8* m = seen_.find(v))
            return *m == 2;
        bool r = false;
        for (const Value c : v.children())
            if ((c.is_expr() || c.is_list()) && has_safemath(c)) {
                r = true;
                break;
            }
        seen_.put(v, r ? 2 : 1);
        return r;
    }
    const std::vector<u32>& fn_of_;
    const std::vector<std::vector<Value>>& data_;
    Memo<Value, Value> memo_;
    Memo<Value, u8> seen_;
};

bool mentions_safemath(Value v, Memo<Value, u8>& memo)
{
    check_stack();
    if (v.is(Op::SAFEMATH))
        return true;
    if (!v.is_expr() && !v.is_list())
        return false;
    if (const u8* m = memo.find(v))
        return *m == 2;
    bool r = false;
    for (const Value c : v.children())
        if (mentions_safemath(c, memo)) {
            r = true;
            break;
        }
    memo.put(v, r ? 2 : 1);
    return r;
}

// A function of the table with a message is a function's require, shown
// there, when that function only calls it, at this many places at most.
constexpr u32 kMaxOwnSites = 2;

// the last id of the _N names v has, 0 for none
u32 last_name(Value v, MemoSet<Value>& seen)
{
    if (v.is_name(NameKind::TMP))
        return v.name_id();
    if ((!v.is_expr() && !v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v))
        return 0;
    check_stack();
    u32 n = 0;
    for (const Value c : v.children())
        n = std::max(n, last_name(c, seen));
    return n;
}

// t with its names from id `first` on numbered: the lowest ids it has none
// of, in the order its lines set them
Value number_names(Value t, Value entry, u32 first)
{
    std::unordered_set<u32> used;
    std::vector<u32> made;
    MemoSet<Value> seen;
    const auto look = [&](auto&& self, Value v) -> void {
        if (v.is_name(NameKind::TMP)) {
            if (used.insert(v.name_id()).second && v.name_id() >= first)
                made.push_back(v.name_id());
            return;
        }
        if ((!v.is_expr() && !v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v))
            return;
        check_stack();
        for (const Value c : v.children())
            self(self, c);
    };
    look(look, entry);
    look(look, t);
    if (made.empty())
        return t;
    std::unordered_map<u32, Value> to;
    u32 next = 1;
    for (const u32 id : made) {
        while (used.contains(next))
            ++next;
        to.emplace(id, Value::name(NameKind::TMP, next));
        ++next;
    }
    Memo<Value, Value> memo;
    const auto rename = [&](auto&& self, Value v) -> Value {
        if (v.is_name(NameKind::TMP)) {
            const auto it = to.find(v.name_id());
            return it == to.end() ? v : it->second;
        }
        if ((!v.is_expr() && !v.is_list()) || !v.has_flags(F_VAR))
            return v;
        if (const Value* r = memo.find(v))
            return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (const Value c : v.children()) {
            const Value n = self(self, c);
            changed |= n != c;
            args.push_back(n);
        }
        Value r = v;
        if (changed) {
            r = mk_like(v, args.span());
            cx().pcs.inherit(r, v);
        }
        memo.put(v, r);
        return r;
    };
    return rename(rename, t);
}

// a pass of the rewrite over the contract's functions: the asts rewritten
// aside (the sites' numbers in their calls)
struct Pass {
    std::unique_ptr<Rewriter> rw;
    std::vector<std::pair<FunctionInfo*, Value>> done;
};

Pass run_pass(std::span<FunctionInfo> functions, std::span<FunctionInfo> internals, const ExactConds& exact,
              const Policy* policy)
{
    Pass p;
    p.rw = std::make_unique<Rewriter>(exact, policy);
    Memo<Value, u8> seen;
    u32 names = 0;
    MemoSet<Value> named;
    for (const std::span<FunctionInfo> fs : {functions, internals})
        for (const FunctionInfo& f : fs) {
            names = std::max(names, last_name(f.trace, named));
            names = std::max(names, last_name(f.entry.entry_lines, named));
        }
    p.rw->names_from(names + 1);
    for (const std::span<FunctionInfo> fs : {functions, internals})
        for (FunctionInfo& f : fs) {
            poll();
            if (f.problem || !f.trace.is_trace() || mentions_safemath(f.trace, seen))
                continue;
            const Value r = p.rw->placed(p.rw->ast(f.trace), f.entry.entry_lines);
            if (r != f.trace)
                p.done.emplace_back(&f, r);
        }
    return p;
}

// What the second pass leaves as it is (Policy), from the first's sites:
// nullopt when it would leave nothing - the first pass is the rewrite.
std::optional<Policy> second_pass(const Pass& p)
{
    const std::vector<Site>& sites = p.rw->sites;
    Policy pol;
    pol.free = free_keys(sites);
    pol.strict = true;
    bool needed = false;
    for (const Site& s : sites)
        if ((s.shape == Shape::Same || s.shape == Shape::Vanished) && !s.exact() && !join_of(s, pol.free))
            needed = true;
    // the functions of the contract each table function would be called in
    const Keys ks = assign_keys(sites);
    std::vector<std::vector<u32>> fns(ks.keys.size());
    for (u32 d = 0; d < p.done.size(); ++d) {
        MemoSet<Value> seen;
        std::vector<u32> ids;
        site_ids(p.done[d].second, seen, ids);
        for (const u32 id : ids) {
            if (id >= sites.size())
                continue;
            std::vector<u32>& in = fns[ks.key_of[id]];
            if (std::find(in.begin(), in.end(), d) == in.end())
                in.push_back(d);
        }
    }
    // a function with a message, called from one function at one or two
    // places (no library of the contract's: its message the require of that
    // function), each message exactly the text's (printed `revert with
    // '...'`, not the words of memory past it)
    std::vector<u32> count(ks.keys.size(), 0);
    std::vector<u8> exact(ks.keys.size(), 1);
    for (u32 s = 0; s < sites.size(); ++s) {
        const u32 k = ks.key_of[s];
        ++count[k];
        for (const Failure& f : sites[s].fails)
            if (f.kind == FailKind::Error && !exact_error(f.data))
                exact[k] = 0;
    }
    for (u32 s = 0; s < sites.size(); ++s) {
        const u32 k = ks.key_of[s];
        const bool message = std::any_of(ks.keys[k].checks.begin(), ks.keys[k].checks.end(),
                                         [](const KeyCheck& c) { return c.kind == FailKind::Error; });
        if (!message || fns[k].size() != 1 || count[k] > kMaxOwnSites || !exact[k])
            continue;
        for (usize c = 0; c < sites[s].fails.size(); ++c)
            if (sites[s].fails[c].kind == FailKind::Error) {
                pol.keep.add(sites[s].lines[c]);
                needed = true;
            }
    }
    if (!needed)
        return std::nullopt;
    return pol;
}

}  // namespace

std::shared_ptr<const SafeMathTable> rewrite(std::span<FunctionInfo> functions, std::span<FunctionInfo> internals,
                                             const ContractShared&)
{
    // The first pass makes every site it proves. A second, when the first
    // made sites whose functions wouldn't say what they do (a Same or a
    // Vanished site no Free site's function takes) or whose messages belong
    // to one function (a function with a message that one function only
    // calls, at one or two places: its require, shown there), makes the same
    // sites but those - their checks and their arithmetic stay as they are.
    const ExactConds exact;
    Pass first = run_pass(functions, internals, exact, nullptr);
    if (first.rw->sites.empty()) {
        // (no call made; a check that never fails may be gone)
        for (const auto& [f, t] : first.done)
            f->trace = t;
        return nullptr;
    }
    std::optional<Policy> pol = second_pass(first);
    Pass again;
    if (pol)
        again = run_pass(functions, internals, exact, &*pol);
    Rewriter& rw = pol ? *again.rw : *first.rw;
    std::vector<std::pair<FunctionInfo*, Value>>& done = pol ? again.done : first.done;
    if (NonZero proof(rw.sites, exact); proof.any()) {
        for (const auto& [f, t] : done) {
            rw.words_in(t, f->entry.entry_lines);
            proof.walk(t, [&](Value v) { return rw.word(v); });
        }
        rw.words_in(NIL, NIL);
        proof.guard(exact);
    }
    if ((rw.capped_groups || rw.capped_uses || rw.capped_passes) && log_enabled(log_debug))
        try {
            pan::log(log_debug, "panoramix.decompiler",
                     std::format("SafeMath: searched in part ({} runs of checks longer than {}, {} uses past {} lines, "
                                 "{} uses past more than {} checks): those keep their plain arithmetic",
                                 rw.capped_groups, kMaxGroup, rw.capped_uses, kMaxUses, rw.capped_passes, kMaxPassed));
        } catch (...) {
        }
    if (rw.sites.empty()) {
        for (const auto& [f, t] : done)
            f->trace = t;
        return nullptr;
    }
    auto table = std::make_shared<SafeMathTable>();
    std::vector<u32> fn_of;
    std::vector<std::vector<Value>> data;
    make_table(rw.sites, assign_keys(rw.sites), *table, fn_of, data);
    Finish finish(fn_of, data);
    std::vector<Value> asts;
    asts.reserve(done.size());
    for (const auto& [f, t] : done)
        asts.push_back(number_names(finish(t), f->entry.entry_lines, rw.first_name()));
    // (nothing can fail past here)
    for (usize k = 0; k < done.size(); ++k)
        done[k].first->trace = asts[k];
    return table;
}

}  // namespace pan::safemath
