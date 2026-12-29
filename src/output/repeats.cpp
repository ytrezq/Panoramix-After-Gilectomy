// (round 12) The values an ast still writes out again and again, named - the
// last of its passes (output.hpp name_repeats), on cx().
//
// The naming of the simplifier (vars.cpp name_values) works before lot 9's
// forms and lot 8's SafeMath, which match on the arithmetic: it leaves what
// a check reads, what a slot is made of, and every line below the long
// line's width. What is left then repeats: the base of a member of a tuple
// in the calldata at every member (`cd[cd[4] + cd[s] + 136]`), the time past
// since an update in each term of an interest, the steps of a square root
// each written with the one before. Nothing matches on the ast after this
// pass but the printer: an expression that prints in two places or more,
// where it pays, is set to a variable before the first line that reads it
// and read by its name there and wherever it still has that value.
//
// Exact: the expressions named are computations and reads that change
// nothing, set where every variable they read is set on every path, and read
// by the name only until a line that may change what they read (lot 7's
// affects). One that may fail (it holds a SafeMath call) is only set before a
// line that evaluates it in every run, before anything else of the line that
// may fail: it fails there as it did, and past it, evaluated again, it can't.
// A sum's terms are named together in a longer sum too: the same word mod
// 2^256. And an expression a variable of the ast's own was set to reads as
// that variable while both keep their values, no line made.
//
// An address the text says by an object's variable (objects.hpp) - `_23[s]`,
// `_7.field_256`, `_8[0 len _9]` for `mem[_23 + 32 * s + 32]`... - prints none of
// its sums: only the word it starts from and what is in the brackets are counted,
// and named, in it. (A name for `_23 + 32 * s` would make `_23[s + 1]` the
// `_6.field_512` of a struct there isn't.)
//
// What pays: the characters the name saves - those of the expression at each
// place but one, less the names' and the new line's - past a bound; a line
// more for a value read twice is only worth it when the value is long.
#include <algorithm>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/factor.hpp"
#include "algebra/masks.hpp"
#include "analysis/safemath.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/memo.hpp"
#include "core/order.hpp"
#include "output/objects.hpp"
#include "output/output.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::output {

namespace {

using simplify::EffectSummary;
using simplify::summary;

constexpr u32 kRounds = 12;            // walks of the trace, each naming what is apart from what it named
constexpr usize kMaxSteps = 1u << 23;  // (parts visited, at most: past them the ast stays as it is by then)
constexpr usize kMaxTerms = 8;         // a longer sum is named whole only
constexpr i64 kSaves = 40;             // the characters a name must save
constexpr i64 kSavesLong = 12;         // one read twice by a long line: a step of a computation, each written with the one before
constexpr i64 kSavesMemory = 12;       // one for a word of memory: each `mem[752 len 16]` gone is worth more than its characters
constexpr i64 kSavesCall = 0;          // one for a call that keeps a choice from being written as one
constexpr u32 kLongLine = 120;         // the characters of such a line
constexpr u32 kPageLine = 240;         // of one no reader sees whole
constexpr u32 kLeast = 12;             // the width of the shortest expression named
constexpr u32 kLeastHeld = 8;          // of one a variable of the ast's own holds
constexpr u32 kLeastNamed = 60;        // of one that says more than a number: a name (`balanceOf[_to]`), one operation of named words
constexpr u32 kLeastPage = 24;         // of such an operation in a line of kPageLine that has it twice
constexpr u32 kModulusReads = 6;       // the additions and products modulo a long number that give it a name
constexpr usize kMaxHeld = 512;        // the expressions a variable of the ast's own holds that are looked for (the newest)

// operand k of the line l is a block of lines (an if's branch, a loop's body)
bool block_at(Value l, u32 k) { return l.is_expr() && simplify::arg_kind(l.op(), k) == simplify::Arg::Trace; }

bool small_in(Value v, i64 lo, i64 hi) noexcept { return v.is_small() && v.small_val() >= lo && v.small_val() <= hi; }

class Repeats {
public:
    explicit Repeats(const TraceContext& ctx) : ctx_(ctx) {}

    Value run(Value trace)
    {
        names_of(trace);
        if (ctx_.fn)
            names_of(ctx_.fn->entry.entry_lines);
        if (reads_msize_ || jumped_to_)
            return trace;
        read_before_ = variables_read(trace);
        const Value whole = trace, first = trace = spelled(trace);
        find_objects(trace);
        for (u32 round = 0; round < kRounds; ++round) {
            blocks_.clear();
            taken_.clear();
            named_ = 0;
            last_ = round + 1 == kRounds;
            weigh(trace);
            block(trace);
            if (steps_ > kMaxSteps)
                break;
            std::vector<Active> env;
            Defined defined;
            const Value next = walk(trace, env, defined, 1);
            if (steps_ > kMaxSteps)
                break;
            // (until a walk changes nothing: a variable read as another's name
            // makes what the next line sets the word a third one holds, and so on)
            const bool same = next == trace;
            trace = next;
            if (named_ == 0 && same)
                break;
        }
        // (nothing named: the ast as it was, but for a test that is shorter as a product's)
        if (trace == first)
            return unread_copies(shorter_ ? first : whole);
        // (a variable each path set to the word named here - three arms of 0x032's
        // fillOrder, `_585 = _5` - is that name)
        return unread_copies(simplify::merge_copies(read_once(trace)));
    }

private:
    // ---- the addresses that print as an object's ----------------------------------------------

    // (whichever line says it so: where another says it as memory, that one's
    // sums stay too)
    void find_objects(Value trace)
    {
        const detail::MemoryObjects objects(trace, ctx_.fn, ctx_.safemath);
        const auto look = [&](auto&& self, Value v, std::unordered_set<u64>& seen) -> void {
            if (!(v.is_expr() || v.is_list()) || !seen.insert(v.raw()).second)
                return;
            check_stack();
            poll();
            if ((v.is(Op::MEM, 1) || v.is(Op::SETMEM, 2)) && v[0].is(Op::RANGE, 2)) {
                const Value at = v[0][0], n = v[0][1];
                const bool all = at.is(Op::ADD, 2) && at[0] == Value::small(32) && n.is(Op::MEM, 1) && n[0].is(Op::RANGE, 2) && n[0][0] == at[1] &&
                                 n[0][1] == Value::small(32) && objects.is_bytes(at[1]);
                if (all || objects.place(at, 0, n) || objects.words(at, n)) {
                    objects_.insert(v[0].raw());
                } else if (objects.data(at, 0, n)) {
                    objects_.insert(v[0].raw());
                    bytes_.insert(v[0].raw());
                }
            }
            for (const Value a : v.args())
                self(self, a, seen);
        };
        const auto lines = [&](auto&& self, Value block) -> void {
            check_stack();
            for (const Value l : block.args()) {
                if (!l.is_expr())
                    continue;
                objects.at_line(l);
                std::unordered_set<u64> seen;
                if (l.is(Op::WHILE, 4)) {
                    // (its starts are read before it, its test by its variables)
                    look(look, l[3], seen);
                    objects.enter(l);
                    std::unordered_set<u64> inside;
                    look(look, l[0], inside);
                    self(self, l[1]);
                    objects.leave();
                    continue;
                }
                if (l.is(Op::SETMEM, 2))
                    look(look, l, seen);
                else
                    for (u32 k = 0; k < l.size(); ++k)
                        if (!block_at(l, k))
                            look(look, l[k], seen);
                for (u32 k = 0; k < l.size(); ++k)
                    if (block_at(l, k))
                        self(self, l[k]);
            }
        };
        lines(lines, trace);
    }
    // f(part) for what the text says of a sum of an object's address, of how
    // many words of it: its words, the factors of its multiples of 32
    template <class F>
    static void each_part(Value sum, const F& f)
    {
        const auto term = [&](Value t) {
            if (t.is(Op::MUL) && t.size() >= 2 && t[0].is_int())
                for (const Value x : t.args().subspan(1))
                    f(x);
            else if (detail::scaled_bits(t) >= 5)
                f(t[3]);
            else if (!t.is_int())
                f(t);
        };
        if (sum.is(Op::ADD))
            for (const Value t : sum.args())
                term(t);
        else
            term(sum);
    }
    // the sum with f(part) for each of them
    template <class F>
    static Value with_parts(Value sum, const F& f)
    {
        const auto with = [](Value v, u32 from, u32 to, const auto& g) {
            SmallVec<Value, 8> ops;
            bool changed = false;
            for (u32 k = 0; k < v.size(); ++k) {
                const Value n = k >= from && k < to ? g(v[k]) : v[k];
                changed |= n != v[k];
                ops.push_back(n);
            }
            return changed ? mk_like(v, ops.span()) : v;
        };
        const auto term = [&](Value t) {
            if (t.is(Op::MUL) && t.size() >= 2 && t[0].is_int())
                return with(t, 1, t.size(), f);
            if (detail::scaled_bits(t) >= 5)
                return with(t, 3, 4, f);
            return t.is_int() ? t : f(t);
        };
        return sum.is(Op::ADD) ? with(sum, 0, sum.size(), term) : term(sum);
    }

    // ---- the names read once -----------------------------------------------------------------

    // The trace without the names made here that, once all of them are, one
    // place reads only - what held the others has a name itself -, where the
    // line that reads it doesn't print long with the value in it: the value
    // is read there again - as it prints by then, so by what no line between
    // changes: a name of the ast's own it reads may be set again where the
    // words it was named for stay. One nothing reads goes too.
    Value read_once(Value trace)
    {
        std::unordered_map<u64, u32> reads;
        const auto count = [&](auto&& self, Value v) -> void {
            if (v.is_name()) {
                if (made_.contains(v.raw()))
                    ++reads[v.raw()];
                return;
            }
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
                return;
            check_stack();
            if (const auto c = choice(v)) {
                for (const Value a : c->printed())
                    self(self, a);
                return;
            }
            for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
                self(self, v[k]);
        };
        count(count, trace);
        // (a name, where it is set: the block being made that holds its line)
        struct Set {
            std::vector<Value>* block;
            usize at;
            Value e;
        };
        std::unordered_map<u64, Set> once;
        const auto put = [&](auto&& self, Value v, Value name, Value e) -> Value {
            if (v == name)
                return e;
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
                return v;
            check_stack();
            if (const auto c = choice(v))
                return chosen(v, *c, [&](Value a) { return self(self, a, name, e); });
            SmallVec<Value, 8> ops;
            bool changed = false;
            for (u32 k = 0; k < v.size(); ++k) {
                const Value n = block_at(v, k) || (v.is(Op::SETVAR, 2) && k == 0) ? v[k] : self(self, v[k], name, e);
                changed |= n != v[k];
                ops.push_back(n);
            }
            if (!changed)
                return v;
            const Value r = v.is(Op::MUL) ? times(EvmInt(1), ops.span()) : v.is(Op::ADD) ? plus(ops.span()) : mk_like(v, ops.span());
            cx().pcs.inherit(r, v);
            return r;
        };
        const auto names_read = [&](auto&& self, Value v, SmallVec<Value, 8>& out) -> void {
            if (v.is_name()) {
                if (once.contains(v.raw()))
                    out.push_back(v);
                return;
            }
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
                return;
            check_stack();
            for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
                if (!block_at(v, k))
                    self(self, v[k], out);
        };
        const auto walk = [&](auto&& self, Value t) -> Value {
            check_stack();
            std::vector<Value> out;
            out.reserve(t.size());  // (the places in it kept: no line is added)
            for (const Value line : t.args()) {
                poll();
                Value l = line;
                const bool loop = l.is(Op::WHILE) || l.is(Op::LOOP_PATH);
                const auto changed_by = [&](Value by) {
                    std::erase_if(once, [&](const auto& kv) { return affects(by, kv.second.e); });
                };
                if (loop)
                    changed_by(line);
                if (l.is_expr() && l.has_flags(F_VAR)) {
                    SmallVec<Value, 8> in;
                    names_read(names_read, l, in);
                    for (const Value name : in) {
                        const Set s = once.at(name.raw());
                        const Value n = put(put, l, name, s.e);
                        if (n == l || long_line(n))
                            continue;
                        l = n;
                        (*s.block)[s.at] = Value();
                    }
                    SmallVec<Value, 4> ops;
                    bool changed = false;
                    for (u32 k = 0; k < l.size(); ++k) {
                        const Value b = block_at(l, k) ? self(self, l[k]) : l[k];
                        changed |= b != l[k];
                        ops.push_back(b);
                    }
                    if (changed) {
                        const Value n = mk_like(l, ops.span());
                        cx().pcs.inherit(n, l);
                        l = n;
                    }
                }
                if (!loop && !once.empty())
                    changed_by(line);
                const bool mine = l.is(Op::SETVAR, 2) && made_.contains(l[0].raw()) && kind(l[1]) == Kind::Pure;
                const auto n = mine ? reads.find(l[0].raw()) : reads.end();
                if (mine && n == reads.end())
                    continue;
                out.push_back(l);
                if (mine && n->second == 1)
                    once.insert_or_assign(l[0].raw(), Set{&out, out.size() - 1, l[1]});
            }
            std::erase_if(once, [&](const auto& kv) { return kv.second.block == &out; });
            std::erase_if(out, [](Value l) { return l.nil(); });
            return out.size() == t.size() && std::equal(out.begin(), out.end(), t.begin()) ? t : mk_trace(std::span<const Value>(out.data(), out.size()));
        };
        return walk(walk, trace);
    }

    // ---- the sums as they print -----------------------------------------------------------

    // v with each sum the printer writes as products (alg::factor_sum: x * (a -
    // b) for x * a - x * b) as those products. The same words - the factoring
    // is the ring's of the integers mod 2^256 - and the same text; what the
    // text reads of such a sum is its factors, `a - b`, not the terms it was:
    // what is read twice is counted, and named, as it stands there. (No normal
    // form of the algebra's: nothing but the printer reads the ast after this pass.)
    Value spelled(Value v)
    {
        if (!(v.is_expr() || v.is_list()))
            return v;
        if (const Value* r = spelled_.find(v))
            return *r;
        check_stack();
        if (++steps_ > kMaxSteps)
            return v;
        Value r = v;
        if (const auto f = v.is(Op::ADD) ? alg::factor_sum(v) : std::nullopt) {
            r = sum_of(*f, 0);
        } else {
            r = parts_spelled(v);
        }
        spelled_.put(v, r);
        return r;
    }
    Value parts_spelled(Value v)
    {
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (u32 k = 0; k < v.size(); ++k) {
            Value n = spelled(v[k]);
            // (a sum only its truth counts of: the printer may have another form
            // for it - two slices compared, not the bits their difference moves
            // -, which the product isn't; it is the shorter of the two)
            if (n != v[k] && v[k].is(Op::ADD) && tested(v, k)) {
                if (test_width(n) >= test_width(v[k]))
                    n = parts_spelled(v[k]);
                else
                    shorter_ = true;
            }
            changed |= n != v[k];
            ops.push_back(n);
        }
        if (!changed)
            return v;
        const Value r = mk_like(v, ops.span());
        cx().pcs.inherit(r, v);
        return r;
    }
    // operand k of v counts by its truth alone
    static bool tested(Value v, u32 k) noexcept
    {
        switch (v.is_expr() ? v.op() : Op::STOP) {
            case Op::ISZERO:
            case Op::BOOL:
            case Op::LAND:
            case Op::LOR:
            case Op::FAND:
            case Op::FOR: return true;
            case Op::IF:
            case Op::MERGED_IF:
            case Op::WHILE:
            case Op::REQUIRE:
            case Op::ASSERT: return k == 0;
            default: return false;
        }
    }
    Value sum_of(const alg::Factored& f, u32 s)
    {
        const auto& items = f.sums[s].items;
        if (items.size() == 1)
            return item_of(f, items[0]);
        SmallVec<Value, 8> ts;
        for (const auto& it : items)
            if (it.fs.empty() && it.subs.empty())
                ts.push_back(it.k.value());
        for (const auto& it : items)
            if (!it.fs.empty() || !it.subs.empty())
                ts.push_back(item_of(f, it));
        return mk(Op::ADD, ts.span());
    }
    Value item_of(const alg::Factored& f, const alg::Factored::Item& it)
    {
        SmallVec<Value, 8> fs, subs;
        for (const Value x : it.fs)
            fs.push_back(spelled(x));
        for (const u32 s : it.subs)
            subs.push_back(sum_of(f, s));
        return times(it.k, it.subs_first ? subs.span() : fs.span(), it.subs_first ? fs.span() : subs.span());
    }
    // k * the factors (those of a product among them its own)
    static Value times(EvmInt k, std::span<const Value> xs, std::span<const Value> ys = {})
    {
        SmallVec<Value, 8> all;
        all.push_back(Value::small(1));
        for (const auto& fs : {xs, ys})
            for (const Value x : fs) {
                if (x.is_int()) {
                    k = k * EvmInt(x).to_signed();
                } else if (!x.is(Op::MUL)) {
                    all.push_back(x);
                } else {
                    for (const Value y : x.args())
                        if (y.is_int())
                            k = k * EvmInt(y).to_signed();
                        else
                            all.push_back(y);
                }
            }
        if (all.size() == 1)
            return k.value();
        if (k == 1)
            return all.size() == 2 ? all[1] : mk(Op::MUL, all.span().subspan(1));
        all[0] = k.value();
        return mk(Op::MUL, all.span());
    }
    // the terms added (those of a sum among them its own)
    static Value plus(std::span<const Value> ts)
    {
        EvmInt k;
        SmallVec<Value, 8> all;
        all.push_back(Value::small(0));
        const auto put = [&](auto&& self, Value t) -> void {
            if (t.is_int())
                k = k + EvmInt(t);
            else if (!t.is(Op::ADD))
                all.push_back(t);
            else
                for (const Value a : t.args())
                    self(self, a);
        };
        for (const Value t : ts)
            put(put, t);
        k = k.to_signed();
        if (k.is_zero() || all.size() == 1)
            return all.size() == 1 ? k.value() : all.size() == 2 ? all[1] : mk(Op::ADD, all.span().subspan(1));
        all[0] = k.value();
        return mk(Op::ADD, all.span());
    }
    // What a sum is counted by, wherever it stands and whatever the order its
    // terms are in there: its terms in the algebra's order, the first of them
    // added - `a - b` for b - a too, a factor's opposite (turned). The sum
    // itself where a term of it is a product of sums.
    Value upright(Value v, bool& turned)
    {
        turned = false;
        if (!v.is(Op::ADD))
            return v;
        if (const Upright* u = uprights_.find(v)) {
            turned = u->turned;
            return u->sum;
        }
        Value r = v;
        if (std::none_of(v.begin(), v.end(), [](Value t) {
                return t.is(Op::ADD) || (t.is(Op::MUL) && std::any_of(t.begin(), t.end(), [](Value x) { return x.is(Op::ADD); }));
            })) {
            if (const Value sum = alg::add(v.args()); sum.is(Op::ADD)) {
                const Value first = sum[sum[0].is_int() ? 1 : 0];
                turned = first.is(Op::MUL) && first[0].is_int() && EvmInt(first[0]).to_signed().sign() < 0;
                r = turned ? alg::neg(sum) : sum;
            }
        }
        uprights_.put(v, Upright{r, turned});
        return r;
    }
    Value upright(Value v)
    {
        bool turned = false;
        return upright(v, turned);
    }
    Value opposite(Value sum)
    {
        if (const Value* r = opposites_.find(sum))
            return *r;
        const Value r = alg::neg(sum);
        opposites_.put(sum, r);
        return r;
    }
    // e is what the count holds as k (a sum: whichever way round)
    bool same(Value e, Value k) { return e == k || (e.is(Op::ADD) && k.is(Op::ADD) && upright(e) == k); }

    // the variables the lines read (what they set is no read)
    std::unordered_set<u64> variables_read(Value trace) const
    {
        std::unordered_set<u64> read;
        MemoSet<Value> seen;
        const auto look = [&](auto&& self, Value v) -> void {
            if (v.is_name()) {
                read.insert(v.raw());
                return;
            }
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v))
                return;
            check_stack();
            for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
                self(self, v[k]);
        };
        look(look, trace);
        if (ctx_.fn)
            look(look, ctx_.fn->entry.entry_lines);
        return read;
    }
    // the trace without the lines that set a variable to another where the
    // names left it unread (one nothing read before - what follows it was cut -
    // stays: the ast's own)
    Value unread_copies(Value trace)
    {
        const std::unordered_set<u64> read = variables_read(trace);
        const auto unread = [&](Value l) { return copy(l) && !read.contains(l[0].raw()) && read_before_.contains(l[0].raw()); };
        const auto without = [&](auto&& self, Value t) -> Value {
            check_stack();
            std::vector<Value> out;
            bool changed = false;
            for (const Value l : t.args()) {
                if (unread(l)) {
                    changed = true;
                    continue;
                }
                Value n = l;
                if (l.is_expr() && l.has_flags(F_VAR)) {
                    SmallVec<Value, 4> ops;
                    bool ch = false;
                    for (u32 k = 0; k < l.size(); ++k) {
                        const Value b = block_at(l, k) ? self(self, l[k]) : l[k];
                        ch |= b != l[k];
                        ops.push_back(b);
                    }
                    if (ch || (l.is(Op::IF, 3) && l[1].is_trace() && l[1].size() == 0)) {
                        n = arms(ch ? mk_like(l, ops.span()) : l);
                        if (!n.nil() && n != l)
                            cx().pcs.inherit(n, l);
                    }
                }
                changed |= n != l;
                if (!n.nil())
                    out.push_back(n);
            }
            return changed ? mk_trace(std::span<const Value>(out.data(), out.size())) : t;
        };
        return without(without, trace);
    }
    static bool copy(Value l) noexcept { return l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && l[1].is_name(NameKind::TMP); }

    // ---- what is named ------------------------------------------------------------------

    // e may be named: a word computed or read, nothing that fails, no truth
    // value (a comparison reads as itself), no part of a form the printer
    // reads whole (a select's xor, a sign's shift, bytes put together)
    bool eligible(Value e)
    {
        if (!e.is_expr())
            return false;
        switch (e.op()) {
            case Op::ADD:
                for (const Value a : e.args())
                    if (a.is(Op::SAR))
                        return false;
                break;
            case Op::MUL:
                // (`x if c else 0`: a value like another, x no number)
                if (std::any_of(e.begin(), e.end(), [](Value a) { return a.is(Op::XOR); }) ||
                    (std::any_of(e.begin(), e.end(), truth) && flag_of(e).nil()))
                    return false;
                // (-x: x is what says it)
                if (e.size() == 2 && small_in(e[0], -1, -1))
                    return false;
                break;
            case Op::XOR:
                if (!choice(e))
                    return false;
                break;
            case Op::OR:
                // (of truth values: it prints `a or b`)
                if (std::all_of(e.begin(), e.end(), truth) || together(e))
                    return false;
                break;
            case Op::MEM:
                if (!e[0].is(Op::RANGE, 2) || !small_in(e[0][1], 1, 32))
                    return false;
                break;
            case Op::RETURNDATA_BYTES:
                if (e.size() != 3 || !small_in(e[2], 1, 32))
                    return false;
                break;
            case Op::DIV:
            case Op::MOD:
            case Op::SDIV:
            case Op::SMOD:
            case Op::EXP:
            case Op::ADDMOD:
            case Op::MULMOD:
            case Op::MULHI:
            case Op::MULDIV:
            case Op::SHL:
            case Op::SHR:
            case Op::MASK_SHL:
            case Op::MIN:
            case Op::MAX:
            case Op::SIGNEXTEND:
            case Op::CALLDATALOAD:
            case Op::SHA3:
            case Op::ST:
            case Op::SAFEMATH:
                break;
            default:
                return false;
        }
        return kind(e) != Kind::Moves;
    }
    // v as the choice the text prints of it: each of its words once
    std::optional<Choice> choice(Value v) const { return v.is(Op::XOR, 2) ? choice_of(v, ctx_.safemath) : std::nullopt; }
    // v, the choice c, with each of its words as `in` writes it: the node the
    // printer knows for a choice, or an absolute value, made again (|x| is |-x|)
    template <class F>
    static Value chosen(Value v, const Choice& c, F&& in)
    {
        Value r;
        if (!c.abs.nil()) {
            Value x = in(c.abs);
            if (x == c.abs)
                return v;
            if (x.is(Op::MUL, 2) && small_in(x[0], -1, -1))
                x = x[1];
            const Value one[] = {x}, sign = mk(Op::SAR, Value::small(255), x);
            SmallVec<Value, 8> sum;
            for (const Value t : x.is(Op::ADD) ? x.args() : std::span<const Value>(one))
                sum.push_back(t);
            sum.push_back(sign);
            r = mk(Op::XOR, mk(Op::ADD, sum.span()), sign);
        } else {
            const Value b = v[c.arm], m = v[1 - c.arm], x = m[c.factor], nb = b.is_int() ? b : in(b);
            SmallVec<Value, 8> fs;
            for (u32 k = 0; k < m.size(); ++k) {
                if (k != c.factor)
                    fs.push_back(in(m[k]));
                else if (x == b || !x.is(Op::XOR, 2))
                    fs.push_back(x == b ? nb : x);
                else if (x[0] == b)
                    fs.push_back(mk(Op::XOR, nb, x[1].is_int() ? x[1] : in(x[1])));
                else
                    fs.push_back(mk(Op::XOR, x[0].is_int() ? x[0] : in(x[0]), nb));
            }
            const Value nm = mk(Op::MUL, fs.span());
            r = c.arm ? mk(Op::XOR, nm, nb) : mk(Op::XOR, nb, nm);
        }
        if (r != v)
            cx().pcs.inherit(r, v);
        return r;
    }
    static bool truth(Value v) noexcept
    {
        switch (v.is_expr() ? v.op() : Op::STOP) {
            case Op::BOOL:
            case Op::ISZERO:
            case Op::EQ:
            case Op::LT:
            case Op::GT:
            case Op::LE:
            case Op::GE:
            case Op::SLT:
            case Op::SGT:
            case Op::SLE:
            case Op::SGE:
                return true;
            default:
                return false;
        }
    }
    // the product e's one truth value, NIL where it has none, more, or only
    // numbers besides
    static Value flag_of(Value e) noexcept
    {
        if (!e.is(Op::MUL))
            return Value();
        Value c;
        bool words = false;
        for (const Value f : e.args()) {
            if (!truth(f)) {
                words = words || !f.is_int();
                continue;
            }
            if (!c.nil())
                return Value();
            c = f;
        }
        return words ? c : Value();
    }
    // c is a factor of the term t
    static bool by(Value t, Value c) { return t == c || (t.is(Op::MUL) && std::find(t.begin(), t.end(), c) != t.end()); }
    // e is x * c, c a truth value: a product, or a sum the algebra spread c over
    static bool by_flag(Value e)
    {
        if (!e.is(Op::ADD) || e.size() > kMaxTerms)
            return !flag_of(e).nil();
        return std::any_of(e.begin(), e.end(), [&](Value t) {
            const Value c = flag_of(t);
            return !c.nil() && std::all_of(e.begin(), e.end(), [&](Value u) { return by(u, c); });
        });
    }
    // e: a value that is the same wherever it is evaluated while nothing
    // changes what it reads (Pure), one that may fail besides (Calls: it
    // holds a SafeMath call), or not such a value (a read of the gas left,
    // which each moves; bytes)
    enum class Kind : u8 { Moves = 1, Pure, Calls };
    Kind kind(Value e)
    {
        if (e.is_leaf())
            return e.op() == Op::GAS || e.op() == Op::MSIZE ? Kind::Moves : Kind::Pure;
        if (e.is_name() || !(e.is_expr() || e.is_list()))
            return Kind::Pure;
        if (const u8* m = kinds_.find(e))
            return Kind(*m);
        check_stack();
        Kind k = e.is(Op::SAFEMATH) ? Kind::Calls : Kind::Pure;
        if (e.is(Op::ARR) || e.is(Op::SALL) || e.is(Op::SBYTES))
            k = Kind::Moves;
        for (const Value a : e.args()) {
            if (k == Kind::Moves)
                break;
            const Kind ka = kind(a);
            if (ka != Kind::Pure)
                k = ka;
        }
        kinds_.put(e, u8(k));
        return k;
    }
    u32 width(Value e)
    {
        if (const u32* w = widths_.find(e))
            return *w;
        const u32 w = u32(std::min<usize>(print_exp(e, ctx_).size(), 1u << 20));
        widths_.put(e, w);
        return w;
    }
    // of the test that e is 0, as a statement prints it
    u32 test_width(Value e)
    {
        if (const u32* w = tests_.find(e))
            return *w;
        const u32 w = u32(std::min<usize>(print_test(mk(Op::ISZERO, e), ctx_).size(), 1u << 20));
        tests_.put(e, w);
        return w;
    }

    bool named(Value e)
    {
        if (const u8* m = said_.find(e))
            return *m == 2;
        const bool r = prints_name(e, ctx_);
        said_.put(e, r ? 2 : 1);
        return r;
    }

    // How many operations deep e is, over the words that have a name: 0 for a
    // variable, a number, `owner`, a cast of one; one more for each operation
    // and each read (an offset from a word is no operation: `cd[_data + 68]`
    // is one read). One operation of named words - `32 * path.length`,
    // `block.timestamp - lastUpdate`, `ceil32(return_data.size)`,
    // `min(_5, _amount)`, `address(cd[_data + 68])` - says more than a number.
    u32 level(Value e)
    {
        if (e.is_int() || e.is_name() || e.is_leaf() || e.is_bytes() || !(e.is_expr() || e.is_list()))
            return 0;
        if (const u32* n = levels_.find(e))
            return *n;
        check_stack();
        const auto most = [&](std::span<const Value> vs) {
            u32 n = 0;
            for (const Value a : vs)
                n = std::max(n, level(a));
            return n;
        };
        u32 r = 0;
        if (e.is_list() || e.is(Op::DATA) || e.is(Op::SIZED) || e.is(Op::RANGE) || e.is(Op::BOOL)) {
            r = most(e.args());
        } else if (e.is(Op::MASK_SHL, 4) && e[1] == Value::small(0) && e[2] == Value::small(0)) {
            r = level(e[3]);  // (a cast)
        } else if (e.is(Op::ADD, 2) && e[0].is_int()) {
            r = level(e[1]);  // (an offset)
        } else if (e.is(Op::MUL, 2) && small_in(e[0], -1, -1)) {
            r = level(e[1]);
        } else if (!named(e)) {
            r = 1 + most(e.args());
        }
        levels_.put(e, r);
        return r;
    }
    // e says as much as a name would, and more than a number (a word of memory
    // says where it is, not what: `mem[752 len 16]`)
    bool says_itself(Value e)
    {
        return !e.is(Op::MEM) && width(e) < kLeastNamed && kind(e) == Kind::Pure && (named(e) || level(e) < 2);
    }

    // operand k of v is a word (or a list of them), not bytes, a place, a
    // variable set, a call's gas
    static bool word_operand(Value v, u32 k) noexcept
    {
        switch (v.op()) {
            case Op::SETVAR: return k == 1;
            case Op::SI: return true;  // (its key; its base a place, whose keys are)
            case Op::CALL:
            case Op::CALLCODE:
            case Op::DELEGATECALL:
            case Op::STATICCALL: return k >= 2;
            default: return true;
        }
    }
    // operand k of v is a place in memory, in the calldata: what is a number
    // of bytes past a word is named without the number - the places next to
    // it share the word, and a word written after its length is read as text
    static bool offset(Value v, u32 k) noexcept
    {
        const bool place = k == 0 ? v.is(Op::RANGE) || v.is(Op::CALLDATALOAD) || v.is(Op::CALLDATA_BYTES) || v.is(Op::CODE_BYTES)
                                  : k == 1 && v.is(Op::RETURNDATA_BYTES);
        return place && v[k].is(Op::ADD) && v[k][0].is_int();
    }
    // operand k of v is a length of bytes made of a difference, `len _5 + 96 -
    // mem[64]`, `len floor32(cd[b] - cd[a] + 31)`: an end less a start, read
    // against the place it goes with - as it is
    static bool difference(Value v, u32 k)
    {
        const bool length = k == 1 ? v.is(Op::RANGE) || v.is(Op::CALLDATA_BYTES) || v.is(Op::CODE_BYTES) || v.is(Op::STORAGE_RANGE) || v.is(Op::STORE_RANGE)
                                   : k == 2 && v.is(Op::RETURNDATA_BYTES);
        if (!length)
            return false;
        const auto less = [](auto&& self, Value n) -> bool {
            if (n.is(Op::MASK_SHL, 4))
                return self(self, n[3]);  // (rounded to words, a number of words)
            if (n.is(Op::DIV, 2))
                return self(self, n[0]);
            if (!n.is(Op::ADD) && !n.is(Op::MUL))
                return false;
            check_stack();
            return std::any_of(n.begin(), n.end(), [&](Value t) {
                return (n.is(Op::ADD) && t.is(Op::MUL) && t[0].is_int() && EvmInt(t[0]).sign() < 0) || self(self, t);
            });
        };
        return less(less, v[k]);
    }
    // v is bytes put together, each operand in its place - a selector over the
    // top of a word, `mem[164 len 1] << 24 | ...`: the printer reads the word,
    // or the list, they make; none of them has a name
    static bool together(Value v)
    {
        const auto small = [](Value n) { return n.is_small() && n.small_val() % 8 == 0; };
        const auto piece = [&](Value a) {
            if (a.is(Op::MUL, 2) && a[0].is_int()) {
                const EvmInt n = EvmInt(a[0]).word();
                return !n.is_zero() && n == EvmInt::pow2(n.bit_length() - 1) && n.bit_length() % 8 == 1;
            }
            return a.is_int() || (a.is(Op::MASK_SHL, 4) && small(a[0]) && small(a[1]) && small(a[2])) || a.is(Op::MEM) ||
                   a.is(Op::RETURNDATA_BYTES) || a.is(Op::CALLDATA_BYTES) || a.is(Op::CODE_BYTES);
        };
        return v.is(Op::OR) && std::all_of(v.begin(), v.end(), piece);
    }
    // the operand of a piece that is bytes of memory moved to their place
    // (`mem[164 len 1] << 24`), 0 for another piece: no word either, what its
    // place reads is
    static u32 moved_bytes(Value piece) noexcept
    {
        const u32 at = piece.is(Op::MASK_SHL, 4) ? 3 : piece.is(Op::MUL, 2) ? 1 : 0;
        const Value b = at ? piece[at] : Value();
        return at && (b.is(Op::MEM) || b.is(Op::RETURNDATA_BYTES) || b.is(Op::CALLDATA_BYTES) || b.is(Op::CODE_BYTES)) ? at : 0;
    }
    // operand k of v is the place a line writes (its keys read, not itself)
    static bool place_operand(Value v, u32 k) noexcept { return k == 0 && v.is(Op::SET, 2) && (v[0].is(Op::ST, 3) || v[0].is(Op::SALL, 1)); }
    // e stands where a word is read (not the bytes of a hash, a write)
    static bool bytes_at(Value v, u32 k) noexcept
    {
        switch (v.op()) {
            case Op::DATA:
            case Op::SHA3:
                return true;
            case Op::SIZED:
                return false;
            case Op::SETMEM:
                return k == 1;
            case Op::RETURN:
            case Op::REVERT:
                return true;
            case Op::LOG0:
            case Op::LOG1:
            case Op::LOG2:
            case Op::LOG3:
            case Op::LOG4:
                return k == 0;
            case Op::CALL:
            case Op::CALLCODE:
                return k >= 4;
            case Op::DELEGATECALL:
            case Op::STATICCALL:
                return k >= 3;
            case Op::CREATE:
            case Op::CREATE2:
                return k == 2;
            case Op::PRECOMPILED:
                return k == 3;
            case Op::REQUIRE:
                return k == 1;
            case Op::STORE_RANGE:
                return k == 2;
            case Op::ARR:
                return k > 0;
            default:
                return false;
        }
    }

    // ---- how many times each is read (backward) --------------------------------------------

    using Counts = std::unordered_map<u64, u32>;
    // a block's: for each line, the expressions it holds that are read again
    // past it, or by it alone twice - with every read until one is changed
    struct Candidate {
        Value e;
        u32 reads = 0;    // in the line and after it
        u32 own = 0;      // by the line's own operands
        bool here = false;  // the line reads it itself (its own operands)
        bool spread = false;  // else: more than one of its blocks and the lines after do
    };
    struct Block {
        std::vector<std::vector<Candidate>> lines;
        Counts exposed;  // the reads a name set before the block would serve
    };

    void add(Counts& c, Value e)
    {
        if (weighing_)
            known_.emplace(e.raw(), e);
        else if (!worth_.contains(e.raw()))
            return;
        ++c[e.raw()];
    }
    // the expressions the ast holds often enough, wherever they are, that a
    // name could pay
    void weigh(Value trace)
    {
        Counts all;
        MemoSet<Value> seen;
        weighing_ = true;
        turns_.clear();
        const auto rec = [&](auto&& self, Value t) -> void {
            if (!seen.add(t))
                return;
            check_stack();
            for (const Value l : t.args()) {
                poll();
                if (!l.is_expr())
                    continue;
                count(l, false, all);
                for (u32 k = 0; k < l.size(); ++k)
                    if (block_at(l, k))
                        self(self, l[k]);
            }
        };
        rec(rec, trace);
        weighing_ = false;
        worth_.clear();
        for (const auto& [raw, n] : all)
            if (n >= 2) {
                const Value e = known_.find(raw)->second;
                if (saves(e, n, 0, true) >= least_of_arm(e))
                    worth_.insert(raw);
            }
    }
    // what a name for e must save at the least, in an arm (kSavesLong elsewhere)
    i64 least_of_arm(Value e) { return arms_.contains(e.raw()) && kind(e) == Kind::Calls ? kSavesCall : kSavesLong; }
    // the characters a name for e read n times saves, its line depth levels
    // deep (page: a line of kPageLine has it twice: one operation of named
    // words is named too - `uint128(claimData[_id].field_1024 + 1)` six times
    // over in one -, not a name)
    i64 saves(Value e, u32 n, u32 depth, bool page = false)
    {
        const i64 w = width(e);
        if (w < i64(kLeast) || (says_itself(e) && (!page || w < i64(kLeastPage) || named(e))) || (e.is_int() && n < kModulusReads))
            return -1;
        return i64(n - 1) * w - i64(n) * 4 - 8 - 4 * i64(depth);
    }
    // one of the line's own expressions prints long
    bool long_line(Value l)
    {
        for (u32 k = 0; k < l.size(); ++k)
            if (l[k].is_expr() && !block_at(l, k) && word_operand(l, k) && !l[k].is(Op::RANGE) && width(l[k]) > kLongLine)
                return true;
        return false;
    }
    // the line prints on more than kPageLine characters
    bool page_line(Value l)
    {
        u32 n = 0;
        for (u32 k = 0; k < l.size() && n <= kPageLine; ++k)
            if (l[k].is_expr() && !block_at(l, k))
                n += width(l[k]);
        return n > kPageLine;
    }
    // A branchless select, b ^ (c * (a ^ b)), stays arithmetic in the text where
    // an arm may fail (a SafeMath call the text would skip): that arm's name is
    // worth more than its characters, the choice reads it (`_x if n % 2 else 10**18`)
    void unchosen(Value v)
    {
        for (u32 k = 0; k < 2; ++k) {
            const Value b = v[k], m = v[1 - k];
            if (!m.is(Op::MUL) || m.size() < 2)
                continue;
            for (const Value f : m.args()) {
                if (!f.is(Op::XOR, 2) || (f[0] != b && f[1] != b) || !std::all_of(m.begin(), m.end(), [&](Value c) { return c == f || (!c.is_int() && alg::is_bool(c)); }))
                    continue;
                for (const Value arm : {f[0], f[1]})
                    if (kind(arm) == Kind::Calls)
                        arms_.insert(arm.raw());
            }
        }
    }
    // `x * c`, c a truth value, is written `x if c else 0` by itself only: in a
    // sum, a length it stays the product. Its name is worth more than its
    // characters, set to the choice - and where it holds a SafeMath call, that
    // keeps it a product anywhere (the choice would skip the call), the call's.
    void flagged(Value v)
    {
        if (kind(v) != Kind::Calls) {
            arms_.insert(v.raw());
            return;
        }
        const auto calls = [&](auto&& self, Value e) -> void {
            if (e.is(Op::SAFEMATH)) {
                arms_.insert(e.raw());
                return;
            }
            if (!(e.is_expr() || e.is_list()) || kind(e) != Kind::Calls)
                return;
            check_stack();
            for (const Value a : e.args())
                self(self, a);
        };
        calls(calls, v);
    }
    // what a flag multiplies in e, a length made of a difference (the rest of it
    // stays as it is), as `put` writes it: `-_49 + x * c - 32`
    template <class F>
    static Value flagged_in(Value e, F&& put)
    {
        if (by_flag(e))
            return put(e);
        if (!e.is(Op::ADD) && !e.is(Op::MUL) && !e.is(Op::DIV, 2) && !e.is(Op::MASK_SHL, 4))
            return e;
        check_stack();
        SmallVec<Value, 8> ops, flags;
        for (const Value a : e.args())
            ops.push_back(a);
        bool changed = false;
        for (usize i = 0; i < ops.size(); ++i) {
            const Value c = e.is(Op::ADD) ? flag_of(ops[i]) : Value();
            if (c.nil()) {
                const Value n = flagged_in(ops[i], put);
                changed |= n != ops[i];
                ops[i] = n;
                continue;
            }
            if (std::find(flags.begin(), flags.end(), c) != flags.end())
                continue;
            flags.push_back(c);
            SmallVec<Value, 8> its, rest;
            for (usize k = i; k < ops.size(); ++k)
                if (by(ops[k], c))
                    its.push_back(ops[k]);
            const Value p = its.size() == 1 ? its[0] : mk(Op::ADD, its.span()), n = put(p);
            if (n == p)
                continue;
            for (usize k = 0; k < ops.size(); ++k)
                if (k == i)
                    rest.push_back(n);
                else if (k < i || !by(ops[k], c))
                    rest.push_back(ops[k]);
            ops = rest;
            changed = true;
        }
        return !changed ? e : ops.size() == 1 ? ops[0] : mk_like(e, ops.span());
    }
    // the eligible expressions of v (at: bytes stand there), each as many
    // times as it prints
    void count(Value v, bool at_bytes, Counts& c, bool place = false)
    {
        if (!(v.is_expr() || v.is_list()))
            return;
        check_stack();
        if (++steps_ > kMaxSteps)
            return;
        if (v.is(Op::RANGE, 2) && objects_.contains(v.raw())) {
            if (v[1].is(Op::MEM))  // (all of its bytes: `_5[all]`)
                return;
            const auto part = [&](Value a) { count(a, false, c); };
            each_part(v[0], part);
            if (bytes_.contains(v.raw()))  // (`_5.data[0 len ceil32(_9)]`: the length as it is)
                part(v[1]);
            else
                each_part(v[1], part);
            return;
        }
        if (wide_as_said(v)) {
            count(v[0], false, c);
            count(v[1][1], false, c);
            return;
        }
        const bool glued = v.is_expr() && together(v);
        if (v.is_expr() && !at_bytes) {
            if (!place)
                put(v, c);
            if (terms(v) && !glued)
                sums(v, c);
        }
        if (const auto one = choice(v)) {
            for (const Value a : one->printed())
                count(a, false, c);
            return;
        }
        if (v.is(Op::XOR, 2))
            unchosen(v);
        else if (by_flag(v))
            flagged(v);
        if (glued) {
            for (const Value a : v.args()) {
                const u32 at = moved_bytes(a);
                count(at ? a[at] : a, true, c);
            }
            return;
        }
        for (u32 k = 0; k < v.size(); ++k)
            if (v.is_expr() && modulus(v, k))
                add(c, v[k]);
            else if (v.is_expr() && slot_operand(v, k))
                count_slot(v[k], c);
            else if (v.is_expr() && difference(v, k))
                (void)flagged_in(v[k], [&](Value e) {
                    count(e, false, c);
                    return e;
                });
            else if (!block_at(v, k) && (v.is_list() || word_operand(v, k)))
                count(place_operand(v, k) ? v[k][1] : v[k], v.is_expr() && bytes_at(v, k), c, v.is_expr() && offset(v, k));
    }
    // a write of memory of as many bytes as its range says, `mem[_5 len 32 * n] =
    // 0`: how many is said there, once
    static bool wide_as_said(Value v) noexcept
    {
        return v.is(Op::SETMEM, 2) && v[0].is(Op::RANGE, 2) && v[1].is(Op::SIZED, 2) && v[1][0] == v[0][1];
    }
    // The number of a storage slot, `stor[(owner << 96) + 32 * n + 64]`: what says
    // which region of the storage it is in is read in its place, wherever it is
    // read - a name for a part of the sum would hide it, `stor[_6 + 64]`. What is
    // named there: an index, a key; and the number of a slot that is a hash alone.
    // operand k of v is one
    static bool slot_operand(Value v, u32 k) noexcept
    {
        switch (v.op()) {
            case Op::SR:
            case Op::STORAGE_RANGE:
            case Op::STORE_RANGE:
            case Op::TLOAD:
            case Op::TSTORE: return k == 0;
            case Op::STORAGE:
            case Op::STORE: return k == 2;
            default: return false;
        }
    }
    // t, all of a slot's number or a term of it, says the region: a hash (a
    // mapping's element, an array's data), a word in the high bits alone (the
    // 2^64 slots from there on are its own)
    static bool region(Value t) { return t.is_expr() && (t.is(Op::SHA3) || alg::low_zero_bits(t) >= 64); }
    // s, such a number, with each word in it that says no region as `word`
    // writes it (its second argument: bytes stand there)
    template <class F>
    static Value in_slot(Value s, F&& word)
    {
        check_stack();
        const bool sum = s.is(Op::ADD), hashed = s.is(Op::SHA3) || s.is(Op::DATA) || s.is(Op::SIZED);
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (u32 k = 0; k < s.size(); ++k) {
            const Value a = s[k];
            const bool within = sum      ? region(a)
                                : hashed ? a.is(Op::SHA3) || a.is(Op::DATA) || a.is(Op::SIZED) || (a.is(Op::ADD) && std::any_of(a.begin(), a.end(), region))
                                         : false;
            ops.push_back(within ? in_slot(a, word) : word(a, bytes_at(s, k)));
            changed |= ops.back() != a;
        }
        if (!changed)
            return s;
        const Value r = mk_like(s, ops.span());
        cx().pcs.inherit(r, s);
        return r;
    }
    void count_slot(Value s, Counts& c)
    {
        if (!s.is(Op::ADD) && !region(s))
            return count(s, false, c);
        if (!s.is(Op::ADD))
            put(s, c);
        (void)in_slot(s, [&](Value a, bool at_bytes) {
            count(a, at_bytes, c);
            return a;
        });
    }
    // operand k of v is the number v is computed modulo - of a field, a
    // curve's: 32 bytes at every step of the computation, one name in them
    static bool modulus(Value v, u32 k) noexcept { return k == 2 && (v.is(Op::ADDMOD, 3) || v.is(Op::MULMOD, 3)) && v[2].is_int(); }
    // v is made of terms some of which may be named: a sum, the bits of
    // several words (`r | 64 * (x > y)`, a step of a logarithm)
    static bool terms(Value v) noexcept { return v.is(Op::ADD) || v.is(Op::OR); }
    // the sums of some of a sum's terms, next to one another in their order
    // (without its constant: what `base + 36` and `base + 68` share)
    void sums(Value v, Counts& c)
    {
        std::span<const Value> ts = v.args();
        const bool constant = v.is(Op::ADD) && !ts.empty() && ts[0].is_int();
        if (constant)
            ts = ts.subspan(1);
        if (ts.size() < 2 || ts.size() > kMaxTerms)
            return;
        // (one printed as a product - (t - L) * (t - L - 1), spread over its
        // terms - prints none of its parts)
        if (alg::factor_sum(v))
            return;
        for (usize i = 0; i < ts.size(); ++i)
            for (usize n = 2; i + n <= ts.size(); ++n) {
                if (n == ts.size() && !constant)
                    continue;  // (v itself)
                put(mk(v.op(), ts.subspan(i, n)), c);
            }
    }
    // e, one more time
    void put(Value e, Counts& c)
    {
        bool turned = false;
        const Value k = upright(e, turned);
        if (!eligible(k))
            return;
        if (weighing_ && k.is(Op::ADD))
            turns_[k.raw()] += turned ? 1 : -1;
        add(c, k);
    }

    // what the line may change leaves the counts
    void kill(Value l, Counts& c)
    {
        const EffectSummary& s = summary(l);
        if (!(s.writes & ~(simplify::S_LOG | simplify::S_GAS | simplify::S_MSIZE)) || c.empty())
            return;
        const bool state = s.writes & ~(simplify::S_LOG | simplify::S_GAS | simplify::S_MSIZE | simplify::S_VARS);
        const bool vars = s.writes & simplify::S_VARS;
        std::erase_if(c, [&](const auto& kv) {
            const Value e = known_.find(kv.first)->second;
            if (!(vars && e.has_flags(F_VAR)) && !(state && e.has_flags(F_MEM | F_MSIZE | F_STORAGE | F_STATE)))
                return false;
            return affects(l, e);
        });
    }

    const Block& block(Value trace)
    {
        if (const auto it = blocks_.find(trace.raw()); it != blocks_.end())
            return it->second;
        check_stack();
        Block b;
        b.lines.resize(trace.size());
        Counts after;
        for (u32 i = trace.size(); i-- > 0;) {
            poll();
            const Value l = trace[i];
            if (!l.is_expr() || steps_ > kMaxSteps)
                continue;
            Counts own;
            const bool loop = l.is(Op::WHILE) || l.is(Op::LOOP_PATH);
            count(l, false, own);
            std::vector<const Counts*> in;
            for (u32 k = 0; k < l.size(); ++k)
                if (block_at(l, k))
                    in.push_back(&block(l[k]).exposed);
            // (a loop's body, its head: every iteration's - only what no
            // iteration changes is read there by a name set before it)
            Counts inner;
            for (const Counts* c : in)
                for (const auto& [e, n] : *c)
                    inner[e] += n;
            if (loop) {
                kill(l, inner);
                kill(l, own);
            }
            kill(l, after);
            std::vector<Candidate>& cs = b.lines[i];
            const auto look = [&](u64 raw, bool here) {
                Candidate k;
                k.e = known_.find(raw)->second;
                k.here = here && !loop;
                if (const auto it = own.find(raw); k.here && it != own.end())
                    k.own = it->second;
                u32 groups = 0;
                const auto of = [&](const Counts& c) {
                    const auto it = c.find(raw);
                    if (it == c.end())
                        return;
                    k.reads += it->second;
                    ++groups;
                };
                of(own);
                if (loop) {
                    of(inner);
                    k.spread = k.reads >= 2;
                } else {
                    for (const Counts* c : in)
                        of(*c);
                }
                of(after);
                k.spread = k.spread || groups >= 2;
                if (k.reads >= 2 && (k.here || k.spread))
                    cs.push_back(k);
            };
            for (const auto& [raw, n] : own)
                look(raw, true);
            for (const auto& [raw, n] : inner)
                if (!own.contains(raw))
                    look(raw, false);
            // (in an order that is the ast's: the map's isn't)
            std::sort(cs.begin(), cs.end(), [](const Candidate& x, const Candidate& y) { return compare(x.e, y.e) < 0; });
            for (const auto& [e, n] : own)
                after[e] += n;
            for (const auto& [e, n] : inner)
                after[e] += n;
        }
        b.exposed = std::move(after);
        return blocks_.emplace(trace.raw(), std::move(b)).first->second;
    }

    // ---- the names set, read (forward) ------------------------------------------------------

    // An expression this round gave a name to, with all its parts. The round
    // names nothing of them, nor what holds it (nor the parts of that), where
    // the name is read: the counts there are the next round's. Where it isn't -
    // another arm of the if, past a write that ends it - they are as counted,
    // and the same expression gets a name again (c00778's exponentiations,
    // forty in one function).
    struct Taken {
        Value e;
        std::unordered_set<u64> parts;
    };
    struct Active {
        Value e, name;
        const Taken* taken = nullptr;  // (a name this round gave)
    };
    // its name, for the same number where a sum or a comparison has it (`p - x`,
    // `x == p`); NIL for another number
    static Value number_name(Value c, const std::vector<Active>& env)
    {
        if (c.is_int() && !c.is_small())
            for (const Active& a : env)
                if (a.e.is_int() && EvmInt(a.e).word() == EvmInt(c).word())
                    return a.name;
        return Value();
    }
    static bool compares(Value v) noexcept { return v.is(Op::EQ, 2) || v.is(Op::LT, 2) || v.is(Op::GT, 2) || v.is(Op::LE, 2) || v.is(Op::GE, 2); }
    // the line l may change what e gives, or the name
    bool changes(Value l, const Active& a) { return affects(l, a.e) || affects(l, a.name); }

    // The variables the line l sets, its blocks' lines too, all of them; known:
    // it sets no other; rest: what else it does.
    struct Written {
        bool known = true;
        std::unordered_set<u64> names;
        EffectSummary rest;
    };
    const Written& written(Value l)
    {
        if (const auto it = written_.find(l.raw()); it != written_.end())
            return it->second;
        check_stack();
        Written w;
        const EffectSummary& s = summary(l);
        bool within = false;  // (a line of blocks: what they set)
        for (u32 k = 0; k < l.size(); ++k) {
            const simplify::Arg a = simplify::arg_kind(l.op(), k);
            if (a != simplify::Arg::Trace && a != simplify::Arg::Setvars)
                continue;
            within = true;
            const Value lines = l[k];
            for (const Value x : lines.children()) {
                if (!x.is_expr())
                    continue;
                const Written& in = written(x);
                w.known = w.known && in.known;
                w.names.insert(in.names.begin(), in.names.end());
            }
        }
        if (!within && (s.writes_any & simplify::S_VARS))
            w.known = false;
        if (!s.var_writes.nil())
            for (const Value n : s.var_writes.args())
                w.names.insert(n.raw());
        w.rest = s;
        w.rest.writes &= ~u32(simplify::S_VARS);
        w.rest.writes_any &= ~u32(simplify::S_VARS);
        w.rest.var_writes = Value();
        return written_.emplace(l.raw(), std::move(w)).first->second;
    }
    // The line l may change what e gives. (A summary lists 32 variables, past
    // them it says any: a long loop, a long if would end every name - those it
    // sets are asked for then.)
    bool affects(Value l, Value e)
    {
        const EffectSummary& s = summary(l);
        if (!simplify::affects(s, e))
            return false;
        if (!(s.writes_any & simplify::S_VARS) || !e.has_flags(F_VAR))
            return true;
        const EffectSummary& r = summary(e);
        const Written& w = written(l);
        if (!w.known || (r.reads_any & simplify::S_VARS))
            return true;
        if (!r.var_reads.nil() && std::any_of(r.var_reads.begin(), r.var_reads.end(), [&](Value n) { return w.names.contains(n.raw()); }))
            return true;
        return simplify::affects(w.rest, e);
    }

    // e, evaluated by the line l in every run, is the first of its parts
    // that may fail: the first SafeMath call the machine evaluates there
    // (the operands of each operation before it, in their order) is e's
    static bool first_to_fail(Value l, Value e)
    {
        const Value at = l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3) || l.is(Op::REQUIRE) || l.is(Op::ASSERT, 1) ? l[0] : l;
        if (l.is(Op::WHILE) || l.is(Op::LOOP_PATH))
            return false;
        bool found = false, sure = false;
        const auto look = [&](auto&& self, Value v, bool eager) -> void {
            if (found || !(v.is_expr() || v.is_list()))
                return;
            check_stack();
            if (v == e) {
                found = true;
                sure = eager;
                return;
            }
            for (u32 k = 0; k < v.size() && !found; ++k)
                self(self, v[k], eager && !skipped(v, k));
            if (!found && v.is(Op::SAFEMATH))
                found = true;  // (another's first)
        };
        look(look, at, true);
        return found && sure;
    }
    // the variables set on every path so far
    using Defined = std::unordered_set<u64>;

    // (a loop: the variables it starts with - its body may run never)
    static void define(Value l, Defined& d)
    {
        if (l.is(Op::WHILE, 4)) {
            const Value starts = l[3];
            for (const Value x : starts.children())
                if (x.is(Op::SETVAR, 2))
                    d.insert(x[0].raw());
            return;
        }
        if (l.is(Op::LOOP_PATH))
            return;
        const EffectSummary& s = summary(l);
        if (!s.var_writes.nil())
            for (const Value n : s.var_writes.args())
                d.insert(n.raw());
    }
    bool all_set(Value e, const Defined& d)
    {
        const EffectSummary& s = summary(e);
        if (s.reads_any & simplify::S_VARS)
            return false;
        if (!s.var_reads.nil())
            for (const Value n : s.var_reads.args())
                if (!d.contains(n.raw()))
                    return false;
        return true;
    }
    // e holds x's terms among a sum's
    static bool within(Value sum, Value x)
    {
        if (!terms(sum) || !x.is(sum.op()) || sum.size() < x.size())
            return false;
        for (const Value t : x.args())
            if (std::find(sum.begin(), sum.end(), t) == sum.end())
                return false;
        return true;
    }

    // a slot's number with what the names hold read by them (count_slot)
    Value read_slot(Value s, const std::vector<Active>& env, Memo<Value, Value>& memo)
    {
        if (!s.is(Op::ADD) && !region(s))
            return read(s, false, env, memo);
        if (!s.is(Op::ADD))
            for (const Active& a : env)
                if (a.e == s)
                    return a.name;
        return in_slot(s, [&](Value a, bool at_bytes) { return read(a, at_bytes, env, memo); });
    }
    // v with what the names hold read by them
    Value read(Value v, bool at_bytes, const std::vector<Active>& env, Memo<Value, Value>& memo, bool place = false)
    {
        if (place) {
            // (a name of the ast's own that holds it all, else its word's)
            for (const Active& a : env)
                if (a.e == v && !made_.contains(a.name.raw()))
                    return a.name;
        } else if (!at_bytes && (v.is_expr() || v.is_name())) {
            for (const Active& a : env)
                if (a.e == v)
                    return a.name;
            if (bool t1 = false, t2 = false; v.is(Op::ADD))
                for (const Active& a : env)
                    if (a.e.is(Op::ADD) && a.e.size() == v.size() && upright(a.e, t1) == upright(v, t2) && t1 == t2)
                        return a.name;
        }
        if (!(v.is_expr() || v.is_list()))
            return v;
        // (memoized where a word stands: bytes hold no name themselves)
        at_bytes = at_bytes || place;
        if (!at_bytes)
            if (const Value* r = memo.find(v))
                return *r;
        check_stack();
        if (++steps_ > kMaxSteps)
            return v;
        if (v.is(Op::RANGE, 2) && objects_.contains(v.raw())) {
            if (v[1].is(Op::MEM))
                return v;
            const auto part = [&](Value a) { return read(a, false, env, memo); };
            const bool bytes = bytes_.contains(v.raw());
            const Value at = with_parts(v[0], part), n = bytes ? part(v[1]) : with_parts(v[1], part);
            if (at == v[0] && n == v[1])
                return v;
            const Value r = mk(Op::RANGE, at, n);
            objects_.insert(r.raw());
            if (bytes)
                bytes_.insert(r.raw());
            return r;
        }
        if (wide_as_said(v)) {
            const Value range = read(v[0], false, env, memo), set = read(v[1][1], false, env, memo);
            if (range == v[0] && set == v[1][1])
                return v;
            const Value args[] = {range, mk(Op::SIZED, range[1], set)}, r = mk_like(v, args);
            cx().pcs.inherit(r, v);
            return r;
        }
        SmallVec<Value, 8> ops;
        bool changed = false;
        const bool glued = v.is_expr() && together(v);
        if (const auto one = choice(v)) {
            const Value r = chosen(v, *one, [&](Value a) {
                if (bool t1 = false, t2 = false; !one->abs.nil() && a.is(Op::ADD))
                    for (const Active& n : env)  // (or the opposite of what a name holds)
                        if (n.e.is(Op::ADD) && n.e.size() == a.size() && upright(n.e, t1) == upright(a, t2))
                            return n.name;
                return read(a, false, env, memo);
            });
            if (!at_bytes)
                memo.put(v, r);
            return r;
        }
        if (glued) {
            for (const Value a : v.args()) {
                const u32 at = moved_bytes(a);
                Value n = at ? read(a[at], true, env, memo) : read(a, true, env, memo);
                if (at) {
                    SmallVec<Value, 4> parts;
                    for (u32 k = 0; k < a.size(); ++k)
                        parts.push_back(k == at ? n : a[k]);
                    n = n == a[at] ? a : mk_like(a, parts.span());
                }
                changed |= n != a;
                ops.push_back(n);
            }
        } else if (terms(v)) {
            // some of its terms a name's sum
            for (const Value t : v.args())
                ops.push_back(t);
            for (const Active& a : env) {
                // (or taken away: the opposite of its terms)
                const bool added = within(v, a.e);
                if (!added && !(v.is(Op::ADD) && a.e.is(Op::ADD) && v.size() > a.e.size()))
                    continue;
                const Value e = added ? a.e : opposite(a.e);
                if (!e.is(v.op()) || !std::all_of(e.begin(), e.end(), [&](Value t) { return std::find(ops.begin(), ops.end(), t) != ops.end(); }))
                    continue;
                SmallVec<Value, 8> rest;
                bool put = false;
                for (const Value t : ops) {
                    if (std::find(e.begin(), e.end(), t) == e.end())
                        rest.push_back(t);
                    else if (!put) {
                        rest.push_back(added ? a.name : mk(Op::MUL, Value::small(-1), a.name));
                        put = true;
                    }
                }
                // (not where the sum prints shorter whole: the product it is)
                const Value r = rest.size() == 1 ? rest[0] : mk_like(v, rest.span());
                if (width(r) >= width(ops.size() == v.size() ? v : mk_like(v, ops.span())))
                    continue;
                ops = rest;
                changed = true;
            }
            for (Value& t : ops) {
                const Value p = v.is(Op::ADD) ? number_name(t, env) : Value(), n = p.nil() ? read(t, false, env, memo) : p;
                changed |= n != t;
                t = n;
            }
        } else if (v.is(Op::MUL)) {
            bool turned = false;
            for (const Value f : v.args()) {
                Value n = f;
                if (bool t1 = false, t2 = false; f.is(Op::ADD))
                    // (its name, or its opposite's)
                    for (const Active& a : env)
                        if (a.e.is(Op::ADD) && a.e.size() == f.size() && upright(a.e, t1) == upright(f, t2)) {
                            n = a.name;
                            turned ^= t1 != t2;
                            break;
                        }
                if (n == f)
                    n = read(f, false, env, memo);
                changed |= n != f;
                ops.push_back(n);
            }
            if (changed) {
                const Value r = times(EvmInt(turned ? -1 : 1), ops.span());
                if (!at_bytes)
                    memo.put(v, r);
                return r;
            }
        } else {
            for (u32 k = 0; k < v.size(); ++k) {
                const Value c = v[k];
                Value n = c;
                if (v.is_expr() && place_operand(v, k)) {
                    const Value at = read(c[1], false, env, memo);
                    if (at != c[1])
                        n = mk(Op::ST, c[0], at, c[2]);
                } else if (v.is_expr() && (modulus(v, k) || (c.is_int() && compares(v)))) {
                    if (const Value p = number_name(c, env); !p.nil())
                        n = p;
                } else if (v.is_expr() && slot_operand(v, k)) {
                    n = read_slot(c, env, memo);
                } else if (v.is_expr() && difference(v, k)) {
                    n = flagged_in(c, [&](Value e) { return read(e, false, env, memo); });
                } else if (!block_at(v, k) && (v.is_list() || word_operand(v, k))) {
                    n = read(c, v.is_expr() && bytes_at(v, k), env, memo, v.is_expr() && offset(v, k));
                    // (a test the printer has a form for, `mem[a len 4] ==
                    // mem[b len 4]`: not with a name in it that prints it longer)
                    if (n != c && (c.is(Op::ADD) || c.is(Op::MUL)) && tested(v, k) && test_width(n) >= test_width(c))
                        n = c;
                }
                changed |= n != c;
                ops.push_back(n);
            }
        }
        Value r = v;
        if (changed) {
            r = ops.size() == 1 && terms(v) ? ops[0] : mk_like(v, ops.span());
            if (v.is(Op::EQ, 2) && width(r) >= width(v))
                r = v;  // (a slice compared with its value: as above)
            else
                cx().pcs.inherit(r, v);
        }
        if (!at_bytes)
            memo.put(v, r);
        return r;
    }

    Value walk(Value trace, std::vector<Active>& env, Defined& defined, u32 depth)
    {
        check_stack();
        const auto it = blocks_.find(trace.raw());
        std::vector<Value> out;
        out.reserve(trace.size());
        bool changed = false;
        for (u32 i = 0; i < trace.size(); ++i) {
            poll();
            const Value l = trace[i];
            if (!l.is_expr() || ++steps_ > kMaxSteps) {
                out.push_back(l);
                continue;
            }
            // the names worth a line before this one, the most first
            bool calls_set = false;
            if (it != blocks_.end()) {
                std::vector<std::pair<i64, Value>> pays;
                // (those that hold what this walk gave a name to: the next one's)
                std::vector<std::pair<i64, Value>> waits;
                for (const Candidate& k : it->second.lines[i]) {
                    // (a variable that holds it, or is set to it here, is its name)
                    if (part_of_taken(k.e, env) || (l.is(Op::SETVAR, 2) && same(l[1], k.e)) || !all_set(k.e, defined) ||
                        std::any_of(env.begin(), env.end(), [&](const Active& a) { return same(a.e, k.e); }))
                        continue;
                    if (kind(k.e) == Kind::Calls && !(k.here && first_to_fail(l, k.e)))
                        continue;
                    // (an arm: however deep it stands, the line its name takes is worth it)
                    if (const i64 s = saves(k.e, k.reads, depth, k.own >= 2 && page_line(l));
                        s >= (k.e.is(Op::MEM) ? kSavesMemory : kSaves) || (s >= kSavesLong && k.own >= 2 && long_line(l)) ||
                        (arms_.contains(k.e.raw()) && saves(k.e, k.reads, 0) >= least_of_arm(k.e)))
                        (holds_taken(k.e, env) ? waits : pays).emplace_back(s, k.e);
                }
                std::stable_sort(pays.begin(), pays.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                for (const auto& [gain, e] : pays) {
                    // (one that may fail: the first of them set first)
                    if (part_of_taken(e, env) || (kind(e) == Kind::Calls && calls_set))
                        continue;
                    if (holds_taken(e, env)) {
                        waits.emplace_back(gain, e);
                        continue;
                    }
                    // (a part of one that waits, and is worth more, waits with it: named
                    // now it would break the sum - c00638's `_param3 + _4 + _3 + 36`, each
                    // place of a tuple's members, for `_159 + 36`)
                    if (!last_ && std::any_of(waits.begin(), waits.end(), [&](const auto& w) { return w.first > gain && (reads(w.second, e) || overlaps(w.second, e)); }))
                        continue;
                    calls_set = calls_set || kind(e) == Kind::Calls;
                    // (its own parts named before it read so in it)
                    const Value name = fresh();
                    // (a sum: the way round most of its readers have it)
                    const auto turns = turns_.find(e.raw());
                    const Value held = turns != turns_.end() && turns->second > 0 ? alg::neg(e) : e;
                    const Value set = mk(Op::SETVAR, name, held);
                    cx().pcs.inherit(set, l);
                    out.push_back(set);
                    taken_.push_back(taken(e));
                    env.push_back(Active{held, name, &taken_.back()});
                    made_.insert(name.raw());
                    defined.insert(name.raw());
                    ++named_;
                    changed = true;
                }
            }
            bool traces = false;
            for (u32 k = 0; k < l.size(); ++k)
                traces = traces || block_at(l, k);
            const bool loop = l.is(Op::WHILE) || l.is(Op::LOOP_PATH);
            // (a variable the line itself sets, not by a SETVAR: no read)
            if (!traces && !l.is(Op::SETVAR, 2))
                if (const Value w = summary(l).var_writes; !w.nil())
                    std::erase_if(env, [&](const Active& a) { return a.e.is_name() && std::find(w.begin(), w.end(), a.e) != w.end(); });
            Memo<Value, Value> memo;
            Value n = env.empty() ? l : read(l, false, env, memo);
            if (loop)
                // (its head and its body: what no iteration changes)
                std::erase_if(env, [&](const Active& a) { return changes(l, a); });
            if (loop && !env.empty()) {
                Memo<Value, Value> again;
                n = read(l, false, env, again);
            } else if (loop) {
                n = l;
            }
            if (n != l && !loop)
                n = past_calls(n, env);
            if (n.is(Op::SETVAR, 2) && n[0] == n[1]) {
                // (a variable set to what it holds)
                changed = true;
                continue;
            }
            if (loop)
                define(l, defined);
            if (traces) {
                SmallVec<Value, 4> ops;
                std::vector<Defined> ends;
                bool ch = false;
                for (u32 k = 0; k < n.size(); ++k) {
                    if (!block_at(n, k)) {
                        ops.push_back(n[k]);
                        continue;
                    }
                    std::vector<Active> in = env;
                    Defined d = defined;
                    const Value t = walk(n[k], in, d, depth + 1);
                    if (!simplify::ends(n[k]))
                        ends.push_back(std::move(d));
                    ch |= t != n[k];
                    ops.push_back(t);
                }
                if (ch) {
                    const Value m = arms(mk_like(n, ops.span()));
                    if (!m.nil())
                        cx().pcs.inherit(m, l);
                    n = m;
                }
                if (!loop && !ends.empty()) {
                    // (set on every path past it)
                    Defined both = std::move(ends[0]);
                    for (usize k = 1; k < ends.size(); ++k)
                        std::erase_if(both, [&](u64 x) { return !ends[k].contains(x); });
                    if (ends.size() < 2 || l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3))
                        defined = std::move(both);
                }
            } else {
                define(l, defined);
            }
            if (!loop)
                std::erase_if(env, [&](const Active& a) { return changes(l, a); });
            // a variable set to an expression: what reads it past the line
            if (l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && l[1].is_expr() && !truth(l[1]) &&
                kind(l[1]) != Kind::Moves && !l[1].is(Op::SIZED) && !simplify::affects(l, l[1]) &&
                width(l[1]) >= kLeastHeld && !says_itself(l[1]) &&
                std::none_of(env.begin(), env.end(), [&](const Active& a) { return a.e == l[1]; }))
                env.push_back(Active{l[1], l[0]});
            // (one set to another: read as it, while both stay)
            if (n.is(Op::SETVAR, 2) && n[0].is_name(NameKind::TMP) && n[1].is_name(NameKind::TMP))
                env.push_back(Active{n[0], n[1]});
            if (env.size() > kMaxHeld)
                if (const auto old = std::find_if(env.begin(), env.end(), [&](const Active& a) { return !made_.contains(a.name.raw()); }); old != env.end())
                    env.erase(old);
            changed |= n != l;
            if (!n.nil())
                out.push_back(n);
        }
        return changed ? mk_trace(std::span<const Value>(out.data(), out.size())) : trace;
    }
    // The line l past the names set before it: a SafeMath call one of them made,
    // which l reads again in what it may not evaluate alone - the second
    // operand of an `and`, an `or` -, has run, its checks with it: there it is
    // the arithmetic it gives, `_16 = sha3(SafeMath.sub(_1, 1), ..)`, then `not
    // stor[_16] and x < _1 - 1`, not a check that looks skipped (as lot 8
    // writes the lines past a call: Rewriter::uses).
    Value past_calls(Value l, const std::vector<Active>& env)
    {
        if (!ctx_.safemath)
            return l;
        for (const Active& a : env) {
            if (!made_.contains(a.name.raw()) || kind(a.e) != Kind::Calls)
                continue;
            // (one with another in it first, while it has it as the name's)
            std::vector<Value> calls;
            calls_in(a.e, calls);
            for (usize k = calls.size(); k-- > 0;)
                if (at_once(a.e, calls[k]) && !at_once(l, calls[k]))
                    l = replaced(l, calls[k], result(calls[k]));
        }
        return l;
    }
    static void calls_in(Value v, std::vector<Value>& out)
    {
        if (!(v.is_expr() || v.is_list()))
            return;
        check_stack();
        for (const Value a : v.args())
            calls_in(a, out);
        if (v.is(Op::SAFEMATH) && std::find(out.begin(), out.end(), v) == out.end())
            out.push_back(v);
    }
    // every evaluation of v evaluates x, in the text too
    static bool at_once(Value v, Value x)
    {
        if (v == x)
            return true;
        if (!(v.is_expr() || v.is_list()))
            return false;
        check_stack();
        for (u32 k = 0; k < v.size(); ++k)
            if (!block_at(v, k) && !skipped(v, k) && at_once(v[k], x))
                return true;
        return false;
    }
    // operand k of v may not be evaluated where v is (a call's gas never is in
    // the text)
    static bool skipped(Value v, u32 k) noexcept
    {
        switch (v.is_expr() ? v.op() : Op::STOP) {
            case Op::LAND:
            case Op::LOR:
            case Op::AND:
            case Op::OR:
            case Op::FAND:
            case Op::FOR: return k > 0;
            case Op::CALL:
            case Op::CALLCODE:
            case Op::DELEGATECALL:
            case Op::STATICCALL: return k == 1;
            default: return false;
        }
    }
    // v's own parts (not its blocks) with y for x
    static Value replaced(Value v, Value x, Value y)
    {
        if (v == x)
            return y;
        if (!(v.is_expr() || v.is_list()))
            return v;
        check_stack();
        SmallVec<Value, 8> ops;
        bool changed = false;
        for (u32 k = 0; k < v.size(); ++k) {
            const Value n = block_at(v, k) ? v[k] : replaced(v[k], x, y);
            changed |= n != v[k];
            ops.push_back(n);
        }
        if (!changed)
            return v;
        // (a sum in a sum: one)
        const Value r = v.is(Op::ADD) || v.is(Op::MUL) ? alg::apply(v.op(), ops.span()) : mk_like(v, ops.span());
        cx().pcs.inherit(r, v);
        return r;
    }
    // what a SafeMath call gives, its checks passed
    Value result(Value call) const
    {
        const auto n = usize(call[0].small_val());
        if (n >= ctx_.safemath->fns.size() || call.size() < 2 || (ctx_.safemath->fns[n].params > 1 && call.size() < 3))
            return call;
        const auto& f = ctx_.safemath->fns[n];
        const auto of = [&](auto&& self, Value v) -> Value {
            if (v.is_name(NameKind::SAFEMATH_PARAM))
                return v.name_id() == 0 ? call[1] : call[2];
            if (!v.is_expr())
                return v;
            check_stack();
            SmallVec<Value, 4> ops;
            for (const Value a : v.args())
                ops.push_back(self(self, a));
            return alg::apply(v.op(), ops.span());
        };
        return of(of, f.result);
    }

    // an if one arm of which has no line left: on the other alone (NIL: none
    // has, and its condition can't fail)
    static Value arms(Value l)
    {
        if (!l.is(Op::IF, 3) || l[1].size())
            return l;
        if (l[2].size())
            return mk(Op::IF, alg::iszero(l[0]), l[2], l[1]);
        return simplify::summary(l[0]).control ? l : Value();
    }

    Taken taken(Value e)
    {
        Taken t{e, {}};
        const auto rec = [&](auto&& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !t.parts.insert(v.raw()).second)
                return;
            check_stack();
            if (v.is(Op::ADD))
                t.parts.insert(upright(v).raw());
            for (const Value a : v.args())
                self(self, a);
        };
        rec(rec, e);
        return t;
    }
    // env: the names read where e would get its own
    static bool part_of_taken(Value e, const std::vector<Active>& env)
    {
        return std::any_of(env.begin(), env.end(), [&](const Active& a) { return a.taken && a.taken->parts.contains(e.raw()); });
    }
    bool holds_taken(Value e, const std::vector<Active>& env)
    {
        return std::any_of(env.begin(), env.end(), [&](const Active& a) { return a.taken && (reads(e, a.taken->e) || overlaps(e, a.taken->e)); });
    }
    // e holds x, or a sum with its terms, whichever way round
    bool reads(Value e, Value x)
    {
        if (e == x)
            return true;
        if (!(e.is_expr() || e.is_list()))
            return false;
        check_stack();
        if (within(e, x) || (e.is(Op::ADD) && x.is(Op::ADD) && e.size() >= x.size() && (upright(e) == upright(x) || within(e, opposite(x)))))
            return true;
        return std::any_of(e.begin(), e.end(), [&](Value a) { return reads(a, x); });
    }
    static bool overlaps(Value a, Value b)
    {
        if (!terms(a) || !b.is(a.op()))
            return false;
        for (const Value t : a.args())
            if (!t.is_int() && std::find(b.begin(), b.end(), t) != b.end())
                return true;
        return false;
    }
    // ---- names -------------------------------------------------------------------------------

    void names_of(Value v)
    {
        if (v.is_name(NameKind::TMP)) {
            used_.insert(v.name_id());
            return;
        }
        if (v.is_leaf() && v.op() == Op::MSIZE)
            reads_msize_ = true;
        if (v.is(Op::LABEL))
            jumped_to_ = true;  // (no while: the lines after it run again, past what they change)
        if (!(v.is_expr() || v.is_list()) || !seen_.add(v))
            return;
        check_stack();
        for (const Value a : v.args())
            names_of(a);
    }
    Value fresh()
    {
        while (used_.contains(next_))
            ++next_;
        used_.insert(next_);
        return Value::name(NameKind::TMP, next_);
    }

    const TraceContext& ctx_;
    std::unordered_map<u64, Block> blocks_;
    std::unordered_map<u64, Written> written_;
    std::unordered_map<u64, Value> known_;
    std::unordered_set<u64> worth_;
    std::unordered_set<u64> arms_;  // (unchosen's, flagged's: worth a name whatever the characters)
    Memo<Value, u8> kinds_, said_;
    Memo<Value, Value> spelled_, opposites_;
    struct Upright {
        Value sum;
        bool turned = false;
    };
    Memo<Value, Upright> uprights_;
    std::unordered_map<u64, i32> turns_;  // (a sum -> the times it stands the other way round, less those it doesn't)
    Memo<Value, u32> widths_, tests_, levels_;
    MemoSet<Value> seen_;
    std::deque<Taken> taken_;  // (this round's)
    std::unordered_set<u32> used_;
    std::unordered_set<u64> objects_;  // the RANGEs of memory that print as an object's place
    std::unordered_set<u64> bytes_;    // ... those of them as bytes of one
    std::unordered_set<u64> made_;  // (the names set here)
    std::unordered_set<u64> read_before_;  // (those the ast reads as it came)
    u32 next_ = 1, named_ = 0;
    usize steps_ = 0;
    bool reads_msize_ = false, jumped_to_ = false, weighing_ = false;
    bool last_ = false;     // (no walk after this one)
    bool shorter_ = false;  // (a test's sum is written as its product)
};

}  // namespace

Value name_repeats(Value trace, const TraceContext& ctx)
{
    if (!trace.is_trace())
        return trace;
    return Repeats(ctx).run(trace);
}

}  // namespace pan::output
