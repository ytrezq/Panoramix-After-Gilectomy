// thread_failures: the paths a join merged whose own values decide the tests
// after it into a revert get that revert at their end (a jump threading).
//
// Where branches meet again the VM merges them: each path sets the
// variables of the words they differ in (`_42 = 2` on one, `_42 = 0` on
// another) and the lines after the join read the variables. A code that
// returns an error code from several places and tests it after the join
// (`if _42: if _42 == 1: revert ... if _42 == 2: revert ...`) then prints
// as a state machine: each path's constants, the copies of the variables
// at each join (`_44 = _42`), and the tests of the code, read for every
// path - and the memory the paths left (a free memory pointer each moved
// differently) is not known after the join, so every read of it stays.
//
// For each IF with lines after it in its list, its leaves - the ends of the
// lists every run past it goes through, those of its branches' last IF
// that goes on, recursively - are run over those lines with what they set
// (numbers, other variables: substituted), through the tests that read
// only variables set to numbers only (ConstantVars) and that the values
// decide, memory writes and variables: a leaf that gets to a revert or an
// invalid that way, one test decided at least, gets those lines at its end
// (its last SETVARs the copy reads as values dropped) - where no other
// leaf's run, stopped by a test it can't decide or a line of another
// effect, may still get to that revert: it moves, nothing is printed twice.
// The continuation is kept for the other leaves; its tests read variables
// the threaded paths no longer set, which the simplifier then decides. The
// branches are then lists of their own (their IFs' runs within them); not
// a loop's body (what the copies read in memory isn't known there: the
// free pointer moves at every iteration). An IF whose leaves get to one
// revert only - a flag joined with the path that goes on, ok or not, or
// codes that all fail the same way - is left as it is: its test reads as
// well, and the values the other path computed keep their names; an error
// code tested for several failures (two reverts at least) is threaded.
// kMaxLines bounds a run, kMaxSteps all of them.
#include <algorithm>
#include <optional>
#include <vector>

#include "algebra/construct.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

namespace {

constexpr u32 kMaxLines = 64;

bool is_branch(Value l) { return l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3); }

// a list's last line lets the run go on past it
bool falls_through(Value list);
bool line_falls_through(Value l) {
    if (!l.is_expr()) return true;
    if (is_branch(l)) return falls_through(l[1]) || falls_through(l[2]);
    switch (l.op()) {
        case Op::GOTO:
        case Op::CONTINUE:
        case Op::BREAK: return false;
        default: return !has(l.op(), HALT);
    }
}
bool falls_through(Value list) {
    if (!list.is_list() || list.size() == 0) return true;
    check_stack();
    return line_falls_through(list[list.size() - 1]);
}

// 1 / 0: the condition is decided true / false; -1: not decided
int decided(Value c) {
    if (c.is_bool()) return c.is_true() ? 1 : 0;
    if (c.is_small()) return c.small_val() != 0 ? 1 : 0;
    if (c.is_big()) return 1;  // (a big integer is never zero: zero is small)
    return -1;
}

// a value a variable can be replaced by wherever it is read on the path: a
// number, a boolean, another variable (set once on the path, before)
bool substitutable(Value v) { return v.is_int() || v.is_bool() || v.is_name(NameKind::TMP); }

// the ids of the _N names v has
void tmp_ids(Value v, std::vector<u32>& out, MemoSet<Value>& seen) {
    if (v.is_name(NameKind::TMP)) {
        out.push_back(v.name_id());
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
    check_stack();
    for (Value a : v.args()) tmp_ids(a, out, seen);
}

// the names this pass makes: ids no _N of the trace or of the entry lines has
class Names {
public:
    Names(Value trace, Value entry_lines) {
        MemoSet<Value> seen;
        tmp_ids(trace, used_, seen);
        if (entry_lines.is_list()) tmp_ids(entry_lines, used_, seen);
        std::sort(used_.begin(), used_.end());
        used_.erase(std::unique(used_.begin(), used_.end()), used_.end());
    }
    Value make() {
        while (std::binary_search(used_.begin(), used_.end(), next_)) ++next_;
        return Value::name(NameKind::TMP, next_++);
    }

private:
    std::vector<u32> used_;
    u32 next_ = 1;
};

// the variables known on a path: name -> a substitutable value
struct Env {
    SmallVec<Value, 8> names, values;
    void set(Value n, Value v) {
        for (usize i = 0; i < names.size(); ++i)
            if (names[i] == n) {
                values[i] = v;
                return;
            }
        names.push_back(n);
        values.push_back(v);
    }
    void erase(Value n) {
        for (usize i = 0; i < names.size(); ++i)
            if (names[i] == n) {
                names[i] = names.back();
                values[i] = values.back();
                names.pop_back();
                values.pop_back();
                return;
            }
    }
    Value apply(Value e) const {
        if (names.empty()) return e;
        return alg::normalize(substitute(e, names.span(), values.span()));
    }
};

// the names a line other than a SETVAR assigns (a loop's, a call's result)
void other_assignments(Value l, SmallVec<Value, 8>& out) {
    SmallVec<Value, 8> values;
    if (!l.is(Op::SETVAR)) (void)assignments(l, out, values);
    if (l.is(Op::WHILE, 4)) setvars_of(l[3], out, values);
    if (l.is(Op::PRECOMPILED, 4) && l[1].is_name()) out.push_back(l[1]);
    if (l.is(Op::INTERNAL, 3) && l[2].is_list()) {
        const Value results = l[2];
        for (Value n : results.args()) out.push_back(n);
    }
}

// every name a SETVAR (or another line) inside v assigns
void assigned_inside(Value v, SmallVec<Value, 8>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    check_stack();
    if (v.is_list()) {
        for (Value l : v.args()) assigned_inside(l, out);
        return;
    }
    if (v.is(Op::SETVAR, 2)) {
        out.push_back(v[0]);
        return;
    }
    other_assignments(v, out);
    for (Value a : v.args())
        if (a.is_list()) assigned_inside(a, out);
}

// The variables set to numbers only: every SETVAR of each sets a number, a
// boolean, or another such variable - a merge's codes, their copies at
// each join. A variable set otherwise too (a loop's, a call's result, a
// value read from the state on some path: `_x = a > 0 and b > 0`'s second
// operand) is none of them: a test of it after the join tests more than
// which path came, threading it would copy the revert to the paths that
// set the constant and keep it for the others.
class ConstantVars {
public:
    explicit ConstantVars(Value trace) {
        walk(trace);
        // (the candidates: not excluded, every value a number or a name)
        for (const Entry& e : entries_) {
            if (excluded_.contains(e.name)) continue;
            bool ok = true;
            for (Value v : e.values) ok = ok && (v.is_int() || v.is_bool() || v.is_name(NameKind::TMP));
            if (ok) in_.slot(e.name) = 1;
        }
        // (a copy of a variable that isn't one isn't one either)
        for (bool changed = true; changed;) {
            changed = false;
            for (const Entry& e : entries_) {
                if (!contains(e.name)) continue;
                for (Value v : e.values)
                    if (v.is_name(NameKind::TMP) && !contains(v)) {
                        in_.slot(e.name) = 0;
                        changed = true;
                        break;
                    }
            }
        }
    }
    bool contains(Value n) const {
        const u8* f = in_.find(n);
        return f && *f;
    }
    // every _N the condition reads is one of them
    bool reads_only_them(Value c) const {
        if (c.is_name(NameKind::TMP)) return contains(c);
        if (!(c.is_expr() || c.is_list()) || !c.has_flags(F_VAR)) return true;
        check_stack();
        for (Value a : c.args())
            if (!reads_only_them(a)) return false;
        return true;
    }

private:
    struct Entry {
        Value name;
        std::vector<Value> values;
    };
    void walk(Value v) {
        if (!(v.is_expr() || v.is_list())) return;
        check_stack();
        if (v.is_list()) {
            for (Value l : v.args()) walk(l);
            return;
        }
        if (v.is(Op::SETVAR, 2)) {
            u32& i = index_.slot(v[0]);
            if (!i) {
                entries_.push_back(Entry{v[0], {}});
                i = u32(entries_.size());
            }
            entries_[i - 1].values.push_back(v[1]);
            return;
        }
        SmallVec<Value, 8> others;
        other_assignments(v, others);
        for (Value n : others) excluded_.add(n);
        for (Value a : v.args())
            if (a.is_list()) walk(a);
    }
    std::vector<Entry> entries_;
    Memo<Value, u32> index_;  // name -> 1 + its entry
    MemoSet<Value> excluded_;
    Memo<Value, u8> in_;
};

// A place in the trace: the index of a line in its list, then the branch
// (1, 2) of the IF there and the index in that branch's list, ... (a line's
// ends with its index); the paths of two places tell whether a run at the
// first may get to the second
using Path = SmallVec<u32, 16>;

Path extended(const Path& p, std::initializer_list<u32> more) {
    Path r = p;
    for (u32 x : more) r.push_back(x);
    return r;
}

// a run stopped at s (a line it can't go past knowing which way: an IF it
// can't decide, a line of another effect) may get to the line at h: h is s,
// inside s (s an IF), or after it in a list s is in (not in another branch
// of an IF s is in)
bool reachable(const Path& s, const Path& h) {
    usize k = 0;
    while (k < s.size() && k < h.size() && s[k] == h[k]) ++k;
    if (k == s.size()) return true;
    if (k == h.size()) return false;
    if (k % 2 == 1) return false;
    return s[k] < h[k];
}

class Threader {
public:
    Threader(Value trace, Value entry_lines) : names_(trace, entry_lines), constants_(trace) {}

    Value run(Value trace) { return list(trace, Path{}, Env{}); }
    bool changed() const { return changed_; }

private:
    // where a run goes on: list[at...], the list at path
    struct Frame {
        Value list;
        u32 at;
        Path path;
    };
    // a path's end the run goes on from: the list (its path) whose end it
    // is, what's known there, where it goes on (innermost last)
    struct Leaf {
        Value list;
        Path path;
        Env env;
        std::vector<Frame> frames;
    };
    // what a leaf's run does: reverts at `at` through the lines `lines`
    // (halt), stops at `at` - a test it can't decide, a line of another
    // effect - or goes past the end of the lines looked at (passes)
    struct Outcome {
        enum Kind : u8 { Halt, Stop, Passes } kind = Passes;
        Path at;
        std::vector<Value> lines;
    };

    static constexpr u64 kMaxSteps = 1u << 18;  // (the lines the runs walk, in all)

    // env past the lines [from, to) of l: their SETVARs known, what an IF or
    // another line assigns forgotten
    static Env env_through(Value l, u32 from, u32 to, Env env) {
        for (u32 i = from; i < to; ++i) {
            const Value x = l[i];
            if (x.is(Op::SETVAR, 2)) {
                const Value v = env.apply(x[1]);
                if (substitutable(v))
                    env.set(x[0], v);
                else
                    env.erase(x[0]);
                continue;
            }
            if (x.is_expr() && (has(x.op(), LOOPCTL) || x.is(Op::LABEL) || x.is(Op::WHILE, 4))) {
                env = Env{};
                continue;
            }
            SmallVec<Value, 8> assigned;
            assigned_inside(x, assigned);
            for (Value n : assigned) env.erase(n);
        }
        return env;
    }

    // the leaves of a list that falls through: those of its last IF that
    // does (every run to its end goes through one), or its end
    void collect(Value l, const Path& path, const Env& env, std::vector<Frame>& inner, std::vector<Leaf>& out) {
        check_stack();
        i64 last = -1;
        for (u32 j = 0; j < l.size(); ++j)
            if (is_branch(l[j]) && line_falls_through(l[j])) last = j;
        if (last < 0) {
            out.push_back(Leaf{l, path, env_through(l, 0, l.size(), env), inner});
            return;
        }
        const u32 j = u32(last);
        const Env ej = env_through(l, 0, j, env);
        inner.push_back(Frame{l, j + 1, path});
        for (u32 b = 1; b <= 2; ++b)
            if (falls_through(l[j][b])) collect(l[j][b], extended(path, {j, b}), ej, inner, out);
        inner.pop_back();
    }

    // a leaf's run, its constants given: through tests they decide (one at
    // least), memory writes and variables, to a revert or an invalid
    Outcome follow(const Leaf& leaf) {
        std::vector<Frame> st(leaf.frames.begin(), leaf.frames.end());
        // (the leaf's last SETVARs of substitutable values: in env, dropped
        // when the leaf is threaded - the copy reads their values)
        Env env = leaf.env;
        Outcome o;
        bool tested = false;
        u32 budget = kMaxLines;
        while (!st.empty()) {
            poll();
            Frame& f = st.back();
            if (f.at >= f.list.size()) {
                st.pop_back();
                continue;
            }
            const u32 idx = f.at++;
            const Value l = f.list[idx];
            Path here = extended(f.path, {idx});
            if (++steps_ > kMaxSteps || budget-- == 0 || !l.is_expr()) return Outcome{Outcome::Stop, here, {}};
            if (l.is(Op::SETVAR, 2)) {
                const Value v = env.apply(l[1]);
                if (substitutable(v)) {
                    env.set(l[0], v);
                } else {
                    // (a name of its own: the continuation keeps its line)
                    const Value n = names_.make();
                    o.lines.push_back(mk(Op::SETVAR, n, v));
                    env.set(l[0], n);
                }
                continue;
            }
            if (is_branch(l)) {
                const int d = decided(env.apply(l[0]));
                if (d < 0 || !constants_.reads_only_them(l[0])) return Outcome{Outcome::Stop, here, {}};
                tested = true;
                const u32 b = d ? 1 : 2;
                st.push_back(Frame{l[b], 0, extended(here, {b})});
                continue;
            }
            if ((l.is(Op::REVERT) || l.is(Op::INVALID)) && tested) {
                o.lines.push_back(line(l, env));
                o.kind = Outcome::Halt;
                o.at = std::move(here);
                return o;
            }
            if (!l.is(Op::SETMEM, 2)) return Outcome{Outcome::Stop, here, {}};
            o.lines.push_back(line(l, env));
        }
        return Outcome{};  // (past the lines looked at)
    }

    static Value line(Value l, const Env& env) {
        return map_line_exprs(l, [&](Value e, Pos) { return env.apply(e); });
    }

    // the leaf's list threaded: its last SETVARs of substitutable values
    // dropped, the revert's lines at its end
    static Value threaded(const Leaf& leaf, const std::vector<Value>& tail) {
        const Value l = leaf.list;
        u32 first = l.size();
        while (first > 0 && l[first - 1].is(Op::SETVAR, 2)) --first;
        SmallVec<Value, 64> out;
        for (u32 i = 0; i < first; ++i) out.push_back(l[i]);
        // (those of other values kept: the copy reads their names)
        for (u32 i = first; i < l.size(); ++i)
            if (!leaf_knows(leaf.env, l[i][0])) out.push_back(l[i]);
        for (Value x : tail) out.push_back(x);
        return make_trace(out.span());
    }
    static bool leaf_knows(const Env& env, Value name) {
        for (Value n : env.names)
            if (n == name) return true;
        return false;
    }

    // the IF at l[i]'s leaves threaded where the revert they get to is got
    // to by no other leaf's run (nothing copied twice): the IF rebuilt
    Value group(Value l, u32 i, const Path& path, const Env& env) {
        const Value x = l[i];
        std::vector<Leaf> leaves;
        std::vector<Frame> inner;
        inner.push_back(Frame{l, i + 1, path});
        const Env ei = env_through(l, 0, i, env);
        for (u32 b = 1; b <= 2; ++b)
            if (falls_through(x[b])) collect(x[b], extended(path, {i, b}), ei, inner, leaves);
        std::vector<Outcome> outs;
        outs.reserve(leaves.size());
        std::vector<const Path*> halts;
        for (const Leaf& leaf : leaves) {
            outs.push_back(follow(leaf));
            if (outs.back().kind != Outcome::Halt) continue;
            const Path& h = outs.back().at;
            bool seen = false;
            for (const Path* q : halts)
                seen |= q->size() == h.size() && std::equal(h.begin(), h.end(), q->begin());
            if (!seen) halts.push_back(&h);
        }
        // (one failure - a flag, ok or not, or codes that all fail the same
        // way, joined with the path that goes on: its test reads as well as
        // the paths would, and the values the other path computed keep
        // their names; an error code tested for several failures is
        // threaded)
        if (halts.size() < 2) return x;
        // (path of a leaf's list -> its threaded list)
        std::vector<std::pair<Path, Value>> mods;
        for (usize k = 0; k < leaves.size(); ++k) {
            if (outs[k].kind != Outcome::Halt) continue;
            bool blocked = false;
            for (usize m = 0; m < outs.size() && !blocked; ++m)
                blocked = outs[m].kind == Outcome::Stop && reachable(outs[m].at, outs[k].at);
            if (blocked) continue;
            mods.emplace_back(leaves[k].path, threaded(leaves[k], outs[k].lines));
        }
        if (mods.empty()) return x;
        changed_ = true;
        const Path at = extended(path, {i});
        SmallVec<Value, 3> args{x[0], rebuild(x[1], extended(at, {1}), mods), rebuild(x[2], extended(at, {2}), mods)};
        return mk_like(x, args.span());
    }

    // l (at path) with the threaded lists of mods in place
    static Value rebuild(Value l, const Path& path, const std::vector<std::pair<Path, Value>>& mods) {
        bool under = false;
        for (const auto& [p, v] : mods) {
            if (p.size() == path.size() && std::equal(path.begin(), path.end(), p.begin())) return v;
            if (p.size() > path.size() && std::equal(path.begin(), path.end(), p.begin())) under = true;
        }
        if (!under || !l.is_list()) return l;
        check_stack();
        SmallVec<Value, 64> out;
        bool changed = false;
        for (u32 j = 0; j < l.size(); ++j) {
            Value y = l[j];
            if (is_branch(y)) {
                const Value t = rebuild(y[1], extended(path, {j, 1}), mods);
                const Value e = rebuild(y[2], extended(path, {j, 2}), mods);
                if (t != y[1] || e != y[2]) {
                    SmallVec<Value, 3> args{y[0], t, e};
                    y = mk_like(y, args.span());
                    changed = true;
                }
            }
            out.push_back(y);
        }
        return changed ? make_trace(out.span()) : l;
    }

    // a list (at path): each IF with lines after it threaded as a group (its
    // leaves' runs over the rest of this list), then its branches as lists
    // of their own; a loop's body as one
    Value list(Value l, const Path& path, Env env) {
        if (!l.is_list()) return l;
        check_stack();
        poll();
        SmallVec<Value, 64> out;
        bool any = false;
        for (u32 i = 0; i < l.size(); ++i) {
            Value x = l[i];
            if (is_branch(x)) {
                const Value orig = x;
                if (i + 1 < l.size() && line_falls_through(x) && steps_ <= kMaxSteps) x = group(l, i, path, env);
                const Env ei = env_through(l, 0, i, env);
                const Path at = extended(path, {i});
                const Value t = list(x[1], extended(at, {1}), ei);
                const Value e = list(x[2], extended(at, {2}), ei);
                if (t != x[1] || e != x[2]) {
                    SmallVec<Value, 3> args{x[0], t, e};
                    x = mk_like(x, args.span());
                }
                if (x != orig) any = true;
                out.push_back(x);
                // (what follows a test both branches of which end now: run by none)
                if (x != orig && !line_falls_through(x)) break;
                continue;
            }
            // (not in a loop's body: the free pointer moves at every
            // iteration, what the copies read in memory isn't known there -
            // they would print raw where the one test after the join does)
            out.push_back(x);
        }
        if (!any) return l;
        return make_trace(out.span());
    }

    Names names_;
    ConstantVars constants_;
    bool changed_ = false;
    u64 steps_ = 0;
};

}  // namespace

Value thread_failures(Value trace, Value entry_lines) {
    if (!trace.is_list()) return trace;
    Threader t(trace, entry_lines);
    Value r = t.run(trace);
    return t.changed() ? r : trace;
}

}  // namespace pan::simplify
