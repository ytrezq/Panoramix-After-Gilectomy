// Labels and gotos made whiles and continues (python whiles.make /
// to_while, asm whiles.s).
//
// The raw trace (vm.hpp): LABEL(id, setvars) at a loop's head - the lines
// after it in its trace are the loop: the trace machine runs them, and a
// GOTO(id, setvars) in them (any depth) assigns the setvars and goes back
// to the line after the LABEL. Their end (falling off the trace) is the end
// of the trace that holds the LABEL.
//
// The general form: WHILE(BOOL(1), those lines with each GOTO(id) a
// CONTINUE(id), id, setvars) - the same runs: the setvars at the start, the
// lines, a CONTINUE back to the start, falling off the body is leaving the
// loop for what follows the WHILE: nothing, as it was the end of the trace.
// Always equivalent; python's to_while finds a nicer one when it is:
//
//   LABEL(id, S0); P; IF(c, B, O); R      (R: the IF's continuation, the
//                                           paths that fall off B and O)
//
// with B the branch that jumps back, O the other one, P the lines before
// the exit test (checks on the way: an IF one of whose branches only ends -
// a revert - kept, its other branch spliced after it):
//
//   P[v := S0]; WHILE(c, B', id, S0); R'    B': each GOTO(id, Sk) in B
//                                           preceded by P[v := Sk]
//
// equivalent when (rotation) P sets no loop variable, holds no loop control
// (no jump, no loop), and no line
// of P[v := S] changes what a value of S reads (S: S0, each Sk) - the
// values are the same evaluated after it, where the setvars are now (a call
// in P copied with its id: each run of a copy is that call's latest); and
// when O, which ran before R when the condition failed, is nothing once its
// merge variables are renamed (python exit_values: each one R reads a loop
// variable R neither reads nor sets, the breaks of B setting it instead -
// none of their setvars reading another such), or when no path of B falls
// off it (O then runs after the loop: R' = O; R). Without a continuation
// (the IF the last line of the loop): R' = O, when no path of B falls off
// it or O is nothing.
#include "loops/loops.hpp"

#include <algorithm>
#include <memory_resource>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "loops/internal.hpp"
#include "simplify/effects.hpp"
#include "simplify/simplify.hpp"

namespace pan::loops {

using namespace detail;

namespace {

Value small(i64 x) { return Value::small(x); }

// the nodes of the lines a rotation may copy, all copies together
constexpr u32 kMaxRotation = 1u << 14;

using Lines = std::pmr::vector<Value>;

bool in(std::span<const Value> xs, Value x) { return std::find(xs.begin(), xs.end(), x) != xs.end(); }

// The names of `names` that every path through the trace falling off its
// end sets (a SETVAR on the path, through IFs any depth; past a LABEL, the
// path of its last iteration - what was set before it holds there too),
// added to `set`; false when no path falls off it (`set` as it was).
bool fall_sets(Value trace, std::span<const Value> names, SmallVec<Value, 8>& set) {
    if (!trace.is_list()) return true;
    check_stack();
    SmallVec<Value, 8> cur = set;
    for (Value l : trace.args()) {
        if (!l.is_expr()) continue;
        if (l.is(Op::SETVAR, 2)) {
            if (in(names, l[0]) && !in(cur, l[0])) cur.push_back(l[0]);
            continue;
        }
        if ((l.is(Op::IF) || l.is(Op::MERGED_IF)) && l.size() == 3) {
            SmallVec<Value, 8> a = cur, b = cur;
            const bool fa = fall_sets(l[1], names, a), fb = fall_sets(l[2], names, b);
            if (!fa && !fb) return false;
            if (!fa) cur = b;
            else if (!fb) cur = a;
            else {
                cur = SmallVec<Value, 8>();
                for (Value x : a)
                    if (in(b, x)) cur.push_back(x);
            }
            continue;
        }
        if (!line_falls_through(l)) return false;
    }
    set = cur;
    return true;
}

// an aborted path in v (an UNDEFINED line, any depth)
bool has_undefined(Value v) {
    if (v.is(Op::UNDEFINED)) return true;
    if (!(v.is_list() || (v.is_expr() && has(v.op(), LINE)))) return false;
    for (Value a : v.children())
        if (has_undefined(a)) return true;
    return false;
}

// the trace without its SETVARs of the name (any depth)
Value drop_setvars(Value t, Value name) {
    if (!t.is_list()) return t;
    check_stack();
    SmallVec<Value, 32> out;
    bool changed = false;
    for (Value l : t.args()) {
        Value r = l;
        if (l.is(Op::SETVAR, 2) && l[0] == name) {
            changed = true;
            continue;
        }
        if (l.is(Op::IF, 3)) r = mk_like(l, std::span<const Value>({l[0], drop_setvars(l[1], name), drop_setvars(l[2], name)}));
        else if (l.is(Op::WHILE, 4)) r = mk(Op::WHILE, l[0], drop_setvars(l[1], name), l[2], l[3]);
        if (r != l) {
            cx().pcs.inherit(r, l);
            changed = true;
        }
        out.push_back(r);
    }
    return changed ? mk_trace(out.span()) : t;
}

// every SETVAR of b in the trace (any depth) has a SETVAR of a to the same
// value in its list, nothing but SETVARs of the other names of `group`
// between them, the value reading none of `group` (the same word there)
bool paired(Value t, Value a, Value b, std::span<const Value> group) {
    if (!t.is_list()) return true;
    check_stack();
    const u32 n = t.size();
    for (u32 i = 0; i < n; ++i) {
        const Value l = t[i];
        if (l.is(Op::SETVAR, 2) && l[0] == b) {
            if (reads_any(l[1], group)) return false;
            bool found = false;
            for (int dir = -1; dir <= 1 && !found; dir += 2)
                for (i64 j = i64(i) + dir; j >= 0 && j < i64(n); j += dir) {
                    const Value m = t[u32(j)];
                    if (!m.is(Op::SETVAR, 2) || m[0] == b || !in(group, m[0])) break;
                    if (m[0] == a) {
                        found = m[1] == l[1];
                        break;
                    }
                }
            if (!found) return false;
            continue;
        }
        if (l.is_expr())
            for (Value x : l.args())
                if (x.is_list() && !paired(x, a, b, group)) return false;
    }
    return true;
}

// The statements of the lines before an exit test that a rotation would
// print again before each CONTINUE, any depth, counted up to cap:
//  - an IF one, and its branches' (a branch that only fails none: a check
//    prints as one line, `require` or `if ...: revert`);
//  - a SETVAR none (a read the text mostly inlines - the lines that compute
//    an exit's condition);
//  - a check (one branch ends the run, the other is nothing) whose
//    condition no line of the iteration changes - the path, the body, the
//    CONTINUEs' setvars - none: the copy before the loop decided it for
//    every copy before a CONTINUE, which the simplifier's known conditions
//    drop (a calldata bound checked before the exit test: c00046's
//    `require`s of a nested array's offsets, read before `while t < len`);
//  - a memory write at a constant place that the next lines (writes and
//    SETVARs) hash none: the words of a hash, which the simplifier puts in
//    it, the writes then dead (a mapping's key and slot written to be
//    hashed: c00040's `_248 = s and ... >= stor13[s].field_48` before
//    `while _248`).
class Weight {
public:
    Weight(std::span<const Value> path, Value body) {
        for (Value l : path) it_ = simplify::combine(it_, simplify::summary(l), true);
        it_ = simplify::combine(it_, simplify::summary(body), true);
    }
    u32 operator()(std::span<const Value> lines, u32 cap) const {
        check_stack();
        u32 n = 0;
        for (usize i = 0; i < lines.size(); ++i) {
            const Value l = lines[i];
            if (l.is(Op::SETVAR)) continue;
            if (l.is(Op::SETMEM, 2) && hashed(lines, i)) continue;
            const bool is_if = l.is_expr() && (l.is(Op::IF) || l.is(Op::MERGED_IF)) && l.size() == 3;
            if (is_if && invariant_check(l)) continue;
            if (++n > cap) return n;
            if (is_if)
                for (u32 b = 1; b < 3; ++b)
                    if (l[b].is_list() && !fails(l[b])) {
                        n += (*this)(l[b].args(), cap - n + 1);
                        if (n > cap) return n;
                    }
        }
        return n;
    }

private:
    // the write lines[i], at constant places, inside the constant range a
    // hash (a SETVAR of a SHA3) after it reads, with nothing but writes and
    // SETVARs between
    static bool hashed(std::span<const Value> lines, usize i) {
        const Value w = lines[i][0];
        if (!w.is(Op::RANGE, 2) || !w[0].is_small() || !w[1].is_small()) return false;
        const i64 lo = w[0].small_val(), hi = lo + w[1].small_val();
        for (usize j = i + 1; j < lines.size(); ++j) {
            const Value x = lines[j];
            if (x.is(Op::SETMEM, 2)) continue;
            if (!x.is(Op::SETVAR, 2)) return false;
            const Value h = x[1];
            if (!h.is(Op::SHA3)) continue;
            for (Value a : h.args())
                if (a.is(Op::MEM, 1) && a[0].is(Op::RANGE, 2) && a[0][0].is_small() && a[0][1].is_small() &&
                    a[0][0].small_val() <= lo && hi <= a[0][0].small_val() + a[0][1].small_val())
                    return true;
        }
        return false;
    }
    bool invariant_check(Value l) const {
        const Value t = l[1], e = l[2];
        const bool check = (t.is_list() && t.size() == 0 && is_check_branch(e)) ||
                           (e.is_list() && e.size() == 0 && is_check_branch(t));
        return check && !simplify::affects(it_, l[0]);
    }
    simplify::EffectSummary it_;  // what an iteration may write
};

class Whiles {
public:
    explicit Whiles(const WhilesOptions& o)
        : opts_(o), open_(cx().budget.resource()), known_(cx().budget.resource()) {}

    // python make: the trace with its labels made whiles, its gotos continues
    Value make(Value trace);

    std::vector<Value> gone;  // the loops whose LABEL nothing loops back to (made plain SETVARs)

private:
    // what a LABEL becomes: before; WHILE(cond, body, id, setvars); remaining
    struct Made {
        explicit Made(std::pmr::memory_resource* r) : before(r), remaining(r) {}
        Lines before;
        Value body;
        Lines remaining;
        Value cond;
        bool loop = true;  // false: nothing loops back (the setvars, then the lines)
        bool renamed = false, exit_after = false, check_exit = false, head_test = false;  // (stats)
        bool hoisted = false;                                                            // (stats)
    };

    struct Label {
        Value id;
        Value setvars;
        SmallVec<Value, 8> names, starts;
    };

    void to_while(std::span<const Value> rest, const Label& lb, Made& m);
    void as_while_true(Made& m, const Lines& body, std::span<const Value> remaining);
    bool check_exit(const Lines& body, std::span<const usize> checks, const Label& lb, Made& m, bool failing,
                    u32 cap, Value back = Value());
    bool counter_test(Value c, const Label& lb, std::span<const Value> back);
    bool head_test(const Lines& path, Value body, Value out, std::span<const Value> after, Value cond,
                   const Label& lb, Made& m);
    void learn(Value line);
    void know(Value cond);
    bool exit_values(Value out, Value body, std::span<const Value> after, const Label& lb, Value& body2,
                     Lines& after2, std::span<const Value> hoisted = {});
    bool hoist(Value out, Value body, const Lines& path, Value cond, const Label& lb, Lines& hoisted,
               SmallVec<Value, 8>& names);
    bool same_values(Value out, Value& body, Value& after_t, std::span<const Value> skip, SmallVec<Value, 8>& same);
    bool jumps_outward(std::span<const Value> lines) const;
    bool break_setvars(Value trace, bool tail, std::span<const Value> from, std::span<const Value> to,
                       std::span<const Value> group);
    bool rotates(const Lines& path, Value body, const Label& lb, u32 cap);
    Value add_path(Value trace, const Lines& path, const Label& lb);
    void substituted(const Lines& path, const Label& lb, Value setvars, Lines& out);
    bool independent(const Lines& lines, Value setvars);
    void gotos(Value v, Value id, SmallVec<Value, 8>& out);

    const WhilesOptions& opts_;
    std::pmr::vector<Value> open_;  // the loops around: their ids
    // the conditions known where make's walk is (the enclosing IFs', the
    // checks passed), each dropped at a line that may change what it reads
    std::pmr::vector<Value> known_;
    static constexpr usize kMaxKnown = 16;
};

Value Whiles::make(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    check_stack();
    std::pmr::memory_resource* res = cx().budget.resource();
    Lines out(res);
    bool changed = false;
    const u32 n = trace.size();
    for (u32 i = 0; i < n; ++i) {
        poll();
        Value l = trace[i];
        if (!l.is_expr() || !l.has_flags(F_LOOPCTL)) {
            out.push_back(l);
            learn(l);
            continue;
        }
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                const std::pmr::vector<Value> saved(known_, res);
                know(l[0]);
                Value t = make(l[1]);
                known_.assign(saved.begin(), saved.end());
                know(alg::iszero(l[0]));
                Value e = make(l[2]);
                known_.assign(saved.begin(), saved.end());
                Value r = mk_like(l, std::span<const Value>({l[0], t, e}));
                cx().pcs.inherit(r, l);
                if (r != l) changed = true;
                out.push_back(r);
                learn(l);
                break;
            }
            case Op::WHILE: {
                const std::pmr::vector<Value> saved(known_, res);
                known_.clear();  // (what an iteration changes: not told apart)
                open_.push_back(l[2]);
                Value b = make(l[1]);
                open_.pop_back();
                known_.assign(saved.begin(), saved.end());
                Value r = b == l[1] ? l : mk(Op::WHILE, l[0], b, l[2], l[3]);
                cx().pcs.inherit(r, l);
                if (r != l) changed = true;
                out.push_back(r);
                learn(l);
                break;
            }
            case Op::LABEL: {
                if (!l[0].is_name(NameKind::LOOP_ID) || !l[1].is_list())
                    throw Unsupported("loops: a malformed LABEL");
                Label lb{l[0], l[1], {}, {}};
                const Value setvars = l[1];
                for (Value x : setvars.args()) {
                    if (!x.is(Op::SETVAR, 2)) throw Unsupported("loops: a LABEL's setvars that are not SETVARs");
                    lb.names.push_back(x[0]);
                    lb.starts.push_back(x[1]);
                }
                Made m(res);
                to_while(std::span<const Value>(trace.data() + i + 1, n - i - 1), lb, m);
                {
                    WhilesStats& ws = whiles_stats();
                    if (!m.loop)
                        ++ws.no_loop;
                    else {
                        ++ws.labels;
                        if (m.cond.is(Op::BOOL, 1) && m.cond[0] == small(1)) {
                            ++ws.while_true;
                        } else {
                            ++ws.exit_test;
                            if (!m.before.empty()) ++ws.rotated;
                            if (m.renamed) ++ws.renamed;
                            if (m.exit_after) ++ws.exit_after;
                            if (m.check_exit) ++ws.check_exit;
                            if (m.head_test) ++ws.head_test;
                            if (m.hoisted) ++ws.hoisted;
                        }
                    }
                }
                // what runs before the loop (no jump of its own: make for the
                // outer loops' gotos all the same)
                if (!m.before.empty()) {
                    Value b = make(trace_of(std::span<const Value>(m.before.data(), m.before.size())));
                    for (Value x : b.args()) out.push_back(x);
                }
                // (in the loop and after it, the conditions known before it
                // aren't told apart from those it changes: forgotten)
                known_.clear();
                if (m.loop) {
                    open_.push_back(l[0]);
                    Value body = make(m.body);
                    open_.pop_back();
                    known_.clear();
                    Value w = mk(Op::WHILE, m.cond, body, l[0], l[1]);
                    cx().pcs.inherit(w, l);
                    out.push_back(w);
                } else {
                    // nothing loops back: the first iteration's setvars (one
                    // after the other: none reads what another sets), the lines
                    for (Value x : setvars.args()) out.push_back(x);
                    gone.push_back(l[0]);
                    Value b = make(m.body);
                    for (Value x : b.args()) out.push_back(x);
                    known_.clear();
                }
                if (!m.remaining.empty()) {
                    Value r = make(trace_of(std::span<const Value>(m.remaining.data(), m.remaining.size())));
                    for (Value x : r.args()) out.push_back(x);
                }
                return trace_of(std::span<const Value>(out.data(), out.size()));
            }
            case Op::GOTO:
            case Op::CONTINUE: {
                if (!l[0].is_name(NameKind::LOOP_ID) || !l[1].is_list())
                    throw Unsupported("loops: a malformed GOTO");
                if (std::find(open_.begin(), open_.end(), l[0]) == open_.end())
                    throw Unsupported("loops: a GOTO out of its loop");
                Value r = l.is(Op::GOTO) ? mk(Op::CONTINUE, l[0], l[1]) : l;
                cx().pcs.inherit(r, l);
                if (r != l) changed = true;
                out.push_back(r);
                break;
            }
            default: out.push_back(l); break;
        }
    }
    return changed ? trace_of(std::span<const Value>(out.data(), out.size())) : trace;
}

// the conditions known after the line: those it may change forgotten; a
// check's (an IF one of whose branches ends) added, where the branch that
// goes on doesn't change what it reads
void Whiles::learn(Value line) {
    if (!known_.empty()) std::erase_if(known_, [&](Value c) { return simplify::affects(line, c); });
    if (!(line.is_expr() && (line.is(Op::IF) || line.is(Op::MERGED_IF)) && line.size() == 3)) return;
    const bool te = simplify::ends(line[1]), ee = simplify::ends(line[2]);
    if (te == ee) return;
    const Value holds = te ? alg::iszero(line[0]) : line[0];
    if (!simplify::affects(te ? line[2] : line[1], holds)) know(holds);
}

// (the newest kept: past kMaxKnown, the oldest forgotten - fewer facts are
// as sound, and the nearest guard is the one a loop's first test needs)
void Whiles::know(Value cond) {
    if (cond.is_int()) return;
    if (known_.size() >= kMaxKnown) known_.erase(known_.begin());
    known_.push_back(cond);
}

void Whiles::as_while_true(Made& m, const Lines& body, std::span<const Value> remaining) {
    m.before.clear();
    m.body = trace_of(std::span<const Value>(body.data(), body.size()));
    m.remaining.assign(remaining.begin(), remaining.end());
    m.cond = mk(Op::BOOL, small(1));
    m.loop = true;
}

// A loop whose only way out (but halts and outer loops) is a check - IF(c,
// X, []) on its path, X ending the run (a return of what the loop made):
//
//   LABEL(id, S0); P; IF(c, X, []); B          (no path of B falls off it)
//   P[v := S0]; WHILE(iszero(c), B', id, S0); X
//
// (B': B with P[v := Sk] before each GOTO, the rotation's conditions on P).
// X runs where the loop is left, in the state the check saw. The check
// chosen, among those whose X isn't a lone REVERT / INVALID (those stay
// checks, python's): the first whose condition reads a variable of the loop
// (a counter's test at the head), else the last one (a test at the end, the
// loop's state in memory: Vyper's, python's exit test there) - each only
// where the lines before it rotate (few: cap). Where the loop has another
// way out (`failing` false: an exit test - the last line of `body`, `back`
// its branch that loops back - whose other branch goes on, to an outer loop
// or after the loop), only a counter's test at the head, and not one whose
// X only fails (a revert's data made in memory: a Panic, an Error) unless
// it tests a counter against the loop's bound (counter_test: a search that
// reverts once past the end, c00227's) - the loop isn't left for a revert:
// c00134's `while u >= t`, a subtraction's check, its real bound an exit
// inside the body by `continue loop1`; c00015's Panic(50) of the outer
// index's bound, which the inner loop doesn't step.
bool Whiles::check_exit(const Lines& body, std::span<const usize> checks, const Label& lb, Made& m, bool failing,
                        u32 cap, Value back) {
    if (!opts_.exit_test || checks.empty()) return false;
    std::pmr::memory_resource* res = cx().budget.resource();
    const std::span<const Value> names(lb.names.data(), lb.names.size());
    SmallVec<Value, 8> backs;  // (the back edges of the branch that loops back)
    if (!back.nil()) gotos(back, lb.id, backs);
    auto lone = [](Value x) { return x.size() == 1 && (x[0].is(Op::REVERT) || x[0].is(Op::INVALID)); };
    auto out = [&](Value chk) {
        const Value x = chk[1];
        return lone(x) ||
               (!failing && fails(x) && !counter_test(chk[0], lb, std::span<const Value>(backs.data(), backs.size())));
    };
    auto attempt = [&](usize k) {
        const Value chk = body[k];
        const Value c = chk[0], x = chk[1];
        const Value rest = trace_of(std::span<const Value>(body.data() + k + 1, body.size() - k - 1));
        // (no break: X only when the check holds)
        if (falls_through(rest)) return false;
        Lines p(body.begin(), body.begin() + isize(k), res);
        if (!rotates(p, rest, lb, cap)) return false;
        Lines before(res);
        substituted(p, lb, lb.setvars, before);
        m.before.swap(before);
        m.body = add_path(rest, p, lb);
        m.remaining.assign(x.args().begin(), x.args().end());
        m.cond = alg::iszero(c);
        m.loop = true;
        m.check_exit = true;
        return true;
    };
    for (usize k : checks) {
        const Value chk = body[k];
        if (out(chk) || !reads_any(chk[0], names)) continue;
        if (attempt(k)) return true;
    }
    // (the last check: one that only fails, where the loop has another way
    // out, not its exit)
    for (usize i = checks.size(); i-- > 0;) {
        const usize k = checks[i];
        if (lone(body[k][1])) continue;
        return !out(body[k]) && attempt(k);
    }
    return false;
}

// c compares a counter of the loop with a bound: one side a loop variable
// (plus a constant) that every back edge of `back` steps by a constant, the
// other reading no loop variable
bool Whiles::counter_test(Value c, const Label& lb, std::span<const Value> back) {
    for (int k = 0; k < 8 && c.is(Op::ISZERO, 1); ++k) c = c[0];
    switch (c.is_expr() && c.size() == 2 ? c.op() : Op::STOP) {
        case Op::LT: case Op::GT: case Op::LE: case Op::GE:
        case Op::SLT: case Op::SGT: case Op::SLE: case Op::SGE:
        case Op::EQ: break;
        default: return false;
    }
    if (back.empty()) return false;
    const std::span<const Value> names(lb.names.data(), lb.names.size());
    for (u32 side = 0; side < 2; ++side) {
        const Value a = c[side], b = c[1 - side];
        if (reads_any(b, names)) continue;
        const Value v = a.is(Op::ADD, 2) && a[0].is_int() ? a[1] : a;
        if (std::find(lb.names.begin(), lb.names.end(), v) == lb.names.end()) continue;
        bool steps = true;
        for (Value g : back) {
            const Value sv = setvar_of(g[1], v);
            steps = steps && sv.is(Op::ADD, 2) && ((sv[0].is_int() && sv[1] == v) || (sv[1].is_int() && sv[0] == v));
        }
        if (steps) return true;
    }
    return false;
}

// python to_while: the lines after the label (rest) as before, the loop's
// condition and body, what follows the loop
void Whiles::to_while(std::span<const Value> rest, const Label& lb, Made& m) {
    std::pmr::memory_resource* res = cx().budget.resource();
    const Value id = lb.id;
    Lines path(res);
    std::pmr::vector<usize> checks(res);  // the checks spliced into the path: their places in it
    Lines lines(rest.begin(), rest.end(), res);  // the lines left, from `at`
    usize at = 0;
    // the lines left that jump back to the label
    usize jumps = 0;
    for (Value x : lines) jumps += has_jump_to(x, id);
    // a branch spliced in front of the lines left (after the current line)
    auto splice = [&](Value branch) {
        Lines next(res);
        next.reserve(branch.size() + lines.size() - at);
        for (Value x : branch.args()) {
            next.push_back(x);
            jumps += has_jump_to(x, id);
        }
        next.insert(next.end(), lines.begin() + isize(at), lines.end());
        lines.swap(next);
        at = 0;
    };
    auto left = [&]() { return std::span<const Value>(lines.data() + at, lines.size() - at); };

    while (at < lines.size()) {
        poll();
        const Value line = lines[at++];
        if (has_jump_to(line, id)) --jumps;
        if (!line.is_expr()) {
            path.push_back(line);
            continue;
        }
        switch (line.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                const Value c = line[0], t = line[1], e = line[2];
                // a branch that only ends (a revert): a check on the way
                // to the exit test, kept as it is
                if (is_check_branch(t)) {
                    Value r = mk(line.op(), c, t, mk_trace(std::span<const Value>()));
                    cx().pcs.inherit(r, line);
                    checks.push_back(path.size());
                    path.push_back(r);
                    splice(e);
                    continue;
                }
                if (is_check_branch(e)) {
                    Value r = mk(line.op(), alg::iszero(c), e, mk_trace(std::span<const Value>()));
                    cx().pcs.inherit(r, line);
                    checks.push_back(path.size());
                    path.push_back(r);
                    splice(t);
                    continue;
                }
                const bool jt = has_jump_to(t, id), je = has_jump_to(e, id);
                const bool more = at < lines.size();
                if (more && (jt || je) && jumps == 0) {
                    // The branches go on after the IF, and the loop doesn't:
                    // what follows the IF is where the loop is left for (by
                    // its exit test, a break...). The IF is the loop's last
                    // line.
                    if (opts_.exit_test && jt != je) {
                        const Value body = jt ? t : e, out = jt ? e : t;
                        const Value cond = jt ? c : alg::iszero(c);
                        if (head_test(path, body, out, left(), cond, lb, m)) return;
                        // (the exit's values the loop doesn't change set
                        // before it, the others renamed)
                        Lines hoisted(res);
                        SmallVec<Value, 8> moved;
                        hoist(out, body, path, c, lb, hoisted, moved);
                        Value body2;
                        Lines after2(res);
                        if (exit_values(out, body, left(), lb, body2, after2, moved.span()) &&
                            rotates(path, body2, lb, opts_.max_rotated)) {
                            Lines before(res);
                            substituted(path, lb, lb.setvars, before);
                            before.insert(before.begin(), hoisted.begin(), hoisted.end());
                            m.before.swap(before);
                            m.body = add_path(body2, path, lb);
                            m.remaining.swap(after2);
                            m.cond = cond;
                            m.renamed = body2 != body;
                            m.hoisted = !hoisted.empty();
                            return;
                        }
                        if (!falls_through(body) && rotates(path, body, lb, opts_.max_rotated)) {
                            // no break: the exit branch runs after the loop
                            Lines before(res);
                            substituted(path, lb, lb.setvars, before);
                            m.before.swap(before);
                            m.body = add_path(body, path, lb);
                            m.remaining.assign(out.args().begin(), out.args().end());
                            m.remaining.insert(m.remaining.end(), left().begin(), left().end());
                            m.cond = cond;
                            m.exit_after = out.size() != 0;
                            return;
                        }
                    }
                    path.push_back(line);
                    as_while_true(m, path, left());
                    return;
                }
                if (more || (!jt && !je)) {
                    // a line of the body (its gotos continues), not the exit
                    // test, the last thing on the loop's path
                    path.push_back(line);
                    continue;
                }
                // the IF is the last line of the loop
                if (opts_.exit_test && jt != je) {
                    const Value body = jt ? t : e, out = jt ? e : t;
                    if (head_test(path, body, out, {}, jt ? c : alg::iszero(c), lb, m)) return;
                    // a path of the body that falls off it goes on after the
                    // IF (the loop's end), not with the exit branch: unless
                    // that's nothing
                    if ((out.size() == 0 || !falls_through(body)) && rotates(path, body, lb, opts_.max_rotated)) {
                        Lines before(res);
                        substituted(path, lb, lb.setvars, before);
                        m.before.swap(before);
                        m.body = add_path(body, path, lb);
                        m.remaining.assign(out.args().begin(), out.args().end());
                        m.cond = jt ? c : alg::iszero(c);
                        m.exit_after = out.size() != 0;
                        return;
                    }
                    // (or nothing once its values are set before the loop)
                    Lines hoisted(res);
                    SmallVec<Value, 8> moved;
                    if (hoist(out, body, path, c, lb, hoisted, moved) && hoisted.size() == out.size() &&
                        rotates(path, body, lb, opts_.max_rotated)) {
                        Lines before(res);
                        substituted(path, lb, lb.setvars, before);
                        before.insert(before.begin(), hoisted.begin(), hoisted.end());
                        m.before.swap(before);
                        m.body = add_path(body, path, lb);
                        m.remaining.clear();
                        m.cond = jt ? c : alg::iszero(c);
                        m.hoisted = true;
                        return;
                    }
                }
                if (opts_.exit_test && jt != je) {
                    // (rotating the lines before it refused - too many: a test
                    // at the end of the iteration) a check may be the exit;
                    // else while True, the exit branch after the loop where no
                    // path of the body falls off it (the iteration and what
                    // follows the loop each printed once)
                    Lines with(path, res);
                    with.push_back(line);
                    const Value body = jt ? t : e, out = jt ? e : t;
                    if (check_exit(with, checks, lb, m, false, opts_.max_rotated, body)) return;
                    if (out.size() != 0 && !falls_through(body)) {
                        const Value none = mk_trace(std::span<const Value>());
                        Value r = mk(line.op(), c, jt ? t : none, jt ? none : e);
                        cx().pcs.inherit(r, line);
                        path.push_back(r);
                        as_while_true(m, path, out.args());
                        m.exit_after = true;
                        return;
                    }
                }
                path.push_back(line);
                // (a revert's check the exit only where both branches loop back)
                if (check_exit(path, checks, lb, m, jt && je, opts_.max_rotated, jt != je ? (jt ? t : e) : Value()))
                    return;
                as_while_true(m, path, {});
                return;
            }
            case Op::GOTO:
            case Op::CONTINUE:
                if (line[0] == id) {
                    // the path loops back whatever happens: the loop as it is
                    // (what follows the goto never runs: left where it is)
                    path.push_back(line);
                    const usize g = path.size() - 1;
                    path.insert(path.end(), left().begin(), left().end());
                    // a check at the loop's head (nothing before it a
                    // rotation would print again) its condition; else a check
                    // right before the GOTO a test of the next iteration's
                    // values (head_test); else a check whose lines before it
                    // rotate
                    if (check_exit(path, checks, lb, m, true, 0)) return;
                    if (opts_.exit_test && !checks.empty() && checks.back() + 1 == g && !fails(path[checks.back()][1])) {
                        const Value chk = path[checks.back()];
                        const Lines p(path.begin(), path.begin() + isize(checks.back()), res);
                        if (head_test(p, mk_trace(std::span<const Value>(&line, 1)), chk[1], {}, alg::iszero(chk[0]), lb, m))
                            return;
                    }
                    if (check_exit(path, checks, lb, m, true, opts_.max_rotated)) return;
                    // (no check could be the exit: the lines before each too
                    // many to rotate) a check right before the GOTO - a test
                    // at the end of the iteration, X ending the run - left
                    // as the loop's way out, X after the loop:
                    //   P; IF(c, X, []); GOTO   ->   WHILE(True, [P; IF(not c, [GOTO], [])]); X
                    // (c holds: off the body's end, out of the loop, X; P's
                    // paths all go on to the check or end; a check that only
                    // fails stays a check: c00102's Panic left the loop by
                    // a break falling into a revert)
                    if (opts_.exit_test && !checks.empty() && checks.back() + 1 == g) {
                        const usize k = checks.back();
                        const Value chk = path[k], x = chk[1];
                        if (!fails(x)) {
                            Lines body(path.begin(), path.begin() + isize(k), res);
                            const Value none = mk_trace(std::span<const Value>());
                            Value r = mk(chk.op(), alg::iszero(chk[0]), mk_trace(std::span<const Value>(&line, 1)), none);
                            cx().pcs.inherit(r, chk);
                            body.push_back(r);
                            as_while_true(m, body, x.args());
                            m.exit_after = true;
                            return;
                        }
                    }
                    as_while_true(m, path, {});
                    return;
                }
                path.push_back(line);
                continue;
            case Op::LABEL: {
                // a loop in this one before its exit test (Vyper tests it at
                // the end): the rest is that loop and what follows it, where
                // this one goes on or ends. A check before it may be the
                // exit, as at a GOTO: the outer loop of a nested pair, its
                // counter's test at the head, its branch the function's
                // `stop` or `return` (review t02: c00601, c00652, c00752,
                // c00799, c00818, c00893...)
                path.push_back(line);
                path.insert(path.end(), left().begin(), left().end());
                // (nothing rotated; no check that only fails - a bound's, a
                // require's - nor one whose branch the decompiler cut: the
                // loop's exit, not a check on the way)
                std::pmr::vector<usize> exits(res);
                for (usize k : checks)
                    if (!has_undefined(path[k][1])) exits.push_back(k);
                if (check_exit(path, exits, lb, m, false, 0)) return;
                as_while_true(m, path, {});
                return;
            }
            default: path.push_back(line); continue;
        }
    }
    // nothing jumps back to the label: the lines run once
    bool plain = true;
    for (Value s : lb.starts)
        if (reads_any(s, std::span<const Value>(lb.names.data(), lb.names.size()))) plain = false;
    if (plain) {
        m.before.clear();
        m.body = trace_of(std::span<const Value>(path.data(), path.size()));
        m.remaining.clear();
        m.loop = false;
        return;
    }
    as_while_true(m, path, {});
}

// A test at the end of the iteration that tests the values the next one
// starts with (the do-while a compiler makes of a loop whose test it moved
// to the end, behind a test at the loop's entry - a guard -, or a range
// loop counting to a constant):
//
//   LABEL(id, S0); P; IF(c, [GOTO(id, S')], X); R
//   WHILE(h, [P; GOTO(id, S')], id, S0); X; R
//
// with h the test c made at the next iteration's head: each loop variable v
// c reads steps by a constant (S'(v) = v + k), h = c[v := v - k] and c =
// h[v := S'(v)] (checked: the substitution undone gives c back), no bigger
// than c (c tests the next values: `t - 1`, `i + 1 != 3`), and h holds
// at the first head - h[v := S0(v)] decided true by constants or by the
// conditions known at the LABEL (the guard). The same runs: the first
// iteration runs as before; at a later head, h is the test the iteration
// ended with, evaluated in the same state (nothing but the GOTO's
// assignments between them), and it reads no variable P sets but the
// loop's (none unset at the first head). Where it fails, the loop is left
// with its variables at S'(S), not S: X and R read them a step back (v - k:
// the values S gave), none of those that don't step by a constant, and set
// none of those they read. P has no other way back to the head (another
// back edge would test h where the code doesn't), and the branch that
// loops back is the GOTO alone (lines before it would run on the last
// iteration too). Nothing is copied: no first iteration before the loop
// (P3), no `while True`.
bool Whiles::head_test(const Lines& path, Value body, Value out, std::span<const Value> after, Value cond,
                       const Label& lb, Made& m) {
    if (!opts_.exit_test || !opts_.head_test || path.empty()) return false;  // (empty: the test at the head already)
    if (!body.is_list() || body.size() != 1) return false;
    const Value g = body[0];
    if (!(g.is(Op::GOTO, 2) || g.is(Op::CONTINUE, 2)) || g[0] != lb.id || !g[1].is_list()) return false;
    const Value pt = trace_of(std::span<const Value>(path.data(), path.size()));
    if (has_jump_to(pt, lb.id)) return false;
    const Value at = trace_of(after);
    // a step back: v - k for each v stepping by a constant k (S'(v) = v + k)
    Subst back, fwd, first;
    bool steps = false;
    for (Value v : lb.names) {
        const Value sv = setvar_of(g[1], v);
        first.add(v, setvar_of(lb.setvars, v));
        if (sv.nil() || sv == v) continue;  // (the same in every iteration)
        const bool read = reads_name(out, v) || reads_name(at, v);
        Value k;
        if (sv.is(Op::ADD, 2)) k = sv[0].is_int() && sv[1] == v ? sv[0] : sv[1].is_int() && sv[0] == v ? sv[1] : Value();
        if (k.nil()) {
            // (no step back: nothing reads it where the loop is left, nor tests it)
            if (read || reads_name(cond, v)) return false;
            continue;
        }
        if (read && (sets_name(out, v) || sets_name(at, v))) return false;
        back.add(v, alg::sub(v, k));
        fwd.add(v, sv);
        steps = steps || reads_name(cond, v);
    }
    if (!steps) return false;  // (a test of nothing that steps: not the loop's)
    const Value h = back(cond);
    if (fwd(h) != cond) return false;
    // (a test of the next values reads them as they are, h then the smaller:
    // `t - 1` made `t`; a test of the current ones would read `v - k` - the
    // rotation's form reads better)
    if (node_count(h, 4096) > node_count(cond, 4096)) return false;
    // no variable P sets but the loop's (unset at the first head)
    const simplify::EffectSummary& hs = simplify::summary(h);
    if (hs.reads_any & simplify::S_VARS) return false;
    if (!hs.var_reads.nil())
        for (Value x : hs.var_reads.args())
            if (std::find(lb.names.begin(), lb.names.end(), x) == lb.names.end() && sets_name(pt, x)) return false;
    // h holds at the first head
    alg::Facts facts;
    for (Value k : known_) facts = facts.with_cond(k);
    if (alg::eval_bool(first(h), known_.empty() ? nullptr : &facts) != Tri::True) return false;
    Lines b(path.begin(), path.end(), cx().budget.resource());
    b.push_back(g);
    m.before.clear();
    m.body = trace_of(std::span<const Value>(b.data(), b.size()));
    const Value out2 = back(out), at2 = back(at);
    m.remaining.assign(out2.args().begin(), out2.args().end());
    m.remaining.insert(m.remaining.end(), at2.args().begin(), at2.args().end());
    m.cond = h;
    m.loop = true;
    m.exit_after = out.size() != 0;
    m.head_test = true;
    return true;
}

// Two of the exit branch's names set to the same value wherever they're set
// - b next to a, the same value, at the exit and at the end of each break
// (`paired`), that value reading none of the exit's names - hold the same
// word wherever the loop is left: what follows reads b as a, b's SETVARs
// dropped from the body (`same`: the bs; body and after made so; false when
// the exit's lines aren't all SETVARs). The VM's merge of two stack slots
// that hold the same word (c00732's Newton loop: `_43 = y; _44 = y` at each
// exit) - then one name, which exit_values may rename the loop's variable.
bool Whiles::same_values(Value out, Value& body, Value& after_t, std::span<const Value> skip,
                         SmallVec<Value, 8>& same) {
    SmallVec<Value, 8> group;
    for (Value l : out.args()) {
        if (!l.is(Op::SETVAR, 2)) return false;
        group.push_back(l[0]);
    }
    Renamer ren;
    for (u32 i = 1; i < out.size(); ++i) {
        const Value b = out[i][0], e = out[i][1];
        if (in(skip, b) || in(same, b) || in(group.span().subspan(0, i), b) || reads_any(e, group.span()) ||
            !reads_name(after_t, b) || reads_name(body, b) || sets_name(after_t, b))
            continue;
        for (u32 j = 0; j < i; ++j) {
            const Value a = out[j][0];
            if (out[j][1] != e || in(skip, a) || in(same, a) || sets_name(after_t, a) ||
                !paired(body, a, b, group.span()))
                continue;
            const Value nb = drop_setvars(body, b);
            if (sets_name(nb, b)) continue;
            body = nb;
            ren.add(b, a);
            same.push_back(b);
            break;
        }
    }
    if (!ren.empty()) after_t = ren(after_t);
    return true;
}

// python exit_values: `out`, the exit branch, made nothing - the variables
// it sets that `after` reads renamed the loop variables it sets them to, in
// the body and after
bool Whiles::exit_values(Value out, Value body, std::span<const Value> after, const Label& lb, Value& body2,
                         Lines& after2, std::span<const Value> hoisted) {
    Value after_t = trace_of(after);
    SmallVec<Value, 8> same;
    if (!same_values(out, body, after_t, hoisted, same)) return false;
    Renamer ren;
    SmallVec<Value, 8> from, to, group;
    for (Value l : out.args()) {
        if (!l.is(Op::SETVAR, 2)) return false;
        const Value name = l[0], value = l[1];
        group.push_back(name);
        if (in(hoisted, name) || in(same, name)) continue;  // (set before the loop; read as another)
        if (!reads_name(after_t, name)) continue;  // (nobody reads what it sets)
        if (!value.is_name(NameKind::LOOP)) return false;
        if (std::find(lb.names.begin(), lb.names.end(), value) == lb.names.end()) return false;
        if (std::find(to.begin(), to.end(), value) != to.end()) return false;
        if (std::find(from.begin(), from.end(), name) != from.end()) return false;
        if (reads_name(after_t, value) || sets_name(after_t, value)) return false;
        ren.add(name, value);
        from.push_back(name);
        to.push_back(value);
    }
    if (ren.empty()) {
        body2 = body;
        after2.assign(after_t.args().begin(), after_t.args().end());
        return true;
    }
    // the body sets the renamed variables only at the end of its breaks
    // (the merge's setvars: nothing but such setvars after them until the
    // body's end), and none of those setvars reads another one's new name
    // (they run one after the other: a swap would read it set)
    if (!break_setvars(body, true, std::span<const Value>(from.data(), from.size()),
                       std::span<const Value>(to.data(), to.size()),
                       std::span<const Value>(group.data(), group.size())))
        return false;
    body2 = ren(body);
    const Value a2 = ren(after_t);
    after2.assign(a2.args().begin(), a2.args().end());
    return true;
}

// The exit branch's SETVARs whose values the loop doesn't change, to be set
// before it instead (`hoisted`, in their order; `moved` their names; false
// when there's none):
//
//   LABEL(id, S0); P; IF(c, B, [x = e]); R    ->   x = e; P[S0]; WHILE(c, B', id, S0); R
//
// (the rotation's conditions on P). The same runs where e reads no variable
// of the loop and nothing an iteration (P, B, the exit) may change - its
// value before the loop is the one it has wherever the loop is left; no line
// of the loop (its start values included) reads x, nor sets it but at the end
// of a path that falls off the body (a break: SETVARs of the exit's names
// only after it), and every such path sets it - where the loop is left, x
// holds what the exit or the break gave it, as before; no path jumps to a
// loop around it (whose next lines would find x set). A search's result:
// `idx = len; found = 0` before `while i < len`, its break `idx = i; found =
// 1` (review t02: c00758, c00799, c00747; python's exit_values renames the
// exit's values that are loop variables).
bool Whiles::hoist(Value out, Value body, const Lines& path, Value cond, const Label& lb, Lines& hoisted,
                   SmallVec<Value, 8>& moved) {
    hoisted.clear();
    moved = SmallVec<Value, 8>();
    if (!opts_.hoist || !out.is_list() || out.size() == 0 || !body.is_list()) return false;
    SmallVec<Value, 8> group;
    for (Value l : out.args()) {
        if (!l.is(Op::SETVAR, 2) || in(group, l[0])) return false;
        group.push_back(l[0]);
    }
    // (only where the body has a break: without one the exit runs after the loop)
    SmallVec<Value, 8> set;
    if (!fall_sets(body, group, set)) return false;
    if (jumps_outward(path) || jumps_outward(body.args())) return false;
    const Value pt = trace_of(std::span<const Value>(path.data(), path.size()));
    simplify::EffectSummary it = simplify::combine(simplify::summary(pt), simplify::summary(body), true);
    it = simplify::combine(it, simplify::summary(out), true);
    const std::span<const Value> names(lb.names.data(), lb.names.size());
    for (Value l : out.args()) {
        const Value x = l[0], e = l[1];
        if (in(set, x) && !reads_any(e, names) && !simplify::affects(it, e) && !reads_name(pt, x) &&
            !sets_name(pt, x) && !reads_name(cond, x) && !reads_name(body, x) && !reads_name(out, x) &&
            !reads_name(lb.setvars, x))
            moved.push_back(x);
    }
    // the body sets them only at the end of its breaks
    if (moved.empty() || !break_setvars(body, true, moved.span(), std::span<const Value>(), group.span())) {
        moved = SmallVec<Value, 8>();
        return false;
    }
    for (Value l : out.args())
        if (in(moved, l[0])) hoisted.push_back(l);
    return true;
}

// a line of these jumps to the head of a loop around this one
bool Whiles::jumps_outward(std::span<const Value> lines) const {
    for (Value o : open_)
        for (Value l : lines)
            if (has_jump_to(l, o)) return true;
    return false;
}

// In trace (a part of the body: `tail` says whether falling off its end
// goes on to the body's end through nothing but setvars of the merge's
// variables - `group`, those the exit branch sets), every line setting a
// name of `from` is a SETVAR followed by nothing but such setvars to the
// body's end, its value reading no other name of `to` (the group's others
// that `after` doesn't read: dead, whatever they read).
bool Whiles::break_setvars(Value trace, bool tail, std::span<const Value> from, std::span<const Value> to,
                           std::span<const Value> group) {
    if (!trace.is_list()) return true;
    check_stack();
    const u32 n = trace.size();
    auto is_from_setvar = [&](Value l) {
        return l.is(Op::SETVAR, 2) && std::find(group.begin(), group.end(), l[0]) != group.end();
    };
    // ok[i]: the lines from i on are such setvars
    SmallVec<u8, 32> ok;
    ok.resize(usize(n) + 1);
    ok[usize(n)] = 1;
    for (u32 i = n; i-- > 0;) ok[i] = ok[i + 1] && is_from_setvar(trace[i]);
    for (u32 i = 0; i < n; ++i) {
        poll();
        const Value l = trace[i];
        const bool t = tail && ok[i + 1];
        if (l.is(Op::SETVAR, 2)) {
            auto it = std::find(from.begin(), from.end(), l[0]);
            if (it == from.end()) continue;
            if (!t) return false;
            const usize k = usize(it - from.begin());
            for (usize j = 0; j < to.size(); ++j)
                if (j != k && reads_name(l[1], to[j])) return false;
            continue;
        }
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            if (!break_setvars(l[1], t, from, to, group) || !break_setvars(l[2], t, from, to, group)) return false;
            continue;
        }
        for (Value name : from)
            if (sets_name(l, name)) return false;
    }
    return true;
}

// the GOTO / CONTINUE lines of the loop in v (any depth)
void Whiles::gotos(Value v, Value id, SmallVec<Value, 8>& out) {
    if (!has_jump_to(v, id)) return;
    check_stack();
    if (v.is_list()) {
        for (Value l : v.args()) gotos(l, id, out);
        return;
    }
    if ((v.is(Op::GOTO) || v.is(Op::CONTINUE)) && v[0] == id) {
        if (std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
        return;
    }
    for (Value a : v.args())
        if (a.is_list()) gotos(a, id, out);
}

// the path with the loop's variables replaced by the values of setvars (all at once)
void Whiles::substituted(const Lines& path, const Label& lb, Value setvars, Lines& out) {
    out.clear();
    if (path.empty()) return;
    Subst s;
    for (const Value& name : lb.names) {
        Value v = setvar_of(setvars, name);
        // (a variable a GOTO leaves as it is keeps its value)
        if (!v.nil()) s.add(name, v);
    }
    for (Value l : path) out.push_back(s(l));
}

// no line changes what a value of setvars reads (they are the same
// evaluated after the lines)
bool Whiles::independent(const Lines& lines, Value setvars) {
    SmallVec<Value, 8> vals;
    setvar_values(setvars, vals);
    for (Value l : lines)
        for (Value v : vals)
            if (simplify::affects(l, v)) return false;
    return true;
}

// python rotates: the lines before the exit test can run before the loop
// with its start values, and before each CONTINUE with the next ones
bool Whiles::rotates(const Lines& path, Value body, const Label& lb, u32 cap) {
    if (path.empty()) return true;
    if (!opts_.rotate) return false;
    std::pmr::memory_resource* res = cx().budget.resource();
    const std::span<const Value> ps(path.data(), path.size());
    if (Weight(ps, body)(ps, cap) > cap) {
        // the test late in the iteration (at its end: a do-while, Vyper's
        // range loops): rotated, the first iteration would print before the
        // loop and again before each continue - while True, the test inside
        ++whiles_stats().too_big;
        return false;
    }
    const Value pt = trace_of(std::span<const Value>(path.data(), path.size()));
    if (pt.has_flags(F_LOOPCTL)) return false;  // a jump, a loop: not copied
    // (a call in it: copied with its id, as python did - each run of a copy
    // is the call's latest, as each run of it was)
    for (Value name : lb.names)
        if (sets_name(pt, name)) return false;
    SmallVec<Value, 8> gs;
    gotos(body, lb.id, gs);
    if (u64(node_count(pt, kMaxRotation)) * (gs.size() + 1) > kMaxRotation) return false;
    Lines sub(res);
    substituted(path, lb, lb.setvars, sub);
    if (!independent(sub, lb.setvars)) return false;
    for (Value g : gs) {
        substituted(path, lb, g[1], sub);
        if (!independent(sub, g[1])) return false;
    }
    return true;
}

// python add_path: each GOTO of the loop in trace preceded by the path, the
// loop's variables replaced by the GOTO's values
Value Whiles::add_path(Value trace, const Lines& path, const Label& lb) {
    if (path.empty() || !trace.is_list() || !has_jump_to(trace, lb.id)) return trace;
    check_stack();
    std::pmr::memory_resource* res = cx().budget.resource();
    Lines out(res), sub(res);
    for (Value l : trace.args()) {
        poll();
        if (!l.is_expr() || !has_jump_to(l, lb.id)) {
            out.push_back(l);
            continue;
        }
        switch (l.op()) {
            case Op::GOTO:
            case Op::CONTINUE:
                substituted(path, lb, l[1], sub);
                out.insert(out.end(), sub.begin(), sub.end());
                out.push_back(l);
                break;
            case Op::IF:
            case Op::MERGED_IF: {
                Value r = mk_like(l, std::span<const Value>({l[0], add_path(l[1], path, lb), add_path(l[2], path, lb)}));
                cx().pcs.inherit(r, l);
                out.push_back(r);
                break;
            }
            case Op::WHILE: {
                Value r = mk(Op::WHILE, l[0], add_path(l[1], path, lb), l[2], l[3]);
                cx().pcs.inherit(r, l);
                out.push_back(r);
                break;
            }
            default: out.push_back(l); break;
        }
    }
    return trace_of(std::span<const Value>(out.data(), out.size()));
}

}  // namespace

WhilesStats& whiles_stats() noexcept {
    static thread_local WhilesStats s;
    return s;
}

Value make_whiles(Value trace, std::vector<LoopInfo>& loops, const WhilesOptions& opts) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    Whiles w(opts);
    Value r = w.make(trace);
    if (!w.gone.empty())
        std::erase_if(loops, [&](const LoopInfo& li) {
            return std::find(w.gone.begin(), w.gone.end(), Value::name(NameKind::LOOP_ID, li.id)) != w.gone.end();
        });
    return r;
}

void whiles_function(FunctionInfo& fn, const WhilesOptions& opts) {
    fn.trace = make_whiles(fn.trace, fn.loops, opts);
}

// ---- after lot 7: a `while True` whose first line became its exit test ------------------

namespace {

bool always(Value c) {
    return c.is_true() || (c.is_small() && c.small_val() == 1) || (c.is(Op::BOOL, 1) && c[0] == small(1));
}

// a BREAK in v (a line or a trace, any depth; the printer's, never made: kept out)
bool has_break(Value v) {
    if (v.is(Op::BREAK)) return true;
    if (!(v.is_list() || (v.is_expr() && has(v.op(), LINE)))) return false;
    for (Value a : v.children())
        if (has_break(a)) return true;
    return false;
}

class HeadTests {
public:
    // the names whose values a merged test took (their SETVARs dead where
    // nothing else reads them)
    SmallVec<Value, 8> subst;

    Value trace(Value t) {
        if (!t.is_list() || !t.has_flags(F_LOOPCTL)) return t;
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        for (Value l : t.args()) {
            poll();
            if (!l.is_expr() || !l.has_flags(F_LOOPCTL)) {
                out.push_back(l);
                continue;
            }
            if (l.is(Op::IF, 3)) {
                Value r = mk_like(l, std::span<const Value>({l[0], trace(l[1]), trace(l[2])}));
                cx().pcs.inherit(r, l);
                changed |= r != l;
                out.push_back(r);
                continue;
            }
            if (l.is(Op::WHILE, 4)) {
                SmallVec<Value, 8> after;
                Value w = head(l, after);
                Value b = trace(w[1]);
                Value r = b == w[1] ? w : mk(Op::WHILE, w[0], b, w[2], w[3]);
                if (r != l) {
                    cx().pcs.inherit(r, l);
                    changed = true;
                }
                out.push_back(r);
                const Value a = trace(mk_trace(after.span()));
                for (Value x : a.args()) out.push_back(x);
                continue;
            }
            out.push_back(l);
        }
        return changed ? mk_trace(out.span()) : t;
    }

private:
    // the loop with its exit test at its head, `after` the exit's lines
    // (nothing when none: the loop itself)
    Value head(Value w, SmallVec<Value, 8>& after) {
        const Value body = w[1], id = w[2];
        if (!always(w[0]) || !body.is_list() || body.size() == 0 || has_break(body)) return w;
        Value first = body[0];
        if (!first.is(Op::IF, 3)) return w;
        SmallVec<Value, 8> substituted;
        first = merged(first, substituted);
        const bool last = body.size() == 1;
        for (u32 side = 1; side < 3; ++side) {
            const Value x = first[side], y = first[3 - side];
            // (a branch that only fails - a require's, a bound's - is a
            // check, not the loop's exit, as make_whiles has it; a cut path
            // stays where the decompiler cut it)
            if (has_jump_to(x, id) || fails(x) || has_undefined(x)) continue;
            // (x goes on to the lines after the IF where it falls off: an
            // exit only as the body's last line)
            if (!last && falls_through(x)) continue;
            SmallVec<Value, 32> nb(y.args());
            for (u32 i = 1; i < body.size(); ++i) nb.push_back(body[i]);
            const Value nbody = mk_trace(nb.span());
            if (falls_through(nbody)) continue;
            const Value cond = side == 1 ? alg::iszero(first[0]) : first[0];
            Value r = mk(Op::WHILE, cond, nbody, id, w[3]);
            for (Value l : x.args()) after.push_back(l);
            subst.append(substituted.span());
            ++whiles_stats().late_head;
            return r;
        }
        return w;
    }
    // IF(c1, X, [s...; IF(c2, X, Y)]) - two tests at the head that end
    // alike, SETVARs between - as IF(c1 or c2', X, [s...; Y]), c2' c2 with
    // the SETVARs' values for their names: the same runs where X reads
    // none of those names and no value or test reads memory (a read can
    // grow msize; the gas: none here, no line between) - each name the
    // same value either way, the SETVARs set wherever X doesn't run (c00753's
    // `while stor[_1] and (not _param2 or s < _param2)`)
    Value merged(Value f, SmallVec<Value, 8>& substituted) {
        for (u32 n = 0; n < 8; ++n) {
            bool done = true;
            for (u32 side = 1; side < 3 && done; ++side) {
                const Value x = f[side], y = f[3 - side];
                if (!y.is_list() || y.size() == 0) continue;
                const Value g = y[y.size() - 1];
                if (!g.is(Op::IF, 3)) continue;
                if (falls_through(x)) continue;  // (what follows reads only what's set where x doesn't run)
                for (u32 gs = 1; gs < 3; ++gs) {
                    if (g[gs] != x) continue;
                    // the lines between: SETVARs (an IF that sets one name a
                    // value in each branch as lot 7's short circuits make it,
                    // `b = not p or s < p`)
                    const Value between = simplify::short_circuits(mk_trace(y.args().subspan(0, y.size() - 1)));
                    constexpr u32 kMoved = simplify::S_MEM | simplify::S_MSIZE | simplify::S_GAS;
                    SmallVec<Value, 8> names;
                    bool ok = true;
                    for (Value l : between.args()) {
                        ok = l.is(Op::SETVAR, 2) && l[0].is_name() && !in(names, l[0]) && !reads_name(x, l[0]) &&
                             !(simplify::summary(l[1]).reads & kMoved);
                        if (!ok) break;
                        names.push_back(l[0]);
                    }
                    // (values of what was set before them: no name among them read)
                    Subst s;
                    for (u32 i = 0; i < between.size() && ok; ++i) {
                        ok = !reads_any(between[i][1], names.span());
                        s.add(between[i][0], between[i][1]);
                    }
                    const Value c1 = side == 1 ? f[0] : alg::iszero(f[0]);
                    const Value c2 = gs == 1 ? g[0] : alg::iszero(g[0]);
                    if (!ok || (simplify::summary(c2).reads & kMoved)) continue;
                    SmallVec<Value, 32> rest;
                    for (Value l : between.args()) rest.push_back(l);
                    const Value stay = g[3 - gs];
                    for (Value l : stay.args()) rest.push_back(l);
                    const Value c = alg::bor(alg::to_bool(c1), alg::to_bool(s(c2)));
                    Value r = mk(Op::IF, c, x, mk_trace(rest.span()));
                    cx().pcs.inherit(r, f);
                    f = r;
                    substituted.append(names.span());
                    done = false;
                    break;
                }
            }
            if (done) break;
        }
        return f;
    }
};

}  // namespace

Value head_tests(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    HeadTests h;
    Value r = h.trace(trace);
    // (a merged test's SETVAR nothing else reads: gone with the test it was for)
    for (Value n : h.subst)
        if (!reads_name(r, n)) r = drop_setvars(r, n);
    return r;
}

void whiles_stage(const std::vector<FunctionInfo>& in, std::vector<FunctionInfo>& out, const WhilesOptions& opts) {
    out = in;
    for (FunctionInfo& f : out) {
        if (f.problem || f.trace.nil()) continue;
        try {
            whiles_function(f, opts);
        } catch (const Error&) {
            f.trace = Value();
            f.problem = 0;
        }
    }
}

}  // namespace pan::loops
