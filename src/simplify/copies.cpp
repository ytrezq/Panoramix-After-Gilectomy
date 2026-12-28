// (r12) Reads of memory in a copy whose length is no number (internal.hpp).
//
// `mem[p len n] = call.data[s len n]`, n a word of the calldata: the memory
// pass knows the bytes of such a copy (MemState's pieces), and a read is some
// of them only where it is inside it - which the floors alone don't say. The
// tests of the path do: the decoder's own check of the length, an index
// checked below it, a string that isn't empty.
#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "mem/memory.hpp"
#include "simplify/internal.hpp"

namespace pan::simplify {

namespace {

constexpr u32 kMaxTried = 8;  // (the copies asked, per read)

bool is_int(Value v, i64 x) { return v.is_small() && v.small_val() == x; }

Value ones() { return alg::bnot(Value::small(0)); }

// ~(-1 >> 8 * k): a word's first k bytes (k at most 32) kept
Value top_mask(Value k) { return alg::bnot(alg::shr(alg::bits(k), ones())); }

// k where m is that mask, k at most 32 by the facts
std::optional<Value> top_count(Value m, const alg::Facts* facts) {
    if (!m.is(Op::NOT, 1) || !m[0].is(Op::SHR, 2) || m[0][1] != ones()) return std::nullopt;
    const alg::ToBytes k = alg::to_bytes(m[0][0]);
    if (!k.rem || *k.rem != 0 || alg::le(k.bytes, Value::small(32), alg::Top::Word, facts) != Tri::True) return std::nullopt;
    return k.bytes;
}

// p is a constant number of bytes past the start of a copy of calldata of a
// length that is no number (what top_bytes may read a word's end of)
bool in_copy(Value p, const mem::MemState& st) {
    for (const auto& q : st.pieces())
        if (q.value.is(Op::CALLDATA_BYTES, 2) && !q.range[1].is_int())
            if (const Value d = alg::sub(p, q.range[0]); d.is_small() && d.small_val() >= 0) return true;
    return false;
}

// The word whose first n bytes (n at most 32) are memory's at p, its others
// 0, where these are bytes copied from calldata, or (padded: these alone)
// such bytes then zeroes; NIL otherwise.
//
// The last word of a string's bytes, or its only one, as the code keeps it in
// storage: the bytes of the copy as far as its end, then the zeroes written
// past it (`mem[p + n] = 0`) - or whatever is there, masked away. No word of
// the calldata is that word, its next bytes being something else: the first
// j bytes of one are, `~(-1 >> 8 * j) & cd[s]`, j those of the copy, s where
// they were copied from (the calldata reads as zeroes past its end, in the
// word as in the copy: the same bytes whatever its size).
//
//   name[n / 32] = ~(-1 >> 8 * (n % 32)) & mem[p + floor32(n)]
//                = ~(-1 >> 8 * (n % 32)) & cd[s + floor32(n)]
//   name = 2 * n | 256 * mem[p len 31]      (n < 32, tested before)
//        = 2 * n | ~(-1 >> 8 * n) & cd[s]
//
// Exact: what the bytes are is read from the pieces (MemState::read) with
// what holds at this line - that j, their number, is at most n among it.
Value top_bytes(Value p, Value n, const mem::MemState& st, const ReadFacts& facts, bool padded) {
    const Value range = mem::make_range(p, n);
    std::optional<Value> got = st.read(range);
    if (!got || got->has_flags(F_MEM)) {
        const alg::Facts all = facts(range);
        got = st.read(range, nullptr, &all);
    }
    if (!got) return Value();
    Value v = *got;
    if (v.is(Op::DATA, 2) && v[1].is(Op::SIZED, 2) && is_int(v[1][1], 0))
        v = v[0];
    else if (padded)
        return Value();
    if (!v.is(Op::CALLDATA_BYTES, 2)) return Value();
    return alg::band(top_mask(v[1]), mk(Op::CALLDATALOAD, v[0]));
}

}  // namespace

Value copied_word_end(Value range, const mem::MemState& st, const ReadFacts& facts) {
    if (!range.is(Op::RANGE, 2) || !range[1].is_small() || !in_copy(range[0], st)) return Value();
    const i64 n = range[1].small_val();
    if (n <= 0 || n > 32) return Value();
    const Value w = top_bytes(range[0], range[1], st, facts, true);
    return w.nil() ? w : alg::shr(Value::small(8 * (32 - n)), w);
}

Value copied_top_bytes(Value e, const mem::MemState& st, const ReadFacts& facts) {
    auto read_of = [](Value x) { return x.is(Op::MEM, 1) && x[0].is(Op::RANGE, 2) && x[0][1].is_small(); };
    if (e.is(Op::MUL, 2)) {
        // 2^(8 * (32 - n)) * the n bytes at p
        if (!e[0].is_int() || !read_of(e[1])) return Value();
        const Value p = e[1][0][0], n = e[1][0][1];
        if (n.small_val() <= 0 || n.small_val() >= 32 || !in_copy(p, st)) return Value();
        const auto s = alg::to_exp2(e[0]);
        return s && *s == u32(8 * (32 - n.small_val())) ? top_bytes(p, n, st, facts, true) : Value();
    }
    if (e.is(Op::MASK_SHL, 4)) {
        // the first n bytes of the word at p, in their place
        if (!e[0].is_small() || !e[1].is_small() || !is_int(e[2], 0) || !read_of(e[3]) || !is_int(e[3][0][1], 32)) return Value();
        const i64 n = e[0].small_val() / 8;
        if (n <= 0 || n >= 32 || e[0].small_val() % 8 || e[1].small_val() != 256 - 8 * n || !in_copy(e[3][0][0], st)) return Value();
        return top_bytes(e[3][0][0], Value::small(n), st, facts, true);
    }
    if (!e.is(Op::AND)) return Value();
    for (Value m : e.args()) {
        if (!m.is(Op::NOT, 1)) continue;
        const std::optional<Value> k = top_count(m, st.facts());
        if (!k) continue;
        for (u32 j = 0; j < e.size(); ++j) {
            if (!read_of(e[j]) || !is_int(e[j][0][1], 32)) continue;
            const Value w = top_bytes(e[j][0][0], *k, st, facts, false);
            if (w.nil()) continue;
            SmallVec<Value, 8> args(e.args());
            args[j] = w;
            return alg::band(args.span());
        }
    }
    return Value();
}

namespace {

// a is some of the bits of b, each in its place: `floor32(n)` of n
bool some_bits(Value a, Value b) {
    if (!a.is(Op::MASK_SHL, 4) || !is_int(a[2], 0)) return false;
    if (a[3] == b) return true;
    if (!b.is(Op::MASK_SHL, 4) || !is_int(b[2], 0) || a[3] != b[3]) return false;
    for (Value k : {a[0], a[1], b[0], b[1]})
        if (!k.is_small()) return false;
    return a[1].small_val() >= b[1].small_val() && a[0].small_val() + a[1].small_val() <= b[0].small_val() + b[1].small_val();
}

// The n bytes from d on are inside the len of a copy that was made (len is
// below 2^64), by the facts:
// - d <= len and d + n <= len as words, n a number or at most 2^255 (a length
//   the read was made with: below 2^64): d is below 2^64, and d + n their sum;
// - an element of an array of elements of k bytes: len = k * y, d = k * x + c
//   with c + n <= k, where x < y - `mem[32 * i + p]`, i below the array's
//   length: k * x + c + n <= k * (x + 1) <= k * y, no product of them past a
//   word's end where k * y isn't (y bounded, by the check of the length - or
//   k a power of two that the word len is a multiple of, `32 * uint8(n)`, one
//   mask of n: y is len / k).
bool inside(Value d, Value n, Value len, const alg::Facts& all) {
    auto le = [&](Value a, Value b) {
        return some_bits(a, b) || alg::le(a, b, alg::Top::Word, &all) == Tri::True;
    };
    if (le(d, len) && le(alg::add(d, n), len) && (n.is_small() ? n.small_val() >= 0 : le(n, EvmInt::pow2(255).value()))) return true;
    if (!n.is_small() || n.small_val() <= 0) return false;
    const alg::Linear ll = alg::linear(len), ld = alg::linear(d);
    if (ld.terms.size() != 1 || !ld.constant.is_small()) return false;
    const Value k = ld.terms[0].coeff, x = ld.terms[0].term;
    const i64 c = ld.constant.small_val();
    if (!k.is_small() || k.small_val() < 1 || c < 0 || c + n.small_val() > k.small_val()) return false;
    Value y;
    if (ll.terms.size() == 1 && is_int(ll.constant, 0) && ll.terms[0].coeff == k) {
        y = ll.terms[0].term;
        if (!le(y, floordiv(EvmInt::pow2(256) - EvmInt(1), EvmInt(k)).value())) return false;
    } else if (const auto s = alg::to_exp2(k); s && alg::low_zero_bits(len) >= *s) {
        y = alg::shr(Value::small(*s), len);
    } else {
        return false;
    }
    return alg::lt(x, y, alg::Top::Word, &all) == Tri::True;
}

}  // namespace

std::optional<Value> copied_bytes(Value range, const mem::MemState& st, const ReadFacts& facts, bool at_end) {
    // (a word at a constant place: the memory pass' own, mems.cpp read_at)
    if (!range.is(Op::RANGE, 2) || range[0].is_int()) return std::nullopt;
    std::optional<alg::Facts> all;
    u32 tries = 0;
    for (const auto& q : st.pieces()) {
        // (the bytes copied: the piece's own, or the first of it - a string's,
        // then the zeroes up to a whole number of words)
        const Value copy = q.value.is(Op::DATA) ? q.value[0] : q.value;
        // (the calldata's, or what a call returned)
        const bool returned = copy.is(Op::RETURNDATA_BYTES, 3);
        if (!(returned || copy.is(Op::CALLDATA_BYTES, 2)) || !q.range.is(Op::RANGE, 2)) continue;
        const Value len = copy == q.value ? q.range[1] : copy[returned ? 2 : 1];
        if (len.is_int()) continue;
        if (returned && !at_end) {
            run_flags().kept_places = true;
            continue;
        }
        if (++tries > kMaxTried) break;
        if (!all) all = facts(range);
        const Value d = alg::sub(range[0], q.range[0]), n = range[1];
        if (!inside(d, n, len, *all)) {
            continue;
        }
        if (d == Value::small(0) && n == len) return copy;
        // its bytes from d on: d is below 2^64 (inside the copy), and so the
        // place they were copied from d past its start is a word still, where
        // the start is below 2^256 - 2^64
        const Value from = copy[returned ? 1 : 0];
        if (alg::range(from, alg::Top::Word, &*all).hi + EvmInt::pow2(64) >= EvmInt::pow2(256)) continue;
        return returned ? mk(Op::RETURNDATA_BYTES, copy[0], alg::add(from, d), n) : mk(Op::CALLDATA_BYTES, alg::add(from, d), n);
    }
    return std::nullopt;
}

std::vector<u64> place_words(Value trace) {
    const auto at_number = [](Value range) { return range.is(Op::RANGE, 2) && range[0].is_int() && range[1] == Value::small(32); };
    std::vector<u64> out;
    // (a variable's values, those stored at a constant place)
    std::unordered_map<u64, std::vector<Value>> sets, stored;
    std::vector<Value> names;  // (the variables, the words read in places)
    MemoSet<Value> seen, in_place;
    const auto place = [&](const auto& self, Value v) -> void {
        if (v.is_name()) {
            names.push_back(v);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM | F_VAR) || !in_place.add(v)) return;
        check_stack();
        if (v.is(Op::MEM, 1)) {
            out.push_back(v.raw());
            if (at_number(v[0])) names.push_back(v[0]);
        }
        for (Value a : v.args()) self(self, a);
    };
    const auto walk = [&](const auto& self, Value v) -> void {
        if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return;
        check_stack();
        poll();
        if (v.is(Op::SETVAR, 2)) sets[v[0].raw()].push_back(v[1]);
        if (v.is(Op::SETMEM, 2) && at_number(v[0])) stored[v[0].raw()].push_back(v[1]);
        if (v.is(Op::RANGE, 2) || v.is(Op::CALLDATALOAD, 1) || v.is(Op::CALLDATA_BYTES, 2))
            for (Value a : v.args()) place(place, a);
        for (Value a : v.args()) self(self, a);
    };
    walk(walk, trace);
    for (usize i = 0; i < names.size(); ++i) {
        auto& from = names[i].is_name() ? sets : stored;
        const auto it = from.find(names[i].raw());
        if (it == from.end()) continue;
        const std::vector<Value> values = std::move(it->second);
        from.erase(it);
        for (Value v : values) place(place, v);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// - x >= k where the test says that x - k, as a word, is at most x: below k the
//   difference wraps, 2^256 + x - k, more than x. A checked subtraction that
//   went on, `if n - 1 > n: revert`: the last of n bytes read after it,
//   `mem[p + n - 1 len 1]`, is one of them.
// - what is left of a comparison of two sums once what they have in common is
//   taken out, `p + offset + 32 <= p + length`: offset + 32 <= length. Each
//   side is the integer its sum is where the words in it, by what the path
//   said before, can't add up past a word's end - so the terms both have go,
//   as in any sum of integers.
// - and of signed words, where a side may have something taken from it: with
//   what is added below 2^255 and what is taken below 2^255, their difference
//   is above -2^255 and below 2^255, the integer that the signed word is. The
//   bytes a decoder leaves past an offset it read, `require length - offset
//   >=' 64`, is offset + 64 <= length: the two words there are in the copy.
//   (Without those bounds an offset past the length has a difference as
//   large, 2^256 less.)
Value said_besides(Value cond, bool holds, const alg::Facts& facts) {
    while (cond.is(Op::ISZERO, 1) || cond.is(Op::BOOL, 1)) {
        if (cond.is(Op::ISZERO)) holds = !holds;
        cond = cond[0];
    }
    if (!cond.is_expr() || cond.size() != 2) return Value();
    // (a <= b, or a < b: strict)
    Value a = cond[0], b = cond[1];
    bool strict = false;
    switch (cond.op()) {
        case Op::SLT:
        case Op::LT: strict = holds; break;
        case Op::SLE:
        case Op::LE: strict = !holds; break;
        case Op::SGT:
        case Op::GT: strict = holds; std::swap(a, b); break;
        case Op::SGE:
        case Op::GE: strict = !holds; std::swap(a, b); break;
        default: return Value();
    }
    const bool with_sign = cond.is(Op::SLT) || cond.is(Op::SLE) || cond.is(Op::SGT) || cond.is(Op::SGE);
    if (!holds) std::swap(a, b);
    if (a.is_int() && b.is_int()) return Value();
    if (!with_sign && !b.is_int())
        if (const Value k = alg::sub(b, a); k.is_small()) return k.small_val() > 0 ? mk(Op::GE, b, k) : Value();
    // b - a, term by term
    const alg::Linear side[2] = {alg::linear(b), alg::linear(a)};
    struct Part {
        Value word;
        i64 k;
    };
    SmallVec<Part, 8> rest;
    i64 c = strict ? -1 : 0;
    bool common = false, taken = false;
    for (const bool left : {false, true}) {
        const alg::Linear& l = side[left];
        const auto number = [](Value k) { return k.is_small() && k.small_val() != INT64_MIN; };
        if (!number(l.constant) || (l.constant.small_val() < 0 && !with_sign)) return Value();
        if (__builtin_sub_overflow(c, left ? l.constant.small_val() : -l.constant.small_val(), &c)) return Value();
        for (const alg::LinTerm& t : l.terms) {
            if (!number(t.coeff)) return Value();
            const i64 k = t.coeff.small_val();
            taken = taken || k < 0;
            Part* p = nullptr;
            for (Part& x : rest)
                if (x.word == t.term) p = &x;
            common = common || p;
            if (!p)
                rest.push_back(Part{t.term, left ? -k : k});
            else if (__builtin_sub_overflow(p->k, k, &p->k))
                return Value();
        }
    }
    // (nothing else than what it says)
    if ((!common && !taken) || (taken && !with_sign) || c == INT64_MIN) return Value();
    // each side the integer it is: what is added, and what is taken, below
    // the least that wraps
    const EvmInt wraps = EvmInt::pow2(with_sign ? 255 : 256);
    for (const alg::Linear& l : side) {
        EvmInt sum[2] = {EvmInt(0), EvmInt(0)};
        const auto part = [&](i64 k, const EvmInt& most) { sum[k < 0] = sum[k < 0] + most * EvmInt(k < 0 ? -k : k); };
        part(l.constant.small_val(), EvmInt(1));
        for (const alg::LinTerm& t : l.terms) part(t.coeff.small_val(), alg::range(t.term, alg::Top::Word, &facts).hi);
        if (!(sum[0] < wraps) || !(sum[1] < wraps)) return Value();
    }
    SmallVec<Value, 8> more{Value::small(std::max<i64>(c, 0))}, less{Value::small(c < 0 ? -c : 0)};
    bool any = false;
    for (const Part& p : rest) {
        if (p.k == 0) continue;
        any = true;
        (p.k > 0 ? more : less).push_back(alg::mul(Value::small(p.k < 0 ? -p.k : p.k), p.word));
    }
    return any ? mk(Op::LE, alg::add(less.span()), alg::add(more.span())) : Value();
}

}  // namespace pan::simplify
