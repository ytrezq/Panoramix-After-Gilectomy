// A truth value named for one read (round 12): the last rewrite of an ast, after
// one_name.
//
// A condition of several parts - `require(a || owner == msg.sender)` - is
// computed part by part: the arms of a test each leave their truth value where
// they meet, for the next test. The folder writes each such meeting as what it
// computes, `v = a or b`, and v is read once, by the line after it:
//
//     _4 = _3 or owner == caller
//     if not _4:                          if not (_3 or owner == caller):
//         revert with 'not allowed'           revert with 'not allowed'
//
// Here the line that names it goes and the next one has the whole condition, as
// the source has it: a test, a check, a value set, stored or returned. A test is
// then written with the fewest `not`s: `if not (not a or not b)` is `if a and b`
// - each side evaluated where it was, the second for the same outcome of the
// first (`tidied`: a and b are not both so exactly when one of them isn't).
//
// Exact: v is a variable each read of which comes right after a line that sets
// it to a truth value, each such line read once (all of this counted over the
// whole ast): no other line needs v. Between that line and its read there are
// only lines that name other truth values (kBack at most), none of which sets
// what v's value reads: evaluated at the read, it is what it was. An expression
// that may fail (a SafeMath call) moves past no other line and stays the first
// thing the next one evaluates, in every run - not a side of an `and` or an `or`
// that may be skipped. A line that would then print past the long line's width
// keeps the name.
//
// So is any value a variable is given for the `return` right after it alone - the
// result each arm of a function leaves where they meet, each then returning it:
// `_31 = _7 / 10000`, `return _31` is `return _7 / 10000`. But none read in memory,
// a truth value either: its word has a name, the bytes returned would not.
#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "output/fold.hpp"
#include "output/output.hpp"

namespace pan::output {

namespace {

class OneRead {
public:
    explicit OneRead(const TraceContext& ctx) : ctx_(ctx) {}

    Value run(Value ast)
    {
        look(ast);
        if (steps_ > kMaxSteps || std::none_of(vars_.begin(), vars_.end(), [](const auto& v) { return once(v.second); }))
            return ast;
        return lines(ast, 0);
    }

private:
    static constexpr u64 kMaxSteps = u64(1) << 21;  // (a walk past it: the ast as it is)
    static constexpr u32 kBack = 8;

    struct Var {
        u32 sets = 0;         // the lines that set it to a truth value
        u32 reads = 0;        // every read of it
        u32 pairs = 0;        // those of what such a line right before them set
        bool shared = false;  // two reads of one line's
    };
    static bool once(const Var& v) { return !v.shared && v.pairs > 0 && v.pairs == v.reads && v.pairs == v.sets; }

    // a read of a variable as a truth value, or as the whole value, of a line
    struct Leaf {
        Value name;
        bool skipped;  // not evaluated in every run, or not first
    };

    // ---- the lines ----

    static bool is_tmp(Value v) noexcept { return v.is_name(NameKind::TMP); }
    static bool is_if(Value l) noexcept { return l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3); }

    // the operand k of the line l is lines of its own
    static bool nested(Value l, u32 k)
    {
        return is_if(l) ? k > 0 : l.is(Op::WHILE, 4) ? k == 1 : l.is(Op::LOOP_PATH) && k == 0;
    }

    // a line that names a truth value
    static bool names(Value l)
    {
        return l.is(Op::SETVAR, 2) && is_tmp(l[0]) && l[1].is_expr() &&
               (l[1].is(Op::LAND) || l[1].is(Op::LOR) || alg::is_bool(l[1]));
    }

    // the line before list[i], a return, gives what it reads as x: any value
    static bool given_before(Value list, u32 i, const Leaf& x)
    {
        if (i == 0 || !(list[i].is(Op::RETURN) || list[i].is(Op::LEAVE)))
            return false;
        const Value l = list[i - 1];
        return l.is(Op::SETVAR, 2) && l[0] == x.name && !l[1].is_list() && !(l[1].flags() & (F_MEM | F_MSIZE)) &&
               !(x.skipped && detail::may_fail(l[1]));
    }

    static void leaves(Value v, bool skipped, std::vector<Leaf>& out)
    {
        check_stack();
        if (is_tmp(v)) {
            out.push_back({v, skipped});
        } else if (v.is(Op::LAND) || v.is(Op::LOR)) {
            for (u32 i = 0; i < v.size(); ++i)
                leaves(v[i], skipped || i > 0, out);
        } else if (v.is(Op::ISZERO, 1) || v.is(Op::BOOL, 1)) {
            leaves(v[0], skipped, out);
        }
    }
    // (the words a function returns: values, evaluated one after the other - one
    // alone is the first thing the line evaluates)
    static void given(Value v, bool alone, std::vector<Leaf>& out)
    {
        check_stack();
        if (v.is(Op::SIZED, 2) && v[0] == Value::small(32))
            return given(v[1], alone, out);
        if (v.is_list() || v.is(Op::DATA))
            for (const Value a : v.args())
                given(a, alone && v.size() == 1, out);
        else
            leaves(v, !alone, out);
    }
    static std::vector<Leaf> leaves_of(Value l)
    {
        std::vector<Leaf> r;
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF:
            case Op::REQUIRE:
            case Op::ASSERT: leaves(l[0], false, r); break;
            case Op::SETVAR:
                if (names(l))
                    leaves(l[1], false, r);
                break;
            case Op::STORE:
                if (l.size() == 4)
                    leaves(l[3], true, r);
                break;
            case Op::SET:
            case Op::TSTORE:
                if (l.size() == 2)
                    leaves(l[1], true, r);
                break;
            case Op::RETURN:
            case Op::LEAVE:
                for (const Value a : l.args())
                    given(a, l.size() == 1, r);
                break;
            default: break;
        }
        return r;
    }

    // ---- the reads, counted ----

    void reads(Value v, std::vector<Value>& out)
    {
        check_stack();
        if (++steps_ > kMaxSteps)
            return;
        if (v.is_name()) {
            if (is_tmp(v))
                out.push_back(v);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !(v.flags() & F_VAR))
            return;
        for (u32 i = v.is(Op::SETVAR, 2) ? 1 : 0; i < v.size(); ++i)
            reads(v[i], out);
    }
    static bool reads_name(Value v, Value name)
    {
        check_stack();
        if (v.is_name())
            return v == name;
        return (v.is_expr() || v.is_list()) && (v.flags() & F_VAR) &&
               std::any_of(v.begin(), v.end(), [&](Value a) { return reads_name(a, name); });
    }

    void look(Value list)
    {
        check_stack();
        if (!list.is_list() || !seen_.insert(list.raw()).second || steps_ > kMaxSteps)
            return;
        std::vector<u8> taken(list.size());  // (the lines that name one a line reads)
        for (u32 i = 0; i < list.size(); ++i) {
            poll();
            const Value l = list[i];
            if (!l.is_expr())
                continue;
            if (names(l)) {
                ++vars_[l[0].raw()].sets;
                if (l[1].flags() & (F_MEM | F_MSIZE))
                    of_memory_.insert(l[0].raw());
            }
            std::vector<Value> in;
            for (u32 k = l.is(Op::SETVAR, 2) ? 1 : 0; k < l.size(); ++k)
                if (nested(l, k))
                    look(l[k]);
                else
                    reads(l[k], in);
            if (in.empty())
                continue;
            for (const Value n : in)
                ++vars_[n.raw()].reads;
            if (names(l) && std::any_of(in.begin(), in.end(), [&](Value n) { return of_memory_.contains(n.raw()); }))
                of_memory_.insert(l[0].raw());
            const bool returns = l.is(Op::RETURN) || l.is(Op::LEAVE);
            for (const Leaf& x : leaves_of(l)) {
                if (std::count(in.begin(), in.end(), x.name) != 1 || (returns && of_memory_.contains(x.name.raw())))
                    continue;
                i64 j = named_before(list, i, x);
                Var& v = vars_[x.name.raw()];
                if (j < 0 && !given_before(list, i, x))
                    continue;
                if (j < 0) {
                    j = i64(i) - 1;
                    v.sets += !names(list[u32(j)]);
                    given_.insert({list.raw(), u32(j)});
                }
                ++v.pairs;
                v.shared |= taken[usize(j)] != 0;
                taken[usize(j)] = 1;
            }
        }
    }

    // the line before list[i] that names what it reads as x; -1: none it may
    // be evaluated past
    static i64 named_before(Value list, u32 i, const Leaf& x)
    {
        for (u32 j = i; j-- > 0 && i - j <= kBack;) {
            const Value l = list[j];
            if (!names(l))
                return -1;
            if (l[0] != x.name)
                continue;
            if ((x.skipped || j + 1 < i) && detail::may_fail(l[1]))
                return -1;
            for (u32 k = j + 1; k < i; ++k)
                if (reads_name(l[1], list[k][0]))
                    return -1;
            return i64(j);
        }
        return -1;
    }

    // ---- the lines written again ----

    static Value made(Value l, std::span<const Value> a)
    {
        if (std::equal(a.begin(), a.end(), l.args().begin(), l.args().end()))
            return l;
        const Value r = mk_like(l, a);
        cx().pcs.inherit(r, l);
        return r;
    }

    // v with the names of `in` as what they stand for
    static Value put(Value v, const std::unordered_map<u64, Value>& in)
    {
        check_stack();
        if (v.is_name()) {
            const auto it = in.find(v.raw());
            return it == in.end() ? v : it->second;
        }
        if (!(v.is_expr() || v.is_list()) || !(v.flags() & F_VAR))
            return v;
        std::vector<Value> args;
        args.reserve(v.size());
        bool changed = false;
        for (const Value a : v.args()) {
            args.push_back(put(a, in));
            changed = changed || args.back() != a;
        }
        return changed ? mk_like(v, args) : v;
    }
    // ... a line's operands, but the lines in it
    static Value put_line(Value l, const std::unordered_map<u64, Value>& in)
    {
        std::vector<Value> args(l.args().begin(), l.args().end());
        for (u32 k = l.is(Op::SETVAR, 2) ? 1 : 0; k < l.size(); ++k)
            if (!nested(l, k))
                args[k] = put(l[k], in);
        return made(l, args);
    }

    // a condition's truth, and what writing it takes: its `not`s
    struct Truth {
        Value v;
        u32 nots;
    };
    static bool both(Value v) { return v.is(Op::LAND, 2) || v.is(Op::LOR, 2); }
    // v, or not v, as a truth value (not the value itself)
    static Truth truth(Value v, bool negated)
    {
        check_stack();
        if (v.is(Op::ISZERO, 1))
            return truth(v[0], !negated);
        if (v.is(Op::BOOL, 1))
            return truth(v[0], negated);
        if (!both(v)) {
            if (!negated)
                return {v, 0};
            // (`a != b`, `a >= b`: the comparison turned)
            const bool turns = v.is(Op::EQ) || v.is(Op::LT) || v.is(Op::GT) || v.is(Op::LE) || v.is(Op::GE) || v.is(Op::SLT) ||
                               v.is(Op::SGT) || v.is(Op::SLE) || v.is(Op::SGE);
            return {mk(Op::ISZERO, v), turns ? 0u : 1u};
        }
        const auto of = [&](Op op, bool n) {
            const Truth a = truth(v[0], n), b = truth(v[1], n);
            return Truth{mk(op, a.v, b.v), a.nots + b.nots};
        };
        const Truth is = of(v.op(), false);
        if (!negated)
            return is;
        const Truth turned = of(v.is(Op::LAND) ? Op::LOR : Op::LAND, true);
        return turned.nots <= is.nots ? turned : Truth{mk(Op::ISZERO, is.v), is.nots + 1};
    }
    static Value tidied(Value l)
    {
        if (!is_if(l) && !l.is(Op::REQUIRE) && !l.is(Op::ASSERT))
            return l;
        std::vector<Value> args(l.args().begin(), l.args().end());
        args[0] = truth(l[0], false).v;
        return made(l, args);
    }

    bool wide(Value l, u32 depth) const
    {
        try {
            return detail::line_width(l, depth, ctx_) > detail::kLongLine;
        } catch (const Error&) {  // (one the printer can't write by itself)
            return true;
        }
    }

    Value lines(Value list, u32 depth)
    {
        check_stack();
        if (!list.is_list())
            return list;
        const std::pair<u64, u32> key{list.raw(), depth};
        if (const auto it = made_.find(key); it != made_.end())
            return it->second;
        std::vector<Value> out;
        out.reserve(list.size());
        std::vector<Value> held;  // the names not written yet: their lines
        for (u32 i = 0; i < list.size(); ++i) {
            poll();
            const Value l = list[i];
            Value r = l;
            if (l.is_expr()) {
                std::vector<Value> args(l.args().begin(), l.args().end());
                for (u32 k = 0; k < l.size(); ++k)
                    if (nested(l, k))
                        args[k] = lines(l[k], depth + 1);
                r = made(l, args);
                if (!held.empty())
                    r = with_names(r, leaves_of(l), held, out, depth);
                if ((names(l) || given_.contains({list.raw(), i})) && once(vars_[l[0].raw()])) {
                    held.push_back(r);
                    continue;
                }
            }
            out.push_back(r);
        }
        out.insert(out.end(), held.begin(), held.end());  // (none: each has its read)
        const Value r = std::equal(out.begin(), out.end(), list.args().begin(), list.args().end()) ? list : mk_like(list, out);
        made_.emplace(key, r);
        return r;
    }

    // the line l with the names it reads of those held as what they stand for -
    // or their lines written before it, where it would print too wide
    Value with_names(Value l, const std::vector<Leaf>& at, std::vector<Value>& held, std::vector<Value>& out, u32 depth) const
    {
        std::unordered_map<u64, Value> in;
        const auto read = [&](Value h) {
            return std::any_of(at.begin(), at.end(), [&](const Leaf& x) { return x.name == h[0]; });
        };
        bool was_wide = false;
        for (const Value h : held)
            if (read(h)) {
                in.emplace(h[0].raw(), h[1]);
                was_wide = was_wide || wide(h, depth);
            }
        if (in.empty())
            return l;
        const Value r = tidied(put_line(l, in));
        const bool fits = !wide(r, depth) || was_wide || wide(l, depth);
        for (usize k = 0; k < held.size();) {
            if (!read(held[k])) {
                ++k;
                continue;
            }
            if (!fits)
                out.push_back(held[k]);
            held.erase(held.begin() + isize(k));
        }
        return fits ? r : l;
    }

    const TraceContext& ctx_;
    u64 steps_ = 0;
    std::unordered_set<u64> seen_;
    std::unordered_map<u64, Var> vars_;
    std::unordered_set<u64> of_memory_;  // (the names of truth values read in memory, themselves or by another's name)
    std::set<std::pair<u64, u32>> given_;  // (a list, the line of it a return alone reads: given_before)
    std::map<std::pair<u64, u32>, Value> made_;  // (a list, its depth: its lines' widths)
};

}  // namespace

Value one_read(Value ast, const TraceContext& ctx)
{
    return ast.is_list() && (ast.flags() & F_VAR) ? OneRead(ctx).run(ast) : ast;
}

}  // namespace pan::output
