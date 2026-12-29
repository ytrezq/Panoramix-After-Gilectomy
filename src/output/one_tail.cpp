// What the two arms of a test end with, printed once after it (round 12).
//
// Where the arms of a test meet again with a line or two to go, the exploration
// follows each on its own (vm.cpp kPastOne: what a short tail names stays named
// in each), and arms that set the same variables to the same values at their
// ends print them twice:
//
//     if c:                       if c:
//         x = a                       x = a
//         y = b                   else:
//     else:                           x = d
//         x = d                   y = b
//         y = b
//
// Exact: a path through either arm runs the lines it ran, in the same order,
// once. Only lines that go on after them (no return, no revert, no way round a
// loop): what ends both arms ends each where its guard says so. After one_name:
// two arms that ended with their own names for one value end alike.
//
// Lines alike but for a number are the same line: the call each arm makes, the
// same one with the same arguments, has an id of its own in each - its success,
// what it returned are read by it -, a loop its id and its variables, a read of the
// gas its number; and a name both ends set to one value may be two. They are
// paired one to one, line by line from the first of the two ends on (`Pairs`), and
// each of a pair is read nowhere but in its own end (counted over the whole ast):
// past the join nothing tells which of the two ran.
#include <algorithm>
#include <optional>
#include <unordered_map>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "output/fold.hpp"
#include "output/output.hpp"

namespace pan::output {

namespace {

// What stands for one thing in a line of each of two ends: a call's id, a loop's,
// a read of the gas, a name. Keys: the node of a name, of a leaf; a call's id as
// the leaf of its success.
using Symbol = u64;
Symbol of_call(i64 id) { return Value::leaf(Op::CALL_SUCCESS, u32(id)).raw(); }
bool by_call(Op op) { return op == Op::CALL_SUCCESS || op == Op::CREATE_ADDRESS || op == Op::RETURNDATASIZE; }
bool is_call(Value l)
{
    switch (l.is_expr() ? l.op() : Op::NONE) {
        case Op::CALL:
        case Op::CALLCODE:
        case Op::DELEGATECALL:
        case Op::STATICCALL:
        case Op::CREATE:
        case Op::CREATE2:
        case Op::PRECOMPILED: return l.size() > 0 && l[0].is_small();
        default: return false;
    }
}
bool is_symbol(Value v) { return v.is_name(NameKind::TMP) || v.is_name(NameKind::LOOP) || v.is_name(NameKind::LOOP_ID); }

// visit(symbol) on each v has, each time it has it (steps: how many nodes more;
// 0: too many)
template <class F>
void symbols(Value v, u64& steps, F&& visit)
{
    if (steps == 0 || --steps == 0)
        return;
    if (is_symbol(v))
        return visit(v.raw());
    if (v.is_leaf()) {
        if (by_call(v.op()))
            visit(of_call(v.leaf_n()));
        else if (v.op() == Op::GAS)
            visit(v.raw());
        return;
    }
    if (!(v.is_expr() || v.is_list()))
        return;
    check_stack();
    if (is_call(v) || (v.is(Op::RETURNDATA_BYTES, 3) && v[0].is_small()))
        visit(of_call(v[0].small_val()));
    for (const Value a : v.args())
        symbols(a, steps, visit);
}

// the symbols of two ends, paired one to one
class Pairs {
public:
    // the lines a, b are the same but for what is paired: those seen so far, those
    // they set
    bool line(Value a, Value b)
    {
        if (a.is(Op::SETVAR, 2) && b.is(Op::SETVAR, 2))
            return same(a[1], b[1]) && set(a[0], b[0]);
        if (a.is(Op::WHILE, 4) && b.is(Op::WHILE, 4)) {
            // (its start values, read before it; its variables; its lines)
            if (!sets(a[3], b[3]) || !bind(a[2].raw(), b[2].raw()))
                return false;
            return same(a[0], b[0]) && lines(a[1], b[1]);
        }
        if (is_call(a) && is_call(b)) {
            if (a.op() != b.op() || a.size() != b.size())
                return false;
            const bool named = a.is(Op::PRECOMPILED);
            for (u32 i = named ? 2 : 1; i < a.size(); ++i)
                if (!same(a[i], b[i]))
                    return false;
            return bind(of_call(a[0].small_val()), of_call(b[0].small_val())) && (!named || a.size() < 2 || set(a[1], b[1]));
        }
        if (a.is(Op::IF, 3) || a.is(Op::MERGED_IF, 3))
            return a.op() == b.op() && b.size() == 3 && same(a[0], b[0]) && lines(a[1], b[1]) && lines(a[2], b[2]);
        if (a.is(Op::INTERNAL, 3) && b.is(Op::INTERNAL, 3)) {
            if (a[0] != b[0] || !same(a[1], b[1]) || !a[2].is_list() || !b[2].is_list() || a[2].size() != b[2].size())
                return false;
            for (u32 i = 0; i < a[2].size(); ++i)
                if (!set(a[2][i], b[2][i]))
                    return false;
            return true;
        }
        return same(a, b);
    }
    // (those that aren't one and the same in both)
    std::vector<std::pair<Symbol, Symbol>> renamed() const
    {
        std::vector<std::pair<Symbol, Symbol>> r;
        for (const auto& [x, y] : to_)
            if (x != y)
                r.emplace_back(x, y);
        return r;
    }

private:
    bool lines(Value a, Value b)
    {
        check_stack();
        if (!a.is_list() || !b.is_list() || a.size() != b.size())
            return a == b;
        for (u32 i = 0; i < a.size(); ++i)
            if (!line(a[i], b[i]))
                return false;
        return true;
    }
    // several set at once: each value before them all
    bool sets(Value a, Value b)
    {
        if (!a.is_list() || !b.is_list() || a.size() != b.size())
            return a == b;
        for (u32 i = 0; i < a.size(); ++i)
            if (!a[i].is(Op::SETVAR, 2) || !b[i].is(Op::SETVAR, 2) || !same(a[i][1], b[i][1]))
                return false;
        for (u32 i = 0; i < a.size(); ++i)
            if (!set(a[i][0], b[i][0]))
                return false;
        return true;
    }
    bool set(Value a, Value b) { return is_symbol(a) && is_symbol(b) && a.name_kind() == b.name_kind() ? bind(a.raw(), b.raw()) : same(a, b); }
    bool bind(Symbol x, Symbol y)
    {
        const auto [i, first] = to_.try_emplace(x, y);
        const auto [j, first2] = from_.try_emplace(y, x);
        return i->second == y && j->second == x;
    }
    // what is read: paired so already, or the same thing in both
    bool read(Symbol x, Symbol y)
    {
        const auto i = to_.find(x);
        const auto j = from_.find(y);
        if (i == to_.end() && j == from_.end())
            return x == y;
        return i != to_.end() && i->second == y && j != from_.end() && j->second == x;
    }
    bool same(Value a, Value b)
    {
        if (is_symbol(a) || is_symbol(b))
            return is_symbol(a) && is_symbol(b) && read(a.raw(), b.raw());
        if (a.is_leaf() && b.is_leaf() && a.op() == b.op()) {
            if (by_call(a.op()))
                return read(of_call(a.leaf_n()), of_call(b.leaf_n()));
            return a.op() == Op::GAS ? bind(a.raw(), b.raw()) : a == b;
        }
        if (!(a.is_expr() || a.is_list()) || !(b.is_expr() || b.is_list()))
            return a == b;
        if (a.is_expr() != b.is_expr() || a.size() != b.size() || (a.is_expr() && a.op() != b.op()))
            return false;
        check_stack();
        u32 i = 0;
        if (a.is(Op::RETURNDATA_BYTES, 3) && a[0].is_small() && b[0].is_small()) {
            if (!read(of_call(a[0].small_val()), of_call(b[0].small_val())))
                return false;
            i = 1;
        } else if (a.is(Op::CONTINUE, 2)) {
            return same(a[0], b[0]) && sets(a[1], b[1]);
        }
        for (; i < a.size(); ++i)
            if (!same(a[i], b[i]))
                return false;
        return true;
    }

    std::unordered_map<Symbol, Symbol> to_, from_;
};

class OneTail {
public:
    explicit OneTail(Value ast)
    {
        u64 steps = kMaxSteps;
        symbols(ast, steps, [&](Symbol s) { ++count_[s]; });
        counted_ = steps > 0;
    }

    Value lines(Value list)
    {
        check_stack();
        if (!list.is_list())
            return list;
        if (const auto it = made_.find(list.raw()); it != made_.end())
            return it->second;
        std::vector<Value> out;
        out.reserve(list.size());
        for (const Value l : list.args()) {
            poll();
            if (l.is(Op::WHILE, 4))
                out.push_back(made(l, {l[0], lines(l[1]), l[2], l[3]}));
            else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3))
                test(l, out);
            else
                out.push_back(l);
        }
        const bool same = std::equal(out.begin(), out.end(), list.args().begin(), list.args().end());
        const Value r = same ? list : mk_like(list, out);
        made_.emplace(list.raw(), r);
        return r;
    }

private:
    static bool goes_on(Value l)
    {
        return l.is_expr() && !detail::ends_path(l) && !l.is(Op::CONTINUE) && !l.is(Op::BREAK) && !l.is(Op::GOTO) && !l.is(Op::LABEL);
    }

    // the if l, its arms' common end after it
    void test(Value l, std::vector<Value>& out)
    {
        const Value t = lines(l[1]), f = lines(l[2]);
        u32 k = 0;
        if (t.is_list() && f.is_list()) {
            while (k < std::min(t.size(), f.size()) && t[t.size() - 1 - k] == f[f.size() - 1 - k] && goes_on(t[t.size() - 1 - k]))
                ++k;
            k = std::max(k, paired(t, f, k));
        }
        // (nothing left of either: a test that may fail still runs)
        if (k && k == t.size() && k == f.size() && detail::may_fail(l[0]))
            k = 0;
        if (k < std::max(t.size(), f.size()) || k == 0)
            out.push_back(made(l, {l[0], without(t, k), without(f, k)}));
        for (u32 i = k; i-- > 0;)
            out.push_back(t[t.size() - 1 - i]);
    }
    static constexpr u64 kMaxSteps = u64(1) << 21;
    static constexpr u32 kMaxTries = 8;

    // the number of lines t and f end with that are the same but for what each
    // numbers for itself, more than k; 0: none
    u32 paired(Value t, Value f, u32 k)
    {
        if (!counted_)
            return 0;
        const auto at = [](Value list, u32 n, u32 i) { return list[list.size() - n + i]; };
        u32 n = k;
        while (n < std::min(t.size(), f.size())) {
            const Value a = at(t, n + 1, 0), b = at(f, n + 1, 0);
            if (!goes_on(a) || !goes_on(b) || (a != b && form(a) != form(b)))
                break;
            ++n;
        }
        for (u32 tries = 0; n > k && tries < kMaxTries; ++tries) {
            Pairs pairs;
            u32 i = 0;
            while (i < n && pairs.line(at(t, n, i), at(f, n, i)))
                ++i;
            if (i == n)
                return apart(pairs, t, f, n) ? n : 0;
            n -= i + 1;  // (from the line after the one that differs)
        }
        return 0;
    }
    // each of a pair is read in its own end alone
    bool apart(const Pairs& pairs, Value t, Value f, u32 n)
    {
        const std::vector<std::pair<Symbol, Symbol>> two = pairs.renamed();
        if (two.empty())
            return true;
        u64 steps = kMaxSteps;
        std::unordered_map<Symbol, u32> in_t, in_f;
        for (u32 i = 0; i < n; ++i) {
            symbols(t[t.size() - n + i], steps, [&](Symbol s) { ++in_t[s]; });
            symbols(f[f.size() - n + i], steps, [&](Symbol s) { ++in_f[s]; });
        }
        return steps > 0 && std::all_of(two.begin(), two.end(), [&](const auto& p) {
            return in_t[p.first] == count_[p.first] && in_f[p.second] == count_[p.second];
        });
    }
    // what a line is but for its symbols (two lines of two forms are no pair)
    u64 form(Value v)
    {
        if (is_symbol(v))
            return u64(v.name_kind()) * 0x9e3779b97f4a7c15ull;
        if (v.is_leaf())
            return by_call(v.op()) || v.op() == Op::GAS ? (u64(v.op()) + 7) * 0xc2b2ae3d27d4eb4full : v.raw();
        if (!(v.is_expr() || v.is_list()))
            return v.raw();
        if (const auto it = forms_.find(v.raw()); it != forms_.end())
            return it->second;
        check_stack();
        poll();
        u64 h = v.is_expr() ? u64(v.op()) + 3 : 1;
        const bool numbered = is_call(v) || (v.is(Op::RETURNDATA_BYTES, 3) && v[0].is_small());
        for (u32 i = numbered ? 1 : 0; i < v.size(); ++i)
            h = (h ^ form(v[i])) * 0x100000001b3ull + (h >> 29);
        forms_.emplace(v.raw(), h);
        return h;
    }

    static Value without(Value list, u32 k)
    {
        return k ? mk_like(list, std::vector<Value>(list.args().begin(), list.args().end() - k)) : list;
    }
    static Value made(Value l, std::initializer_list<Value> args)
    {
        const std::span<const Value> a(args.begin(), args.size());
        if (std::equal(a.begin(), a.end(), l.args().begin(), l.args().end()))
            return l;
        const Value r = mk_like(l, a);
        cx().pcs.inherit(r, l);
        return r;
    }

    std::unordered_map<u64, Value> made_;
    std::unordered_map<Symbol, u32> count_;  // (each time the ast has it)
    bool counted_ = false;
    std::unordered_map<u64, u64> forms_;
};

}  // namespace

Value one_tail(Value ast) { return OneTail(ast).lines(ast); }

}  // namespace pan::output
