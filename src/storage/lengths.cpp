// The decoded lengths of bytes (lengths.hpp).
#include "storage/lengths.hpp"

#include "core/context.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

// the slot e reads `size` bits of from the bit `off` on; NIL: another read
Value read_of(Value e, i64 size, i64 off) {
    return e.is(Op::STORAGE, 3) && is_small(e[0], size) && is_small(e[1], off) && !e[2].is(Op::LENGTH) ? e[2] : Value();
}

// the line `v = LENGTH(slot)` an if is; NIL: not one
Value length_line(Value l) {
    if (!l.is(Op::IF, 3)) return Value();
    // (the arm of a long one first)
    Value cond = l[0], odd = l[1], even = l[2];
    for (bool more = true; more;) {
        more = false;
        if (cond.is(Op::BOOL, 1)) {
            cond = cond[0];
            more = true;
        } else if (cond.is(Op::ISZERO, 1)) {
            cond = cond[0];
            std::swap(odd, even);
            more = true;
        }
    }
    const Value slot = read_of(cond, 1, 0);
    if (slot.nil()) return Value();
    for (Value arm : {odd, even})
        if (!arm.is_trace() || arm.size() != 1 || !arm[0].is(Op::SETVAR, 2)) return Value();
    if (odd[0][0] != even[0][0] || read_of(odd[0][1], 255, 1) != slot || read_of(even[0][1], 7, 1) != slot) return Value();
    const Value key = slot.is_int() ? mk(Op::LOC, slot) : slot;
    return mk(Op::SETVAR, odd[0][0], mk(Op::STORAGE, small(256), small(0), mk(Op::LENGTH, key)));
}

Value walk(Value v, Memo<Value, Value>& done) {
    check_stack();
    if (!(v.is_list() || (v.is_expr() && info(v.op()).sort == Sort::Line)) || !v.has_flags(F_STORAGE) || v.is(Op::ASM)) return v;
    if (const Value* m = done.find(v)) return *m;
    poll();
    Value r = length_line(v);
    if (r.nil()) {
        SmallVec<Value, 16> ops;
        bool changed = false;
        for (Value c : v.args()) {
            const Value n = walk(c, done);
            changed |= n != c;
            ops.push_back(n);
        }
        r = !changed ? v : v.is_trace() ? mk_trace(ops.span()) : v.is_list() ? mk_list(ops.span()) : mk_like(v, ops.span());
    }
    if (r != v && v.is_expr()) cx().pcs.inherit(r, v);
    done.put(v, r);
    return r;
}

}  // namespace

Value join_lengths(Value trace) {
    Memo<Value, Value> done;
    return walk(trace, done);
}

}  // namespace pan::storage::detail
