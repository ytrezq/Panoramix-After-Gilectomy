// A packed array copied out of the storage, element by element (round 12, T15;
// DESIGN.md "Loops and whiles"). An array of a type narrower than half a word is
// kept 256 / n to a slot, and the loop that writes its elements to memory, a
// word each, goes through two variables beside the place it writes, the slot
// and the byte in it:
//
//   while idx < end:
//       mem[idx] = uint32(stor[base + t] / 256**s)
//       idx = idx + 32
//       t = t + (s + 7) / 32
//       s = (s + 4) * (1 - (s + 7) / 32)
//     ->  mem[p len 32 * n] = uint32[](packed stor[base len n])
//
// What the two become is proven by their numbers, not by their shape: the byte
// s reads nothing of the loop but itself, so from its start - a number - each
// next one is a number, and so is what t gets with it; once s is back to its
// start, t one slot further, the same steps repeat. In between, the elements
// read must be the next ones, one after the other: the bits n * (e % (256 / n))
// of the slot e / (256 / n), e from 0 on - or from 1 on past the first element,
// that the line before the loop wrote just below (`first`: that line).
//
// Exact: the loop writes memory alone, so every iteration reads the storage as it
// was; the values are the array's by the numbers above, as many as the counter's
// trips; the counter's last value is known, and the slot's and the byte's are read
// by nothing after the loop (Live) - else the loop stays. The slots past the last
// element that the value names (as many slots as elements) are read by the text
// alone: `packed` reads the first ones.
#include "loops/internal.hpp"

#include <algorithm>

#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"

namespace pan::loops::detail {

namespace {

Value small(i64 x) { return Value::small(x); }

Value word_of_line(Value v) { return v.is(Op::SIZED, 2) && v[0] == small(32) ? v[1] : v; }

// two words the same, or the same bits of one word (a field of a slot, those
// of the slot's word)
bool same_word(Value a, Value b) {
    if (a == b) return true;
    const auto x = mem::as_clean_word(a), y = mem::as_clean_word(b);
    return x && y && x->kind == y->kind && x->bits == y->bits && x->word == y->word;
}

// v with the variable's value a number
Value at_number(Value v, Value name, Value number) {
    Subst s;
    s.add(name, number);
    return s(v);
}

}  // namespace

bool packed_shape(Value w) {
    if (!w.is(Op::WHILE, 4) || !w[1].is_list() || w[1].size() != 2 || !w[3].is_list() || w[3].size() != 3) return false;
    const Value sm = w[1][0], next = w[1][1];
    return sm.is(Op::SETMEM, 2) && sm[0].is(Op::RANGE, 2) && sm[0][1] == small(32) && !sm[0][0].has_flags(F_MEM) && sm[1].has_flags(F_STORAGE) &&
           next.is(Op::CONTINUE, 2) && next[0] == w[2] && next[1].is_list() && next[1].size() == 3;
}

Value packed_copy(Value w, const Induction& ind, Value line_before, const std::function<bool(Value)>& read_after, bool& first) {
    first = false;
    if (!packed_shape(w) || ind.trips.nil() || ind.step != small(32) || ind.bound.has_flags(F_MEM)) return Value();
    const Value sv = w[3], sm = w[1][0], next = w[1][1];
    // the value: how it is read, the outermost first; the field of the slot
    struct Read {
        mem::WordKind kind;
        i64 bits;
    };
    SmallVec<Read, 2> reads;
    Value v = word_of_line(sm[1]);
    if (v.is(Op::BOOL, 1)) {
        reads.push_back(Read{mem::WordKind::Truth, 1});
        v = v[0];
    }
    i64 bits = 0;
    if (v.is(Op::SIGNEXTEND, 2) && v[0].is_small() && v[0].small_val() >= 0 && v[0].small_val() < 16) {
        bits = 8 * (v[0].small_val() + 1);
        reads.push_back(Read{mem::WordKind::Signed, bits});
        v = v[1];
        if (v.is(Op::MASK_SHL, 4) && v[0] == small(bits) && v[1] == small(0) && v[2] == small(0)) v = v[3];
    } else if (v.is(Op::MASK_SHL, 4) && v[0].is_small() && v[1] == small(0) && v[2] == small(0)) {
        bits = v[0].small_val();
        v = v[3];
    }
    if (bits < 8 || bits > 128 || bits % 8 || !v.is(Op::DIV, 2) || !v[1].is(Op::EXP, 2) || v[1][0] != small(256) || !v[0].is(Op::STORAGE, 3) ||
        v[0][0] != small(256) || v[0][1] != small(0))
        return Value();
    const Value slot = v[0][2], byte = v[1][1];
    // the variables: the counter's, the slot's, the byte's - the last two
    // stepping as said, read by nothing after the loop
    SmallVec<Value, 8> names;
    setvar_names(sv, names);
    if (names.size() != 3) return Value();
    Value s, t;
    for (Value n : names) {
        if (n == ind.var) continue;
        if (reads_name(byte, n)) s = n;
        else t = n;
    }
    if (s.nil() || t.nil() || !reads_name(slot, t) || reads_name(byte, t) || reads_name(byte, ind.var) || reads_name(slot, ind.var) || read_after(s) ||
        read_after(t))
        return Value();
    auto of = [](Value setvars, Value n) {
        for (Value l : setvars.args())
            if (l.is(Op::SETVAR, 2) && l[0] == n) return l[1];
        return Value();
    };
    const Value s0 = of(sv, s), t0 = of(sv, t), s1 = of(next[1], s), t1 = of(next[1], t);
    if (s0.nil() || t0.nil() || s1.nil() || t1.nil() || !s0.is_small() || reads_any(t0, names.span()) || reads_name(s1, t) || reads_name(s1, ind.var) ||
        reads_name(t1, ind.var))
        return Value();
    // one slot's elements, by their numbers
    const i64 per = 256 / bits, bytes = bits / 8;
    const Value base0 = alg::sub(at_number(slot, s, s0), t), t_step = alg::sub(t1, t);
    if (reads_any(base0, names.span())) return Value();
    Value at = s0;
    i64 passed = 0, from = 0;  // the slots passed; the first element's number
    for (i64 k = 0; k <= per; ++k) {
        poll();
        if (!at.is_small() || at.small_val() < 0 || at.small_val() > 32) return Value();
        const Value o = at_number(byte, s, at), more = alg::sub(alg::sub(at_number(slot, s, at), t), base0);
        if (!o.is_small() || !more.is_small() || o.small_val() < 0 || o.small_val() % bytes || o.small_val() / bytes >= per) return Value();
        const i64 element = (passed + more.small_val()) * per + o.small_val() / bytes;
        if (k == 0) from = element;
        if (element != from + k) return Value();
        if (k == per && (at != s0 || passed != 1)) return Value();
        const Value step = at_number(t_step, s, at);
        if (!step.is_small()) return Value();
        passed += step.small_val();
        at = at_number(s1, s, at);
    }
    if (from != 0 && from != 1) return Value();
    // the place, as the loop starts; the slots the elements are in
    Subst starts;
    for (Value l : sv.args()) starts.add(l[0], l[1]);
    const Value p = starts(sm[0][0]), base = alg::add(t0, base0);
    if (reads_any(p, names.span()) || alg::const_diff(at_number(sm[0][0], ind.var, alg::add(ind.var, small(32))), sm[0][0]) != std::optional<Value>(small(32)))
        return Value();
    auto read = [&](Value words) {
        for (usize k = reads.size(); k-- > 0;) words = mem::words(reads[k].kind, reads[k].bits, words);
        return words;
    };
    Value place = p, count = ind.trips;
    if (from == 1) {
        // (the first element, in the line before)
        place = alg::sub(p, small(32));
        const Value one = read(mem::words(mem::WordKind::Packed, bits, mk(Op::STORAGE_RANGE, base, small(1))));
        if (line_before.nil() || !line_before.is(Op::SETMEM, 2) || line_before[0] != mem::make_range(place, small(32)) ||
            !same_word(word_of_line(line_before[1]), word_of_line(one)))
            return Value();
        count = alg::add(count, small(1));
        first = true;
    }
    const Value set = mk(Op::SETMEM, mem::make_range(place, alg::mul(small(32), count)),
                         read(mem::words(mem::WordKind::Packed, bits, mk(Op::STORAGE_RANGE, base, count))));
    if (reads_any(set, names.span())) return Value();
    cx().pcs.inherit(set, sm);
    return set;
}

}  // namespace pan::loops::detail
