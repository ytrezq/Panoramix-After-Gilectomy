// One name for the variables that hand one value over (r12; the simplifier's
// last step, display only: simplify_trace, once the algebra has forgotten the
// values of the names it was given - the name left is more than the one of
// them it had).
//
// Where paths meet, each arm of an if ends setting the join's variable; at
// the next join out, the next one: `_24 = _22` in the arm that computed it,
// `_24 = _17` in the other, then `_31 = _24` and `_31 = 0` one level up - a
// line per arm and per level that says nothing but that the value goes on
// under another name. A register allocator's answer: two variables one of
// which is a copy of the other are one where neither is set while the other
// is still to be read for something else (they don't interfere): one name
// for both, the copy gone.
//
//     if c:                          if c:
//         if d:                          if d:
//             _22 = x                        _31 = x
//         else:              ->          else:
//             _22 = y                        _31 = y
//         _31 = _22                  else:
//     else:                              _31 = 0
//         _31 = 0
//
// Exact, by the liveness of the names over the structured trace: at every
// line that sets one of them, the other isn't live after it (read on some
// path before it is set again) - or the line sets the one to the other, and
// both hold the same value. So at every read of the one name left, the last
// line that set it is the one that set the variable read there before, or a
// copy of it. The setvars of a loop are read before any is set, and set
// together; a trace whose loops are still jumps (LABEL, GOTO) is left as it
// is.
//
// Not a name a storage slot reads: the storage's analysis reads the hash such
// a name holds, from the one line that sets it.
#include <algorithm>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

namespace {

// the names one trace may merge at most (a bit each in the sets below)
constexpr u32 kMaxNames = 2048;

class Coalesce {
public:
    Value run(Value trace) {
        MemoSet<Value> seen;
        if (!copies_of(trace, seen) || copies_.empty()) return trace;
        {
            MemoSet<Value> s2;
            slots_of(trace, s2);
        }
        for (const auto& [x, y] : copies_) {
            if (slots_.contains(x) || slots_.contains(y)) continue;
            (void)index(x, true);
            (void)index(y, true);
        }
        if (names_.empty() || names_.size() > kMaxNames) return trace;
        words_ = (names_.size() + 63) / 64;
        edges_.assign(names_.size(), Set(words_, 0));
        Set live(words_, 0);
        walk(trace, live);
        // the copies in the order the text has them
        root_.resize(names_.size());
        for (u32 i = 0; i < root_.size(); ++i) root_[i] = i;
        bool any = false;
        for (const auto& [x, y] : copies_) {
            const u32 i = index(x), j = index(y);
            if (i == kNone || j == kNone) continue;
            any |= merge(root(i), root(j));
        }
        if (!any) return trace;
        return rewrite(trace);
    }

private:
    using Set = std::vector<u64>;
    static constexpr u32 kNone = ~0u;

    // the copies `x = y` of one _N to another, those of the loops' setvars
    // with them; false for a trace whose loops are jumps
    bool copies_of(Value v, MemoSet<Value>& seen) {
        if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return true;
        check_stack();
        if (v.is_expr()) {
            if (!has(v.op(), LINE)) return true;
            if (v.is(Op::LABEL) || v.is(Op::GOTO) || v.is(Op::LOOP_PATH) || v.is(Op::ASM)) return false;
            if (v.is(Op::SETVAR, 2)) {
                if (v[0].is_name(NameKind::TMP) && v[1].is_name(NameKind::TMP) && v[0] != v[1]) copies_.push_back({v[0], v[1]});
                return true;
            }
        }
        for (Value a : v.args())
            if (!copies_of(a, seen)) return false;
        return true;
    }
    // the names the storage's slots read
    void slots_of(Value v, MemoSet<Value>& seen) {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
        check_stack();
        Value slot;
        if (v.is(Op::STORAGE, 3) || v.is(Op::STORE, 4))
            slot = v[2];
        else if (v.is(Op::STORE_RANGE) || v.is(Op::STORAGE_RANGE) || v.is(Op::TLOAD) || v.is(Op::TSTORE) || v.is(Op::LENGTH))
            slot = v[0];
        if (!slot.nil()) names_in(slot);
        for (Value a : v.args()) slots_of(a, seen);
    }
    void names_in(Value v) {
        if (v.is_name()) {
            slots_.add(v);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return;
        for (Value a : v.args()) names_in(a);
    }

    u32 index(Value name, bool make = false) {
        if (const u32* k = ids_.find(name)) return *k;
        if (!make) return kNone;
        const u32 k = u32(names_.size());
        ids_.put(name, k);
        names_.push_back(name);
        return k;
    }

    // ---- liveness ----
    static void add(Set& s, u32 i) { s[i / 64] |= u64(1) << (i % 64); }
    static void remove(Set& s, u32 i) { s[i / 64] &= ~(u64(1) << (i % 64)); }
    static bool has_bit(const Set& s, u32 i) { return s[i / 64] >> (i % 64) & 1; }
    static bool unite(Set& a, const Set& b) {
        bool grew = false;
        for (usize k = 0; k < a.size(); ++k) {
            grew |= (b[k] & ~a[k]) != 0;
            a[k] |= b[k];
        }
        return grew;
    }
    void edge(u32 i, u32 j) {
        if (i == j) return;
        add(edges_[i], j);
        add(edges_[j], i);
    }
    // the names v reads added to live
    void reads(Value v, Set& live) {
        if (v.is_name()) {
            if (const u32 i = index(v); i != kNone) add(live, i);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return;
        const EffectSummary& s = summary(v);
        if (!(s.reads & S_VARS)) return;
        if (!(s.reads_any & S_VARS)) {
            if (!s.var_reads.nil())
                for (Value n : s.var_reads.args())
                    if (const u32 i = index(n); i != kNone) add(live, i);
            return;
        }
        // (past the summary's cap: its parts')
        check_stack();
        for (Value a : v.args()) reads(a, live);
    }
    // x set to v (NIL: to anything), live after it: another name live there
    // holds another value - but the one x is a copy of
    void sets(Value x, Value v, const Set& live) {
        const u32 i = index(x);
        if (i == kNone) return;
        const u32 from = v.nil() ? kNone : index(v);
        for (u32 k = 0; k < words_; ++k) {
            u64 w = live[k];
            while (w) {
                const u32 j = k * 64 + u32(__builtin_ctzll(w));
                w &= w - 1;
                if (j != from) edge(i, j);
            }
        }
    }
    // the setvars svs, all set together, before a head where live is live:
    // live before them
    void sets_together(Value svs, Set& live) {
        if (!svs.is_list()) return;
        SmallVec<Value, 8> xs, vs;
        for (Value x : svs.args())
            if (x.is(Op::SETVAR, 2)) {
                xs.push_back(x[0]);
                vs.push_back(x[1]);
            }
        for (usize i = 0; i < xs.size(); ++i) {
            // (the copy of a name that is set here too holds its old value)
            Value from = vs[i];
            for (Value y : xs)
                if (y == from) from = Value();
            sets(xs[i], from, live);
            // (nor one another reads: the lines that print them one after
            // the other would need a copy)
            const u32 a = index(xs[i]);
            if (a == kNone) continue;
            Set r(words_, 0);
            for (usize j = 0; j < xs.size(); ++j)
                if (j != i) reads(vs[j], r);
            for (u32 b = 0; b < names_.size(); ++b)
                if (has_bit(r, b)) edge(a, b);
        }
        for (Value x : xs)
            if (const u32 i = index(x); i != kNone) remove(live, i);
        for (Value v : vs) reads(v, live);
    }
    void walk(Value list, Set& live) {
        if (!list.is_list()) return;
        check_stack();
        for (u32 i = list.size(); i-- > 0;) {
            poll();
            line(list[i], live);
        }
    }
    void line(Value l, Set& live) {
        if (!l.is_expr()) return;
        switch (l.op()) {
            case Op::SETVAR: {
                sets(l[0], l[1], live);
                if (const u32 i = index(l[0]); i != kNone) remove(live, i);
                reads(l[1], live);
                return;
            }
            case Op::IF:
            case Op::MERGED_IF: {
                decides(l);
                Set le = live;
                walk(l[1], live);
                if (l.size() > 2) walk(l[2], le);
                unite(live, le);
                reads(l[0], live);
                return;
            }
            case Op::WHILE: {
                // (at its head: what follows it reads, its condition, an
                // iteration from there - up to the least set that holds)
                Set head = live;
                reads(l[0], head);
                for (;;) {
                    poll();
                    loops_.push_back(Loop{l[2], head, live});
                    Set body = live;
                    walk(l[1], body);
                    loops_.pop_back();
                    if (!unite(head, body)) break;
                }
                live = head;
                sets_together(l[3], live);
                return;
            }
            case Op::CONTINUE:
            case Op::BREAK: {
                const bool next = l.is(Op::CONTINUE);
                for (usize k = loops_.size(); k-- > 0;)
                    if (loops_[k].id == l[0]) {
                        live = next ? loops_[k].head : loops_[k].after;
                        break;
                    }
                if (next && l.size() > 1) sets_together(l[1], live);
                return;
            }
            default: break;
        }
        const EffectSummary& s = summary(l);
        if (s.control & C_ENDS) std::fill(live.begin(), live.end(), 0);
        if ((s.writes & S_VARS) && !s.var_writes.nil())
            for (Value x : s.var_writes.args()) {
                sets(x, Value(), live);
                if (const u32 i = index(x); i != kNone) remove(live, i);
            }
        reads(l, live);
    }

    // `if y: x = y else: x = b` is `x = y or b` (short_circuits, once the
    // trace is an ast): the variable the test reads and the one its arm
    // hands it to stay two
    void decides(Value l) {
        Value c = l[0];
        while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) c = c[0];
        const u32 y = c.is_name() ? index(c) : kNone;
        if (y == kNone) return;
        for (u32 k = 1; k < l.size(); ++k)
            if (l[k].is_list() && l[k].size() == 1 && l[k][0].is(Op::SETVAR, 2) && l[k][0][1] == c)
                if (const u32 x = index(l[k][0][0]); x != kNone) edge(x, y);
    }

    // ---- the names merged ----
    u32 root(u32 i) const {
        while (root_[i] != i) i = root_[i];
        return i;
    }
    bool merge(u32 i, u32 j) {
        if (i == j || has_bit(edges_[i], j)) return false;
        // (the lower number the name of both)
        if (names_[j].name_id() < names_[i].name_id()) std::swap(i, j);
        root_[j] = i;
        for (u32 k = 0; k < names_.size(); ++k)
            if (has_bit(edges_[j], k)) edge(i, k);
        return true;
    }
    Value rename(Value v) {
        if (v.is_name()) {
            const u32 i = index(v);
            return i == kNone ? v : names_[root(i)];
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return v;
        if (const Value* r = memo_.find(v)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : v.args()) {
            const Value n = rename(a);
            changed |= n != a;
            args.push_back(n);
        }
        // (an expression in its normal form again: a sum's terms in order)
        const Value r = !changed ? v
                        : v.is_expr() && !has(v.op(), LINE) ? alg::apply(v.op(), args.span())
                                                            : mk_like(v, args.span());
        memo_.put(v, r);
        return r;
    }
    // a loop's setvars with the names merged, but those of a name to itself
    Value sets_left(Value svs) {
        if (!svs.is_list()) return svs;
        SmallVec<Value, 8> out;
        for (Value x : svs.args()) {
            const Value y = rename(x);
            if (!(y.is(Op::SETVAR, 2) && y[0] == y[1])) out.push_back(y);
        }
        const Value r = mk_list(out.span(), ListKind(svs.node()->op));
        return r;
    }
    // the trace with the names merged, the copies of a name to itself gone
    Value rewrite(Value t) {
        if (!t.is_list()) return t;
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        for (Value l : t.args()) {
            poll();
            Value r = l;
            if (l.is(Op::IF) || l.is(Op::MERGED_IF)) {
                SmallVec<Value, 3> a{rename(l[0]), rewrite(l[1])};
                if (l.size() > 2) a.push_back(rewrite(l[2]));
                // (arms that did nothing but hand a value over)
                if (a.size() > 2 && a[1].is_list() && a[1].size() == 0 && a[2].is_list() && a[2].size() == 0 &&
                    !(l[1].size() == 0 && l[2].size() == 0) && !(summary(a[0]).control & C_FAILS)) {
                    changed = true;
                    continue;
                }
                r = mk_like(l, a.span());
            } else if (l.is(Op::WHILE, 4)) {
                r = mk(Op::WHILE, rename(l[0]), rewrite(l[1]), l[2], sets_left(l[3]));
            } else if (l.is(Op::CONTINUE, 2)) {
                r = mk(Op::CONTINUE, l[0], sets_left(l[1]));
            } else {
                r = rename(l);
                if (r.is(Op::SETVAR, 2) && r[0] == r[1]) {
                    changed = true;
                    continue;
                }
            }
            if (r != l) {
                cx().pcs.inherit(r, l);
                changed = true;
            }
            out.push_back(r);
        }
        return changed ? mk_trace(out.span()) : t;
    }

    std::vector<std::pair<Value, Value>> copies_;
    MemoSet<Value> slots_;
    Memo<Value, u32> ids_;
    std::vector<Value> names_;
    usize words_ = 0;
    std::vector<Set> edges_;
    std::vector<u32> root_;
    // the loops the walk is in: what is live at the head of each, and past it
    struct Loop {
        Value id;
        Set head, after;
    };
    std::vector<Loop> loops_;
    Memo<Value, Value> memo_;
};

// The variables of a loop that are one: they start at one value, and every way
// back to the loop's head sets them to one - by induction over the iterations
// equal at every head, in the body, and where the loop is left (a counter the
// code keeps in memory beside the copy it computes with: `_39 = _8 + 1`, `_8 =
// _8 + 1`, both from 0). Set nowhere else - by the loop's setvars and its
// CONTINUEs alone -, so that every read of either, in the loop or past it, is
// of what the loop last gave both.
class LoopTwins {
public:
    Value run(Value trace) {
        if (!lines(trace) || loops_.empty()) return trace;
        for (const Loop& w : loops_) twins(w);
        return to_.empty() ? trace : rename(trace);
    }

private:
    struct Loop {
        Value line;
        std::vector<Value> conts;  // (its CONTINUEs' setvars)
    };
    static bool named(Value x) { return x.is_name(NameKind::TMP) || x.is_name(NameKind::LOOP); }
    // the loops of t two variables of which start alike, with their CONTINUEs;
    // the names other lines set; false where the loops are jumps
    bool lines(Value t) {
        if (!t.is_list()) return true;
        check_stack();
        for (Value l : t.args()) {
            poll();
            if (!l.is_expr()) continue;
            if (l.is(Op::LABEL) || l.is(Op::GOTO) || l.is(Op::LOOP_PATH) || l.is(Op::ASM)) return false;
            if (l.is(Op::IF) || l.is(Op::MERGED_IF)) {
                for (u32 k = 1; k < l.size(); ++k)
                    if (!lines(l[k])) return false;
            } else if (l.is(Op::WHILE, 4)) {
                count(l[3]);
                if (start_alike(l[3])) loops_.push_back(Loop{l, {}});
                if (!lines(l[1])) return false;
            } else if (l.is(Op::CONTINUE, 2)) {
                count(l[1]);
                for (Loop& w : loops_)
                    if (w.line[2] == l[0]) w.conts.push_back(l[1]);
            } else {
                const EffectSummary& s = summary(l);
                if (!(s.writes & S_VARS)) continue;
                if (s.var_writes.nil() || (s.writes_any & S_VARS)) return false;
                for (Value n : s.var_writes.args()) others_.add(n);
            }
        }
        return true;
    }
    // (the lists that set a name: a loop's own are counted against them)
    void count(Value svs) {
        if (!svs.is_list()) return;
        for (Value x : svs.args())
            if (x.is(Op::SETVAR, 2)) ++times_[x[0]];
    }
    static bool start_alike(Value svs) {
        if (!svs.is_list()) return false;
        for (u32 i = 0; i < svs.size(); ++i)
            for (u32 j = 0; j < i; ++j) {
                const Value a = svs[i], b = svs[j];
                if (a.is(Op::SETVAR, 2) && b.is(Op::SETVAR, 2) && a[1] == b[1] && named(a[0]) && named(b[0])) return true;
            }
        return false;
    }
    static Value set_to(Value svs, Value x) {
        for (Value y : svs.args())
            if (y.is(Op::SETVAR, 2) && y[0] == x) return y[1];
        return x;
    }
    // the loop's variables that are one, each its class's first (to_): those
    // that start alike, split where a CONTINUE sets two of a class apart -
    // each read as its class's first there -, until none does
    void twins(const Loop& w) {
        std::vector<Value> names, starts;
        const Value svs = w.line[3];
        // (the code's own names - idx, s - before those of the passes)
        for (const NameKind kind : {NameKind::LOOP, NameKind::TMP})
            for (Value x : svs.args()) {
                if (!x.is(Op::SETVAR, 2) || !x[0].is_name(kind) || others_.contains(x[0]) || to_of(x[0]) != x[0]) continue;
                u32 own = 1;
                for (Value c : w.conts) {
                    if (!c.is_list()) return;
                    for (Value y : c.args()) own += y.is(Op::SETVAR, 2) && y[0] == x[0];
                }
                if (own != times_[x[0]]) continue;
                names.push_back(x[0]);
                starts.push_back(x[1]);
            }
        const usize n = names.size();
        std::vector<usize> cls(n);
        for (usize i = 0; i < n; ++i) {
            cls[i] = i;
            for (usize j = 0; j < i && cls[i] == i; ++j)
                if (starts[j] == starts[i]) cls[i] = cls[j];
        }
        for (bool split = true; split;) {
            split = false;
            SmallVec<Value, 8> from, to;
            for (usize i = 0; i < n; ++i)
                if (cls[i] != i) {
                    from.push_back(names[i]);
                    to.push_back(names[cls[i]]);
                }
            if (from.empty()) return;
            for (Value c : w.conts) {
                std::vector<Value> next(n);
                for (usize i = 0; i < n; ++i) next[i] = substitute(set_to(c, names[i]), from.span(), to.span());
                std::vector<usize> finer(n);
                for (usize i = 0; i < n; ++i) {
                    finer[i] = i;
                    for (usize j = 0; j < i && finer[i] == i; ++j)
                        if (cls[j] == cls[i] && next[j] == next[i]) finer[i] = finer[j];
                }
                if (finer != cls) {
                    cls = std::move(finer);
                    split = true;
                    break;
                }
            }
        }
        for (usize i = 0; i < n; ++i)
            if (cls[i] != i) to_.push_back({names[i], names[cls[i]]});
    }
    Value to_of(Value x) const {
        for (const auto& [a, b] : to_)
            if (a == x) return b;
        return x;
    }
    // the trace with each name read as its class's first, the others' SETVARs
    // gone from the lists that set the loop's variables
    Value rename(Value v) {
        if (v.is_name()) return to_of(v);
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return v;
        if (const Value* r = memo_.find(v)) return *r;
        check_stack();
        SmallVec<Value, 16> args;
        bool changed = false;
        for (Value a : v.args()) {
            if (a.is(Op::SETVAR, 2) && to_of(a[0]) != a[0]) {
                changed = true;
                continue;
            }
            const Value n = rename(a);
            changed |= n != a;
            args.push_back(n);
        }
        // (an expression in its normal form again: a sum's terms in order)
        const Value r = !changed                                ? v
                        : v.is_list()                           ? mk_list(args.span(), ListKind(v.node()->op))
                        : v.is_expr() && !has(v.op(), LINE)     ? alg::apply(v.op(), args.span())
                                                                : mk_like(v, args.span());
        if (r != v && v.is_expr() && has(v.op(), LINE)) cx().pcs.inherit(r, v);
        memo_.put(v, r);
        return r;
    }

    std::vector<Loop> loops_;
    MemoSet<Value> others_;
    Memo<Value, u32> times_;
    std::vector<std::pair<Value, Value>> to_;
    Memo<Value, Value> memo_;
};

// The assignments both arms of an if end with, once after it. Where paths meet
// each arm sets the join's variable; once the word each has there is known the
// two may be one, `_25 = return_data.size + 384` at the end of either arm: a
// line written twice - and a variable set at two places is no value to the
// passes that read it (a write at `mem[_64]`, a read at the sum both arms set
// `_64` to: one place).
//
// Exact: every path that gets to the end of an arm runs its last lines, then
// what follows the if. Assignments change nothing but their variables: one of
// them moves past another where neither reads the other's variable nor sets
// it, so those that both arms have can all be last, in one order. (raw: those
// that read memory too - at the end only, until then the state of either arm
// may know what they read.)
//
// One whose value the checks right before the if read - `if not n: revert`,
// then `_10 = a / n` at the end of both arms: the code computed it there - goes
// before the if: exact where the condition and the arms read nothing it sets
// and change nothing it reads (a path that ends in an arm reads no variable
// after it).
class SharedEnds {
public:
    explicit SharedEnds(bool raw) : raw_(raw) {}

    // checked_on_the_way, of the arm that ends so - or v computes a product, and
    // some product is checked there: the same one in other words, a field of the
    // storage in the check and the variable that holds it in v
    static bool checked_product(Value arm, Value v) {
        const End e = end_of(arm);
        if (checked_on_the_way(e, v)) return true;
        return !products_checked(e).empty() && computes_product(v);
    }

    Value trace(Value t) const {
        if (!t.is_list()) return t;
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        for (Value l : t.args()) {
            poll();
            const Value r = lists(l);
            changed |= r != l;
            if (share(r, l, out))
                changed = true;
            else
                out.push_back(r);
        }
        return changed ? mk_trace(out.span()) : t;
    }

private:
    using Lines = SmallVec<u32, 16>;
    static constexpr u32 kMost = 16;  // (the last assignments of an arm looked at)

    // (the lists in the line l first)
    Value lists(Value l) const {
        if (!l.is_expr() || !has(l.op(), LINE)) return l;
        SmallVec<Value, 4> args;
        bool changed = false;
        for (Value a : l.args()) {
            const Value x = a.is_list() ? trace(a) : a;
            changed |= x != a;
            args.push_back(x);
        }
        if (!changed) return l;
        const Value r = mk_like(l, args.span());
        cx().pcs.inherit(r, l);
        return r;
    }
    // An arm's end: its last lines, or - where its last line is an if one
    // branch of which ends, a check - those of the branch that goes on, and so
    // on: every path past the arm ran them last. lists: the arm, then the lists
    // on the way; branch: the one taken at the last line of each.
    struct End {
        SmallVec<Value, 8> lists;
        SmallVec<u32, 8> branch;
        Value last() const { return lists.back(); }
    };
    static End end_of(Value arm) {
        End e;
        e.lists.push_back(arm);
        while (e.last().size() > 0) {
            const Value l = e.last()[e.last().size() - 1];
            if (!l.is(Op::IF, 3) || !l[1].is_list() || !l[2].is_list() || ends(l[1]) == ends(l[2])) break;
            e.branch.push_back(ends(l[1]) ? 2 : 1);
            e.lists.push_back(l[e.branch.back()]);
        }
        return e;
    }
    // the arm of e without the lines taken of its last list
    static Value without(const End& e, const Lines& taken) {
        Value r = without(e.last(), taken);
        for (usize k = e.branch.size(); k > 0; --k) {
            const Value list = e.lists[k - 1], l = list[list.size() - 1];
            const Value c = mk(Op::IF, l[0], e.branch[k - 1] == 1 ? r : l[1], e.branch[k - 1] == 2 ? r : l[2]);
            cx().pcs.inherit(c, l);
            SmallVec<Value, 32> out(std::span<const Value>(list.args().data(), list.size() - 1));
            out.push_back(c);
            r = mk_trace(out.span());
        }
        return r;
    }
    // the first of the assignments t ends with
    static u32 first_of_end(Value t) {
        u32 k = t.size();
        while (k > 0 && t.size() - k < kMost && t[k - 1].is(Op::SETVAR, 2)) --k;
        return k;
    }
    static bool holds(const Lines& v, u32 i) {
        for (u32 x : v)
            if (x == i) return true;
        return false;
    }
    static bool reads(Value line, Value name) {
        const EffectSummary& s = summary(line);
        if (s.reads_any & S_VARS) return true;
        if (s.var_reads.nil()) return false;
        for (Value n : s.var_reads.args())
            if (n == name) return true;
        return false;
    }
    // two assignments that may run in either order
    static bool commute(Value x, Value y) { return x[0] != y[0] && !reads(x, y[0]) && !reads(y, x[0]); }
    // the line i of the end of t moves past those after it that stay
    static bool moves(Value t, u32 i, const Lines& taken) {
        for (u32 k = i + 1; k < t.size(); ++k)
            if (!holds(taken, k) && !commute(t[i], t[k])) return false;
        return true;
    }
    // the assignment s may run before the if of cond and those arms, which are
    // without it
    static bool runs_before(Value s, Value cond, Value a, Value b) {
        const EffectSummary& v = summary(s[1]);
        if ((v.reads & (S_GAS | S_MSIZE)) || (v.control & C_FAILS) || (run_flags().msize && (v.reads & S_MEM))) return false;
        if (reads(cond, s[0])) return false;
        for (Value arm : {a, b})
            if (reads(arm, s[0]) || affects(arm, s[0]) || affects(arm, s[1])) return false;
        return true;
    }
    static void terms(Value e, MemoSet<Value>& out) {
        if (e.is_int() || !out.add(e) || !e.is_expr()) return;
        check_stack();
        for (Value a : e.args()) terms(a, out);
    }
    // an operation of e whose operands are all among `of`, a check's terms
    static bool operation_of(Value e, const MemoSet<Value>& of, MemoSet<Value>& seen) {
        if (!e.is_expr() || !seen.add(e)) return false;
        check_stack();
        if (e.is(Op::DIV) || e.is(Op::MOD) || e.is(Op::SDIV) || e.is(Op::SMOD) || e.is(Op::ADD) || e.is(Op::MUL)) {
            bool all = true, any = false;
            for (Value a : e.args()) {
                if (a.is(Op::MUL, 2) && a[0] == Value::small(-1)) a = a[1];
                if (a.is_int()) continue;
                any = true;
                all = all && of.contains(a);
            }
            if (any && all) return true;
        }
        for (Value a : e.args())
            if (operation_of(a, of, seen)) return true;
        return false;
    }
    // the checks that out ends with read what an operation of e does
    static bool checked_by(std::span<const Value> out, Value e) {
        for (usize k = out.size(); k > 0 && out.size() - k < 4; --k) {
            const Value c = out[k - 1];
            if (!c.is(Op::IF, 3) || !c[1].is_list() || !c[2].is_list() || ends(c[1]) == ends(c[2])) break;
            const Value fails = ends(c[1]) ? c[1] : c[2];
            if (fails.size() != 1 || !(fails[0].is(Op::REVERT) || fails[0].is(Op::INVALID))) break;
            MemoSet<Value> of, seen;
            terms(c[0], of);
            if (operation_of(e, of, seen)) return true;
        }
        return false;
    }
    // e is a product, or the sum that one is once written out: `_1 * n + 80000 *
    // _1` (a multiple of -1 is a difference)
    static bool product(Value e) {
        const auto scaled = [](Value t) { return t.is(Op::MUL) && !(t.size() == 2 && t[0] == Value::small(-1)); };
        if (scaled(e)) return true;
        if (!e.is(Op::ADD)) return false;
        bool all = true;
        for (Value t : e.args()) {
            if (t.is(Op::MUL) && std::ranges::count_if(t.args(), [](Value a) { return !a.is_int(); }) >= 2) return true;
            all = all && scaled(t);
        }
        return all;
    }
    static bool computes_product(Value v) {
        if (!v.is_expr()) return false;
        check_stack();
        return product(v) || std::ranges::any_of(v.args(), computes_product);
    }
    // the products that a condition divides (`y != x * y / x`: whether x * y
    // wrapped)
    static void divided(Value c, MemoSet<Value>& seen, SmallVec<Value, 4>& out) {
        if (!c.is_expr() || !seen.add(c)) return;
        check_stack();
        if (c.is(Op::DIV, 2) && product(c[0]) && std::find(out.begin(), out.end(), c[0]) == out.end()) out.push_back(c[0]);
        for (Value a : c.args()) divided(a, seen, out);
    }
    static SmallVec<Value, 4> products_checked(const End& e) {
        MemoSet<Value> seen;
        SmallVec<Value, 4> of;
        for (usize k = 0; k < e.branch.size(); ++k) divided(e.lists[k][e.lists[k].size() - 1][0], seen, of);
        return of;
    }
    static bool holds_one(Value e, const SmallVec<Value, 4>& of) {
        if (std::find(of.begin(), of.end(), e) != of.end()) return true;
        if (!e.is_expr()) return false;
        check_stack();
        for (Value a : e.args())
            if (holds_one(a, of)) return true;
        return false;
    }
    // v reads a product that a check on the way to the arm's end tests: the two
    // are one operation, `x = SafeMath.mul(a, b) / c`, as long as they are in one
    // arm - the check alone, each arm's, and the bare product after the if else
    static bool checked_on_the_way(const End& e, Value v) {
        const SmallVec<Value, 4> of = products_checked(e);
        return !of.empty() && holds_one(v, of);
    }
    // x (l with its lists rewritten): an if whose arms end with assignments
    // that are the same, put in out without them, then they
    bool share(Value x, Value l, SmallVec<Value, 32>& out) const {
        if (!x.is(Op::IF, 3) || !x[1].is_list() || !x[2].is_list()) return false;
        const End ea = end_of(x[1]), eb = end_of(x[2]);
        const Value a = ea.last(), b = eb.last();
        const u32 a0 = first_of_end(a), b0 = first_of_end(b);
        Lines ta, tb;  // (the lines taken off, last of a first)
        for (u32 i = a.size(); i > a0; --i) {
            const Value s = a[i - 1];
            if ((!raw_ && s[1].has_flags(F_MEM)) || checked_on_the_way(ea, s[1]) || checked_on_the_way(eb, s[1])) continue;
            for (u32 j = b.size(); j > b0; --j) {
                if (b[j - 1] != s || holds(tb, j - 1)) continue;
                bool ok = moves(a, i - 1, ta) && moves(b, j - 1, tb);
                // (those taken already are after it in a: in b's order too,
                // or either order is the same)
                for (u32 k : tb) ok = ok && (k > j - 1 || commute(b[k], s));
                if (ok) {
                    ta.push_back(i - 1);
                    tb.push_back(j - 1);
                }
                break;
            }
        }
        if (ta.empty()) return false;
        const Value ra = without(ea, ta), rb = without(eb, tb);
        if (ra.size() == 0 && rb.size() == 0 && (summary(x[0]).control & C_FAILS)) return false;
        SmallVec<Value, 16> after;
        const std::span<const Value> checks(out.data(), out.size());
        SmallVec<Value, 16> first;
        for (u32 k = u32(ta.size()); k > 0; --k) {
            const Value s = a[ta[k - 1]];
            bool early = checked_by(checks, s[1]) && runs_before(s, x[0], ra, rb);
            for (Value y : after) early = early && commute(y, s);
            (early ? first : after).push_back(s);
        }
        for (Value s : first) out.push_back(s);
        if (ra.size() > 0 || rb.size() > 0) {
            const Value r = mk(Op::IF, x[0], ra, rb);
            cx().pcs.inherit(r, l);
            out.push_back(r);
        }
        for (Value s : after) out.push_back(s);
        return true;
    }
    static Value without(Value t, const Lines& taken) {
        SmallVec<Value, 32> out;
        for (u32 k = 0; k < t.size(); ++k)
            if (!holds(taken, k)) out.push_back(t[k]);
        return mk_trace(out.span());
    }

    bool raw_;
};

}  // namespace

Value share_ends(Value trace, bool raw) {
    if (!trace.is_list() || !trace.has_flags(F_VAR)) return trace;
    return SharedEnds(raw).trace(trace);
}

bool checked_product(Value arm, Value v) { return arm.is_list() && SharedEnds::checked_product(arm, v); }

Value merge_loop_twins(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_LOOPCTL)) return trace;
    return LoopTwins().run(trace);
}

Value coalesce_names(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_VAR)) return trace;
    return Coalesce().run(trace);
}

}  // namespace pan::simplify
