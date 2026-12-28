// The forms a function's text will show (text_forms.hpp): one walk of its ast
// in the printer's layout (lines.cpp: the same lines, as deep), each
// expression's counts memoized.
#include "output/text_forms.hpp"

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <span>

#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "output/fold.hpp"
#include "output/output.hpp"
#include "simplify/effects.hpp"
#include "simplify/simplify.hpp"

namespace pan::output {

namespace {

enum Item : u64 { CALLED = 1, EVENT = 2, ERROR_ = 3, STRING = 4, ARRAY = 5 };

u64 mix(u64 a, u64 b) noexcept
{
    u64 h = (a ^ (b + 0x9e3779b97f4a7c15ull + (a << 6) + (a >> 2))) * 0xff51afd7ed558ccdull;
    return h ^ (h >> 33);
}

class Walk {
public:
    TextForms f;

    // (breaks: a loop's body, left where its end is reached - a `break`)
    void trace(Value t, u32 depth, bool breaks = false)
    {
        check_stack();
        const u32 n = t.is_list() ? t.size() : 0;
        for (u32 i = 0; i < n; ++i) {
            poll();
            if (t[i].is_expr())
                line(t[i], depth, breaks && i + 1 == n);
        }
        if (breaks && (n == 0 || !(detail::ends_path(t[n - 1]) || is_if(t[n - 1]))))
            one(depth);
    }

private:
    struct Counts {
        u32 mem = 0;      // MEM nodes, each as it prints
        u32 keys = 0;     // hashes that read memory
        u32 diffs = 0;    // ranges whose length is a difference of places
    };

    static bool is_if(Value l) { return l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3); }

    // a line, width characters past its indentation
    void one(u32 depth, u64 width = 8)
    {
        const u64 w = 2 + 4 * u64(depth) + width;
        ++f.lines;
        f.depth = std::max(f.depth, depth);
        f.depth_sum += depth;
        f.chars += w;
        f.long_lines += w > LONG;
    }
    static u64 width(std::initializer_list<Value> es) { return simplify::shown_width(std::span<const Value>(es.begin(), es.size())); }

    // bytes that print as text (zeroes after it, the padding of a word)
    static bool text(std::span<const u8> b)
    {
        while (!b.empty() && b.back() == 0)
            b = b.first(b.size() - 1);
        return !b.empty() && std::all_of(b.begin(), b.end(), [](u8 c) { return (c >= 0x20 && c < 0x7f) || c == '\n'; });
    }

    void show(Item kind, Value v)
    {
        f.shown.push_back(mix(kind, v.hash()));
    }

    // e's counts; its strings and arrays shown
    Counts counts(Value e)
    {
        if (e.is_bytes()) {
            if (text(e.bytes()))
                show(STRING, e);
            return {};
        }
        if (!(e.is_expr() || e.is_list()))
            return {};
        if (const Counts* c = memo_.find(e))
            return *c;
        check_stack();
        Counts c;
        for (const Value a : e.args()) {
            const Counts x = counts(a);
            c.mem += x.mem;
            c.keys += x.keys;
            c.diffs += x.diffs;
        }
        if (e.is(Op::MEM, 1))
            ++c.mem;
        else if (e.is(Op::SHA3) && e.has_flags(F_MEM))
            ++c.keys;
        else if (e.is(Op::RANGE, 2) && difference(e[1]))
            ++c.diffs;
        else if (e.is(Op::ARR))
            show(ARRAY, Value::small(1));
        memo_.put(e, c);
        return c;
    }

    // a length with a place taken away: the word of memory at a constant
    // place, a variable
    static bool difference(Value n)
    {
        if (!n.is_expr() || !(n.is(Op::ADD) || n.is(Op::MUL)))
            return false;
        const alg::Linear l = alg::linear(n);
        for (const alg::LinTerm& t : l.terms)
            if (t.coeff.is_small() && t.coeff.small_val() == -1 &&
                (t.term.is_name(NameKind::TMP) || (t.term.is(Op::MEM, 1) && t.term[0][0].is_int())))
                return true;
        return false;
    }

    // a loop's variables, a line each
    void setvars(Value list, u32 depth)
    {
        if (!list.is_list())
            return;
        for (const Value s : list.args()) {
            one(depth, 8 + width({s[1]}));
            add(s[1]);
        }
    }

    void add(Value l)
    {
        const Counts c = counts(l);
        f.mem_refs += c.mem;
        f.raw_keys += c.keys;
        f.differences += c.diffs > 0;
    }

    // the constant of a word written in 4 bytes (a selector), NIL
    static Value selector(Value v)
    {
        return v.is(Op::SIZED, 2) && v[0].is_small() && v[0].small_val() == 4 && v[1].is_int() ? v[1] : Value();
    }

    static bool starts_raw(Value d)
    {
        while (d.is(Op::DATA) && d.size() > 0)
            d = d[0];
        return d.is(Op::MEM);
    }

    void call(Value sel, Value params)
    {
        if (const Value s = selector(sel); !s.nil())
            show(CALLED, s);
        else if (sel.is_expr() && sel.has_flags(F_MEM))
            ++f.raw_fns;
        if (params.is_expr() && params.has_flags(F_MEM))
            ++f.raw_args;
    }

    void line(Value l, u32 depth, bool breaks)
    {
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                one(depth, 4 + width({l[0]}));
                add(l[0]);
                Value t = l[1], e = l[2];
                if (e.size() == 0) {
                    if (!detail::check_word(t))
                        trace(t, depth + 1);
                    if (breaks)
                        one(depth);
                    return;
                }
                // (a check: `require c`, the other branch after it; one that
                // leaves the loop, the other after the if)
                if (detail::check_word(e)) {
                    trace(t, depth, breaks);
                    return;
                }
                if (detail::check_word(t)) {
                    trace(e, depth, breaks);
                    return;
                }
                const bool bt = detail::breaks_after(t, breaks);
                if (bt || (detail::breaks_after(e, breaks) && (t.size() > 0 || breaks))) {
                    if (!bt)
                        std::swap(t, e);
                    trace(t, depth + 1, breaks);
                    trace(e, depth, breaks);
                    return;
                }
                trace(t, depth + 1, breaks);
                one(depth);  // (else)
                trace(e, depth + 1, breaks);
                return;
            }
            case Op::REQUIRE:
                if (l.size() == 2 && l[1].is_expr()) {  // (`if not c:`, the revert)
                    one(depth, 8 + width({l[0]}));
                    add(l[0]);
                    revert(l[1]);
                    add(l[1]);
                    one(depth + 1, 12 + width({l[1]}));
                    return;
                }
                break;
            case Op::WHILE:
                setvars(l[3], depth);
                one(depth, 7 + width({l[0]}));
                add(l[0]);
                f.copies += copies(l[1]);
                loops_.push_back(l[2]);
                trace(l[1], depth + 1, true);
                loops_.pop_back();
                return;
            case Op::CONTINUE:
                setvars(l[1], depth);
                one(depth);
                f.labels += loops_.empty() || loops_.back() != l[0];
                return;
            case Op::SETMEM:
                ++f.mem_writes;
                ++f.mem_refs;
                add(l[0]);
                add(l[1]);
                one(depth, 8 + width({l[0], l[1]}));
                return;
            case Op::CALL:
            case Op::CALLCODE:
            case Op::DELEGATECALL:
            case Op::STATICCALL: {
                // (its function, its gas, its arguments: a line each)
                const u32 data = l.is(Op::CALL) || l.is(Op::CALLCODE) ? 4 : 3;
                call(l[data], l[data + 1]);
                add(l);
                one(depth, 30 + width({l[2]}));
                one(depth);
                one(depth, 16 + width({l[data + 1]}));
                return;
            }
            case Op::LOG0:
            case Op::LOG1:
            case Op::LOG2:
            case Op::LOG3:
            case Op::LOG4:
                // (its data and topics: a line each, about)
                if (l.size() > 1 && l[1].is_int())
                    show(EVENT, l[1]);
                f.raw_logs += l.has_flags(F_MEM);
                add(l);
                one(depth);
                for (const Value x : l.args())
                    one(depth, 24 + width({x}));
                return;
            case Op::RETURN:
                f.raw_returns += starts_raw(l[0]);
                break;
            case Op::REVERT: revert(l[0]); break;
            default:
                break;
        }
        add(l);
        one(depth, 10 + simplify::shown_width(l.args()));
    }

    // the data a revert has
    void revert(Value d)
    {
        if (starts_raw(d)) {
            ++f.raw_reverts;
            return;
        }
        const Value first = d.is(Op::DATA) && d.size() > 0 ? d[0] : d;
        if (const Value s = selector(first); !s.nil()) {
            show(ERROR_, s);
            // (Error(string): its text, a number in fewer than 32 bytes)
            if (s == Value::small(0x08c379a0) && d.is(Op::DATA))
                for (u32 k = 3; k < d.size(); ++k)
                    if (d[k].is(Op::SIZED, 2) && d[k][1].is_int() && d[k][1] != Value::small(0))
                        show(STRING, d[k]);
        }
        f.raw_errors += d.is_expr() && d.has_flags(F_MEM);
    }

    // a loop's body that copies words of memory and checks nothing
    static bool copies(Value body)
    {
        bool copy = false;
        for (const Value l : body.args()) {
            if (l.is(Op::SETMEM, 2) && l[1].is(Op::MEM))
                copy = true;
            else if (l.is(Op::IF, 3) && (simplify::summary(l).control & simplify::C_FAILS))
                return false;
        }
        return copy;
    }

    static constexpr u64 LONG = 240;  // (tools/readability.py's)
    Memo<Value, Counts> memo_;
    std::vector<Value> loops_;  // the ids of those around the line
};

}  // namespace

TextForms text_forms(const FunctionInfo& fn, i64 deadline_ns)
{
    AstOptions o;
    o.deadline_ns = deadline_ns;
    Walk w;
    w.trace(make_ast(fn, o), 0);
    std::sort(w.f.shown.begin(), w.f.shown.end());
    w.f.shown.erase(std::unique(w.f.shown.begin(), w.f.shown.end()), w.f.shown.end());
    return std::move(w.f);
}

bool TextForms::no_worse(const TextForms& a, const TextForms& b)
{
    if (a.lines >= b.lines)
        return false;
    if (!std::includes(a.shown.begin(), a.shown.end(), b.shown.begin(), b.shown.end()))
        return false;
    // a count, and how much it may grow: the most of `slack` and `percent` of
    // it; `for_`: the counts of what it may stand for, that fell as much (a
    // word of memory read in a call's line for one read into a name)
    struct Rule {
        u64 x, y, slack = 0, percent = 0, for_x = 0, for_y = 0;
        bool grew() const noexcept
        {
            const u64 room = std::max(100 * slack, percent * y);
            return 100 * x > 100 * y + room && 100 * (x + for_x) > 100 * (y + for_y) + room;
        }
    };
    const auto raw = [](const TextForms& f) {
        return f.copies + f.mem_refs + f.raw_reverts + f.raw_returns + f.raw_args + f.raw_fns + f.raw_logs + f.differences;
    };
    const Rule rules[] = {
        {a.raw_reverts, b.raw_reverts},
        {a.raw_returns, b.raw_returns},
        {a.raw_logs, b.raw_logs},
        {a.copies, b.copies},
        {a.labels, b.labels},
        {a.raw_errors, b.raw_errors, 0, 0, a.raw_reverts, b.raw_reverts},
        {a.raw_args, b.raw_args, 0, 0, a.mem_refs, b.mem_refs},
        {a.raw_fns, b.raw_fns, 0, 0, a.raw_args, b.raw_args},
        {a.raw_keys, b.raw_keys, 0, 0, a.mem_refs, b.mem_refs},
        {a.differences, b.differences, 0, 0, a.raw_keys, b.raw_keys},
        {a.long_lines, b.long_lines, 1, 10, raw(a), raw(b)},
        {a.mem_writes, b.mem_writes, 2, 10},
        {a.mem_refs, b.mem_refs, 2, 10},
        {a.chars, b.chars, 2000, 25},
    };
    if (std::any_of(std::begin(rules), std::end(rules), [](const Rule& r) { return r.grew(); }))
        return false;
    // (the mean nesting, in hundredths of a level: where the sum grew too)
    const u64 mean_a = 100 * a.depth_sum / a.lines, mean_b = 100 * b.depth_sum / b.lines;
    return a.depth <= b.depth + 2 &&
           (b.lines < 30 || a.depth_sum <= b.depth_sum || !Rule{mean_a, mean_b, 50, 20}.grew());
}

}  // namespace pan::output
