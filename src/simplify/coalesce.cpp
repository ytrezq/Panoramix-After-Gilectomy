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
                    loops_.push_back({l[2], head});
                    Set body = live;
                    walk(l[1], body);
                    loops_.pop_back();
                    if (!unite(head, body)) break;
                }
                live = head;
                sets_together(l[3], live);
                return;
            }
            case Op::CONTINUE: {
                for (usize k = loops_.size(); k-- > 0;)
                    if (loops_[k].first == l[0]) {
                        live = loops_[k].second;
                        break;
                    }
                if (l.size() > 1) sets_together(l[1], live);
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
    std::vector<std::pair<Value, Set>> loops_;
    Memo<Value, Value> memo_;
};

}  // namespace

Value coalesce_names(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_VAR)) return trace;
    return Coalesce().run(trace);
}

}  // namespace pan::simplify
