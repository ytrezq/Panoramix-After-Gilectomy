// simplify_exp: python simplify_exp's local rules (simplify.hpp), as a
// bottom-up rewrite of hash-consed nodes. The arithmetic normal forms are
// lot 2's constructors (alg::apply), the decisions by ranges lot 3's
// (decide_cmp, eval_bool, reduce_minmax: Top::Word, sound for every
// execution), the bytes lot 4's (sized, concat, narrow_mem_mask); what is
// here are the rules none of them makes - each keeps the value for every
// value of the leaves (tests/simplify_exp_test.cpp checks them by concrete
// evaluation).
#include "simplify/simplify.hpp"
#include "simplify/internal.hpp"

#include <algorithm>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/linear.hpp"
#include "algebra/masks.hpp"
#include "algebra/ranges.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/intops.hpp"
#include "core/memo.hpp"
#include "mem/memory.hpp"

namespace pan::simplify {

namespace {

struct ExpState final : ModuleState {
    Memo<Value, Value> word, bytes, any;
    void clear_caches() override {
        word.clear();
        bytes.clear();
        any.clear();
    }
};

ExpState& est() { return cx().state<ExpState>(); }

Value small(i64 x) { return Value::small(x); }

bool is_int(Value v, i64 x) { return v.is_small() && v.small_val() == x; }

// ---- rules on words -----------------------------------------------------------------

// MUL(-1, y): y
std::optional<Value> negated(Value x) {
    if (x.is(Op::MUL, 2) && is_int(x[0], -1)) return x[1];
    return std::nullopt;
}

}  // namespace

std::optional<Value> same_truth_factor(Value x) {
    // (r12) the low bits of an odd multiple of y are 0 when y's are - the
    // factor has an inverse mod 2^size -: `-y % 32`, y % 32
    if (x.is(Op::MASK_SHL, 4) && x[0].is_small() && is_int(x[1], 0) && x[2].is_small() && x[2].small_val() >= 0 &&
        x[0].small_val() + x[2].small_val() <= 256 && x[3].is(Op::MUL, 2) && x[3][0].is_int() && (alg::word_of(x[3][0]).limb[0] & 1))
        return alg::mask(x[0], small(0), small(0), x[3][1]);
    if (!x.is(Op::MUL, 2) || !x[0].is_int()) return std::nullopt;
    const Word256 c = alg::word_of(x[0]);
    if (c.is_zero()) return std::nullopt;
    u32 tz = 0;
    for (int k = 0; k < 4; ++k) {
        if (c.limb[k] == 0) {
            tz += 64;
            continue;
        }
        tz += u32(__builtin_ctzll(c.limb[k]));
        break;
    }
    if (tz == 0 || alg::range_bits(x[1]) + tz <= 256) return x[1];
    return std::nullopt;
}

// e = a - b, b = 2^s * t with t below 2^(256 - s) and the low s bits of a 0:
// a and b are words whose low s bits are 0, and two such words are equal
// exactly when their bits above are, a >> s == t.
std::optional<Value> fields_eq(Value e) {
    if (!e.is(Op::ADD, 2)) return std::nullopt;
    for (u32 i = 0; i < 2; ++i) {
        const Value b = e[i], a = e[1 - i];
        if (!b.is(Op::MUL, 2) || !b[0].is_int()) continue;
        if (!a.is(Op::MASK_SHL) && !(a.is(Op::MUL, 2) && a[0].is_int())) continue;
        const auto s = alg::to_exp2(alg::word_int(int_neg(b[0])));
        if (!s || *s == 0 || alg::low_zero_bits(a) < *s) continue;
        // (the word of n bytes read is below 2^(8n))
        u32 bits = std::min(alg::max_bits(b[1]), alg::range_bits(b[1]));
        if (const auto n = mem::width_u64(b[1]); n && *n < 32) bits = std::min(bits, u32(8 * *n));
        if (bits + *s > 256) continue;
        Value top = alg::mask(i64(256 - *s), i64(*s), -i64(*s), a);
        // (of a, bytes moved up: the bytes, whole - `mem[p len 4] == mem[q len
        // 4]`, no `uint32(mem[p len 4])`)
        if (top.is(Op::MASK_SHL, 4) && top[1] == small(0) && top[2] == small(0) && top[0].is_small())
            if (const auto n = mem::width_u64(top[3]); n && i64(8 * *n) <= top[0].small_val()) top = top[3];
        // (a mask of a itself says no more than the difference)
        if (top.is(Op::MASK_SHL) && top.args().back() == a) continue;
        return alg::cmp(Op::EQ, top, b[1]);
    }
    return std::nullopt;
}

namespace {

// python equals: c + x == 0 as a comparison
Value equals(Value x, Value c) {
    if (auto y = negated(x)) return alg::cmp(Op::EQ, *y, alg::word_int(c));
    return alg::cmp(Op::EQ, x, alg::word_int(int_neg(c)));
}

// the operands of the sums and products e is made of (a sum's, a
// product's: theirs; anything else: itself) - in a
void atoms(Value e, SmallVec<Value, 8>& out) {
    if (e.is_int()) return;
    if ((e.is(Op::ADD) || e.is(Op::MUL)) && out.size() < 64) {
        for (Value a : e.args()) atoms(a, out);
        return;
    }
    if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
}

// e holds x (x itself, or as a part at any depth)
bool holds(Value e, Value x) {
    if (e == x) return true;
    if (!e.is_expr()) return false;
    for (Value a : e.args())
        if (holds(a, x)) return true;
    return false;
}

// python difference_eq: a == b when exp is a - b (a sum with one negated
// term and no constant). (r11) Not where b's operands are in a too: the sum
// is a polynomial of them, its terms on two sides - `_9 * (-2 * t + _9 + 1)
// + t * t == t` for the product (t - _9) * (t - _9 - 1), whose own form the
// line prints beside it (`... > -1 / (t * (t - 2 * _9 - 1) + _9 * (_9 +
// 1))`): `not x` reads that form, x the sum as it is.
std::optional<Value> difference_eq(Value e) {
    if (!e.is(Op::ADD) || e.size() < 2) return std::nullopt;
    i64 neg = -1;
    for (u32 i = 0; i < e.size(); ++i) {
        if (e[i].is_int()) return std::nullopt;
        if (negated(e[i])) {
            if (neg >= 0) return std::nullopt;
            neg = i;
        }
    }
    if (neg < 0) return std::nullopt;
    SmallVec<Value, 8> others;
    for (u32 i = 0; i < e.size(); ++i)
        if (i64(i) != neg) others.push_back(e[i]);
    const Value b = *negated(e[u32(neg)]);
    {
        SmallVec<Value, 8> bs;
        atoms(b, bs);
        for (Value x : bs)
            for (Value o : others)
                if (holds(o, x)) return std::nullopt;
    }
    return alg::cmp(Op::EQ, alg::add(others.span()), b);
}

// ISZERO(x) rewritten (python's iszero rules); nullopt: as it is
std::optional<Value> iszero_rule(Value x) {
    // iszero(c + x): x == -c
    if (x.is(Op::ADD, 2) && x[0].is_int()) return equals(x[1], x[0]);
    if (auto eq = fields_eq(x)) return *eq;
    if (auto eq = difference_eq(x)) return *eq;
    // a xor b is 0 when they're equal
    if (x.is(Op::XOR, 2)) return alg::cmp(Op::EQ, x[0], x[1]);
    // -x, 3x, 2x of a small x are 0 when x is
    if (auto y = same_truth_factor(x)) return alg::iszero(*y);
    // a shift that loses none of the mask's bits doesn't change whether they're all 0
    // (of a wide operand - a DATA, a MEM of more than a word - the field must
    // lie within the word: the IR's MASK_SHL is a word mod 2^256 whatever its
    // operand, and a field left past bit 256 is 0; review 2026-11-02)
    if (auto m = alg::as_mask(x); m && m->concrete() && m->ishl() != 0) {
        const i64 s = m->isize(), o = m->ioff(), h = m->ishl();
        if (-o <= h && h <= 256 - s - o && (o + s <= 256 || !alg::may_be_wide(m->x)))
            return alg::iszero(alg::mask(s, o, 0, m->x));
    }
    return std::nullopt;
}

// the comparison of two sums without the terms both have, when neither wraps
// (python: the terms below 2^250, here: positive coefficients, the sums
// proven words)
std::optional<Value> cancel_common(Op op, Value a, Value b) {
    if (!a.is(Op::ADD) && !b.is(Op::ADD)) return std::nullopt;
    alg::Linear la = alg::linear(a), lb = alg::linear(b);
    if (la.terms.empty() || lb.terms.empty()) return std::nullopt;
    if (int_sign(la.constant) < 0 || int_sign(lb.constant) < 0) return std::nullopt;
    for (const auto& t : la.terms)
        if (int_sign(t.coeff) <= 0) return std::nullopt;
    for (const auto& t : lb.terms)
        if (int_sign(t.coeff) <= 0) return std::nullopt;
    bool common = false;
    for (const auto& t : la.terms)
        if (int_cmp(lb.coeff_of(t.term), small(0)) != 0) common = true;
    if (!common) return std::nullopt;
    if (!alg::is_word(a) || !alg::is_word(b)) return std::nullopt;
    alg::Linear ra, rb;
    ra.constant = la.constant;
    rb.constant = lb.constant;
    for (const auto& t : la.terms) {
        Value kb = lb.coeff_of(t.term);
        Value k = int_sign(kb) == 0 ? t.coeff : int_sub(t.coeff, kb);
        if (int_sign(k) > 0) ra.terms.push_back({t.term, k});
    }
    for (const auto& t : lb.terms) {
        Value ka = la.coeff_of(t.term);
        Value k = int_sign(ka) == 0 ? t.coeff : int_sub(t.coeff, ka);
        if (int_sign(k) > 0) rb.terms.push_back({t.term, k});
    }
    return alg::cmp(op, alg::from_linear(ra), alg::from_linear(rb));
}

// (r12) A narrow field at the top of a word compared in order with a number -
// the first byte of a string, `mem[p len 1] << 248 < 0x80 << 248` - is the
// field where it is a number of its own compared with the number's bits there,
// `mem[p len 1] < 128`: with z zero bits below the field, 2^z * f < c exactly
// when f < ceil(c / 2^z), 2^z * f <= c when f <= floor(c / 2^z), and their
// negations. nullopt: not such a comparison.
std::optional<Value> top_field_order(Op op, Value a, Value b) {
    if (a.is_int()) {
        std::swap(a, b);
        op = op == Op::LT ? Op::GT : op == Op::GT ? Op::LT : op == Op::LE ? Op::GE : Op::LE;
    }
    if (a.is_int() || !b.is_int()) return std::nullopt;
    const alg::MaskShl m = alg::mask_view(a);
    if (!m.concrete()) return std::nullopt;
    const i64 size = m.isize(), off = m.ioff(), z = off + m.ishl();
    if (size <= 0 || size > 128 || off < 0 || z <= 0 || z + size != 256 || off + size > 256) return std::nullopt;
    const EvmInt c = pymod(EvmInt(b), EvmInt::pow2(256)), p = EvmInt::pow2(u64(z));
    EvmInt q = floordiv(c, p);
    if ((op == Op::LT || op == Op::GE) && q * p != c) q = q + EvmInt(1);
    return alg::cmp(op, alg::mask(size, off, -off, m.x), q.value());
}

std::optional<Value> mask_rule(Value r) {
    auto m = alg::as_mask(r);
    if (!m) return std::nullopt;
    Value x = m->x;
    if (m->concrete()) {
        const i64 size = m->isize(), off = m->ioff(), shl = m->ishl();
        // floor32(num + x) = (num - 31) + floor32(31 + x), num - 31 a multiple of 32
        if (off == 5 && shl == 0 && size + 5 >= 256 && x.is(Op::ADD) && x[0].is_small()) {
            const i64 num = x[0].small_val();
            if (num > 32 && num % 32 == 31) {
                SmallVec<Value, 8> rest;
                rest.push_back(small(31));
                for (u32 i = 1; i < x.size(); ++i) rest.push_back(x[i]);
                return alg::add(small(num - 31), alg::mask(size, 5, 0, alg::add(rest.span())));
            }
        }
        // the other terms multiples of 2^off: one below 2^off changes none of
        // the bits kept (their sum is a multiple too, 2^256 one of them, and
        // no carry leaves the low bits: `(low + (high << 112)) >> 112`, high)
        if (off > 0 && x.is(Op::ADD)) {
            SmallVec<Value, 8> rest;
            Value low;
            bool one = true;
            for (Value t : x.args()) {
                if (alg::low_zero_bits(t) >= u32(off)) rest.push_back(t);
                else if (low.nil()) low = t;
                else one = false;
            }
            auto below = [&](Value t) {
                if (t.is_int()) return int_sign(t) > 0 && EvmInt(t) < EvmInt::pow2(u64(off));
                return !alg::may_be_wide(t) && alg::range_bits(t) <= u32(off);
            };
            if (one && !low.nil() && !rest.empty() && below(low)) return alg::mask(size, off, shl, alg::add(rest.span()));
        }
        // the mask keeps every bit that may be set
        if (shl == 0 && size + off >= 256 && (x.is(Op::ADD) || x.is(Op::MUL)) && alg::low_zero_bits(x) >= u32(off))
            return x;
        // ... by its range: address(caller) is caller (python cleanup_mul_1)
        if (shl == 0 && off == 0 && size > 0 && !alg::may_be_wide(x) && alg::range_bits(x) <= u32(size)) return x;
        // a field of storage (at bit 0) moved down past 0
        if (x.is(Op::STORAGE, 3) && x[0].is_small() && x[1].is_small() && x[1].small_val() >= 0 &&
            x[0].small_val() >= 0 && x[0].small_val() <= -shl)
            return small(0);
        // a whole-bytes mask of a memory read: the narrower read (where
        // msize is read, only one that ends where the read did: the memory
        // touched is the same)
        if (x.is(Op::MEM, 1) && (off == 0 || !run_flags().msize))
            if (auto n = mem::narrow_mem_mask(r)) return *n;
    }
    // mask(size, 0, 0, x / 256^shr): the bits from 8 * shr
    if (is_int(m->off, 0) && is_int(m->shl, 0) && x.is(Op::DIV, 2) && x[1].is(Op::EXP, 2) && is_int(x[1][0], 256)) {
        Value shift = alg::mul(small(8), x[1][1]);
        if (alg::is_word(shift)) return alg::mask(m->size, shift, alg::neg(shift), x[0]);
    }
    return std::nullopt;
}

// z zero bytes, then the low w bytes of a word x, z + w = 32: the word x
// masked to its low w bytes, on all 32 (the same bytes: SIZED(32, v) is v's
// 32 bytes, and v below 2^(8w) has z zero bytes before x's low w). A hash's
// operands are bytes the memory pass gives byte by byte where it read a
// narrow value's word through its bytes (`mem[0] = Bytes(31, 0), mem[p len
// 1]`, the read of mem[p] resolved later): a key of a mapping of a type
// narrower than a word reads as that word - `stor[k][uint8(x)]`, `sha3(
// address(x), 3)`, not `concat(Bytes(31, 0), Bytes(1, x))`. NIL when a, b
// aren't such.
Value zero_word(Value a, Value b) {
    if (!a.is(Op::SIZED, 2) || !is_int(a[1], 0) || !a[0].is_small()) return Value();
    // (the last bytes of a word of return data, calldata or code at a
    // constant offset: that word's low bytes on all 32 - mem::concat's,
    // `concat(Bytes(12, 0), ext_call.return_data[12 len 20])` the address
    // the call returned)
    if (b.is(Op::RETURNDATA_BYTES) || b.is(Op::CALLDATA_BYTES) || b.is(Op::CODE_BYTES)) {
        const Value parts[] = {a, b};
        const Value c = mem::concat(parts);
        if (c.is(Op::SIZED, 2) && is_int(c[0], 32) && !mem::is_bytes(c[1])) return c;
        return Value();
    }
    if (!b.is(Op::SIZED, 2) || !b[0].is_small() || mem::is_bytes(b[1])) return Value();
    const i64 z = a[0].small_val(), w = b[0].small_val();
    if (z <= 0 || w <= 0 || z + w != 32) return Value();
    const Value x = b[1];
    if (std::min(alg::max_bits(x), alg::range_bits(x)) <= u32(8 * w)) return mk(Op::SIZED, small(32), x);
    return mk(Op::SIZED, small(32), alg::mask(8 * w, 0, 0, x));
}

// zero_word on each two parts next to each other; whether one was made. (r12)
// The zeroes from the start of a word of the operand and more than the rest of
// one - an empty buffer's words, `Bytes(88, 0), Bytes(8, x)` -: those words,
// then the word of x.
bool zero_words(SmallVec<Value, 8>& parts) {
    bool changed = false;
    SmallVec<Value, 8> out;
    std::optional<u64> at = 0;  // (where the last of out starts, modulo 32)
    std::optional<u64> width = 0;
    for (Value p : parts) {
        const std::optional<u64> w = mem::width_u64(p);
        if (!out.empty()) {
            const Value zeros = out.back();
            if (const Value m = zero_word(zeros, p); !m.nil()) {
                out.back() = m;
                width = 32;
                changed = true;
                continue;
            }
            if (at && *at == 0 && width && w && *w < 32 && *width + *w > 32 && (*width + *w) % 32 == 0 && zeros.is(Op::SIZED, 2) &&
                is_int(zeros[1], 0))
                if (const Value m = zero_word(mk(Op::SIZED, small(i64(32 - *w)), small(0)), p); !m.nil()) {
                    out.back() = mk(Op::SIZED, small(i64(*width + *w - 32)), small(0));
                    out.push_back(m);
                    width = 32;
                    changed = true;
                    continue;
                }
        }
        at = at && width ? std::optional<u64>((*at + *width) % 32) : std::nullopt;
        width = w;
        out.push_back(p);
    }
    if (changed) parts = out;
    return changed;
}

// (r9) a read of n bytes at p, of memory or of a call's return data:
// MEM(RANGE(p, n)), RETURNDATA_BYTES(id, p, n)
struct ByteRead {
    Op op;
    Value id;   // (RETURNDATA_BYTES' call; nil for memory)
    Value p;
    i64 n;
};
std::optional<ByteRead> byte_read(Value e) {
    if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2) && e[0][1].is_small())
        return ByteRead{Op::MEM, Value(), e[0][0], e[0][1].small_val()};
    if (e.is(Op::RETURNDATA_BYTES, 3) && e[2].is_small()) return ByteRead{Op::RETURNDATA_BYTES, e[0], e[1], e[2].small_val()};
    return std::nullopt;
}

// (r9) w == c * t, w a word read at p and t its first n bytes (read at p
// too), c = 2^(256 - 8n) - the word equal to its top n bytes in place, the
// check that a decoded word is a bytes4 (`mem[p] == mem[p len 4] << 224`,
// slice_check2's form): the 32 - n bytes after them all zero, `not mem[p +
// 4 len 28]`. nullopt: not that form.
std::optional<Value> top_bytes_check(Value w, Value s) {
    const auto rw = byte_read(w);
    if (!rw || rw->n != 32 || !s.is(Op::MUL, 2) || !s[0].is_int()) return std::nullopt;
    const auto rt = byte_read(s[1]);
    if (!rt || rt->op != rw->op || rt->id != rw->id || rt->p != rw->p || rt->n <= 0 || rt->n >= 32) return std::nullopt;
    if (EvmInt(s[0]) != EvmInt::pow2(u64(256 - 8 * rt->n))) return std::nullopt;
    const Value at = alg::add(rw->p, small(rt->n));
    const Value rest = rw->op == Op::MEM ? mk(Op::MEM, mk(Op::RANGE, at, small(32 - rt->n)))
                                         : mk(Op::RETURNDATA_BYTES, rw->id, at, small(32 - rt->n));
    return alg::iszero(rest);
}

// (r12) The first n bytes of a word a call returned, in their place, `Mask(32,
// 224, ext_call.return_data[0])`, compared with a number: those bytes with the
// number they are, `ext_call.return_data[0 len 4] == 0xf23a6e61` (none where the
// number has a byte after them); with the word itself: the bytes after them all
// zero, top_bytes_check's. The memory pass reads the word whole where memory
// held it whole, and its bytes where the code's read of them came first: one
// text for the two. nullopt: not that form.
std::optional<Value> returned_top(Value top, Value other) {
    const auto m = alg::as_mask(top);
    if (!m || !m->concrete() || m->ishl() != 0 || m->isize() <= 0 || m->isize() % 8 || m->ioff() <= 0 || m->isize() + m->ioff() != 256)
        return std::nullopt;
    const auto r = byte_read(m->x);
    if (!r || r->op != Op::RETURNDATA_BYTES || r->n != 32) return std::nullopt;
    const i64 off = m->ioff(), n = m->isize() / 8;
    if (other == m->x) return alg::iszero(mk(Op::RETURNDATA_BYTES, r->id, alg::add(r->p, small(n)), small(32 - n)));
    if (!other.is_int()) return std::nullopt;
    if (!is_int(alg::mask(off, 0, 0, other), 0)) return small(0);
    return alg::apply(Op::EQ, {mk(Op::RETURNDATA_BYTES, r->id, r->p, small(n)), alg::mask(m->isize(), off, -off, other)});
}

// (r12) c compares x with a number: x at most `at` (upper) or at least it,
// both read as unsigned words or as signed ones
struct NumberBound {
    Value x;
    bool upper, sign;
    EvmInt at;
};
std::optional<NumberBound> number_bound(Value c) {
    if (!c.is_expr() || c.size() != 2 || c[0].is_int() == c[1].is_int()) return std::nullopt;
    bool sign = false, less, equal;  // x < k (less), k in too (equal)
    switch (c.op()) {
        case Op::SLT: sign = true; [[fallthrough]];
        case Op::LT: less = true, equal = false; break;
        case Op::SLE: sign = true; [[fallthrough]];
        case Op::LE: less = true, equal = true; break;
        case Op::SGT: sign = true; [[fallthrough]];
        case Op::GT: less = false, equal = false; break;
        case Op::SGE: sign = true; [[fallthrough]];
        case Op::GE: less = false, equal = true; break;
        default: return std::nullopt;
    }
    const bool left = c[1].is_int();
    if (!left) less = !less;
    EvmInt at(alg::word_int(left ? c[1] : c[0]));
    if (sign) at = at.to_signed();
    if (!equal) at = less ? at - EvmInt(1) : at + EvmInt(1);
    return NumberBound{left ? c[0] : c[1], less, sign, at};
}

// (r12) an AND of truth values without the bounds of a word another of its
// bounds implies (`x >= 78 and x >= 32`: x >= 78), an OR without those that
// imply another (`x < 78 or x < 32`: x < 78) - the same 0 or 1
std::optional<Value> one_bound(Value r) {
    const bool all = r.is(Op::AND);
    for (u32 i = 0; i < r.size(); ++i) {
        const auto a = number_bound(r[i]);
        if (!a) continue;
        for (u32 j = i + 1; j < r.size(); ++j) {
            const auto b = number_bound(r[j]);
            if (!b || b->x != a->x || b->upper != a->upper || b->sign != a->sign) continue;
            // (a implies b: the tighter of the two)
            const bool a_in_b = a->upper ? a->at <= b->at : a->at >= b->at;
            const u32 gone = a_in_b == all ? j : i;
            SmallVec<Value, 8> kept;
            for (u32 k = 0; k < r.size(); ++k)
                if (k != gone) kept.push_back(r[k]);
            return all ? alg::band(kept.span()) : alg::bor(kept.span());
        }
    }
    return std::nullopt;
}

// (r12) x + (x < y) * (y - x), mod 2^256: y where x < y, else x - the greater
// of the two; y + (x < y) * (x - y) the less (a library's max and min without
// a branch). The comparison one of the four orders of words, among the
// factors of a term; nullopt: no such sum.
std::optional<Value> chosen(Value r) {
    constexpr u32 kMaxTerms = 6;
    if (r.size() < 2 || r.size() > kMaxTerms) return std::nullopt;
    for (Value t : r.args()) {
        if (!t.is(Op::MUL)) continue;
        for (Value c : t.args()) {
            const bool less = c.is(Op::LT, 2) || c.is(Op::LE, 2);
            if (!less && !c.is(Op::GT, 2) && !c.is(Op::GE, 2)) continue;
            // (x < y, or x <= y: the two alike where they are equal)
            const Value x = c[less ? 0 : 1], y = c[less ? 1 : 0];
            if (alg::sub(r, alg::add(x, alg::mul(c, alg::sub(y, x)))) == small(0)) return alg::max({x, y});
            if (alg::sub(r, alg::add(y, alg::mul(c, alg::sub(x, y)))) == small(0)) return alg::min({x, y});
        }
    }
    return std::nullopt;
}

// rules at a word node whose operands are simplified; nullopt: none applies
std::optional<Value> word_rule(Value r) {
    const Op op = r.op();
    switch (op) {
        case Op::ADD: return chosen(r);
        case Op::EQ: {
            Value a = r[0], b = r[1];
            if (is_int(b, 0)) return alg::iszero(a);
            if (is_int(a, 0)) return alg::iszero(b);
            if (is_int(b, 1) && alg::is_bool(a)) return a;
            if (is_int(a, 1) && alg::is_bool(b)) return b;
            if (auto z = top_bytes_check(a, b)) return *z;
            if (auto z = top_bytes_check(b, a)) return *z;
            if (auto z = returned_top(a, b)) return *z;
            if (auto z = returned_top(b, a)) return *z;
            Tri t = alg::decide_cmp(op, a, b);
            if (alg::decided(t)) return small(t == Tri::True ? 1 : 0);
            return std::nullopt;
        }
        case Op::LT:
        case Op::GT:
        case Op::LE:
        case Op::GE:
        case Op::SLT:
        case Op::SGT:
        case Op::SLE:
        case Op::SGE: {
            Tri t = alg::decide_cmp(op, r[0], r[1]);
            if (alg::decided(t)) return small(t == Tri::True ? 1 : 0);
            if (op == Op::LT || op == Op::GT || op == Op::LE || op == Op::GE) {
                if (auto c = cancel_common(op, r[0], r[1])) return *c;
                if (auto c = top_field_order(op, r[0], r[1])) return *c;
            }
            return std::nullopt;
        }
        case Op::ISZERO: {
            if (auto x = iszero_rule(r[0])) return *x;
            Tri t = alg::eval_bool(r[0]);
            if (alg::decided(t)) return small(t == Tri::True ? 0 : 1);
            return std::nullopt;
        }
        case Op::BOOL: {
            if (auto y = same_truth_factor(r[0])) return alg::to_bool(*y);
            Tri t = alg::eval_bool(r[0]);
            if (alg::decided(t)) return small(t == Tri::True ? 1 : 0);
            return std::nullopt;
        }
        case Op::MAX:
        case Op::MIN: {
            Value x = alg::reduce_minmax(r);
            if (x != r) return x;
            return std::nullopt;
        }
        case Op::MOD: {
            // x % 2^k: its k low bits (python: k > 1)
            if (auto k = alg::to_exp2(r[1]); k && *k > 1) return alg::mask(i64(*k), 0, 0, r[0]);
            return std::nullopt;
        }
        case Op::MASK_SHL: return mask_rule(r);
        case Op::AND:
        case Op::OR: return one_bound(r);
        case Op::CALLDATA_BYTES:
            // a word of the calldata
            if (is_int(r[1], 32)) return mk(Op::CALLDATALOAD, r[0]);
            return std::nullopt;
        case Op::SHA3: {
            // the parts of a DATA operand as operands (the same bytes), no part of no bytes
            bool splice = false;
            auto has_arr = [](Value d) {
                for (Value e : d.args())
                    if (e.is(Op::ARR)) return true;
                return false;
            };
            for (Value a : r.args())
                if ((a.is(Op::DATA) && !has_arr(a)) || a.is_none()) splice = true;
            SmallVec<Value, 8> parts;
            for (Value a : r.args()) {
                if (a.is(Op::DATA) && !has_arr(a))
                    for (Value q : a.args()) parts.push_back(q);
                else if (!a.is_none())
                    parts.push_back(a);
            }
            // (zeroes, then a word's low bytes: one word - zero_word)
            const bool folded = zero_words(parts);
            if (!splice && !folded) return std::nullopt;
            if (parts.empty()) parts.push_back(mk(Op::DATA, std::span<const Value>{}));
            return mk(Op::SHA3, parts.span());
        }
        case Op::MEM:
            // a read of no bytes is the number 0
            if (r[0].is(Op::RANGE, 2) && is_int(r[0][1], 0)) return small(0);
            return std::nullopt;
        case Op::SIZED:
        case Op::WORDS:
            // a byte string where a word is read: the number it is
            if (auto w = mem::as_word(r)) return *w;
            return std::nullopt;
        default: return std::nullopt;
    }
}

// ---- rules on bytes -----------------------------------------------------------------

// zeroes then the low bytes of a number below them: the number on all of
// those bytes (python data_elements). (r12) - and of a variable's word, 32 bytes
// together: the word masked, `uint32(_15)`, `address(_22)`, as a word of memory
// read there is (regroup_head)
bool merge_zeroes(SmallVec<Value, 16>& parts) {
    bool changed = false;
    SmallVec<Value, 16> out;
    for (Value p : parts) {
        if (!out.empty()) {
            Value z = out.back();
            if (z.is(Op::SIZED, 2) && is_int(z[1], 0) && z[0].is_small() && p.is(Op::SIZED, 2) && p[0].is_small() &&
                !mem::is_bytes(p[1])) {
                const i64 zn = z[0].small_val(), w = p[0].small_val();
                if (zn > 0 && w > 0 && zn + w <= 32 && i64(alg::max_bits(p[1])) <= 8 * w) {
                    out.back() = mk(Op::SIZED, small(zn + w), p[1]);
                    changed = true;
                    continue;
                }
                if (zn > 0 && w > 0 && zn + w == 32 && p[1].is_name()) {
                    out.back() = mk(Op::SIZED, small(32), alg::mask(8 * w, 0, 0, p[1]));
                    changed = true;
                    continue;
                }
            }
        }
        out.push_back(p);
    }
    if (changed) parts = out;
    return changed;
}

std::optional<Value> bytes_rule(Value r) {
    switch (r.op()) {
        case Op::SIZED: {
            Value n = mem::sized(r[0], r[1]);
            if (n != r) return n;
            return std::nullopt;
        }
        case Op::DATA: {
            // (an ARR's offset counts from the start of the DATA it's in: a
            // DATA with one isn't flattened, nor what has one)
            auto has_arr = [](Value d) {
                for (Value e : d.args())
                    if (e.is(Op::ARR)) return true;
                return false;
            };
            if (has_arr(r)) {
                // (r12: but its words are said whole all the same)
                SmallVec<Value, 16> words(r.args());
                if (merge_zeroes(words)) return mk(Op::DATA, words.span());
                return std::nullopt;
            }
            SmallVec<Value, 16> parts;
            for (Value p : r.args()) {
                if (p.is(Op::DATA) && !has_arr(p))
                    for (Value q : p.args()) parts.push_back(q);
                else
                    parts.push_back(p);
            }
            Value c = mem::concat(parts.span());
            if (c.is(Op::DATA)) {
                SmallVec<Value, 16> again(c.args());
                if (merge_zeroes(again)) c = mem::concat(again.span());
            }
            if (c != r) return c;
            return std::nullopt;
        }
        case Op::ARR: {
            // (r12) an array's bytes, past its length: a struct an event gives,
            // `uint32(_13), uint32(_14), ..`, its fields variables
            if (r.size() < 3) return std::nullopt;
            SmallVec<Value, 16> parts(r.args().subspan(1));
            if (!merge_zeroes(parts)) return std::nullopt;
            SmallVec<Value, 16> all{r[0]};
            for (Value p : parts) all.push_back(p);
            return mk(Op::ARR, all.span());
        }
        case Op::CALLDATA_BYTES:
            // a word of the calldata
            if (is_int(r[1], 32)) return mk(Op::SIZED, small(32), mk(Op::CALLDATALOAD, r[0]));
            // past the end of the calldata: zeroes (vyper clears memory so;
            // r12: as many as they are, a new array's)
            if (r[0].is(Op::CALLDATASIZE) && ((r[1].is_small() && r[1].small_val() >= 0) || !r[1].is_int()))
                return mk(Op::SIZED, r[1], small(0));
            return std::nullopt;
        case Op::CODE_BYTES:
            // (r12) past the end of the code: zeroes too
            if (!r[1].is_int() && r[0].is_small() && cx().shared && !cx().shared->code.empty() &&
                r[0].small_val() >= i64(cx().shared->code.size()))
                return mk(Op::SIZED, r[1], small(0));
            return std::nullopt;
        case Op::WORDS: {
            // (r12: each word read as a value - its normal form)
            if (!r[0].is_small() || !r[1].is_small()) return std::nullopt;
            const Value n = mem::words(mem::WordKind(r[0].small_val()), r[1].small_val(), r[2]);
            if (n != r) return n;
            return std::nullopt;
        }
        case Op::WORDWISE:
            // (r12: a word, bytes that aren't the memory's: as they are)
            if (!r[0].has_flags(F_MEM) || mem::width_u64(r[0]).value_or(33) <= 32) return r[0];
            return std::nullopt;
        case Op::STORAGE_RANGE:
            // one word of the storage, none
            if (is_int(r[1], 1)) return mk(Op::SIZED, small(32), mk(Op::STORAGE, small(256), small(0), r[0]));
            if (is_int(r[1], 0)) return mk(Op::DATA, std::span<const Value>{});
            return std::nullopt;
        default: return std::nullopt;
    }
}

// ---- the walk -------------------------------------------------------------------------

Value simp(Value v, Pos pos);

Value simp_node(Value v, Pos pos) {
    const Op op = v.op();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (u32 i = 0; i < v.size(); ++i) {
        Value a = v[i];
        Value n = simp(a, operand_pos(op, i, v.size()));
        if (n != a) changed = true;
        args.push_back(n);
    }
    Value r;
    if (alg::is_pure(op))
        r = alg::apply(op, args.span());
    else if (changed)
        r = mem::keep_widths(v, mk_like(v, args.span()));
    else
        r = v;
    for (int round = 0; round < 8; ++round) {
        if (!r.is_expr()) break;
        std::optional<Value> n = pos == Pos::Bytes || (pos == Pos::Any && mem::is_bytes(r)) ? bytes_rule(r) : word_rule(r);
        if (!n || *n == r) break;
        r = *n;
        // what the rule made: its operands simplified too
        if (r.is_expr()) {
            SmallVec<Value, 8> a2;
            bool ch = false;
            for (u32 i = 0; i < r.size(); ++i) {
                Value x = r[i];
                Value y = simp(x, operand_pos(r.op(), i, r.size()));
                if (y != x) ch = true;
                a2.push_back(y);
            }
            if (ch) r = alg::is_pure(r.op()) ? alg::apply(r.op(), a2.span()) : mk_like(r, a2.span());
        }
    }
    return r;
}

Value simp(Value v, Pos pos) {
    if (v.is_list()) {
        // a list of values (an INTERNAL's arguments, LEAVE's values...)
        SmallVec<Value, 8> items;
        bool changed = false;
        for (Value x : v.args()) {
            Value n = x.is_expr() && has(x.op(), LINE) ? x : simp(x, Pos::Word);
            if (n != x) changed = true;
            items.push_back(n);
        }
        return changed ? mk_like(v, items.span()) : v;
    }
    if (!v.is_expr()) return v;
    if (pos == Pos::Any) pos = mem::is_bytes(v) ? Pos::Bytes : Pos::Word;
    ExpState& S = est();
    Memo<Value, Value>& memo = pos == Pos::Bytes ? S.bytes : S.word;
    if (const Value* r = memo.find(v)) return *r;
    check_stack();
    Value r = simp_node(v, pos);
    memo.put(v, r);
    if (r != v && r.is_expr()) memo.put(r, r);
    return r;
}

}  // namespace

Pos operand_pos(Op op, u32 i, u32 n) {
    (void)n;
    switch (op) {
        case Op::SHA3:
        case Op::DATA: return Pos::Bytes;
        case Op::ARR: return i == 0 ? Pos::Word : Pos::Bytes;
        case Op::SIZED: return i == 0 ? Pos::Word : Pos::Any;
        case Op::WORDS: return i == 2 ? Pos::Bytes : Pos::Word;
        case Op::WORDWISE: return i == 0 ? Pos::Bytes : Pos::Word;
        case Op::SETMEM: return i == 0 ? Pos::Word : Pos::Any;
        case Op::STORE_RANGE: return i == 2 ? Pos::Any : Pos::Word;
        case Op::RETURN:
        case Op::REVERT: return Pos::Bytes;
        case Op::LOG0:
        case Op::LOG1:
        case Op::LOG2:
        case Op::LOG3:
        case Op::LOG4: return i == 0 ? Pos::Bytes : Pos::Word;
        case Op::CALL:
        case Op::CALLCODE: return i >= 4 ? Pos::Bytes : Pos::Word;
        case Op::DELEGATECALL:
        case Op::STATICCALL: return i >= 3 ? Pos::Bytes : Pos::Word;
        case Op::CREATE:
        case Op::CREATE2: return i == 2 ? Pos::Bytes : Pos::Word;
        case Op::PRECOMPILED: return i == 3 ? Pos::Bytes : Pos::Word;
        case Op::REQUIRE: return i == 1 ? Pos::Bytes : Pos::Word;
        default: return Pos::Word;
    }
}

Value simplify_word(Value e) { return simp(e, Pos::Word); }
Value simplify_bytes(Value e) { return simp(e, Pos::Bytes); }
Value simplify_at(Value e, Pos pos) { return simp(e, pos); }

Value simplify_exp(Value e) {
    if (e.is_expr() && has(e.op(), LINE)) return simplify_line(e);
    return simp(e, mem::is_bytes(e) ? Pos::Bytes : Pos::Word);
}

}  // namespace pan::simplify
