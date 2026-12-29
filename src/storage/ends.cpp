// The two ends of the ranges of slots (ends.hpp).
#include "storage/ends.hpp"

#include "algebra/construct.hpp"
#include "algebra/linear.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

// the one hash the sum x is an offset of; NIL: none, or several
Value hash_in(Value x) {
    Value h;
    for (const alg::LinTerm& t : alg::linear(x).terms)
        if (t.term.is(Op::SHA3)) {
            if (!h.nil() || t.coeff != small(1)) return Value();
            h = t.term;
        }
    return h;
}

// the end of the n slots from `first` on: n = max(first, end) - first, the
// same expression; NIL: another count
Value end_of(Value first, Value n) {
    auto end_in = [&](Value m) {
        if (!m.is(Op::MAX, 2)) return Value();
        for (usize i = 0; i < 2; ++i)
            if (m[i] == first && slots_between(first, m[1 - i]) == n) return m[1 - i];
        // (r12) The hash spelled another way in the count - `sha3(_77 + 3)`, _77 the
        // hash of a key, where the slot has the key -: both ends are offsets of that
        // one, the first's its offset in the slot. The end is as far from the slot.
        // (Whatever the two hashes are: a hash and an offset don't pass 2^256, the
        // elements of an array have slots one after the other.)
        const Value h = hash_in(first);
        for (usize i = 0; i < 2 && !h.nil(); ++i) {
            const Value from = m[i], to = m[1 - i], g = hash_in(from);
            if (g.nil() || g != hash_in(to) || alg::sub(from, g) != alg::sub(first, h) || slots_between(from, to) != n) continue;
            return alg::add(first, alg::sub(to, from));
        }
        return Value();
    };
    if (!n.is(Op::ADD)) return end_in(n);
    for (Value t : n.args())
        if (const Value e = end_in(t); !e.nil()) return e;
    return Value();
}

Value walk(Value v, Memo<Value, Value>& done) {
    check_stack();
    if (!(v.is_list() || (v.is_expr() && info(v.op()).sort == Sort::Line)) || !v.has_flags(F_WRITES) || v.is(Op::ASM)) return v;
    if (const Value* m = done.find(v)) return *m;
    poll();
    Value r = v;
    if (v.is(Op::STORE_RANGE, 3)) {
        if (const Value e = end_of(v[0], v[1]); !e.nil()) r = mk(Op::STORE_RANGE, v[0], mk(Op::SLOTS_TO, v[0], e), v[2]);
    } else {
        SmallVec<Value, 16> ops;
        bool changed = false;
        for (Value c : v.args()) {
            const Value n = walk(c, done);
            changed |= n != c;
            ops.push_back(n);
        }
        if (changed) r = v.is_trace() ? mk_trace(ops.span()) : v.is_list() ? mk_list(ops.span()) : mk_like(v, ops.span());
    }
    if (r != v && v.is_expr()) cx().pcs.inherit(r, v);
    done.put(v, r);
    return r;
}

}  // namespace

Value slots_between(Value first, Value end) {
    return alg::add(alg::mul(small(-1), first), alg::max({first, end}));
}

Value name_ends(Value trace) {
    Memo<Value, Value> done;
    return walk(trace, done);
}

}  // namespace pan::storage::detail
