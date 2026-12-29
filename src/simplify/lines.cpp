// Lines: their operands' kinds, the walk of simplify_exps, the line-level
// rules of python's simplify_exp / cleanup_mems (no bytes of data: None,
// writes of nothing dropped).
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

#include <algorithm>
#include <array>

#include "algebra/construct.hpp"
#include "algebra/linear.hpp"
#include "algebra/masks.hpp"
#include "algebra/ranges.hpp"
#include "core/context.hpp"
#include "evm/precompiles.hpp"
#include "core/evmint.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"

namespace pan::simplify {

namespace {

struct LineState final : ModuleState {
    Memo<Value, Value> line, trace;
    void clear_caches() override {
        line.clear();
        trace.clear();
    }
};

// the run's flags: kept through a compaction (their entry lines imported)
struct RunState final : ModuleState {
    RunFlags flags;
    Value next_entry;
    bool compact_prepare(Importer& imp) override {
        next_entry = flags.entry_lines.nil() ? Value() : imp(flags.entry_lines);
        return true;
    }
    void compact_commit() noexcept override {
        flags.entry_lines = next_entry;
        flags.exact_done = 0;
    }
    void compact_abort() noexcept override { next_entry = Value(); }
};

LineState& lst() { return cx().state<LineState>(); }

bool is_int(Value v, i64 x) { return v.is_small() && v.small_val() == x; }

// bytes of none (python: a mem of length 0 is None in a data's place)
bool no_bytes(Value b) {
    if (b.is_none()) return true;
    if (b.is(Op::MEM, 1) && b[0].is(Op::RANGE, 2) && is_int(b[0][1], 0)) return true;
    if (b.is(Op::SIZED, 2) && is_int(b[0], 0)) return true;
    if (b.is(Op::DATA) && b.size() == 0) return true;
    if ((b.is(Op::CALLDATA_BYTES, 2) || b.is(Op::CODE_BYTES, 2)) && is_int(b[1], 0)) return true;
    if (b.is(Op::RETURNDATA_BYTES, 3) && is_int(b[2], 0)) return true;
    return false;
}

// A value's adjacent bytes in two parts - SIZED(a, x) SIZED(b, y), together
// the a + b low bytes of one field of a value in its place: x's low 8a bits
// moved up 8b OR y's low 8b bits is one mask, not moved (alg::bor merges
// two fields of one value) - as that field, SIZED(a + b, w): the same
// bytes. mem::concat merges such parts when their masks have the field's
// sizes; a mask narrowed since by the value's range, or a part of zeroes
// where the value's bits are zero, keeps them apart - a word written across
// where a call's selector goes, its 28 and 4 bytes apart: UniswapV3Pool's
// collectProtocol, `Bytes(28, uint96(_10 >> 32)), Bytes(4, uint32(_10))`
// (uint128(_10)); a bytes4 param's word, `Bytes(28, Mask(32, 224, p) >>
// 32), Bytes(4, 0)` (Mask(32, 224, p)). Words only (a part that is bytes,
// a read of memory, stays), a field in its place only (a value moved up
// stays apart: packed data). Two reads of one storage slot likewise
// (storage_fields).

// The parts SIZED(a, x) SIZED(b, y) of two reads of one storage slot, x's
// field right above y's and y's b bytes wide: the one read of both fields
// (a storage read masked is a narrower read, so alg::bor sees no masks of
// one value - OpenZeppelin's TokenTimelock, `Bytes(28, beneficiary >> 32),
// Bytes(4, uint32(beneficiary))`). The same storage at the same line: the
// bytes are the read's - x's low 8a bits (min(its size, 8a)) above y's 8b.
// NIL when they aren't that.
Value storage_fields(Value x, Value y, i64 a, i64 b) {
    if (!x.is(Op::STORAGE, 3) || !y.is(Op::STORAGE, 3) || x[2] != y[2]) return Value();
    if (!x[0].is_small() || !x[1].is_small() || !y[0].is_small() || !y[1].is_small()) return Value();
    const i64 xs = std::min<i64>(x[0].small_val(), 8 * a), xo = x[1].small_val();
    const i64 ys = y[0].small_val(), yo = y[1].small_val();
    if (ys != 8 * b || xo != yo + ys || xs <= 0 || yo < 0 || xo + xs > 256) return Value();
    return mk(Op::STORAGE, Value::small(xs + ys), Value::small(yo), x[2]);
}

// SIZED(a, x) SIZED(b, y) as the one field they are, SIZED(a + b, w) (see
// above); NIL when they aren't one
Value one_field(Value p, Value e) {
    if (!p.is(Op::SIZED, 2) || !e.is(Op::SIZED, 2) || !p[0].is_small() || !e[0].is_small() || mem::is_bytes(p[1]) ||
        mem::is_bytes(e[1]) || (p[1].is_int() && e[1].is_int()))
        return Value();
    const i64 a = p[0].small_val(), b = e[0].small_val();
    if (a <= 0 || b <= 0 || a + b > 32) return Value();
    Value w = alg::bor(alg::mask(8 * a, 0, 8 * b, p[1]), alg::mask(8 * b, 0, 0, e[1]));
    const alg::MaskShl f = alg::mask_view(w);
    if (w.is_int() || !f.concrete() || f.ishl() != 0 || f.x.is(Op::OR) || mem::is_bytes(f.x))
        w = storage_fields(p[1], e[1], a, b);
    return w.nil() ? Value() : mk(Op::SIZED, Value::small(a + b), w);
}

// A constant that ends with the zero bytes of a word, then the word's low
// bytes - SIZED(n, C), the last z bytes of C zero and the others not all,
// then a part of w = 32 - z bytes that is the low bytes of a word:
// SIZED(w, x) of a word x, or the last w bytes of a word of return data,
// calldata or code (as mem::concat reads zeroes before them: that word,
// masked) - as the constant without those zeroes, SIZED(n - z, C >> 8z),
// and the word, SIZED(32, its low w bytes): the same n + w bytes, the
// word's 32 being z zero bytes and its low w. A custom error with an
// address: the memory pass writes the address's masked word as 12 zero
// bytes and 20 bytes, and concat joins the zeroes to the selector's 4
// bytes before its own rule for zeroes and a word's low bytes sees them -
// `revert with Bytes(16, 0xd0103ae5000000000000000000000000), Bytes(20,
// x)`, the selector hidden, is `revert with 0xd0103ae5, address(x)`. A
// rule on the bytes, whatever their number (a 4-byte number after a
// constant of 32 bytes): nothing says which bytes a selector is. Not a
// constant of zeroes alone (concat's own rule), not a constant after it
// (concat joins constants), not bytes of memory (a mask of a memory word
// is the narrower read again). kept, word: the two parts; false when p
// and e aren't that.
bool constant_then_word(Value p, Value e, Value& kept, Value& word) {
    if (!p.is(Op::SIZED, 2) || !p[0].is_small() || !p[1].is_int()) return false;
    const auto width = mem::width_u64(e);
    if (!width || *width < 1 || *width > 31) return false;
    const i64 n = p[0].small_val(), w = i64(*width), z = 32 - w;
    if (n <= z || n > 32) return false;
    if (!is_int(alg::mask(8 * z, 0, 0, p[1]), 0)) return false;
    const Value rest = alg::mask(8 * (n - z), 8 * z, -8 * z, p[1]);
    if (!rest.is_int() || is_int(rest, 0)) return false;
    if (e.is(Op::SIZED, 2)) {
        if (mem::is_bytes(e[1]) || e[1].is_int()) return false;
        word = mk(Op::SIZED, Value::small(32), alg::mask(8 * w, 0, 0, e[1]));
    } else if (e.is(Op::RETURNDATA_BYTES) || e.is(Op::CALLDATA_BYTES) || e.is(Op::CODE_BYTES)) {
        const Value parts[] = {mk(Op::SIZED, Value::small(z), Value::small(0)), e};
        const Value m = mem::concat(parts);
        if (!m.is(Op::SIZED, 2) || !is_int(m[0], 32) || mem::is_bytes(m[1]) || m[1].is_int()) return false;
        word = m;
    } else {
        return false;
    }
    kept = mk(Op::SIZED, Value::small(n - z), rest);
    return true;
}

// A constant that ends with the zero bytes of a word, then bytes of memory
// that end that word - SIZED(n, C), the last z bytes of C zero and the
// others not all, then m bytes of memory at q, m = w + 32k with w = 32 - z
// (the memory's bytes end on a word: those after its first w are whole
// words) - as the constant without those zeroes, SIZED(n - z, C >> 8z), the
// word whose low w bytes are the w bytes at q, SIZED(32, W), and the rest
// of the memory, MEM(q + w, m - w) (none when m = w): the same n + m bytes,
// the word's 32 being z zero bytes and the w at q. A custom error with an
// address read from memory: the memory pass writes the address's masked
// word as 12 zero bytes and the 20 bytes of memory it was masked from (a
// mask of a memory word is the narrower read), and concat joins the zeroes
// to the selector's 4 bytes - `revert with Bytes(16,
// 0xa1726e40000000000000000000000000), mem[q len 20]`, the selector hidden,
// is `revert with 0xa1726e40, address(mem[q - 12])`. W is the word of
// memory at q - z masked to its low w bytes where q - z can't wrap (q at
// least z by its range, sound for every execution: a constant address, a
// bounded one) - its top z bytes are masked off whatever memory holds there
// and its low w bytes are those at q, below where the read ends (msize the
// same); else the w bytes at q as a number, MASK_SHL(8w, 0, 0, MEM(q, w))
// (a read of w bytes as a word is their number: the mask, a no-op on it,
// keeps it a word where bytes are read). A rule on the bytes, whatever
// their number, as constant_then_word's: nothing says which bytes are a
// selector. Not a constant of zeroes alone (zeroes then memory: the
// memory's own form), not memory whose bytes end within a word (m a
// multiple of 32: no word ends with them). kept, word, rest: the parts;
// false when p and e aren't that.
bool constant_then_memory(Value p, Value e, Value& kept, Value& word, Value& rest) {
    if (!p.is(Op::SIZED, 2) || !p[0].is_small() || !p[1].is_int()) return false;
    if (!e.is(Op::MEM, 1) || !e[0].is(Op::RANGE, 2) || !e[0][1].is_small()) return false;
    const i64 n = p[0].small_val(), m = e[0][1].small_val();
    if (m <= 0 || m > (i64(1) << 32) || m % 32 == 0) return false;
    const i64 w = m % 32, z = 32 - w;
    if (n <= z || n > 32) return false;
    if (!is_int(alg::mask(8 * z, 0, 0, p[1]), 0)) return false;
    const Value c = alg::mask(8 * (n - z), 8 * z, -8 * z, p[1]);
    if (!c.is_int() || is_int(c, 0)) return false;
    const Value q = e[0][0];
    Value x;
    if (alg::range(q, alg::Top::Word).lo >= EvmInt(z)) {
        const Value at = simplify_word(alg::sub(q, Value::small(z)));
        const Value y = alg::mask(8 * w, 0, 0, mk(Op::MEM, mem::make_range(at, Value::small(32))));
        // (the masked word as it is: not a form the algebra made another)
        if (y.is(Op::MASK_SHL, 4) && y[3].is(Op::MEM, 1)) x = y;
    }
    if (x.nil())
        x = mk(Op::MASK_SHL, Value::small(8 * w), Value::small(0), Value::small(0),
               mk(Op::MEM, mem::make_range(q, Value::small(w))));
    kept = mk(Op::SIZED, Value::small(n - z), c);
    word = mk(Op::SIZED, Value::small(32), x);
    rest = m == w ? Value()
                  : mk(Op::MEM, mem::make_range(simplify_word(alg::add(q, Value::small(w))), Value::small(m - w)));
    return true;
}

Value merged_parts(Value d) {
    if (!d.is(Op::DATA) || d.size() < 2) return d;
    // (r12: a part ends a word of the data where as many whole words are left
    // after it - or where no number says how many bytes are. One that ends
    // within a word is no word's low bytes, whatever is before it: a text's
    // word, then the 28 bytes of memory after it and the 4 of the next)
    SmallVec<bool, 16> ends_word;
    std::optional<u64> after = 0;
    for (u32 i = d.size(); i-- > 0;) {
        ends_word.push_back(!after || *after % 32 == 0);
        const auto w = mem::width_u64(d[i]);
        after = after && w ? std::optional<u64>(*after + *w) : std::nullopt;
    }
    std::reverse(ends_word.begin(), ends_word.end());
    SmallVec<Value, 8> out;
    bool changed = false;
    for (u32 i = 0; i < d.size(); ++i) {
        out.push_back(d[i]);
        // (a part made joins the part before it in turn: a word's low bytes
        // in two parts, then the constant that ends with its zeroes)
        while (out.size() >= 2) {
            const Value p = out[out.size() - 2], q = out[out.size() - 1];
            if (const Value f = one_field(p, q); !f.nil()) {
                out.pop_back();
                out.back() = f;
                changed = true;
                continue;
            }
            Value kept, word, rest;
            if (!ends_word[i]) break;
            if (constant_then_word(p, q, kept, word)) {
                out[out.size() - 2] = kept;
                out.back() = word;
                changed = true;
            } else if (constant_then_memory(p, q, kept, word, rest)) {
                out[out.size() - 2] = kept;
                out.back() = word;
                if (!rest.nil()) out.push_back(rest);
                changed = true;
            }
            break;
        }
    }
    if (!changed) return d;
    return out.size() == 1 ? out[0] : mk(Op::DATA, out.span());
}

// x a number or'ed with one field of a value, moved: the two
bool number_and_field(Value x, Value& number, Value& field) {
    if (!x.is(Op::OR, 2)) return false;
    const u32 i = x[0].is_int() ? 0 : 1;
    if (!x[i].is_int() || x[1 - i].is_int() || !alg::mask_view(x[1 - i]).concrete()) return false;
    number = x[i];
    field = x[1 - i];
    return true;
}

// (r12) A value whose bytes run over the edge of two parts, each part that
// value's bytes and, where they leave bytes of it, a number's: SIZED(a, C |
// x) SIZED(b, y | D), x's bits below 2^(8k) and C's low k bytes zero, D
// below 2^(8m) and y's bits from 8m up, SIZED(k, x) SIZED(b - m, y >> 8m)
// one field (one_field) - as C's a - k bytes, the field, D's m bytes: the
// same a + b bytes, the value whole. A text and an address packed one after
// the other and stored as words, `sha3(uint136(x >> 24) | 0x696e..6c6564 <<
// 136, Bytes(3, uint24(x)))`, is `sha3('interestEnabled', Bytes(20, x))`; the
// code of a proxy made for an address, `0x3d60..73 | uint24(x >> 136), x <<
// 120 | 0x5af4..f3`, is `0x3d60..73, x, 0x5af4..f3`. A rule on the bytes:
// nothing says what they are. before, field, after: the parts (NIL: none).
bool over_edge(Value p, Value e, Value& before, Value& field, Value& after) {
    if (!p.is(Op::SIZED, 2) || !e.is(Op::SIZED, 2) || !p[0].is_small() || !e[0].is_small()) return false;
    const i64 a = p[0].small_val(), b = e[0].small_val();
    if (a <= 0 || b <= 0 || a > 32 || b > 32) return false;
    i64 k = a, m = 0;
    Value x = p[1], y = e[1], number, part;
    before = after = Value();
    if (number_and_field(x, number, part)) {
        k = (alg::mask_view(part).hi() + 7) / 8;
        if (k <= 0 || k >= a || !is_int(alg::mask(8 * k, 0, 0, number), 0)) return false;
        before = mk(Op::SIZED, Value::small(a - k), alg::mask(8 * (a - k), 8 * k, -8 * k, number));
        x = part;
    }
    if (number_and_field(y, number, part)) {
        m = alg::mask_view(part).lo() / 8;
        if (m <= 0 || m >= b || !is_int(alg::mask(256 - 8 * m, 8 * m, -8 * m, number), 0)) return false;
        after = mk(Op::SIZED, Value::small(m), number);
        y = alg::mask(8 * (b - m), 8 * m, -8 * m, part);
    }
    field = one_field(mk(Op::SIZED, Value::small(k), x), mk(Op::SIZED, Value::small(b - m), y));
    return !field.nil();
}

// A call's params (the bytes after its selector) are read by the callee as
// 32-byte words from their start: parts of a word value that straddle
// those words - stores that overlap, 12 zero bytes, a word moved up 96 bits,
// then the next word's low 20 bytes - cut where the words begin, and joined
// as the words they make (merged_parts' one_field). d itself when that
// gives more parts, or no fewer across a word's edge.
Value recut_words(Value d) {
    if (!d.is(Op::DATA) || d.size() < 2) return d;
    SmallVec<Value, 8> cut;
    u64 off = 0;
    u32 across = 0;  // (parts across a word's edge)
    bool any = false;
    for (Value e : d.args()) {
        const auto w = mem::width_u64(e);
        if (!w || *w == 0 || *w > 4096 || e.is(Op::ARR)) return d;
        const u64 lo = off, hi = off + *w;
        off = hi;
        const bool crosses = lo / 32 != (hi - 1) / 32;
        across += crosses;
        if (!crosses || !e.is(Op::SIZED, 2) || mem::is_bytes(e[1]) || *w > 32) {
            cut.push_back(e);
            continue;
        }
        for (u64 at = lo; at < hi;) {
            const u64 to = std::min(hi, (at / 32 + 1) * 32);
            auto piece = mem::slice(e, Value::small(i64(at - lo)), Value::small(i64(to - lo)));
            if (!piece) return d;
            cut.push_back(*piece);
            at = to;
        }
        any = true;
    }
    if (!any) return d;
    const Value m = merged_parts(mk(Op::DATA, cut.span()));
    const std::span<const Value> parts = m.is(Op::DATA) ? m.args() : std::span<const Value>(&m, 1);
    u64 o = 0;
    u32 across2 = 0;
    for (Value e : parts) {
        const auto w = mem::width_u64(e);
        if (!w) return d;
        across2 += o / 32 != (o + *w - 1) / 32;
        o += *w;
    }
    if (parts.size() > d.size() || across2 >= across) return d;
    return m;
}

// (r11) A word written with bits of its own read masked off, a mask of
// whole bytes counted by k (at most 32): `mem[p] = ~(256**k - 1) & mem[p]`
// clears the word's low k bytes and leaves the others as they are; `mem[p]
// = (256**k - 1) & mem[p]` clears its high 32 - k. The same write as the
// bytes cleared written zero, the others not written - `mem[p + 32 - k len
// k] = 0`, `mem[p len 32 - k] = 0`: what the memory pass keeps (a write
// whose value reads the bytes it writes is no piece of known bytes) and
// what the bytes a buffer ends with are once written (an encoder's last
// word of bytes cleared past their end, `mem[q + floor32(n)] =
// ~(256**(32 - n % 32) - 1) & mem[q + floor32(n)]`: the n % 32 bytes kept,
// the zeroes after them to the word's end - `mem[q + n len 32 - n % 32] =
// 0`). k's bounds by its range (ranges.hpp). (r12) Or by a number, the bytes
// kept read as they are: `mem[p] = mem[p len 17] << 120` is `mem[p + 17 len 15]
// = 0` (not a word's low bytes kept: `address(mem[p])`, a word cleaned). NIL:
// not such a write.
Value cleared_bytes(Value l) {
    if (!l[0].is(Op::RANGE, 2) || !is_int(l[0][1], 32)) return Value();
    Value v = l[1];
    if (v.is(Op::SIZED, 2) && is_int(v[0], 32)) v = v[1];
    // (the bits of a read that are kept, size of them from off up, moved up by
    // shl: a mask, or - all of them, moved to the top - the read times 2^shl)
    struct Kept {
        Value read;
        i64 size, off, shl;
    };
    std::optional<Kept> kept;
    if (const auto m = alg::as_mask(v); m && m->concrete())
        kept = Kept{m->x, m->isize(), m->ioff(), m->ishl()};
    else if (v.is(Op::MUL, 2) && v[0].is_int() && v[1].is(Op::MEM, 1) && v[1][0].is(Op::RANGE, 2) && v[1][0][1].is_small())
        if (const u32 up = alg::low_zero_bits(v[0]); up < 256 && v[0] == EvmInt::pow2(up).value())
            kept = Kept{v[1], 8 * v[1][0][1].small_val(), 0, i64(up)};
    if (kept && kept->read.is(Op::MEM, 1) && kept->read[0].is(Op::RANGE, 2) && kept->read[0][1].is_small()) {
        // (the word's bits from low up: those of the bytes that are there)
        const i64 low = kept->off + kept->shl, n = kept->read[0][1].small_val();
        const auto d = alg::const_diff(kept->read[0][0], l[0][0]);
        if (d && d->is_small() && kept->shl % 8 == 0 && low % 8 == 0 && low > 0 && low + kept->size == 256 &&
            kept->off + kept->size <= 8 * n && d->small_val() == 32 - n - kept->shl / 8) {
            const Value k = Value::small(low / 8);
            return mk(Op::SETMEM, mem::make_range(alg::add(l[0][0], Value::small(32 - low / 8)), k), mem::sized(k, Value::small(0)));
        }
    }
    if (!v.is(Op::AND, 2)) return Value();
    for (u32 s = 0; s < 2; ++s) {
        const Value x = v[1 - s];
        Value m = v[s];
        if (!(x.is(Op::MEM, 1) && x[0] == l[0])) continue;
        // ~(256**k - 1): the high bytes kept; 256**k - 1: the low ones
        const bool keeps_high = m.is(Op::NOT, 1);
        if (keeps_high) m = m[0];
        if (!(m.is(Op::ADD, 2) && is_int(m[0], -1) && m[1].is(Op::EXP, 2) && is_int(m[1][0], 256))) continue;
        const Value k = m[1][1];
        const alg::Range r = alg::range(k);
        if (r.lo.sign() < 0 || r.hi > EvmInt(32)) continue;
        const Value p = l[0][0];
        const Value n = keeps_high ? k : alg::sub(Value::small(32), k);
        const Value at = keeps_high ? alg::add(p, alg::sub(Value::small(32), k)) : p;
        return mk(Op::SETMEM, mem::make_range(at, n), mem::sized(n, Value::small(0)));
    }
    return Value();
}

// the line rules; NIL: drop the line
Value line_rules(Value l) {
    switch (l.op()) {
        case Op::SETMEM: {
            // a write of no bytes, a copy of memory onto itself: nothing changes
            if (l[0].is(Op::RANGE, 2) && is_int(l[0][1], 0)) return Value();
            if (!run_flags().msize && l[1].is(Op::MEM, 1) && l[1][0] == l[0]) return Value();
            // (r11) a word's bytes masked off: those bytes written zero
            if (!run_flags().msize)
                if (const Value z = cleared_bytes(l); !z.nil()) return line_rules(z).nil() ? Value() : z;
            if (!run_flags().msize)
                if (const Value z = loops::partial_word(l); !z.nil()) return line_rules(z).nil() ? Value() : z;
            // (the same: the bytes of a read of the range as its many bytes,
            // whole or masked to them - c00087's `mem[p + 296 len 28] =
            // uint224(mem[p + 296 len 28])`, a selector's write split)
            if (!run_flags().msize && l[0].is(Op::RANGE, 2) && l[0][1].is_small() && l[1].is(Op::SIZED, 2) &&
                l[1][0] == l[0][1]) {
                Value v = l[1][1];
                const i64 n = l[0][1].small_val();
                if (n > 0 && n < 32 && v.is(Op::MASK_SHL, 4) && is_int(v[0], 8 * n) && is_int(v[1], 0) &&
                    is_int(v[2], 0))
                    v = v[3];
                if (v.is(Op::MEM, 1) && v[0] == l[0]) return Value();
            }
            return l;
        }
        case Op::STORE_RANGE: {
            // no slot: nothing changes (nor msize: no byte read); one: a
            // STORE of its word (a read of memory stays one)
            if (l.size() != 3) return l;
            if (is_int(l[1], 0)) return Value();
            if (is_int(l[1], 1)) {
                const auto w = l[2].is_int() ? std::optional<Value>(l[2]) : mem::as_word(l[2]);
                if (w) return mk(Op::STORE, Value::small(256), Value::small(0), l[0], *w);
            }
            return l;
        }
        case Op::RETURN:
            if (no_bytes(l[0])) return mk(Op::STOP, std::span<const Value>{});
            if (Value d = merged_parts(l[0]); d != l[0]) return mk(Op::RETURN, d);
            return l;
        case Op::REVERT:
            if (!l[0].is_none() && no_bytes(l[0])) return mk(Op::REVERT, None);
            if (Value d = merged_parts(l[0]); d != l[0]) return mk(Op::REVERT, d);
            return l;
        case Op::LOG0:
        case Op::LOG1:
        case Op::LOG2:
        case Op::LOG3:
        case Op::LOG4:
            if (!l[0].is_none() && no_bytes(l[0])) {
                SmallVec<Value, 6> a(l.args());
                a[0] = None;
                return mk_like(l, a.span());
            }
            if (Value d = merged_parts(l[0]); d != l[0]) {
                SmallVec<Value, 6> a(l.args());
                a[0] = d;
                return mk_like(l, a.span());
            }
            return l;
        case Op::CALL:
        case Op::CALLCODE:
        case Op::DELEGATECALL:
        case Op::STATICCALL: {
            const u32 s = l.size() - 2, p = l.size() - 1;
            SmallVec<Value, 6> a(l.args());
            bool changed = false;
            if (!a[s].is_none() && no_bytes(a[s])) {
                a[s] = None;
                changed = true;
            }
            if (!a[p].is_none() && no_bytes(a[p])) {
                a[p] = None;
                changed = true;
            }
            // (package 18) a precompile is given its input: no selector
            // apart - one split off before the address was known joined again
            bool precompile = false;
            if (a[2].is_int())
                if (const auto addr = EvmInt(a[2]).to_u64()) precompile = evm_precompile(*addr);
            if (precompile && !a[s].is_none()) {
                const Value parts[] = {a[s], a[p]};
                a[p] = mem::concat(parts);
                a[s] = None;
                changed = true;
            }
            // the selector: the input's first 4 bytes, apart (python's
            // fname / fdata; the input is sel ++ params all the same)
            if (!precompile && a[s].is_none() && !a[p].is_none()) {
                Value d = a[p];
                if (auto w = mem::width_u64(d); w && *w == 4) {
                    a[s] = d;
                    a[p] = None;
                    changed = true;
                } else if (d.is(Op::DATA) && d.size() >= 2) {
                    bool arr = false;
                    for (Value e : d.args()) arr = arr || e.is(Op::ARR);
                    auto w0 = mem::width_u64(d[0]);
                    if (arr) {
                    } else if (w0 && *w0 == 4) {
                        a[s] = d[0];
                        a[p] = d.size() == 2 ? d[1] : mk(Op::DATA, d.args().subspan(1));
                        changed = true;
                    } else if (w0 && *w0 > 4) {
                        // (a first part wider than the selector: cut)
                        auto w = mem::width_of(d);
                        auto sel = mem::slice(d, Value::small(0), Value::small(4));
                        auto rest = w ? mem::slice(d, Value::small(4), *w) : std::nullopt;
                        if (sel && rest) {
                            a[s] = *sel;
                            a[p] = *rest;
                            changed = true;
                        }
                    }
                }
            }
            if (!a[s].is_none())
                if (Value d = recut_words(a[p]); d != a[p]) {
                    a[p] = d;
                    changed = true;
                }
            if (Value d = merged_parts(a[p]); d != a[p]) {
                a[p] = d;
                changed = true;
            }
            // a selector that is no constant but the first bytes of the
            // params' source, not memory (calldata sent on): the input whole,
            // one part - no function to name
            if (!a[s].is_none() && !a[p].is_none() && !(a[s].is(Op::SIZED, 2) && a[s][1].is_int()) &&
                !a[s].is(Op::MEM)) {
                const Value both = mem::concat(std::array<Value, 2>{a[s], a[p]});
                if (!both.is(Op::DATA) && !both.is(Op::MEM) && mem::is_bytes(both)) {
                    a[s] = None;
                    a[p] = both;
                    changed = true;
                }
            }
            return changed ? mk_like(l, a.span()) : l;
        }
        default: return l;
    }
}

}  // namespace

RunFlags& run_flags() { return cx().state<RunState>().flags; }

alg::Facts entry_floors() {
    const RunFlags& f = run_flags();
    if (f.entry_lines.is_list()) return floor_walk(alg::Facts{}, f.entry_lines);
    return f.called ? called_floors(*f.called) : alg::Facts{};
}

Value whole_values(Value d) {
    if (!d.is(Op::DATA) || d.size() < 2) return d;
    SmallVec<Value, 8> out;
    bool changed = false;
    for (Value e : d.args()) {
        Value before, field, after;
        if (out.empty() || !over_edge(out.back(), e, before, field, after)) {
            out.push_back(e);
            continue;
        }
        out.pop_back();
        if (!before.nil()) out.push_back(before);
        out.push_back(field);
        if (!after.nil()) out.push_back(after);
        changed = true;
    }
    if (!changed) return d;
    // (the number before the value may end with the zeros of its word:
    // merged_parts' constant_then_word)
    return out.size() == 1 ? out[0] : merged_parts(mk(Op::DATA, out.span()));
}

Arg arg_kind(Op op, u32 i) {
    switch (op) {
        case Op::IF:
        case Op::MERGED_IF: return i == 0 ? Arg::Expr : Arg::Trace;
        case Op::WHILE: return i == 0 ? Arg::Expr : i == 1 ? Arg::Trace : i == 2 ? Arg::Raw : Arg::Setvars;
        case Op::CONTINUE:
        case Op::LABEL:
        case Op::GOTO: return i == 0 ? Arg::Raw : Arg::Setvars;
        case Op::LOOP_PATH: return i == 0 ? Arg::Trace : Arg::Raw;
        case Op::BREAK:
        case Op::UNDEFINED:
        case Op::INVALID:
        case Op::STOP: return Arg::Raw;
        case Op::SETVAR: return i == 0 ? Arg::Raw : Arg::Expr;
        case Op::INTERNAL: return i == 1 ? Arg::Values : Arg::Raw;
        case Op::LEAVE: return Arg::Values;
        case Op::ASM: return i == 3 ? Arg::Values : Arg::Raw;
        case Op::CALL:
        case Op::CALLCODE:
        case Op::DELEGATECALL:
        case Op::STATICCALL:
        case Op::CREATE:
        case Op::CREATE2: return i == 0 ? Arg::Raw : Arg::Expr;
        case Op::PRECOMPILED: return i == 3 ? Arg::Expr : Arg::Raw;
        default: return Arg::Expr;
    }
}

Value mk_like_checked(Value orig, std::span<const Value> args) {
    Value n = mk_like(orig, args);
    if (n == orig) return n;
    return mem::keep_widths(orig, n);
}

Value rebuilt(Value orig, std::span<const Value> args) {
    return orig.is(Op::ADD) ? alg::add(args) : mk_like_checked(orig, args);
}

Value make_trace(std::span<const Value> lines) { return mk_trace(lines); }

Value append_lines(Value trace, std::span<const Value> more) {
    SmallVec<Value, 32> out(trace.args());
    if (const Value l = out.empty() ? Value() : out.back(); l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
        const auto ends = [](Value arm) { return (summary(arm).control & C_ENDS) != 0; };
        const bool t = ends(l[1]), e = ends(l[2]);
        if (t != e) {
            check_stack();
            const Value arm = append_lines(l[t ? 2 : 1], more);
            out.back() = mk_like(l, std::span<const Value>({l[0], t ? l[1] : arm, t ? arm : l[2]}));
            cx().pcs.inherit(out.back(), l);
            return mk_trace(out.span());
        }
    }
    for (Value x : more) out.push_back(x);
    return mk_trace(out.span());
}

namespace {

Value subst_rec(Value e, std::span<const Value> from, std::span<const Value> to, Memo<Value, Value>& memo) {
    if (e.is_name()) {
        for (usize i = 0; i < from.size(); ++i)
            if (from[i] == e) return to[i];
        return e;
    }
    if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
    if (const Value* r = memo.find(e)) return *r;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        Value n = subst_rec(a, from, to, memo);
        if (n != a) changed = true;
        args.push_back(n);
    }
    Value r = changed ? rebuilt(e, args.span()) : e;
    memo.put(e, r);
    return r;
}

}  // namespace

Value substitute(Value e, std::span<const Value> from, std::span<const Value> to) {
    if (from.empty() || !e.has_flags(F_VAR)) return e;
    Memo<Value, Value> memo;
    return subst_rec(e, from, to, memo);
}

void setvars_of(Value setvars, SmallVec<Value, 8>& names, SmallVec<Value, 8>& values) {
    if (!setvars.is_list()) return;
    for (Value sv : setvars.args())
        if (sv.is(Op::SETVAR, 2)) {
            names.push_back(sv[0]);
            values.push_back(sv[1]);
        }
}

bool assignments(Value line, SmallVec<Value, 8>& names, SmallVec<Value, 8>& values) {
    if (line.is(Op::SETVAR, 2)) {
        names.push_back(line[0]);
        values.push_back(line[1]);
        return true;
    }
    if (line.is(Op::CONTINUE, 2) || line.is(Op::GOTO, 2) || line.is(Op::LABEL, 2)) {
        setvars_of(line[1], names, values);
        return true;
    }
    return false;
}

u32 exp_size(Value e, u32 cap) {
    if (!e.is_expr() && !e.is_list()) return 1;
    u32 n = 1;
    SmallVec<Value, 32> todo;
    for (Value a : e.args()) todo.push_back(a);
    while (!todo.empty()) {
        if (n > cap) return n;
        Value v = todo.back();
        todo.pop_back();
        ++n;
        if (v.is_expr() || v.is_list())
            for (Value a : v.args()) todo.push_back(a);
    }
    return n;
}

Value simplify_line(Value line) {
    if (!line.is_expr()) return line;
    if (const Value* r = lst().line.find(line)) return *r;
    check_stack();
    const Op op = line.op();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (u32 i = 0; i < line.size(); ++i) {
        Value a = line[i];
        Value n = a;
        switch (arg_kind(op, i)) {
            case Arg::Expr: n = simplify_at(a, operand_pos(op, i, line.size())); break;
            case Arg::Trace: n = simplify_exps(a); break;
            case Arg::Setvars:
            case Arg::Values: {
                if (!a.is_list()) break;
                SmallVec<Value, 8> items;
                bool ch = false;
                for (Value x : a.args()) {
                    Value y = x;
                    if (x.is(Op::SETVAR, 2)) {
                        Value e = simplify_word(x[1]);
                        if (e != x[1]) y = mk(Op::SETVAR, x[0], e);
                    } else {
                        y = simplify_word(x);
                    }
                    if (y != x) ch = true;
                    items.push_back(y);
                }
                if (ch) n = mk_like(a, items.span());
                break;
            }
            case Arg::Raw: break;
        }
        if (n != a) changed = true;
        args.push_back(n);
    }
    Value r = changed ? mk_like_checked(line, args.span()) : line;
    r = line_rules(r);
    if (!r.nil() && r != line) cx().pcs.inherit(r, line);
    lst().line.put(line, r);
    return r;
}

Value simplify_exps(Value trace) {
    if (!trace.is_list()) return trace;
    if (const Value* r = lst().trace.find(trace)) return *r;
    SmallVec<Value, 32> out;
    bool changed = false;
    for (Value l : trace.args()) {
        poll();
        Value n = simplify_line(l);
        if (n != l) changed = true;
        if (!n.nil()) out.push_back(n);
    }
    Value r = changed ? mk_trace(out.span()) : trace;
    lst().trace.put(trace, r);
    return r;
}

}  // namespace pan::simplify
