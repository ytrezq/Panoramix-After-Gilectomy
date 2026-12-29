// The printed accesses (python storage.py: form, field, element, raw).
#include "algebra/construct.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

Value st_form(i64 size, Value loc, std::optional<i64> width) {
    return mk(Op::ST, small(size), loc, width ? small(*width) : None);
}

Value sv_form(u32 var) { return mk(Op::SV, Value::name(NameKind::STORVAR, var)); }

namespace {

// a member's or a field's number: small enough for its bits
constexpr i64 FIELD_MAX = i64(1) << 40;

// (offset from the start of the elements, the steps after it)
std::pair<Value, std::span<const Step>> element_offset(std::span<const Step> st) {
    if (!st.empty() && st[0].kind == Step::Kind::Off) return {st[0].e, st.subspan(1)};
    return {small(0), st};
}

i64 mod256(i64 n) { return ((n % 256) + 256) % 256; }

// python field(): the bits [off, off + size) of the slot bit / 256 from base -
// the whole word at the bit 0 as base itself, when whole
Value field(Value base, i64 bit, i64 size, Value off, bool whole) {
    if (!off.is_small()) return Value();
    const i64 o = off.small_val();
    if (o < -FIELD_MAX || o > FIELD_MAX) return Value();
    const i64 n = bit + o;
    if (n == 0 && size == 256 && whole) return st_form(256, base, 256);
    // (the bits of a member of a struct: from the struct's base, as its words')
    if (base.is(Op::SF, 2) && base[1].is_small())
        return st_form(size, mk(Op::SF, base[0], small(base[1].small_val() + n)), 256 - mod256(n));
    return st_form(size, mk(Op::SF, base, small(n)), 256 - mod256(n));
}

// the bits [off, off + size) of a word-wide form, moved to the bit 0 - as
// STORAGE reads them (off < 0: the low size bits moved left)
Value bits_of(Value size, Value off, Value whole) {
    if (off.is_small() && off.small_val() < 0) return alg::mask(size, small(0), small(-off.small_val()), whole);
    return alg::mask(size, off, off.is_small() ? small(-off.small_val()) : alg::mul(small(-1), off), whole);
}

// the bits [off, off + size) of a slot of an array's data that are no
// element's - a slot several elements are packed in, copied, cleared, or
// changed whole by the code - as those of the word there: base.words[i]
Value data_word(Value base, std::span<const Step> st, i64 size, Value off) {
    const auto [e, rest] = element_offset(st);
    if (!rest.empty()) return Value();
    const Value w = mk(Op::SW, base, e);
    return off.is_small() ? field(w, 0, size, off, true) : bits_of(small(size), off, st_form(256, w, 256));
}

// a form that is (bits of) a word of an array's data
bool in_word(Value v) {
    if (v.is(Op::MASK_SHL, 4)) v = v[3];
    if (!v.is(Op::ST, 3)) return false;
    const Value at = v[1].is(Op::SF, 2) ? v[1][0] : v[1];
    return at.is(Op::SW, 2);
}

Value element(const FormCtx& c, Value base, u32 t, std::span<const Step> st, i64 size, Value off) {
    check_stack();
    const StorageType& T = c.types[t];
    const u32 et = T.elem;
    const auto [e, rest] = element_offset(st);
    const u16 width = c.types.elem_width(et);
    if (width < 256 && rest.empty()) {
        const Value i = packed(e, off, small(size));
        if (i.nil() || size != width) return Value();
        return st_form(size, mk(Op::SI, base, i), width);
    }
    const Lin l = linear(e);
    const EvmInt stride = EvmInt::from_u64(T.stride);
    if (!pymod(l.stride, stride).is_zero()) return Value();
    Value index;
    if (!l.stride.is_zero()) {
        index = l.stride == stride ? l.index : alg::mul(floordiv(l.stride, stride).value(), l.index);
        const EvmInt q = floordiv(l.c, stride);
        if (!q.is_zero()) index = alg::add(index, q.value());
    } else {
        index = floordiv(l.c, stride).value();
    }
    const EvmInt member = pymod(l.c, stride);
    Steps r;
    if (!member.is_zero()) {
        if (!member.fits_i64() || member.to_i64() > FIELD_MAX) return Value();
        r.push_back(Step{Step::Kind::Off, member.value(), false});
    }
    r.insert(r.end(), rest.begin(), rest.end());
    return form(c, mk(Op::SI, base, index), et, r, size, off);
}

}  // namespace

Value form(const FormCtx& c, Value base, u32 t, std::span<const Step> st, i64 size, Value off) {
    check_stack();
    const StorageType& T = c.types[t];
    using K = StorageType::Kind;
    // from the start of an array's data: an element, a word of it (and of an
    // element of one slot that is an array itself, the word of the outer one)
    auto in_data = [&](std::span<const Step> from) -> Value {
        const Value v = c.words && element_offset(from).second.empty() ? Value() : element(c, base, t, from, size, off);
        if (!v.nil() && !(T.stride == 1 && in_word(v))) return v;
        const Value w = data_word(base, from, size, off);
        return w.nil() ? v : w;
    };
    if (c.words && T.kind == K::Struct && (st.empty() || st[0].kind == Step::Kind::Off))
        if (const Value v = data_word(base, st, size, off); !v.nil()) return v;
    if (st.empty()) {
        if (T.kind == K::Value) {
            const i64 width = T.width;
            if (is_small(off, 0) && size <= width) return st_form(size, base, width);
            if (off.is_small() && off.small_val() > 0 && off.small_val() + size <= width)
                return alg::mask(size, off.small_val(), -off.small_val(), st_form(width, base, width));
        }
        // (the low bits of a word of fields are a field's, not the length)
        if (T.kind == K::Array && is_small(off, 0) && (size == 256 || !T.fields))
            return st_form(size, mk(Op::SL, base), 256);
        // (bits of a length no code writes on their own: arithmetic on the
        // length - `length >> 1`, a majority of it -, no field beside it)
        if (T.kind == K::Array && !T.fields && off.is_small() && off.small_val() > 0 && off.small_val() + size <= 256)
            return alg::mask(size, off.small_val(), -off.small_val(), st_form(256, mk(Op::SL, base), 256));
        if (T.kind == K::Bytes && is_small(off, 0)) return st_form(size, base, 256);
        if (T.kind == K::Fixed) return in_data({});
        // (the first word of a struct of more slots is its .field_0)
        return field(base, 0, size, off, !(T.kind == K::Struct && T.slots != std::optional<u64>(1)));
    }
    // the steps `rest` from the member at m slots, of its type: NIL when it
    // has none there that is more than words
    auto member = [&](i64 m, std::span<const Step> rest) -> Value {
        for (const StorageMember& x : T.members)
            if (i64(x.slot) == m) return form(c, mk(Op::SF, base, small(256 * m)), x.type, rest, size, off);
        return Value();
    };
    const Step& s = st[0];
    switch (s.kind) {
        case Step::Kind::Map:
            // (an element hashed in the mapping's order only)
            if (T.kind != K::Mapping) return member(0, st);
            if (T.slot_first != s.slot_first) return Value();
            return form(c, mk(Op::SI, base, s.e), T.elem, st.subspan(1), size, off);
        case Step::Kind::Blen: {
            if (T.kind != K::Bytes) return member(0, st);
            if (st.size() > 1) return Value();
            const Value loc = st_form(256, mk(Op::SBL, base), 256);
            if (is_small(off, 0) && size == 256) return loc;
            if (off.is_small() && off.small_val() < 0) return alg::mask(size, 0, -off.small_val(), loc);
            return alg::mask(small(size), off, alg::mul(small(-1), off), loc);
        }
        case Step::Kind::Data: {
            if (T.kind == K::Bytes) {
                const auto [e, rest] = element_offset(st.subspan(1));
                if (!rest.empty()) return Value();
                return field(mk(Op::SI, base, e), 0, size, off, true);
            }
            if (T.kind != K::Array) return member(0, st);
            return in_data(st.subspan(1));
        }
        case Step::Kind::Off: {
            if (T.kind == K::Fixed) return in_data(st);
            // (the elements from the place on, beside what its type says: the
            // fixed array its member 0 is)
            auto elements = [&]() -> Value {
                const bool fixed = !T.members.empty() && T.members[0].slot == 0 && c.types[T.members[0].type].kind == K::Fixed;
                return fixed ? member(0, st) : Value();
            };
            if (s.e.is_int()) {
                if (!s.e.is_small() || s.e.small_val() < -FIELD_MAX || s.e.small_val() > FIELD_MAX) return Value();
                const i64 m = s.e.small_val();
                // (a member that is a mapping, an array, a bytes: from its type)
                if (const Value v = m > 0 ? member(m, st.subspan(1)) : Value(); !v.nil()) return v;
                if (const Value v = T.kind != K::Struct ? elements() : Value(); !v.nil()) return v;
                if (st.size() > 1 || T.kind == K::Value || (m <= 0 && T.kind != K::Struct)) return Value();
                // (the words of a struct - those past a mapping, an array or a
                // bytes it starts with too - by their bits)
                return field(base, 256 * m, size, off, true);
            }
            return elements();
        }
    }
    return Value();
}

// ---- raw ------------------------------------------------------------------------------

Value data_place(Value slot) {
    // (the slot hashed, of a hash of one word)
    auto of = [](Value h) {
        const Value part = h.is(Op::SHA3, 1) ? h[0].is(Op::DATA, 1) ? h[0][0] : h[0] : Value();
        return !part.nil() && is_word(part) && !word(part).is_int() ? word(part) : Value();
    };
    if (const Value x = of(slot); !x.nil()) return mk(Op::SW, mk(Op::SR, x), small(0));
    if (!slot.is(Op::ADD)) return Value();
    Value x;
    SmallVec<Value, 8> rest;
    for (Value t : slot.args()) {
        const Value h = of(t);
        // (a sum over two of them, one's distance from another: a number)
        if (!h.nil() && !x.nil()) return Value();
        if (h.nil()) rest.push_back(t);
        else x = h;
    }
    return x.nil() ? Value() : mk(Op::SW, mk(Op::SR, x), alg::add(rest.span()));
}

Value raw_place(Value slot) {
    const Value p = data_place(slot);
    return p.nil() ? mk(Op::SR, slot) : p;
}

Value raw_read(Value size, Value off, Value idx) {
    if (idx.is(Op::LENGTH, 1)) {
        // the length of a bytes, decoded (solidity's), of the slot
        const Value key = idx[0].is(Op::LOC, 1) ? idx[0][0] : idx[0];
        const Value length = st_form(256, mk(Op::SBL, mk(Op::SR, key)), 256);
        if (is_small(off, 0) && is_small(size, 256)) return length;
        return bits_of(size, off, length);
    }
    if (idx.is(Op::LOC, 1)) idx = idx[0];
    const Value base = raw_place(idx);
    if (!size.is_small()) return bits_of(size, off, st_form(256, base, 256));
    const i64 sz = size.small_val();
    if (is_small(off, 0)) return st_form(sz, base, 256);
    // (bits of the slot only: STORAGE reads none past its 256th)
    if (off.is_small() && off.small_val() > 0 && off.small_val() < 256)
        return st_form(sz, mk(Op::SF, base, off), 256 - off.small_val());
    if (off.is_small() && off.small_val() < 0) return alg::mask(sz, 0, -off.small_val(), st_form(sz, base, 256));
    return bits_of(size, off, st_form(256, base, 256));
}

Value raw_target(Value size, Value off, Value idx) {
    if (idx.is(Op::LENGTH)) throw Unsupported("storage: a write of the length of a bytes");
    if (idx.is(Op::LOC, 1)) idx = idx[0];
    if (!size.is_small()) return Value();
    const Value base = raw_place(idx);
    const i64 sz = size.small_val();
    if (is_small(off, 0)) return st_form(sz, base, 256);
    if (off.is_small() && off.small_val() > 0 && off.small_val() < 256)
        return st_form(sz, mk(Op::SF, base, off), 256 - off.small_val());
    return Value();
}

}  // namespace pan::storage::detail
