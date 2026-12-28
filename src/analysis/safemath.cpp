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
#include <deque>
#include <format>
#include <memory_resource>
#include <utility>
#include <vector>

#include "decompile.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/identity.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "loops/loops.hpp"
#include "simplify/effects.hpp"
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
        case Arith::Add: return alg::add(a, b);
        case Arith::Sub: return alg::sub(a, b);
        case Arith::Mul: return alg::mul(a, b);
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

// ---- the sites -------------------------------------------------------------------------

struct KeyCheck {
    Value cond;  // abstract
    FailKind kind = FailKind::Revert;
    u32 panic = 0, reason = 0;
    bool operator==(const KeyCheck&) const = default;
};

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
    const bool both = op == Arith::Add || op == Arith::Sub || op == Arith::Mul;
    if (!p1 || (both && !p0))
        return Shape::Vanished;
    if (a.is_int() || b.is_int())
        return Shape::Constant;
    return Shape::Free;
}

// The first of keys whose function, called with s's operands, checks what s
// checks: the same failures, each condition at a and b s's own - proven as
// call() proves a site's (the same normal form), both through the local
// rules of the expressions first (simplify_exp: the same values; the
// function's `b != a * b / a and a` at a = 10^9 is `(...) & 1` to the
// algebra, the site's condition the comparison).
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
        for (usize c = 0; c < f.checks.size() && ok; ++c) {
            const Value mine = (*back)(f.checks[c].cond);
            ok = alg::same_value(mine, s.conds[c]) ||
                 alg::same_value(simplify::simplify_exp(mine), simplify::simplify_exp(s.conds[c]));
        }
        if (ok)
            return k;
    }
    return std::nullopt;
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

// The rewrite of the asts (python block / inside / _convert / _call / _uses):
// each distinct trace once, each line's check and failure once (memoized).
class Rewriter {
public:
    explicit Rewriter(const Policy* policy = nullptr) : policy_(policy) {}

    std::vector<Site> sites;
    // the times a cap narrowed the search: a run of checks longer than a
    // group, a use past kMaxUses lines, more than kMaxPassed checks before
    // a use (diagnostics: see the caps)
    usize capped_groups = 0, capped_uses = 0, capped_passes = 0;

    Value ast(Value trace) { return block(trace); }

private:
    const Policy* policy_;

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
        if (policy_) {
            // (a second pass: what the first said to leave as it is)
            if (policy_->strict && (s.shape == Shape::Same || s.shape == Shape::Vanished) &&
                !join_of(s, policy_->free))
                return std::nullopt;
            for (const Value l : s.lines)
                if (policy_->keep.contains(l))
                    return std::nullopt;
        }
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
    Value replace_in(Value v, Value old, Value with, Memo<Value, Value>& memo, bool later)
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

// the distinct functions of the Free sites, in the order they're found
std::vector<FnKey> free_keys(const std::vector<Site>& sites)
{
    std::vector<FnKey> out;
    for (const Site& s : sites) {
        if (s.shape != Shape::Free)
            continue;
        if (std::none_of(out.begin(), out.end(), [&](const FnKey& f) { return f.op == s.op && f.checks == s.key; }))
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
                if (free[k].op == site.op && free[k].checks == site.key)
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
            if (r.keys[k].op == site.op && r.keys[k].checks == site.key)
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
    for (const Arith op : {Arith::Add, Arith::Sub, Arith::Mul, Arith::Div, Arith::Mod, Arith::Inc, Arith::Dec}) {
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

// a pass of the rewrite over the contract's functions: the asts rewritten
// aside (the sites' numbers in their calls)
struct Pass {
    std::unique_ptr<Rewriter> rw;
    std::vector<std::pair<FunctionInfo*, Value>> done;
};

Pass run_pass(std::span<FunctionInfo> functions, std::span<FunctionInfo> internals, const Policy* policy)
{
    Pass p;
    p.rw = std::make_unique<Rewriter>(policy);
    Memo<Value, u8> seen;
    for (const std::span<FunctionInfo> fs : {functions, internals})
        for (FunctionInfo& f : fs) {
            poll();
            if (f.problem || !f.trace.is_trace() || mentions_safemath(f.trace, seen))
                continue;
            const Value r = p.rw->ast(f.trace);
            if (r != f.trace)
                p.done.emplace_back(&f, r);
        }
    return p;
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
        if ((s.shape == Shape::Same || s.shape == Shape::Vanished) && !join_of(s, pol.free))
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
    Pass first = run_pass(functions, internals, nullptr);
    if (first.rw->sites.empty())
        return nullptr;
    std::optional<Policy> pol = second_pass(first);
    Pass again;
    if (pol)
        again = run_pass(functions, internals, &*pol);
    Rewriter& rw = pol ? *again.rw : *first.rw;
    std::vector<std::pair<FunctionInfo*, Value>>& done = pol ? again.done : first.done;
    if ((rw.capped_groups || rw.capped_uses || rw.capped_passes) && log_enabled(log_debug))
        try {
            pan::log(log_debug, "panoramix.decompiler",
                     std::format("SafeMath: searched in part ({} runs of checks longer than {}, {} uses past {} lines, "
                                 "{} uses past more than {} checks): those keep their plain arithmetic",
                                 rw.capped_groups, kMaxGroup, rw.capped_uses, kMaxUses, rw.capped_passes, kMaxPassed));
        } catch (...) {
        }
    if (rw.sites.empty())
        return nullptr;
    auto table = std::make_shared<SafeMathTable>();
    std::vector<u32> fn_of;
    std::vector<std::vector<Value>> data;
    make_table(rw.sites, assign_keys(rw.sites), *table, fn_of, data);
    Finish finish(fn_of, data);
    std::vector<Value> asts;
    asts.reserve(done.size());
    for (const auto& [f, t] : done)
        asts.push_back(finish(t));
    // (nothing can fail past here)
    for (usize k = 0; k < done.size(); ++k)
        done[k].first->trace = asts[k];
    return table;
}

}  // namespace pan::safemath
