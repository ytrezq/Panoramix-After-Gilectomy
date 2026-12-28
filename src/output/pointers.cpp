// The pointers of a loop, said by its index (round 12): a pass of an ast
// before its text (output.hpp: index_pointers).
//
//     idx = 0                             idx = 0
//     s = _115 + 32                       while idx < _115.length:
//     while idx < _115.length:                stor[idx] = _115[idx]
//         stor[idx] = mem[s]                  idx = idx + 1
//         idx = idx + 1                       continue
//         s = s + 32
//         continue
//
// Code that goes through words one after another keeps a pointer to the one
// it is at beside the index it counts with; what the source writes `xs[i]` is
// then `mem[s]`, and which object s is in shows above the loop only.
//
// Why it holds for every execution, by induction on the iterations: at the
// first head the index is the constant c it starts at, the pointer its start
// a; every CONTINUE of the loop - all its ways back to the head - adds 1 to
// the one and k to the other, the same constants, and no other line of the
// loop sets either: at each line of each iteration the pointer is a + k * (i
// - c), mod 2^256, i the index there. a itself doesn't change: no line of the
// loop writes what it reads (changes.hpp: may_change, the loop as the union of
// its lines). The pointer is then a name no line reads: gone with its steps -
// where nothing past the loop reads it, nor its test. (Loops share their
// variables' names, one after the other: a read past the loop is one a path
// goes to from it with no other loop on the way that has the name - Past, the
// loops whose value each name may hold, line by line.)
//
// Which ones: a start that is a number, or a variable and one (an object's or
// a parameter's place: any reads of it), or a short sum read once or twice (a
// buffer's place): what reads it is no harder to read, two lines are fewer.
#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "output/changes.hpp"
#include "output/output.hpp"
#include "simplify/effects.hpp"

namespace pan::output {

namespace {

std::span<const Value> items(Value list)
{
    return list.is_list() ? list.args() : std::span<const Value>{};
}

bool is_small(Value v, i64 x) noexcept { return v.is_small() && v.small_val() == x; }

bool is_variable(Value v) noexcept { return v.is_name(NameKind::LOOP) || v.is_name(NameKind::TMP); }

class Pointers {
public:
    Value run(Value ast)
    {
        Past past;
        read_lines(ast, past);
        return block(ast);
    }

private:
    // ---- the variables read past their loop ----

    // the variables an expression reads
    const std::vector<u64>& names_of(Value v)
    {
        static const std::vector<u64> none;
        check_stack();
        if (!(v.is_name() || v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return none;
        if (const auto it = names_.find(v.raw()); it != names_.end())
            return it->second;
        poll();
        std::vector<u64> r;
        if (v.is_name()) {
            if (is_variable(v))
                r.push_back(v.raw());
        } else {
            for (const Value a : v.args()) {
                const auto& x = names_of(a);
                r.insert(r.end(), x.begin(), x.end());
            }
            std::ranges::sort(r);
            r.erase(std::unique(r.begin(), r.end()), r.end());
        }
        return names_.emplace(v.raw(), std::move(r)).first->second;
    }

    // The loops, by their ids, whose variable each name may hold: past them,
    // up to the next loop that has the name. (What a line sets by itself is
    // held too: no harm)
    using Past = std::unordered_map<u64, std::vector<u64>>;
    static constexpr usize kPast = 64;
    struct Named {
        u64 name, loop;
        bool operator==(const Named&) const = default;
    };
    struct Hash {
        usize operator()(const Named& v) const noexcept { return usize((v.name ^ (v.loop << 21)) * 0x9e3779b97f4a7c15u >> 7); }
    };

    void add(Past& past, u64 name, u64 loop)
    {
        std::vector<u64>& of = past[name];
        if (free_.contains({name, loop}) || std::ranges::find(of, loop) != of.end())
            return;
        of.push_back(loop);
        if (of.size() > kPast) {  // (too many: as if all were read)
            for (const u64 l : of)
                free_.insert({name, l});
            of.clear();
        }
    }
    void join(Past& past, const Past& other)
    {
        for (const auto& [name, loops] : other)
            for (const u64 l : loops)
                add(past, name, l);
    }

    void read(Value v, const Past& past)
    {
        for (const u64 n : names_of(v))
            if (const auto it = past.find(n); it != past.end())
                for (const u64 l : it->second)
                    free_.insert({n, l});
    }

    void read_values(Value setvars, const Past& past)
    {
        for (const Value s : items(setvars))
            read(s.is(Op::SETVAR, 2) ? s[1] : s, past);
    }

    // what the loops in these lines leave
    void left(Value lines, Past& past)
    {
        check_stack();
        for (const Value l : items(lines)) {
            poll();
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                left(l[1], past);
                left(l[2], past);
            } else if (l.is(Op::WHILE, 4)) {
                for (const Value s : items(l[3]))
                    if (s.is(Op::SETVAR, 2))
                        add(past, s[0].raw(), l[2].raw());
                left(l[1], past);
            }
        }
    }

    void read_lines(Value lines, Past& past)
    {
        check_stack();
        for (const Value l : items(lines)) {
            poll();
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                read(l[0], past);
                Past other = past;
                read_lines(l[1], past);
                read_lines(l[2], other);
                join(past, other);
            } else if (l.is(Op::WHILE, 4)) {
                read_values(l[3], past);
                // (at its head, what the loops in it left the last time round:
                // all its lines can leave past it, too)
                left(l[1], past);
                for (const Value s : items(l[3]))
                    if (s.is(Op::SETVAR, 2))
                        past.erase(s[0].raw());
                Past inside = past;
                read(l[0], inside);
                read_lines(l[1], inside);
                for (const Value s : items(l[3]))
                    if (s.is(Op::SETVAR, 2))
                        past[s[0].raw()] = {l[2].raw()};
            } else if (l.is(Op::SETVAR, 2)) {
                read(l[1], past);
            } else if (l.is(Op::CONTINUE, 2)) {
                read_values(l[1], past);
            } else {
                read(l, past);
            }
        }
    }

    // ---- a loop's variables ----

    struct Variable {
        Value name, start;
        std::optional<i64> step;  // what each CONTINUE adds
        bool other = false;       // set some other way
    };

    // what the lines of a loop's body set
    static void sets(Value lines, Value id, std::vector<Variable>& of, bool& known)
    {
        check_stack();
        const auto find = [&](Value name) { return std::ranges::find(of, name, &Variable::name); };
        const auto other = [&](Value name) {
            if (const auto it = find(name); it != of.end())
                it->other = true;
        };
        for (const Value l : items(lines)) {
            poll();
            if (l.is(Op::CONTINUE, 2) && l[0] == id) {
                std::vector<bool> said(of.size());
                for (const Value s : items(l[1])) {
                    if (!s.is(Op::SETVAR, 2))
                        continue;
                    const auto it = find(s[0]);
                    if (it == of.end())
                        continue;
                    said[usize(it - of.begin())] = true;
                    if (!(s[1].is(Op::ADD, 2) && s[1][0].is_small() && s[1][1] == s[0]) ||
                        (it->step && *it->step != s[1][0].small_val()))
                        it->other = true;
                    else
                        it->step = s[1][0].small_val();
                }
                for (usize i = 0; i < of.size(); ++i)  // (left as it is: no step)
                    if (!said[i])
                        of[i].other = true;
            } else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                sets(l[1], id, of, known);
                sets(l[2], id, of, known);
            } else if (l.is(Op::WHILE, 4)) {
                for (const Value s : items(l[3]))
                    if (s.is(Op::SETVAR, 2))
                        other(s[0]);
                sets(l[1], id, of, known);
            } else if (l.is(Op::CONTINUE, 2)) {
                for (const Value s : items(l[1]))
                    if (s.is(Op::SETVAR, 2))
                        other(s[0]);
            } else if (l.is(Op::GOTO) || l.is(Op::LABEL) || l.is(Op::LOOP_PATH)) {
                known = false;  // (a jump the ast shouldn't have)
            } else {
                const simplify::EffectSummary& s = simplify::summary(l);
                if (s.writes_any & simplify::S_VARS)
                    known = false;
                for (const Value n : items(s.var_writes))
                    other(n);
            }
        }
    }

    // the times v says the name, up to 3
    static u32 times(Value v, Value name)
    {
        check_stack();
        if (v == name)
            return 1;
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return 0;
        u32 n = 0;
        for (const Value a : v.args())
            if ((n += times(a, name)) > 2)
                break;
        return n;
    }

    // a start whose reads say it as well: a number, a variable and one; a sum
    // of two short terms and a number where it is read once or twice. (A line
    // that reads the word at it over and over - an offset, the lengths past it
    // - stays short with its name, unless what it reads is an array's: `_5[idx]`)
    static bool plain(Value start, Value body, Value name)
    {
        usize terms = 0, leaves = 0;
        const auto term = [&](Value t) {
            if (t.is_int())
                return;
            ++terms;
            leaves += t.is_name() ? 1 : size_of(t, 8);
        };
        if (start.is(Op::ADD))
            for (const Value t : start.args())
                term(t);
        else
            term(start);
        if (terms > 2 || leaves > 7)
            return false;
        if (start.is(Op::ADD, 2) && is_small(start[0], 32) && start[1].is_name())
            return true;
        Reads r;
        reads(body, name, r);
        return (leaves <= 1 || r.all <= 2) && r.line <= 2;
    }
    static usize size_of(Value v, usize most)
    {
        if (!(v.is_expr() || v.is_list()))
            return 1;
        usize n = 1;
        for (const Value a : v.args())
            if ((n += size_of(a, most)) > most)
                break;
        return n;
    }
    // the reads of a name but by its own steps: all, the most in a line
    struct Reads {
        u32 all = 0, line = 0;
    };
    static void reads(Value lines, Value name, Reads& r)
    {
        check_stack();
        const auto add = [&](Value v) {
            const u32 n = times(v, name);
            r.all += n;
            r.line = std::max(r.line, n);
        };
        const auto add_values = [&](Value setvars) {
            for (const Value s : items(setvars))
                if (s.is(Op::SETVAR, 2) && s[0] != name)
                    add(s[1]);
        };
        for (const Value l : items(lines)) {
            if (r.all > 2 && r.line > 2)
                return;
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                add(l[0]);
                reads(l[1], name, r);
                reads(l[2], name, r);
            } else if (l.is(Op::WHILE, 4)) {
                add(l[0]);
                add_values(l[3]);
                reads(l[1], name, r);
            } else if (l.is(Op::CONTINUE, 2)) {
                add_values(l[1]);
            } else {
                add(l);
            }
        }
    }

    Value loop(Value l)
    {
        std::vector<Variable> of;
        for (const Value s : items(l[3])) {
            if (!s.is(Op::SETVAR, 2) || std::ranges::find(of, s[0], &Variable::name) != of.end())
                return l;
            of.push_back({s[0], s[1], {}, false});
        }
        bool known = of.size() >= 2;
        if (known)
            sets(l[1], l[2], of, known);
        if (!known)
            return l;
        // the index: what the test reads, if some do
        const Variable* index = nullptr;
        for (const Variable& v : of)
            if (!v.other && v.step == 1 && v.start.is_small() && v.start.small_val() >= 0 &&
                (!index || (times(l[0], index->name) == 0 && times(l[0], v.name) != 0)))
                index = &v;
        if (!index)
            return l;
        Said said;
        said.id = l[2];
        for (const Variable& v : of) {
            if (&v == index || v.other || !v.step || *v.step < 32 || *v.step % 32 != 0 || free_.contains({v.name.raw(), l[2].raw()}) ||
                times(l[0], v.name) != 0 || !plain(v.start, l[1], v.name) || simplify::summary(v.start).may_end() ||
                detail::may_change(l, v.start))
                continue;  // (a start that may fail is read once, before the loop)
            const Value k = Value::small(*v.step);
            said.from.push_back(v.name);
            said.to.push_back(alg::add({v.start, alg::mul(k, index->name), alg::mul(k, Value::small(-index->start.small_val()))}));
        }
        if (said.from.empty())
            return l;
        const Value args[] = {l[0], in_lines(l[1], said), l[2], without(l[3], said)};
        const Value r = mk_like(l, args);
        cx().pcs.inherit(r, l);
        return r;
    }

    // ---- the pointers replaced ----

    struct Said {
        Value id;
        std::vector<Value> from, to;
        std::unordered_map<u64, Value> memo;
    };

    // setvars without those of the names that are gone
    static Value without(Value setvars, const Said& x)
    {
        std::vector<Value> left;
        for (const Value s : items(setvars))
            if (!s.is(Op::SETVAR, 2) || std::ranges::find(x.from, s[0]) == x.from.end())
                left.push_back(s);
        return left.size() == setvars.size() ? setvars : mk_like(setvars, left);
    }

    Value in_lines(Value v, Said& x)
    {
        check_stack();
        if (v.is_name()) {
            const auto it = std::ranges::find(x.from, v);
            return it == x.from.end() ? v : x.to[usize(it - x.from.begin())];
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR))
            return v;
        if (const auto it = x.memo.find(v.raw()); it != x.memo.end())
            return it->second;
        poll();
        std::vector<Value> args;
        args.reserve(v.size());
        bool same = true;
        const bool steps = v.is(Op::CONTINUE, 2) && v[0] == x.id;
        for (u32 i = 0; i < v.size(); ++i) {
            args.push_back(in_lines(steps && i == 1 ? without(v[i], x) : v[i], x));
            same = same && args.back() == v[i];
        }
        Value r = v;
        if (!same) {
            const bool line = v.is_expr() && has(v.op(), LINE);
            r = v.is_expr() && !line ? alg::apply(v.op(), args) : mk_like(v, args);
            if (line)
                cx().pcs.inherit(r, v);
        }
        x.memo.emplace(v.raw(), r);
        return r;
    }

    // ---- the lines ----

    Value block(Value lines)
    {
        check_stack();
        if (!lines.is_list())
            return lines;
        if (const auto it = done_.find(lines.raw()); it != done_.end())
            return it->second;
        std::vector<Value> out;
        out.reserve(lines.size());
        bool same = true;
        for (const Value l : lines.args()) {
            poll();
            Value r = l;
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                const Value args[] = {l[0], block(l[1]), block(l[2])};
                if (args[1] != l[1] || args[2] != l[2])
                    r = mk_like(l, args);
            } else if (l.is(Op::WHILE, 4)) {
                // (the loop around first: what an inner one's start reads of it)
                const Value o = loop(l);
                const Value args[] = {o[0], block(o[1]), o[2], o[3]};
                r = args[1] == o[1] ? o : mk_like(o, args);
            }
            if (r != l) {
                cx().pcs.inherit(r, l);
                same = false;
            }
            out.push_back(r);
        }
        const Value r = same ? lines : mk_like(lines, out);
        done_.emplace(lines.raw(), r);
        return r;
    }

    std::unordered_map<u64, std::vector<u64>> names_;
    std::unordered_set<Named, Hash> free_;  // those read past their loop
    std::unordered_map<u64, Value> done_;
};

}  // namespace

Value index_pointers(Value ast)
{
    if (!ast.is_list())
        return ast;
    return Pointers{}.run(ast);
}

}  // namespace pan::output
