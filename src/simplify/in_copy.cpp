// (r12) What memory holds inside a copy at a place its words say: see
// in_copy.hpp.
#include "simplify/in_copy.hpp"

#include <algorithm>
#include <optional>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/entail.hpp"
#include "algebra/eval.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

namespace {

constexpr u32 kMaxTried = 8;  // (the copies looked at for one read)

// each word the difference l is made of is one of the sums a and b are
bool words_of(const alg::Linear& l, Value a, Value b) {
    const auto has = [](Value x, Value t) {
        for (const alg::LinTerm& w : alg::linear(x).terms)
            if (w.term == t) return true;
        return false;
    };
    for (const alg::LinTerm& t : l.terms)
        if (!has(a, t.term) && !has(b, t.term)) return false;
    return true;
}

// the bytes of range within a row of q (its stride: rows.hpp), the row one of
// them by the facts: those of the function of the index it is
Value row_bytes(const mem::MemState::Piece& q, Value range, const alg::Facts& facts) {
    const alg::Linear l = alg::linear(alg::sub(range[0], q.range[0]));
    if (!l.constant.is_small() || l.constant.small_val() < 0 || !range[1].is_small()) return Value();
    const i64 r = l.constant.small_val() % q.stride, n = range[1].small_val();
    if (n <= 0 || r + n > q.value[0].small_val()) return Value();
    SmallVec<Value, 8> index;
    index.push_back(Value::small(l.constant.small_val() / q.stride));
    for (const alg::LinTerm& t : l.terms) {
        if (!t.coeff.is_small() || t.coeff.small_val() <= 0) return Value();
        index.push_back(mem::in_rows(t.coeff.small_val(), t.term, q.stride));
        if (index.back().nil()) return Value();
    }
    // (its row ends within them; each word of the index one of the sums compared)
    const Value most = alg::add(q.range[0], q.range[1]);
    if (!words_of(l, range[0], most) || !alg::follows_le(alg::add(range[0], Value::small(q.stride - r)), most, q.range[0], facts))
        return Value();
    const Value from[] = {mem::row_index()}, to[] = {alg::add(index.span())};
    const std::optional<Value> v = mem::slice(simplify_exp(substitute(q.value, from, to)), Value::small(r), Value::small(r + n));
    return v && !v->has_flags(F_MEM) ? *v : Value();
}

// the bytes [at, at + n) of the words of the slots from `slot` on, within one
// of them: at 32 * i + k the slot i of them, its bytes from k on; NIL when at
// isn't a number of words and a few bytes
Value slot_bytes(Value slot, const alg::Linear& at, Value n) {
    const i64 k = at.constant.small_val() % 32;
    if (!n.is_small() || n.small_val() <= 0 || k + n.small_val() > 32) return Value();
    SmallVec<Value, 8> index;
    index.push_back(slot);
    index.push_back(Value::small(at.constant.small_val() / 32));
    for (const alg::LinTerm& t : at.terms) {
        index.push_back(mem::in_rows(t.coeff.small_val(), t.term, 32));
        if (index.back().nil()) return Value();
    }
    const Value word = mk(Op::STORAGE, Value::small(256), Value::small(0), alg::add(index.span()));
    const std::optional<Value> v = mem::slice(mem::sized(32, word), Value::small(k), Value::small(k + n.small_val()));
    return v ? *v : Value();
}

}  // namespace

Value in_copy(Value range, const mem::MemState& st, const std::function<alg::Facts()>& facts,
              const std::function<bool(Value)>& open) {
    if (!range.is(Op::RANGE, 2) || range.has_flags(F_MSIZE) || range[1].has_flags(F_MEM)) return Value();
    std::optional<alg::Facts> all;
    u32 tried = 0;
    for (const auto pieces : {st.placed(), st.pieces()})
        for (const auto& q : pieces) {
            if (q.stride) {
                if (++tried > kMaxTried) return Value();
                if (!all) all = facts();
                if (const Value v = row_bytes(q, range, *all); !v.nil()) return v;
                continue;
            }
            const bool slots = q.value.is(Op::STORAGE_RANGE, 2), returned = q.value.is(Op::RETURNDATA_BYTES, 3);
            if (!(returned || ((slots || q.value.is(Op::CALLDATA_BYTES, 2)) && !range[0].is_int())) || q.range[1].is_int()) continue;
            const Value at = alg::sub(range[0], q.range[0]);
            const alg::Linear l = alg::linear(at);
            bool inside = l.constant.is_small() && l.constant.small_val() >= 0;
            for (const alg::LinTerm& t : l.terms) inside = inside && t.coeff.is_small() && t.coeff.small_val() > 0;
            if (!inside) continue;
            if (++tried > kMaxTried) return Value();
            if (!all) all = facts();
            // (with every word of the place below 2^64: p + o + k is that sum,
            // at p or past it; and the bytes from there to their end, a sum of
            // words too, no fewer than none - `mem[p + o len n - o]`, o a word
            // nothing bounds, starts below p for some o)
            const Value last = alg::add(range[0], range[1]), most = alg::add(q.range[0], q.range[1]);
            if (!words_of(l, range[0], most) || !alg::follows_le(last, most, q.range[0], *all) ||
                !(range[1].is_int() || alg::follows_le(range[0], last, q.range[0], *all)))
                continue;
            if (slots) {
                if (const Value v = slot_bytes(q.value[0], l, range[1]); !v.nil()) return v;
                continue;
            }
            const Value end = alg::add(at, range[1]);
            alg::Facts with = all->with_cond(mk(Op::LE, end, q.range[1]));
            // (each word of those sums is below 2^64: also one a caller gives,
            // by the test that bounds it)
            for (const alg::LinTerm& t : l.terms)
                if (alg::unchecked(t.term)) with = with.with_cond(mk(Op::LT, t.term, EvmInt::pow2(64).value()));
            const std::optional<Value> v = mem::slice(q.value, at, end, &with);
            if (v && !v->has_flags(F_MEM) && !open(*v)) return *v;
        }
    return Value();
}

void small_by(Value cond, const std::function<void(Value)>& f) {
    static const EvmInt top = EvmInt::pow2(64);
    if (!cond.is_expr()) return;
    for (const bool holds : {true, false})
        for (const alg::CondBound& b : alg::cond_bounds(holds ? cond : alg::iszero(cond)))
            if (b.range().hi < top) f(b.x);
}

std::vector<u64> bounded_names(Value trace) {
    std::vector<u64> out;
    MemoSet<Value> seen;
    const auto walk = [&](const auto& self, Value v) -> void {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
        check_stack();
        if ((v.is(Op::IF, 3) || v.is(Op::MERGED_IF, 3)) && v[0].has_flags(F_VAR))
            small_by(v[0], [&](Value x) {
                if (x.is_name()) out.push_back(x.raw());
            });
        for (Value a : v.args()) self(self, a);
    };
    walk(walk, trace);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace pan::simplify
