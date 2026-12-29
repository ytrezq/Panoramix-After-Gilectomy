// Masks: views, mask constants, structural bit facts (masks.hpp).
#include "algebra/masks.hpp"

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/intops.hpp"

namespace pan::alg {

std::optional<MaskShl> as_mask(Value v) noexcept {
    if (!v.is(Op::MASK_SHL, 4)) return std::nullopt;
    return MaskShl{v[0], v[1], v[2], v[3]};
}

MaskShl mask_view(Value v) {
    if (v.is(Op::MASK_SHL, 4)) return MaskShl{v[0], v[1], v[2], v[3]};
    if (v.is(Op::MUL, 2) && v[0].is_int()) {
        if (auto p = to_exp2(v[0]); p && *p > 0)
            return MaskShl{Value::small(256 - i64(*p)), Value::small(0), Value::small(*p), v[1]};
    }
    return MaskShl{Value::small(256), Value::small(0), Value::small(0), v};
}

std::optional<u32> log2_exact(const Word256& w) noexcept {
    int idx = -1;
    for (int i = 0; i < 4; ++i) {
        if (!w.limb[i]) continue;
        if (idx >= 0 || (w.limb[i] & (w.limb[i] - 1))) return std::nullopt;
        idx = i;
    }
    if (idx < 0) return std::nullopt;
    return u32(idx * 64 + __builtin_ctzll(w.limb[idx]));
}

std::optional<u32> to_exp2(Value v) {
    if (v.is_small()) {
        i64 x = v.small_val();
        if (x <= 0 || (x & (x - 1))) return std::nullopt;
        return u32(__builtin_ctzll(u64(x)));
    }
    if (!v.is_big() || int_sign(v) <= 0) return std::nullopt;
    EvmInt e(v);
    u64 bl = e.bit_length();
    if (bl > 256) return std::nullopt;
    Word256 w = Word256::from_int(e);
    return log2_exact(w);
}

// (size, off) of a word whose set bits are one run
std::optional<BitSpan> as_bit_run(const Word256& w) noexcept {
    if (w.is_zero()) return std::nullopt;
    u32 lo = 256, hi = 0;
    for (u32 i = 0; i < 4; ++i) {
        if (!w.limb[i]) continue;
        u32 l = i * 64 + u32(__builtin_ctzll(w.limb[i]));
        u32 h = i * 64 + 64 - u32(__builtin_clzll(w.limb[i]));
        if (l < lo) lo = l;
        if (h > hi) hi = h;
    }
    // every bit in [lo, hi) set
    Word256 m = mask_word(hi - lo, lo);
    if (!(m == w)) return std::nullopt;
    return BitSpan{hi - lo, lo};
}

namespace {

// e for 2^(k*e) - 1 as SUB(EXP(2^k, e), 1) or ADD(-1, EXP(2^k, e)), when
// k * e < 2^256 structurally: the size k * e as a value
std::optional<Value> symbolic_low_mask(Value v) {
    Value ex;
    if (v.is(Op::SUB, 2) && int_is(v[1], 1))
        ex = v[0];
    else if (v.is(Op::ADD, 2) && v[0].is_int() && word_of(v[0]) == pan::bnot(Word256{}))
        ex = v[1];
    else
        return std::nullopt;
    if (!ex.is(Op::EXP, 2) || !ex[0].is_int()) return std::nullopt;
    auto k = to_exp2(ex[0]);
    if (!k || *k == 0) return std::nullopt;
    Value e = ex[1];
    // k * e must not wrap: e < 2^(256 - bits(k))
    u32 eb = max_bits(e);
    u32 kb = 32 - u32(__builtin_clz(*k));
    if (eb + kb > 255) return std::nullopt;
    if (*k == 1) return e;
    return mul(mk_int(*k), e);
}

}  // namespace

std::optional<MaskFields> to_mask(Value v) {
    if (v.is_int()) {
        auto w = eval_const(v);
        auto r = as_bit_run(*w);
        if (!r) return std::nullopt;
        return MaskFields{Value::small(r->size), Value::small(r->off)};
    }
    if (v.is(Op::NOT, 1)) return to_neg_mask(v[0]);
    if (auto s = symbolic_low_mask(v)) return MaskFields{*s, Value::small(0)};
    return std::nullopt;
}

std::optional<MaskFields> to_neg_mask(Value v) {
    if (v.is(Op::NOT, 1)) return to_mask(v[0]);
    if (!v.is_int()) return std::nullopt;
    Word256 w = pan::bnot(word_of(v));
    auto r = as_bit_run(w);
    if (!r) return std::nullopt;
    return MaskFields{Value::small(r->size), Value::small(r->off)};
}

BitSpan find_mask(const Word256& w) noexcept {
    if (w.is_zero()) return BitSpan{0, 256};
    u32 lo = 256, hi = 0;
    for (u32 i = 0; i < 4; ++i) {
        if (!w.limb[i]) continue;
        u32 l = i * 64 + u32(__builtin_ctzll(w.limb[i]));
        u32 h = i * 64 + 64 - u32(__builtin_clzll(w.limb[i]));
        if (l < lo) lo = l;
        if (h > hi) hi = h;
    }
    u32 pos = lo - lo % 8;
    u32 end = (hi + 7) / 8 * 8;
    return BitSpan{end - pos, pos};
}

bool may_be_wide(Value x) noexcept {
    auto len_le32 = [](Value n) { return n.is_small() && n.small_val() >= 0 && n.small_val() <= 32; };
    switch (x.op()) {
        case Op::DATA:
        case Op::ARR:
        case Op::SALL:
        case Op::SBYTES:
            return true;
        case Op::STORAGE_RANGE:
            return !(x.size() == 2 && x[1].is_small() && x[1].small_val() >= 0 && x[1].small_val() <= 1);
        case Op::WORDS:
            return !(x.size() == 3 && !may_be_wide(x[2]));
        case Op::WORDWISE:
            return !(x.size() == 3 && !may_be_wide(x[0]));
        case Op::FIELDS:
            return !(x.size() == 2 && !may_be_wide(x[1]));
        case Op::SIZED:
            return x.size() == 2 && !len_le32(x[0]);
        case Op::MEM:
            return !(x.size() == 1 && x[0].is(Op::RANGE, 2) && len_le32(x[0][1]));
        case Op::CALLDATA_BYTES:
        case Op::CODE_BYTES:
            return !(x.size() == 2 && len_le32(x[1]));
        case Op::RETURNDATA_BYTES:
            return !(x.size() == 3 && len_le32(x[2]));
        case Op::EXTCODE_BYTES:
            return !(x.size() == 2 && x[1].is(Op::RANGE, 2) && len_le32(x[1][1]));
        default:
            return false;
    }
}

// ---------------------------------------------------------------- bit facts

namespace {

u32 bitlen_word(const Word256& w) noexcept {
    for (int i = 3; i >= 0; --i)
        if (w.limb[i]) return u32(i * 64 + 64 - __builtin_clzll(w.limb[i]));
    return 0;
}

// a non-negative small int field
std::optional<u32> small_field(Value v) noexcept {
    if (!v.is_small()) return std::nullopt;
    i64 x = v.small_val();
    if (x < 0 || x > 4096) return std::nullopt;
    return u32(x);
}

// the bit facts of the nodes, per context (pure: never cleared). A slot
// holds the value + 1 (0: not computed).
struct BitsState final : ModuleState {
    Memo<Value, u32> max_bits, low_zero;
};

u32 max_bits_of(Value v);
u32 low_zero_bits_of(Value v);

}  // namespace

u32 max_bits(Value v) {
    if (v.is_int()) return bitlen_word(word_of(v));
    if (v.is_bool()) return v.is_true() ? 1 : 0;
    if (!v.is_expr()) return 256;
    BitsState& S = cx().state<BitsState>();
    if (const u32* r = S.max_bits.find(v); r && *r) return *r - 1;
    check_stack();
    u32 r = max_bits_of(v);
    S.max_bits.put(v, r + 1);
    return r;
}

u32 word_bits(Value v) {
    const Value n = v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) ? v[0][1]
                    : v.is(Op::RETURNDATA_BYTES, 3)           ? v[2]
                    : v.is(Op::CALLDATA_BYTES, 2) || v.is(Op::CODE_BYTES, 2) ? v[1]
                                                                             : Value();
    if (!n.nil() && n.is_small() && n.small_val() > 0 && n.small_val() < 32) return u32(8 * n.small_val());
    if (v.is(Op::ST, 3) && v[0].is_small() && v[0].small_val() > 0 && v[0].small_val() < 256) return u32(v[0].small_val());
    return max_bits(v);
}

u32 low_zero_bits(Value v) {
    if (v.is_int()) {
        Word256 w = word_of(v);
        if (w.is_zero()) return 256;
        for (u32 i = 0; i < 4; ++i)
            if (w.limb[i]) return i * 64 + u32(__builtin_ctzll(w.limb[i]));
        return 256;
    }
    if (!v.is_expr()) return 0;
    BitsState& S = cx().state<BitsState>();
    if (const u32* r = S.low_zero.find(v); r && *r) return *r - 1;
    check_stack();
    u32 r = low_zero_bits_of(v);
    S.low_zero.put(v, r + 1);
    return r;
}

namespace {

u32 max_bits_of(Value v) {
    switch (v.op()) {
        case Op::LT: case Op::GT: case Op::SLT: case Op::SGT: case Op::EQ: case Op::ISZERO:
        case Op::BOOL: case Op::LE: case Op::GE: case Op::SLE: case Op::SGE:
            return 1;
        case Op::BYTE:
            return 8;
        case Op::CLZ:
            return 9;
        case Op::MASK_SHL: {
            // the fields as the evaluation reads them (eval.hpp clamp_field)
            auto clamp = [](i64 f) { return f > 4096 ? 4096 : f < -4096 ? -4096 : f; };
            if (v.size() == 4 && v[0].is_small() && !v[1].is_int() && !may_be_wide(v[3]) &&
                v[2] == alg::mul(Value::small(-1), v[1])) {
                // a field at an offset computed at runtime moved to the bit 0
                // (shl = -off: an element of a packed array): below 2^size for
                // every offset - one below 0 shortens the field by as much as
                // it moves it up, one past +-4096 leaves nothing
                const i64 size = clamp(v[0].small_val());
                return size <= 0 ? 0 : size > 256 ? 256 : u32(size);
            }
            if (v.size() != 4 || !v[0].is_small() || !v[1].is_small() || !v[2].is_small()) return 256;
            i64 size = clamp(v[0].small_val()), off = clamp(v[1].small_val()), shl = clamp(v[2].small_val());
            if (off < 0) {
                size += off;
                off = 0;
            }
            if (size <= 0) return 0;
            if (may_be_wide(v[3])) {
                // x has bits past 256: the field [off, off + size) is taken
                // whole and moved by shl, what lands below bit 256 is the
                // word (exec's mask_shl_wide; not bounded by x's bits)
                i64 top = off + size + shl;
                return top <= 0 ? 0 : top > 256 ? 256 : u32(top);
            }
            if (off >= 256 || shl >= 256 || shl <= -256) return 0;
            i64 top = off + size;
            i64 xb = max_bits(v[3]);
            if (xb < top) top = xb;
            if (top <= off) return 0;
            top += shl;
            if (top <= 0) return 0;
            return top > 256 ? 256 : u32(top);
        }
        case Op::AND: {
            u32 m = 256;
            for (Value a : v.args()) {
                u32 b = max_bits(a);
                if (b < m) m = b;
            }
            return m;
        }
        case Op::OR:
        case Op::XOR:
        case Op::MAX: {
            u32 m = 0;
            for (Value a : v.args()) {
                u32 b = max_bits(a);
                if (b > m) m = b;
                if (m == 256) break;
            }
            return m;
        }
        case Op::MIN: {
            u32 m = 256;
            for (Value a : v.args()) {
                u32 b = max_bits(a);
                if (b < m) m = b;
            }
            return m;
        }
        case Op::SHR: {
            if (v.size() != 2) return 256;
            u32 xb = max_bits(v[1]);
            if (auto k = small_field(v[0])) return *k >= xb ? 0 : xb - *k;
            return xb;
        }
        case Op::DIV:
            return v.size() == 2 ? max_bits(v[0]) : 256;
        case Op::MOD: {
            if (v.size() != 2) return 256;
            u32 a = max_bits(v[0]), b = max_bits(v[1]);
            return a < b ? a : b;
        }
        case Op::ADD: {
            // non-negative terms (MUL with a negative coefficient wraps)
            u32 m = 0;
            for (Value a : v.args()) {
                if (a.is_int() && int_sign(a) < 0) return 256;
                if (a.is(Op::MUL) && a[0].is_int() && int_sign(a[0]) < 0) return 256;
                u32 b = max_bits(a);
                if (b > m) m = b;
            }
            u32 n = v.size();
            u32 extra = 32 - u32(__builtin_clz((n - 1) | 1));  // bits of the term count
            u32 r = m + extra;
            return r >= 256 ? 256 : r;
        }
        case Op::MUL: {
            u32 s = 0;
            for (Value a : v.args()) {
                if (a.is_int() && int_sign(a) < 0) return 256;
                s += max_bits(a);
                if (s >= 256) return 256;
            }
            return s;
        }
        case Op::STORAGE: {
            if (v.size() != 3) return 256;
            auto size = small_field(v[0]);
            if (!size || !v[1].is_small() || v[1].small_val() < 0) return 256;
            u32 r = *size > 256 ? 256 : *size;
            // the bits from off of a bytes' decoded length: below 2^255 (LENGTH)
            if (v[2].is(Op::LENGTH, 1)) {
                const i64 off = v[1].small_val();
                const u32 top = off >= 255 ? 0 : u32(255 - off);
                if (top < r) r = top;
            }
            return r;
        }
        case Op::LENGTH:
            // a bytes' length decoded (simplify/passes.cpp: (s & (256 *
            // iszero(s & 1) - 1)) >> 1, exec's bytes_length): the slot's word /
            // 2 or its low byte / 2
            return 255;
        default:
            return 256;
    }
}

u32 low_zero_bits_of(Value v) {
    switch (v.op()) {
        case Op::MASK_SHL: {
            if (v.size() != 4 || !v[1].is_small() || !v[2].is_small()) return 0;
            i64 z = v[1].small_val() + v[2].small_val();
            if (z <= 0) return 0;
            return z > 256 ? 256 : u32(z);
        }
        case Op::MUL: {
            u32 s = 0;
            for (Value a : v.args()) {
                s += low_zero_bits(a);
                if (s >= 256) return 256;
            }
            return s;
        }
        case Op::ADD: {
            u32 m = 256;
            for (Value a : v.args()) {
                u32 b = low_zero_bits(a);
                if (b < m) m = b;
                if (!m) break;
            }
            return m;
        }
        case Op::AND: {
            u32 m = 0;
            for (Value a : v.args()) {
                u32 b = low_zero_bits(a);
                if (b > m) m = b;
            }
            return m;
        }
        case Op::MAX:
        case Op::MIN:  // (r12: one of them)
        case Op::OR: {
            u32 m = 256;
            for (Value a : v.args()) {
                u32 b = low_zero_bits(a);
                if (b < m) m = b;
            }
            return m;
        }
        case Op::SHL: {
            if (v.size() != 2) return 0;
            if (auto k = small_field(v[0])) {
                u32 r = *k + low_zero_bits(v[1]);
                return r > 256 ? 256 : r;
            }
            return 0;
        }
        default:
            return 0;
    }
}

}  // namespace

}  // namespace pan::alg
