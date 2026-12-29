// One variable for the two a copy joins (round 12): the last rewrite of an ast.
//
// Where paths meet with a value each, what they hold is a variable that each
// path sets, and a path that already has its value in a variable copies it.
// The source has one variable there:
//
//     x = a                    _3 = a
//     if c: x = b              if c: _12 = b
//     use(x)                   else: _12 = _3
//                              use(_12)
//
// - and a result the arms of a test compute, set again past them for the test
// around it (`_538 = ...` in five arms, `_539 = _538` after them), is one of
// its variables too. Here x and y of a copy `y = x` become one variable where
// no line needs both with two values; the copy goes, the arm that only held it
// with it (`if c: _3 = b`).
//
// When they may (the interference of a register allocator's copies, Chaitin
// 1981): a variable is live at a point where some path from there reads it
// before setting it. x and y are kept apart when, right after a line that sets
// one of them, the other is live - but for the line `y = x` itself, or `x =
// y`, after which they hold one value. Where no line keeps them apart, call n
// the one variable they become: at every point of every run, n holds the value
// of each of the two that is live there. A line that sets x gives n that
// value, and y isn't live after it, or the line is a copy between them, and
// both are what n already held; a line that sets neither changes no value and
// makes none live that wasn't before it. So each read, of a variable live
// before its line, reads what it read. For three or more likewise: a set is
// joined to another only where no variable of the one is kept apart from one
// of the other.
//
// Only variables that SETVAR lines and internal calls set (the loops' own are
// set all at once, by their heads and CONTINUEs), in an ast without the raw
// jumps of an unfolded trace. A variable of a loop that is none any more - its
// one trip in its place, or none - is one of these: joined to the value it was
// given, `_1`, or named as the others (`_12`, not `var20485`).
#include <algorithm>
#include <bit>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "output/fold.hpp"
#include "output/output.hpp"

namespace pan::output {

namespace {

class OneName {
public:
    Value run(Value ast)
    {
        {
            std::unordered_set<u64> seen, seen_loops;
            loops_of(ast, seen_loops);
            collect(ast, seen);
        }
        if (names_.empty() || names_.size() > kMaxNames || gave_up_)
            return ast;
        words_ = (names_.size() + 63) / 64;
        apart_.assign(names_.size(), Set(words_, 0));
        Set live(words_, 0);
        block(ast, live);
        if (gave_up_ || !join(ast))
            return ast;
        return lines(ast);
    }

private:
    // (the lines walked, the variables of copies: past either the ast stays)
    static constexpr u64 kMaxLines = u64(1) << 21;
    static constexpr usize kMaxNames = usize(1) << 13;
    static constexpr u32 kNone = 0xffffffffu;
    using Set = std::vector<u64>;  // of variables, by their numbers

    struct Loop {
        Value id;
        Set head;  // live where its test runs (so far)
        Set out;   // ... after it
    };

    // ---- the copies ----

    // a variable lines set one at a time
    bool is_plain(Value v) const { return v.is_name(NameKind::TMP) || (v.is_name(NameKind::LOOP) && !looped_.contains(v.raw())); }
    static bool is_if(Value l) noexcept { return l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3); }

    u32 number(Value name)
    {
        const auto [it, fresh] = number_.emplace(name.raw(), u32(names_.size()));
        if (fresh)
            names_.push_back(name);
        return it->second;
    }
    u32 number_of(Value v) const
    {
        if (!v.is_name() || !is_plain(v))
            return kNone;
        const auto it = number_.find(v.raw());
        return it == number_.end() ? kNone : it->second;
    }

    // the variables the loops set
    void loops_of(Value list, std::unordered_set<u64>& seen)
    {
        check_stack();
        if (!list.is_list() || !seen.insert(list.raw()).second)
            return;
        for (const Value l : list.args()) {
            const bool loop = l.is(Op::WHILE, 4);
            if (loop || l.is(Op::CONTINUE, 2) || l.is(Op::GOTO, 2) || l.is(Op::LABEL, 2))
                if (const Value sets = l[loop ? 3 : 1]; sets.is_list())
                    for (const Value s : sets.args())
                        if (s.is(Op::SETVAR, 2))
                            looped_.insert(s[0].raw());
            if (loop)
                loops_of(l[1], seen);
            for (u32 k = 1; is_if(l) && k <= 2; ++k)
                loops_of(l[k], seen);
        }
    }

    void collect(Value list, std::unordered_set<u64>& seen)
    {
        check_stack();
        if (!list.is_list() || !seen.insert(list.raw()).second)
            return;
        for (const Value l : list.args()) {
            if (is_if(l)) {
                collect(l[1], seen);
                collect(l[2], seen);
            } else if (l.is(Op::WHILE, 4)) {
                collect(l[1], seen);
            } else if (l.is(Op::SETVAR, 2) && is_plain(l[0])) {
                if (l[1].is_name() && is_plain(l[1]) && l[0] != l[1]) {
                    const u32 to = number(l[0]), from = number(l[1]);
                    copies_.emplace_back(to, from);
                } else if (l[0].is_name(NameKind::LOOP)) {
                    number(l[0]);
                }
            }
        }
    }

    // ---- what is live, from the last line up ----

    static void add(Set& a, const Set& b)
    {
        for (usize i = 0; i < a.size(); ++i)
            a[i] |= b[i];
    }

    // the variables v reads
    void reads(Value v, Set& live)
    {
        check_stack();
        if (v.is_name()) {
            if (const u32 n = number_of(v); n != kNone)
                live[n >> 6] |= u64(1) << (n & 63);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !(v.flags() & F_VAR))
            return;
        for (const u32 n : reads_of(v))
            live[n >> 6] |= u64(1) << (n & 63);
    }
    const std::vector<u32>& reads_of(Value v)
    {
        const auto it = reads_.find(v.raw());
        if (it != reads_.end())
            return it->second;
        std::vector<u32> r;
        std::unordered_set<u64> seen;
        gather(v, r, seen);
        std::sort(r.begin(), r.end());
        r.erase(std::unique(r.begin(), r.end()), r.end());
        return reads_.emplace(v.raw(), std::move(r)).first->second;
    }
    void gather(Value v, std::vector<u32>& r, std::unordered_set<u64>& seen) const
    {
        check_stack();
        if (v.is_name()) {
            if (const u32 n = number_of(v); n != kNone)
                r.push_back(n);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !(v.flags() & F_VAR) || !seen.insert(v.raw()).second)
            return;
        // (a SETVAR among a loop's: its value read, its variable set)
        if (v.is(Op::SETVAR, 2))
            return gather(v[1], r, seen);
        for (const Value a : v.args())
            gather(a, r, seen);
    }

    // the variable n set where `live` is what is live after the line: apart
    // from each of those (but `same`, the one the line copies)
    void sets(u32 n, const Set& live, u32 same)
    {
        for (usize w = 0; w < words_; ++w)
            for (u64 b = live[w]; b; b &= b - 1) {
                const u32 m = u32(w * 64) + u32(std::countr_zero(b));
                if (m == n || m == same)
                    continue;
                apart_[n][m >> 6] |= u64(1) << (m & 63);
                apart_[m][n >> 6] |= u64(1) << (n & 63);
            }
    }
    static void drop(Set& live, u32 n) { live[n >> 6] &= ~(u64(1) << (n & 63)); }

    void block(Value list, Set& live)
    {
        check_stack();
        if (!list.is_list())
            return;
        for (u32 i = list.size(); i-- > 0 && !gave_up_;)
            line(list[i], live);
    }

    // live: after the line, then before it
    void line(Value l, Set& live)
    {
        poll();
        if (++lines_ > kMaxLines) {
            gave_up_ = true;
            return;
        }
        if (is_if(l)) {
            Set other = live;
            block(l[1], live);
            block(l[2], other);
            add(live, other);
            reads(l[0], live);
            return;
        }
        if (l.is(Op::WHILE, 4))
            return loop(l, live);
        if (l.is(Op::SETVAR, 2)) {
            if (const u32 n = number_of(l[0]); n != kNone) {
                sets(n, live, number_of(l[1]));
                drop(live, n);
            }
            reads(l[1], live);
            return;
        }
        if (l.is(Op::CONTINUE, 2)) {
            const auto it = std::find_if(loops_.rbegin(), loops_.rend(), [&](const Loop& x) { return x.id == l[0]; });
            if (it == loops_.rend() || sets_one(l[1])) {
                gave_up_ = true;
                return;
            }
            live = it->head;
            reads(l[1], live);
            return;
        }
        if (l.is(Op::BREAK)) {
            const auto it = std::find_if(loops_.rbegin(), loops_.rend(),
                                         [&](const Loop& x) { return l.size() == 0 || x.id == l[0]; });
            if (it == loops_.rend())
                gave_up_ = true;
            else
                live = it->out;
            return;
        }
        if (l.is(Op::INTERNAL, 3)) {
            // (its results, set together: each apart from the others too)
            const std::span<const Value> results = l[2].is_list() ? l[2].args() : std::span<const Value>{};
            for (const Value r : results)
                if (const u32 n = number_of(r); n != kNone)
                    live[n >> 6] |= u64(1) << (n & 63);
            for (const Value r : results)
                if (const u32 n = number_of(r); n != kNone)
                    sets(n, live, kNone);
            for (const Value r : results)
                if (const u32 n = number_of(r); n != kNone)
                    drop(live, n);
            reads(l[1], live);
            return;
        }
        // (a jump of an unfolded trace, a variable of bytes: none of these)
        if (l.is(Op::GOTO) || l.is(Op::LABEL) || l.is(Op::LOOP_PATH) ||
            (l.is(Op::SETBYTES, 2) && number_of(l[0]) != kNone)) {
            gave_up_ = true;
            return;
        }
        if (l.is_expr() && has(l.op(), HALT))
            std::fill(live.begin(), live.end(), 0);
        reads(l, live);
    }

    // a loop's variables among those of the copies
    bool sets_one(Value setvars) const
    {
        if (setvars.is_list())
            for (const Value s : setvars.args())
                if (s.is(Op::SETVAR, 2) && number_of(s[0]) != kNone)
                    return true;
        return false;
    }

    // what is live at its head, the least set that holds what follows it, what
    // its test reads, and what its body needs with that set at its CONTINUEs
    void loop(Value l, Set& live)
    {
        if (sets_one(l[3])) {
            gave_up_ = true;
            return;
        }
        Set head = live;  // (its test false)
        reads(l[0], head);
        const usize at = loops_.size();
        loops_.push_back(Loop{l[2], head, live});
        while (!gave_up_) {
            // (the end of its body leaves it, as a BREAK)
            Set in = live;
            block(l[1], in);
            add(in, head);
            if (in == head)
                break;
            head = std::move(in);
            loops_[at].head = head;
        }
        loops_.pop_back();
        live = std::move(head);
        reads(l[3], live);
    }

    // ---- the copies' variables joined ----

    u32 find(u32 n)
    {
        while (one_[n] != n)
            n = one_[n] = one_[one_[n]];
        return n;
    }

    bool join(Value ast)
    {
        const usize n = names_.size();
        one_.resize(n);
        std::vector<Set> of(n, Set(words_, 0));
        for (u32 i = 0; i < n; ++i) {
            one_[i] = i;
            of[i][i >> 6] |= u64(1) << (i & 63);
        }
        bool any = false;
        for (const auto& [to, from] : copies_) {
            poll();
            u32 a = find(to), b = find(from);
            if (a == b)
                continue;
            bool apart = false;
            for (usize w = 0; w < words_ && !apart; ++w)
                apart = (apart_[a][w] & of[b][w]) != 0;
            if (apart)
                continue;
            // (the name of the first the code set, no loop's)
            const auto later = [&](u32 k) { return std::pair(names_[k].name_kind() == NameKind::LOOP, names_[k].name_id()); };
            if (later(b) < later(a))
                std::swap(a, b);
            one_[b] = a;
            add(of[a], of[b]);
            add(apart_[a], apart_[b]);
            any = true;
        }
        // (a name of a loop's left: one of the others')
        std::vector<u32> left;
        for (u32 i = 0; i < n; ++i)
            if (find(i) == i && names_[i].name_kind() == NameKind::LOOP)
                left.push_back(i);
        const std::vector<Value> fresh = left.empty() ? std::vector<Value>{} : detail::fresh_tmps(ast, left.size());
        for (usize k = 0; k < left.size(); ++k)
            names_[left[k]] = fresh[k];
        return any || !left.empty();
    }

    // ---- the lines with them ----

    Value lines(Value list)
    {
        check_stack();
        if (!list.is_list())
            return list;
        if (const auto it = made_.find(list.raw()); it != made_.end())
            return it->second;
        std::vector<Value> out;
        out.reserve(list.size());
        bool changed = false;
        for (const Value l : list.args()) {
            poll();
            Value r = l;
            if (is_if(l)) {
                const Value t = lines(l[1]), f = lines(l[2]);
                // (nothing left of either side: the copies were its only lines)
                if (t.is_list() && f.is_list() && t.size() + f.size() == 0 && l[1].size() + l[2].size() != 0 &&
                    !detail::may_fail(l[0])) {
                    changed = true;
                    continue;
                }
                r = made(l, {renamed(l[0]), t, f});
            } else if (l.is(Op::WHILE, 4)) {
                r = made(l, {renamed(l[0]), lines(l[1]), l[2], renamed(l[3])});
            } else {
                r = renamed(l);
                if (r != l && r.is(Op::SETVAR, 2) && r[0] == r[1]) {
                    changed = true;
                    continue;
                }
            }
            changed = changed || r != l;
            out.push_back(r);
        }
        const Value r = changed ? mk_like(list, out) : list;
        made_.emplace(list.raw(), r);
        return r;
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

    Value renamed(Value v)
    {
        if (v.is_name()) {
            const u32 n = number_of(v);
            return n == kNone ? v : names_[find(n)];
        }
        if (!(v.is_expr() || v.is_list()) || !(v.flags() & F_VAR))
            return v;
        if (const auto it = made_.find(v.raw()); it != made_.end())
            return it->second;
        check_stack();
        std::vector<Value> args;
        args.reserve(v.size());
        bool changed = false;
        for (const Value a : v.args()) {
            args.push_back(renamed(a));
            changed = changed || args.back() != a;
        }
        Value r = v;
        if (changed) {
            r = mk_like(v, args);
            if (v.is_expr() && has(v.op(), LINE))
                cx().pcs.inherit(r, v);
        }
        made_.emplace(v.raw(), r);
        return r;
    }

    std::unordered_set<u64> looped_;  // the variables the loops set
    std::vector<Value> names_;  // the variables of the copies, and those of loops that are none
    std::unordered_map<u64, u32> number_;
    std::vector<std::pair<u32, u32>> copies_;  // (set, read), as the text has them
    usize words_ = 0;
    std::vector<Set> apart_;
    std::unordered_map<u64, std::vector<u32>> reads_;
    std::vector<Loop> loops_;  // those the line is in
    u64 lines_ = 0;
    bool gave_up_ = false;
    std::vector<u32> one_;
    std::unordered_map<u64, Value> made_;
};

}  // namespace

Value one_name(Value ast)
{
    return ast.is_list() && (ast.flags() & F_VAR) ? OneName{}.run(ast) : ast;
}

}  // namespace pan::output
