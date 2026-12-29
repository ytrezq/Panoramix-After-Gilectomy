// The forms a function's text will show (text_forms.hpp): one walk of its ast
// in the printer's layout (lines.cpp: the same lines, as deep), each
// expression's counts memoized.
#include "output/text_forms.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <initializer_list>
#include <iterator>
#include <span>

#include "algebra/linear.hpp"
#include "analysis/safemath.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/errors.hpp"
#include "core/memo.hpp"
#include "output/fold.hpp"
#include "output/output.hpp"
#include "output/print.hpp"
#include "sigdb.hpp"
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
    explicit Walk(const TraceContext& ctx) : ctx_(ctx) {}
    TextForms f;

    // (breaks: a loop's body, left where its end is reached - a `break`)
    void trace(Value t, u32 depth, bool breaks = false)
    {
        check_stack();
        const u32 n = t.is_list() ? t.size() : 0;
        for (u32 i = 0; i < n; ++i) {
            poll();
            before_ = i ? t[i - 1] : Value();
            if (t[i].is_expr())
                line(t[i], depth, breaks && i + 1 == n);
        }
        if (breaks && (n == 0 || !(detail::ends_path(t[n - 1]) || is_if(t[n - 1]))))
            one(depth);
    }

    // how a function the text calls fails, printed where it is defined
    void failure(Value l)
    {
        if (!l.is(Op::REVERT, 1))
            return;
        counts(l[0]);
        const Value first = l[0].is(Op::DATA) && l[0].size() > 0 ? l[0][0] : l[0];
        if (const Value s = selector(first); !s.nil()) {
            show(ERROR_, s);
            f.raw_errors += s == Value::small(0x08c379a0) && !constant(l[0]);
        }
    }

private:
    // of an expression: how often each prints
    struct Counts {
        u32 mem = 0;      // MEM nodes
        u32 keys = 0;     // hashes that start with memory as it is
        u32 diffs = 0;    // sums the free pointer's word is taken from, ranges whose length is a difference of places
        u32 joins = 0;    // memory from the free pointer's word on, a variable in its length
        u32 selects = 0;  // `x ^ c * (x ^ y)`
        u32 splits = 0;   // a word's 28 first bytes, then its 4 last
        u32 slices = 0;   // a slice of memory, of the return data moved up in its word: `mem[p len 16] << 128`
        u32 rounds = 0;   // lengths rounded to a word
        u32 gas = 0;      // the gas left, read
        Counts& operator+=(const Counts& o) noexcept
        {
            mem += o.mem, keys += o.keys, diffs += o.diffs, joins += o.joins;
            selects += o.selects, splits += o.splits, slices += o.slices, rounds += o.rounds, gas += o.gas;
            return *this;
        }
    };

    static bool is_if(Value l) { return l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3); }

    // a word that may be the length of a text of one word
    static bool is_length(Value v)
    {
        const Value n = v.is(Op::SIZED, 2) ? v[1] : v;
        return n.is_small() && n.small_val() >= 1 && n.small_val() <= 32;
    }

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
    // the characters these print with, about - as they print where the line
    // may be a long one
    u64 width(std::span<const Value> es)
    {
        const u64 about = simplify::shown_width(es);
        if (about < LONG / 2 || about > 4 * LONG)
            return about;
        u64 w = 0;
        for (const Value e : es)
            w += printed(e) + 2;
        return w - 2;
    }
    u64 width(std::initializer_list<Value> es) { return width(std::span<const Value>(es.begin(), es.size())); }
    u64 printed(Value e)
    {
        if (const u64* n = printed_.find(e))
            return *n;
        const u64 n = print_exp(e, ctx_).size();
        printed_.put(e, n);
        return n;
    }

    void show(Item kind, Value v)
    {
        f.shown.push_back(mix(kind, v.hash()));
    }
    // bytes that print as text (zeroes after it, the padding of a word, are
    // no part of it: one text, however it is written)
    void show_text(std::span<const u8> b)
    {
        while (!b.empty() && b.back() == 0)
            b = b.first(b.size() - 1);
        if (b.empty() || !std::all_of(b.begin(), b.end(), [](u8 c) { return (c >= 0x20 && c < 0x7f) || c == '\n'; }))
            return;
        f.texts.emplace_back(b.begin(), b.end());
    }
    // a number in n bytes
    void show_text(Value v, i64 n)
    {
        if (n < 1 || n > 32 || !v.is_int())
            return;
        u8 word[32];
        EvmInt(v).to_be32(word);
        const std::span<const u8> b(word, 32);
        if (std::all_of(b.begin(), b.end() - n, [](u8 c) { return c == 0; }))
            show_text(b.last(usize(n)));
    }

    // e's counts; its strings and arrays shown
    Counts counts(Value e)
    {
        if (e.is_bytes()) {
            show_text(e.bytes());
            return {};
        }
        if (!(e.is_expr() || e.is_list())) {
            Counts c;
            c.gas = e.is(Op::GAS);
            return c;
        }
        if (const Counts* c = memo_.find(e))
            return *c;
        check_stack();
        Counts c;
        Value before;
        for (const Value a : e.args()) {
            c += counts(a);
            c.splits += (e.is(Op::DATA) || e.is_list()) && bytes_of(before, 28) && bytes_of(a, 4);
            c.slices += e.is(Op::MUL) && moves_up(before) && is_slice(a);
            if (e.is(Op::DATA) && bytes_of(a, 32) && is_length(before))
                show_text(a[1], 32);
            before = a;
        }
        if (e.is_expr()) switch (e.op()) {
                case Op::MEM: ++c.mem; break;
                case Op::ARR:
                    show(ARRAY, Value::small(1));
                    if (e.size() > 0 && e[0] == Value::small(0))
                        f.shown.push_back(mix(STRING, 0));  // (`data=''`)
                    break;
                case Op::SIZED:  // (a whole word: a text after its length only)
                    if (e.size() == 2 && e[0].is_small() && e[0] != Value::small(32))
                        show_text(e[1], e[0].small_val());
                    break;
                case Op::SHA3: c.keys += e.size() > 0 && starts_raw(e[0]); break;
                case Op::ADD: c.diffs += has_term(e, -1, is_free_word); break;
                case Op::RANGE:
                    c.diffs += e.size() == 2 && of_two(e[1]);
                    c.joins += e.size() == 2 && is_free_word(e[0]) && starts_with_variable(e[1]);
                    break;
                case Op::MASK_SHL:
                    if (e.size() != 4)
                        break;
                    c.rounds += e[0] == Value::small(251) && e[1] == Value::small(5) && e[2] == Value::small(0);
                    c.slices += e[2].is_small() && e[2].small_val() > 0 && is_slice(e[3]);
                    break;
                case Op::XOR:
                    if (detail::prints_select(e, ctx_.safemath))
                        break;  // (`min(x, y)`, `x if c else y`)
                    for (const Value a : e.args())
                        c.selects += a.is(Op::MUL) && std::any_of(a.begin(), a.end(), [](Value x) { return x.is(Op::XOR); });
                    break;
                default: break;
            }
        memo_.put(e, c);
        return c;
    }

    static bool bytes_of(Value v, i64 n) { return v.is(Op::SIZED, 2) && v[0] == Value::small(n); }
    // some bytes of the memory, of the return data, not a word: how many is known
    static bool is_slice(Value v)
    {
        const Value n = v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) ? v[0][1] : v.is(Op::RETURNDATA_BYTES, 3) ? v[2] : Value();
        return n.is_small() && n != Value::small(32);
    }
    // a factor that moves them up in a word: 256 and up, a number of ten digits
    static bool moves_up(Value k)
    {
        return k.is_int() && (k == Value::small(256) || k == Value::small(65536) || k == Value::small(1 << 24) || EvmInt(k).bit_length() > 30);
    }
    static bool is_variable(Value v) { return v.is_name(NameKind::TMP); }
    // (the word at 64: tools/readability.py's ptr_diff and join_ptr, what is
    // read at an address the code keeps there)
    static bool is_free_word(Value v)
    {
        return v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][0] == Value::small(64) && v[0][1] == Value::small(32);
    }
    // a term of the sum n: k times one that is(...)
    static bool has_term(Value n, i64 k, bool (*is)(Value))
    {
        if (!n.is_expr() || !(n.is(Op::ADD) || n.is(Op::MUL) || is(n)))
            return false;
        const alg::Linear l = alg::linear(n);
        return std::any_of(l.terms.begin(), l.terms.end(),
                           [&](const alg::LinTerm& t) { return t.coeff == Value::small(k) && is(t.term); });
    }

    // the sum n holds a variable less another: `32 * _5 - _9`
    static bool of_two(Value n)
    {
        if (!n.is(Op::ADD))
            return false;
        bool one = false, other = false;
        for (const alg::LinTerm& t : alg::linear(n).terms) {
            const bool less = t.coeff == Value::small(-1);
            const Value last = t.term.is(Op::MUL) ? t.term[t.term.size() - 1] : t.term;
            other |= less && is_variable(t.term);
            one |= !less && is_variable(last);
        }
        return one && other;
    }
    // a sum that prints a variable first: `_5 - mem[64] + 32`
    static bool starts_with_variable(Value n)
    {
        if (!n.is(Op::ADD))
            return false;
        const Value* first = std::find_if(n.begin(), n.end(), [](Value a) { return !a.is_int(); });
        return first != n.end() && (is_variable(*first) || first->is_name(NameKind::LOOP));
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

    // a line that prints these
    void add(std::initializer_list<Value> parts)
    {
        Counts c;
        for (const Value x : parts)
            c += counts(x);
        f.mem_refs += c.mem;
        f.raw_keys += c.keys > 0;
        f.differences += c.diffs > 0;
        f.join_lengths += c.joins > 0;
        f.selects += c.selects > 0;
        f.split_words += c.splits > 0;
        f.slices += c.slices > 0;
        f.rounded += c.rounds >= 4;
        f.gas_reads += c.gas > 0;
    }
    void add(Value l) { add({l}); }

    // the constant of a word written in 4 bytes (a selector), NIL
    static Value selector(Value v)
    {
        return v.is(Op::SIZED, 2) && v[0].is_small() && v[0].small_val() == 4 && v[1].is_int() ? v[1] : Value();
    }

    // d prints with memory as it is first: `mem[416] < x`
    static bool starts_raw(Value d)
    {
        while ((d.is(Op::DATA) || d.is(Op::LT) || d.is(Op::GT) || d.is(Op::LE) || d.is(Op::GE) || d.is(Op::EQ)) && d.size() > 0)
            d = d[0];
        return d.is(Op::SIZED, 2) ? starts_raw(d[1]) : d.is(Op::MEM);
    }
    // every byte of d is known
    static bool constant(Value d)
    {
        if (d.is(Op::DATA) || d.is(Op::SIZED, 2) || d.is(Op::ARR))
            return std::all_of(d.begin(), d.end(), constant);
        return d.is_int() || d.is_bytes();
    }

    void call(Value sel, Value params)
    {
        if (const Value s = selector(sel); !s.nil())
            show(CALLED, s);
        else if (sel.is_expr() && sel.has_flags(F_MEM)) {
            ++f.raw_fns;
            return;  // (one raw call: its arguments' memory not again)
        }
        if (params.is_expr() && params.has_flags(F_MEM))
            ++f.raw_args;
    }

    // an event's line, its data and topics after its number - or, where the
    // database names it, a line for each of its inputs
    void log(Value l, u32 depth)
    {
        u32 inputs = 0;
        if (l.size() > 1 && l[1].is_int()) {
            show(EVENT, l[1]);
            u8 topic[32];
            EvmInt(l[1]).to_be32(topic);
            if (const auto e = ctx_.db ? ctx_.db->event(std::span<const u8, 32>(topic, 32)) : std::nullopt)
                for ([[maybe_unused]] const auto f : e->params())
                    ++inputs;
        }
        u64 w = l.size() > 0 ? width({l[0]}) : 0;
        for (u32 i = 2; i < l.size(); ++i)
            w += 10 + width({l[i]});
        one(depth, inputs ? 24 : 72 + w);
        for (u32 i = 0; i < inputs; ++i)
            one(depth, 24 + w / inputs);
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
                // (a number in its bytes, as text: a whole word where the line
                // before wrote its length)
                if (l[0].is(Op::RANGE, 2) && l[0][1].is_small() &&
                    (l[0][1] != Value::small(32) || (before_.is(Op::SETMEM, 2) && is_length(before_[1]))))
                    show_text(l[1].is(Op::SIZED, 2) ? l[1][1] : l[1], l[0][1].small_val());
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
                add({l[2], l[data]});
                if (data == 4)
                    add(l[3]);
                add(l[data + 1]);
                f.mem_refs += counts(l[1]).mem;  // (`gas ..`: a line of its own)
                one(depth, 30 + width({l[2]}));
                if (data == 4 && l[3] != Value::small(0))
                    one(depth, 14 + width({l[3]}));
                one(depth);
                if (l[data + 1].is_expr())
                    one(depth, 16 + width({l[data + 1]}));
                return;
            }
            case Op::LOG0:
            case Op::LOG1:
            case Op::LOG2:
            case Op::LOG3:
            case Op::LOG4:
                f.raw_logs += l.has_flags(F_MEM);
                add(l);
                log(l, depth);
                return;
            case Op::RETURN:
                f.raw_returns += starts_raw(l[0]);
                break;
            case Op::REVERT: revert(l[0]); break;
            case Op::UNDEFINED: ++f.cuts; break;
            default:
                break;
        }
        if (!(l.is(Op::SETVAR, 2) && l[1].is(Op::GAS)))  // (the gas left in a name: no read of it in an expression)
            add(l);
        if (l.is(Op::SETVAR, 2))
            one(depth, 3 + width({l[0]}) + width({l[1]}));
        else if (l.is(Op::STORE, 4))
            one(depth, 3 + width({mk(Op::STORAGE, l[0], l[1], l[2])}) + width({l[3]}));
        else
            one(depth, 7 + width(l.args()));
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
            // (Error(string): its text, or its words one by one)
            f.raw_errors += s == Value::small(0x08c379a0) && !constant(d);
        }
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
    const TraceContext& ctx_;
    Memo<Value, Counts> memo_;
    Memo<Value, u64> printed_;
    std::vector<Value> loops_;  // the ids of those around the line
    Value before_;              // the line before it in its list
};

}  // namespace

TextForms text_forms(const FunctionInfo& fn, i64 deadline_ns)
{
    AstOptions o;
    o.deadline_ns = deadline_ns;
    FunctionInfo f = fn;
    f.trace = make_ast(fn, o);
    // (what the contract's last phase does to it, for this function alone:
    // the checked arithmetic as calls, the reads printed where they are used)
    const ContractShared none;
    const ContractShared& shared = cx().shared ? *cx().shared : none;
    std::shared_ptr<const SafeMathTable> table;
    try {
        table = safemath::rewrite(std::span<FunctionInfo>(&f, 1), {}, shared);
        f.trace = inline_gas_reads(f.trace);
        f.trace = inline_word_reads(f.trace, fn.trace, TraceContext{&f, shared.db, false, nullptr, table.get()});
        f.trace = name_results(typed_log_data(f.trace, shared.db));
    } catch (const Timeout&) {
        throw;
    } catch (const Error&) {  // (the ast as the last one left it)
    }
    const TraceContext ctx{&f, shared.db, false, nullptr, table.get()};
    Walk w(ctx);
    w.trace(f.trace, 0);
    if (table)
        for (const SafeMathTable::Fn& x : table->fns)
            for (const SafeMathTable::Check& c : x.checks)
                if (!c.fail.nil())
                    w.failure(c.fail);
    std::sort(w.f.shown.begin(), w.f.shown.end());
    w.f.shown.erase(std::unique(w.f.shown.begin(), w.f.shown.end()), w.f.shown.end());
    std::sort(w.f.texts.begin(), w.f.texts.end());
    w.f.texts.erase(std::unique(w.f.texts.begin(), w.f.texts.end()), w.f.texts.end());
    return std::move(w.f);
}

namespace {

// A count of two texts, and how much it may grow: the most of `slack` and
// `percent` of it; `for_`: the counts of what it may stand for, that fell as
// much (a word of memory read in a call's line for one read into a name)
struct Rule {
    const char* name;
    u64 x, y, slack = 0, percent = 0, for_x = 0, for_y = 0;
    bool grew() const noexcept
    {
        const u64 room = std::max(100 * slack, percent * y);
        return 100 * x > 100 * y + room && 100 * (x + for_x) > 100 * (y + for_y) + room;
    }
};

std::array<Rule, 22> rules_of(const TextForms& a, const TextForms& b)
{
    const auto forms = [](const TextForms& f) {
        return f.raw_reverts + f.raw_returns + f.raw_args + f.raw_fns + f.raw_logs + f.differences;
    };
    const auto raw = [&](const TextForms& f) { return f.copies + f.mem_refs + forms(f); };
    // (the mean nesting, in hundredths of a level: where the sum grew too.
    // These are the lines and the levels of about the text: the sum's part a
    // tenth of it, the mean's bound as much lower than the tool's)
    const bool deeper = b.lines >= 28 && 10 * a.depth_sum > 9 * b.depth_sum;
    return {{
        {"a raw revert", a.raw_reverts, b.raw_reverts},
        {"a raw return", a.raw_returns, b.raw_returns},
        {"a raw log", a.raw_logs, b.raw_logs},
        {"a loop that copies", a.copies, b.copies},
        {"a loop's label", a.labels, b.labels},
        {"an error's words", a.raw_errors, b.raw_errors, 0, 0, a.raw_reverts, b.raw_reverts},
        {"raw arguments", a.raw_args, b.raw_args, 0, 0, a.mem_refs, b.mem_refs},
        {"a raw function", a.raw_fns, b.raw_fns, 0, 0, a.raw_args, b.raw_args},
        {"a raw key", a.raw_keys, b.raw_keys, 0, 0, a.mem_refs, b.mem_refs},
        {"a difference of places", a.differences, b.differences, 0, 0, a.raw_keys, b.raw_keys},
        {"a length from a join", a.join_lengths, b.join_lengths},
        {"a select", a.selects, b.selects},
        {"a word in two", a.split_words, b.split_words},
        {"a slice moved up", a.slices, b.slices},
        {"the gas left", a.gas_reads, b.gas_reads, 0, 0, forms(a), forms(b)},
        {"rounded lengths", a.rounded, b.rounded, 1, 10, raw(a), raw(b)},
        {"long lines", a.long_lines, b.long_lines, 0, 5, raw(a), raw(b)},
        {"writes of memory", a.mem_writes, b.mem_writes, 2, 10},
        {"reads of memory", a.mem_refs, b.mem_refs, 2, 10},
        {"characters", a.chars, b.chars, 2000, 25},
        {"depth", a.depth, b.depth, 2},
        {"nesting", deeper ? 100 * a.depth_sum / a.lines : 0, 100 * b.depth_sum / std::max<u64>(b.lines, 1), 40, 16},
    }};
}

}  // namespace

const char* TextForms::worse(const TextForms& a, const TextForms& b)
{
    if (!std::includes(a.shown.begin(), a.shown.end(), b.shown.begin(), b.shown.end()))
        return "a name";
    // (a string is shown within a longer one too: a message's ` (`, written
    // ` ` then `(` in the other)
    for (const std::vector<u8>& s : b.texts)
        if (!std::binary_search(a.texts.begin(), a.texts.end(), s) &&
            std::none_of(a.texts.begin(), a.texts.end(), [&](const std::vector<u8>& t) {
                return std::search(t.begin(), t.end(), s.begin(), s.end()) != t.end();
            }))
            return "a name";
    if (a.cuts != b.cuts)
        return a.cuts < b.cuts ? nullptr : "a path cut";  // (what follows shows: longer, with counts of its own)
    if (a.lines >= b.lines)
        return "lines";
    for (const Rule& r : rules_of(a, b))
        if (r.grew())
            return r.name;
    return nullptr;
}

std::string TextForms::compared(const TextForms& a, const TextForms& b)
{
    std::string out = std::format("lines {}/{}", a.lines, b.lines);
    for (const Rule& r : rules_of(a, b))
        if (r.x || r.y)
            out += std::format(", {} {}/{}", r.name, r.x, r.y);
    return out;
}

}  // namespace pan::output
