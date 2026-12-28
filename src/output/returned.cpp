// The results of calls, printed as their own call's (round 12): the last pass
// of an ast before it is printed, and the check that it left nothing.
//
// The IR numbers its calls: RETURNDATA_BYTES(k, off, n) are bytes call k
// returned, whatever ran since. The text doesn't: its ext_call.success,
// return_data.size, ext_call.return_data[...] and create.new_address are the
// last call's - the last call or creation made on the path to the line. A
// result of call k printed where another may have run since says something
// the code doesn't do. The snapshots of make_ast (ast_passes.cpp: `_1 =
// ext_call.return_data[0]`, set right after the call) take those a variable
// can hold there: a word at a place the call itself fixes. What was left was
// the read at a place the code computed since - a string decoded from what
// the call returned, `ext_call.return_data[_33 + 32 len _34]`, printed after
// another call (tranche 3's T1: c01108's checkSignatures got bytes of
// getTransactionHash's answer, not the transaction encoded two calls before).
//
// Here, once the ast is what the text prints (after the folder and lot 8,
// which move lines), each read is compared with the calls that may be the
// last one made there. One whose own call may not be is read from a variable
// that holds all the bytes its call returned, set right after each line that
// makes the call:
//
//     _2 = ext_call.return_data[all]
//     ...
//     mem[_111 + 676 len _34] = _2[_33 + 32 len _34]
//
// SETBYTES(_2, k), then RETURNDATA_BYTES(_2, off, n): the same bytes at any
// offset, for any length, whatever off and n read and whenever they were set
// (the trace machine and the text's interpreter keep the variable's bytes and
// read them as they read a call's: zeroes past their end). So nothing is
// asked of the memory pass, which may resolve a read of memory to any call's
// bytes. The other results - a size, a success, a created address - are
// words: a variable each, set after the call.
//
// Why it holds for every execution: a run that reads a result of call k made
// call k before (the IR's rule: a record read before it is written is a
// stage's bug); the variable is set by the line after each of its lines and
// by no other, so at the read it holds the bytes of call k's last run, as the
// record does.
//
// Which calls may be the last one, line by line (At): the walk of the ast in
// the order it runs - a branch that ends leaves nothing to what follows it, a
// loop's head is met by every CONTINUE of its own until nothing changes. A
// variable the VM set to the id of the last call of each path that met there
// (`if _20 == 1:` the copy of call 1's return data, `else:` call 2's - both
// print the same line, the text's own last call) is known to hold it, so its
// test says which call was the last.
#include <algorithm>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "core/errors.hpp"
#include "core/platform.hpp"
#include "output/fold.hpp"
#include "output/output.hpp"

namespace pan::output {

namespace {

using detail::call_line_id;
using detail::fresh_tmps;
using detail::result_id;

constexpr u32 kInternalCalls = 0xffffffffu;  // (what an internal function called: any call)

bool before(Value a, Value b) noexcept { return a.raw() < b.raw(); }

// what is known of the last call where a line runs
struct At {
    bool live = false;       // some path gets here
    std::vector<u32> last;   // the calls that may be the last one made (sorted; 0: none made yet)
    std::vector<Value> ids;  // the variables that hold the last call's id (sorted)
    bool operator==(const At&) const = default;
};

// two paths meet
void meet(At& a, const At& b)
{
    if (!b.live)
        return;
    if (!a.live) {
        a = b;
        return;
    }
    std::vector<u32> last;
    std::set_union(a.last.begin(), a.last.end(), b.last.begin(), b.last.end(), std::back_inserter(last));
    a.last = std::move(last);
    std::vector<Value> ids;
    std::set_intersection(a.ids.begin(), a.ids.end(), b.ids.begin(), b.ids.end(), std::back_inserter(ids), before);
    a.ids = std::move(ids);
}

// a result of call k read at `at` is the last call's (0, no call made: not
// where a result of k is read)
bool is_last(const At& at, u32 k) noexcept
{
    return !at.live || std::all_of(at.last.begin(), at.last.end(), [&](u32 c) { return c == k || c == 0; });
}

class Results {
public:
    // the reads the text would take for another call's, where they are
    std::vector<Misread> find(Value ast)
    {
        run(ast);
        return std::move(found_);
    }

    // the ast with those reads through variables
    Value name(Value ast)
    {
        run(ast);
        if (gave_up())
            return all(ast);
        if (found_.empty())
            return ast;
        name_variables(ast);
        rename_ = true;
        const Value r = run(ast);
        return gave_up() ? all(ast) : r;
    }

private:
    // (the lines walked: past it - an ast whose shared parts the paths meet
    // too often - no path is told from another: all())
    static constexpr u64 kMaxLines = u64(1) << 21;
    bool gave_up() const noexcept { return lines_ > kMaxLines; }

    struct Loop {
        Value id;
        At again;  // where its CONTINUEs are
        At out;    // where a BREAK leaves it
    };

    Value run(Value ast)
    {
        At at;
        at.live = true;
        at.last.push_back(0);
        loops_.clear();
        lines_ = 0;
        settled_ = true;
        return walk(ast, at);
    }

    // ---- what a line says of the last call ----

    // at where v isn't 0 (truth), or is
    static void test(At& at, Value v, bool truth)
    {
        check_stack();
        if (!at.live || at.ids.empty())
            return;
        if (v.is(Op::BOOL, 1))
            return test(at, v[0], truth);
        if (v.is(Op::ISZERO, 1))
            return test(at, v[0], !truth);
        if ((v.is(Op::LAND, 2) && truth) || (v.is(Op::LOR, 2) && !truth)) {
            test(at, v[0], truth);
            test(at, v[1], truth);
            return;
        }
        std::optional<i64> k;
        Value name;
        if (v.is_name()) {  // (an id: 0 where no call was made)
            name = v;
            k = 0;
            truth = !truth;
        } else if (v.is(Op::EQ, 2)) {
            const u32 i = v[0].is_small() ? 0 : 1;
            if (v[i].is_small() && v[1 - i].is_name()) {
                name = v[1 - i];
                k = v[i].small_val();
            }
        }
        if (!k || !std::binary_search(at.ids.begin(), at.ids.end(), name, before))
            return;
        std::erase_if(at.last, [&](u32 c) { return c != kInternalCalls && (i64(c) == *k) != truth; });
        if (at.last.empty())
            at.live = false;  // (no run takes this side)
    }

    // v, where `at` holds, is the last call's id
    static bool is_id(const At& at, Value v)
    {
        if (v.is_small())
            return at.last.size() == 1 && at.last[0] != kInternalCalls && v.small_val() == i64(at.last[0]);
        return v.is_name() && std::binary_search(at.ids.begin(), at.ids.end(), v, before);
    }

    // the SETVARs of `lines` (one line, or the setvars of a loop's head or of
    // a CONTINUE: every value read first)
    static void assign(At& at, std::span<const Value> lines)
    {
        std::vector<Value> ids;
        for (const Value l : lines)
            if (l.is(Op::SETVAR, 2) && is_id(at, l[1]))
                ids.push_back(l[0]);
        for (const Value l : lines)
            if (l.is(Op::SETVAR, 2))
                std::erase(at.ids, l[0]);
        for (const Value n : ids)
            if (const auto it = std::lower_bound(at.ids.begin(), at.ids.end(), n, before);
                it == at.ids.end() || *it != n)
                at.ids.insert(it, n);
    }
    static std::span<const Value> items(Value list)
    {
        return list.is_list() ? list.args() : std::span<const Value>{};
    }

    static bool makes_calls(Value lines, std::unordered_set<u64>& seen)
    {
        check_stack();
        if (!lines.is_list() || !seen.insert(lines.raw()).second)
            return false;
        for (const Value l : lines.args()) {
            if (call_line_id(l) || l.is(Op::INTERNAL))
                return true;
            if (l.is_expr() && has(l.op(), CONTROL))
                for (const Value a : l.args())
                    if (makes_calls(a, seen))
                        return true;
        }
        return false;
    }

    // ---- the lines ----

    // the lines of a block, in the order they run, from `at` on (then: after them)
    Value walk(Value lines, At& at)
    {
        check_stack();
        if (!lines.is_list())
            return lines;
        std::vector<Value> out;
        out.reserve(lines.size());
        for (const Value l : lines.args()) {
            poll();
            if (++lines_ > kMaxLines || l.is(Op::LABEL) || l.is(Op::LOOP_PATH)) {
                lines_ = kMaxLines + 1;  // (a jump the walk doesn't follow: no ast's)
                return lines;
            }
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                const Value c = use(l[0], l, at);
                At other = at;
                test(at, l[0], true);
                test(other, l[0], false);
                const Value t = walk(l[1], at), f = walk(l[2], other);
                meet(at, other);
                out.push_back(made(l, {c, t, f}));
                continue;
            }
            if (l.is(Op::WHILE, 4)) {
                out.push_back(loop(l, at));
                continue;
            }
            std::vector<Value> args;
            args.reserve(l.is_expr() ? l.size() : 0);
            for (const Value a : l.children())
                args.push_back(use(a, l, at));
            out.push_back(l.is_expr() ? made(l, args) : l);
            after(l, at);
            if (const auto id = call_line_id(l); id && rename_)
                set_variables(*id, out);
        }
        return rename_ ? mk_like(lines, out) : lines;
    }

    // `at` past the line l (no if, no loop)
    void after(Value l, At& at)
    {
        if (const auto id = call_line_id(l)) {
            at.last.assign(1, *id);
            at.ids.clear();
        } else if (l.is(Op::INTERNAL)) {
            at.last.assign(1, kInternalCalls);
            at.ids.clear();
        } else if (l.is(Op::SETVAR, 2)) {
            assign(at, std::span<const Value>(&l, 1));
        } else if (l.is(Op::REQUIRE) || l.is(Op::ASSERT)) {
            test(at, l[0], true);
        } else if (l.is(Op::CONTINUE, 2)) {
            assign(at, items(l[1]));
            for (Loop& x : loops_)
                if (x.id == l[0])
                    meet(x.again, at);
            at.live = false;
        } else if (l.is(Op::BREAK)) {
            if (!loops_.empty())
                meet(loops_.back().out, at);
            at.live = false;
        } else if (l.is_expr() && (has(l.op(), HALT) || l.is(Op::GOTO))) {
            at.live = false;
        }
    }

    // A loop: every CONTINUE of its own meets its head (the last call of a
    // round is the next one's) - walked until the head changes no more: its
    // calls only grow, its ids only go
    Value loop(Value l, At& at)
    {
        const Value setvars = use(l[3], l, at);
        assign(at, items(l[3]));
        std::unordered_set<u64> seen;
        // (neither calls nor ids: a round leaves its head as it was)
        bool moves = !at.ids.empty() || makes_calls(l[1], seen);
        const bool settled = settled_;
        At head = at;
        for (;;) {
            settled_ = settled && !moves;
            Loop mine;
            mine.id = l[2];
            loops_.push_back(std::move(mine));
            At in = head, out = head;
            const Value c = use(l[0], l, head);
            test(in, l[0], true);
            test(out, l[0], false);
            const Value body = walk(l[1], in);
            const Loop x = std::move(loops_.back());
            loops_.pop_back();
            settled_ = settled;
            if (gave_up())
                return l;
            if (moves) {
                At next = head;
                meet(next, x.again);
                moves = next != head;  // (then once more: its lines at the head they have)
                head = std::move(next);
                continue;
            }
            // (it is left by its test, by its BREAKs, by the end of its body)
            meet(out, x.out);
            meet(out, in);
            at = std::move(out);
            return made(l, {c, body, l[2], setvars});
        }
    }

    Value made(Value l, std::span<const Value> args) const
    {
        if (!rename_)
            return l;
        const Value r = mk_like(l, args);
        cx().pcs.inherit(r, l);
        return r;
    }
    Value made(Value l, std::initializer_list<Value> args) const
    {
        return made(l, std::span<const Value>(args.begin(), args.size()));
    }

    // ---- the reads ----

    // v, an operand of the line l, as the text may print it at `at`
    Value use(Value v, Value l, const At& at)
    {
        // (not while the head of a loop it is in may change: nothing noted
        // nor made then)
        if (!settled_)
            return v;
        if (l.is(Op::SETBYTES, 2) && v.is_small()) {  // (`_2 = ext_call.return_data[all]`: call v's)
            if (!is_last(at, u32(v.small_val())))
                note(l, v, l);
            return v;
        }
        if (!(v.flags() & F_STATE))
            return v;
        std::unordered_map<u64, Value> memo;
        return use(v, l, at, memo);
    }

    Value use(Value v, Value l, const At& at, std::unordered_map<u64, Value>& memo)
    {
        check_stack();
        if (!(v.flags() & F_STATE))
            return v;
        const std::optional<u32> k = result_id(v);
        const bool other = k && *k != 0 && !is_last(at, *k);
        if (v.is_leaf()) {
            if (!other)
                return v;
            note(v, v, l);
            return rename_ ? variable(v) : v;
        }
        if (!(v.is_expr() || v.is_list()))
            return v;
        if (const auto it = memo.find(v.raw()); it != memo.end())
            return it->second;
        std::vector<Value> args;
        args.reserve(v.size());
        for (const Value a : v.args())
            args.push_back(use(a, l, at, memo));
        if (other) {
            note(v, v[0], l);
            if (rename_)
                args[0] = variable(v[0]);
        }
        const Value r = rename_ ? mk_like(v, args) : v;
        memo.emplace(v.raw(), r);
        return r;
    }

    // ---- the variables ----

    // the read of a result (in the line l) that needs the variable of `held`:
    // a call's id - all the bytes it returned -, or the result, a word
    void note(Value read, Value held, Value l)
    {
        if (rename_)
            return;
        found_.push_back(Misread{read, l});
        if (std::none_of(vars_.begin(), vars_.end(), [&](const auto& x) { return x.first == held; }))
            vars_.emplace_back(held, Value());
    }

    // (numbered in the order of the calls)
    void name_variables(Value ast)
    {
        const auto call = [](Value held) { return held.is_small() ? held.small_val() : i64(result_id(held).value_or(0)); };
        std::stable_sort(vars_.begin(), vars_.end(),
                         [&](const auto& a, const auto& b) { return call(a.first) < call(b.first); });
        const std::vector<Value> fresh = fresh_tmps(ast, vars_.size());
        for (usize i = 0; i < vars_.size(); ++i)
            vars_[i].second = fresh[i];
    }

    Value variable(Value held) const
    {
        for (const auto& [h, name] : vars_)
            if (h == held)
                return name;
        return held;
    }

    // the lines that set the variables of call id, after a line that makes it
    void set_variables(u32 id, std::vector<Value>& out) const
    {
        for (const auto& [held, name] : vars_) {
            if (held.is_small() && held.small_val() == i64(id))
                out.push_back(mk(Op::SETBYTES, name, held));
            else if (!held.is_small() && result_id(held) == id)
                out.push_back(mk(Op::SETVAR, name, held));
        }
    }

    // ---- no path told from another: every result read from its variable ----

    Value all(Value ast)
    {
        vars_.clear();
        std::unordered_set<u64> seen;
        results_in(ast, seen);
        name_variables(ast);
        std::unordered_map<u64, Value> memo;
        return all(ast, memo);
    }

    void results_in(Value v, std::unordered_set<u64>& seen)
    {
        check_stack();
        if (!(v.flags() & F_STATE))
            return;
        const std::optional<u32> k = result_id(v);
        if (k && *k != 0) {
            const Value held = v.is_leaf() ? v : v[0];
            if (seen.insert(held.raw()).second)
                vars_.emplace_back(held, Value());
        }
        if (!(v.is_expr() || v.is_list()) || !seen.insert(v.raw()).second)
            return;
        for (const Value a : v.args())
            results_in(a, seen);
    }

    Value all(Value v, std::unordered_map<u64, Value>& memo)
    {
        check_stack();
        if (v.is_leaf())
            return result_id(v) ? variable(v) : v;
        if (!(v.is_expr() || v.is_list()))
            return v;
        if (const auto it = memo.find(v.raw()); it != memo.end())
            return it->second;
        poll();
        std::vector<Value> args;
        args.reserve(v.size());
        for (const Value a : v.args()) {
            args.push_back(all(a, memo));
            if (v.is_list())
                if (const auto id = call_line_id(a))
                    set_variables(*id, args);
        }
        if (v.is(Op::RETURNDATA_BYTES, 3) && result_id(v))
            args[0] = variable(v[0]);
        const Value r = mk_like(v, args);
        if (v.is_expr() && has(v.op(), LINE))
            cx().pcs.inherit(r, v);
        memo.emplace(v.raw(), r);
        return r;
    }

    bool rename_ = false;   // the walk writes the variables (else it notes what needs one)
    bool settled_ = true;   // the heads of the loops it is in change no more
    u64 lines_ = 0;
    std::vector<Loop> loops_;  // those it is in
    std::vector<Misread> found_;
    // what each variable holds, in the order found, and its name
    std::vector<std::pair<Value, Value>> vars_;
};

}  // namespace

std::vector<Misread> misread_results(Value ast)
{
    if (!ast.is_list())
        return {};
    return Results{}.find(ast);
}

Value name_results(Value ast)
{
    if (!ast.is_list() || !(ast.flags() & F_STATE))
        return ast;
    return Results{}.name(ast);
}

bool results_reported() noexcept
{
    static const bool on = platform::env("PANORAMIX_RESULTS") != nullptr;
    return on;
}

void report_results(std::string_view function, Value before, Value after)
{
    const auto cut = [](Value v) {
        std::string s = dump(v);
        if (s.size() > 200)
            s.resize(200);
        return s;
    };
    const auto write = [&](const char* what, Value ast) {
        for (const Misread& m : misread_results(ast))
            std::fprintf(stderr, "RESULTS\t%s\t%.*s\t%s\t%s\n", what, int(function.size()), function.data(),
                         cut(m.read).c_str(), cut(m.line).c_str());
    };
    // (a function out of its limits here is said so: not checked is not right)
    try {
        write("named", before);
        write("misread", after);
    } catch (const Error&) {
        std::fprintf(stderr, "RESULTS\tunchecked\t%.*s\t-\t-\n", int(function.size()), function.data());
    }
}

}  // namespace pan::output
