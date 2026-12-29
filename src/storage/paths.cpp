// The accesses and the paths of their slots (python storage.py: find_accesses,
// hash_table / hash_constant, word, is_word, parse, steps, from_calldata,
// linear, packed).
#include <algorithm>
#include <bit>

#include "algebra/construct.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "exec/machine.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"
#include "storage/held.hpp"
#include "storage/htab_gen.hpp"  // (generated: the Makefile's STORAGE_HTAB)
#include "storage/internal.hpp"

namespace pan::storage::detail {

// ---- accesses ----------------------------------------------------------------------

namespace {

// a number of the code's arithmetic, or its low bits: no field of a word put
// beside another, which are or-ed (a store of those is split before)
bool computed_number(Value v) {
    while (v.is(Op::MASK_SHL, 4) && is_small(v[1], 0) && is_small(v[2], 0)) v = v[3];
    if (v.is(Op::MUL, 2)) return !alg::to_exp2(v[0]);
    return v.is(Op::ADD) || v.is(Op::MUL) || v.is(Op::DIV) || v.is(Op::MOD) || v.is(Op::EXP);
}

// what a range of n slots is for Accesses::side (one, none: a slot alone)
i64 slots_at_once(Value n) {
    if (!n.is_int()) return Accesses::kMany;
    return n.is_small() && n.small_val() > 1 ? n.small_val() : 0;
}

}  // namespace

void Accesses::add(const Access& a, Written w, bool cut, bool read, Range together, bool alone) {
    bool ins = false;
    u32& k = map_.slot(a.key(), &ins);
    if (ins) {
        list_.push_back(a);
        written_.push_back(w);
        whole_.push_back(!cut);
        read_.push_back(read);
        together_.push_back(together);
        alone_.push_back(alone);
        packed_.push_back(false);
        computed_.push_back(false);
        number_.push_back(false);
        side_.push_back(1);
        span_.push_back(1);
        k = u32(list_.size());
        return;
    }
    if (alone) alone_[k - 1] = true;
    if (together.off != together.end) {
        // (both hold the bits of the access)
        Range& t = together_[k - 1];
        t = t.off == t.end ? together : Range{std::max(t.off, together.off), std::min(t.end, together.end)};
    }
    if (!cut) whole_[k - 1] = true;
    if (read) read_[k - 1] = true;
    Written& cur = written_[k - 1];
    if (w == Written::Yes)
        cur = Written::Yes;
    else if (w == Written::Const && cur != Written::Yes)
        cur = Written::Const;
}

Value short_bytes(Value word) {
    if (!word.is_int()) return Value();
    const Word256 w = Word256::from_value(word);
    const u64 twice = w.limb[0] & 0xff;
    if (twice == 0 || twice % 2 || twice > 62) return Value();
    const Word256 past = Word256::of(256 - 4 * twice), bytes = pan::shr(past, w);
    // (nothing between them and the last byte)
    if (pan::bor(pan::shl(past, bytes), Word256::of(twice)) != w) return Value();
    return mk(Op::SIZED, small(i64(twice / 2)), bytes.to_value());
}

// the access of WORDS(kind, bits, STORAGE_RANGE(slot, n)), as many bits of the
// word at slot as each of the words gives
std::optional<Access> words_access(Value v) {
    if (!v.is(Op::WORDS, 3) || !v[2].is(Op::STORAGE_RANGE, 2) || !v[0].is_small() || !v[1].is_small()) return std::nullopt;
    switch (mem::WordKind(v[0].small_val())) {
        case mem::WordKind::Low:
        case mem::WordKind::Packed:  // (an array's: its first element, as each of the others)
        case mem::WordKind::Signed: return Access{v[1], Value::small(0), v[2][0]};
        case mem::WordKind::High: return Access{v[1], Value::small(256 - v[1].small_val()), v[2][0]};
        default: return std::nullopt;
    }
}

void Accesses::walk(Value v, Memo<Value, u8>& seen) {
    check_stack();
    // (not an ASM line's: --verbose's stacks are no accesses of the code's)
    if (!v.is_node() || !v.has_flags(F_STORAGE | F_WRITES) || v.is(Op::ASM)) return;
    if (v.is_expr() || v.is_list()) {
        if (!seen.add(v)) return;
        poll();
        if (v.is(Op::STORAGE, 3)) {
            add(Access{v[0], v[1], v[2]}, Written::No);
            beside(Access{v[0], v[1], v[2]}, 0);
        } else if (const auto a = words_access(v)) {
            // (r12: the words of slots each read as a value: a read of the
            // first one's, `address(stor5[k])`, as the loop read it)
            add(*a, Written::No);
            const bool values = mem::WordKind(v[0].small_val()) == mem::WordKind::Packed;
            if (values) pack(*a);
            // (so many values packed in fewer slots: nothing of those after it)
            beside(*a, values ? 0 : slots_at_once(v[2][1]));
            walk(v[2][0], seen);
            walk(v[2][1], seen);
            return;
        } else if (v.is(Op::STORAGE_RANGE, 2)) {
            // (the words of slots from slot on: a read of its first word -
            // a copy of a bytes' data, sha3 of its slot, is a read of its
            // data as the loop it was made from read it)
            add(Access{Value::small(256), Value::small(0), v[0]}, Written::No);
            beside(Access{Value::small(256), Value::small(0), v[0]}, slots_at_once(v[1]));
        } else if (v.is(Op::STORE_RANGE, 3)) {
            // (no access of its first slot alone: what the lines around say)
            if (const i64 n = slots_at_once(v[1]); v[0].is_int() && n != 0) stored_.push_back({v[0], n});
        } else if (v.is(Op::STORE, 4)) {
            // (the bits written as they are - the slot's word stored back - are
            // no variable written: read; but a field of the word stored back
            // as it is - a member of a struct copied back, the others
            // changed - is a variable written, its bits apart from the rest)
            const bool same = v[3] == mk(Op::STORAGE, v[0], v[1], v[2]) && v[0] == Value::small(256);
            const Written w = v[3].is_int() ? Written::Const : same ? Written::No : Written::Yes;
            add(Access{v[0], v[1], v[2]}, w, w != Written::Yes || cut_in_fields(v[3], v[2]), w == Written::No);
            beside(Access{v[0], v[1], v[2]}, 0);
            if (w == Written::Yes && computed_number(v[3])) compute(Access{v[0], v[1], v[2]});
            if (w != Written::No && !(is_small(v[3], 0) || is_small(v[3], 1) || alg::max_bits(v[3]) <= 1)) number(Access{v[0], v[1], v[2]});
        }
        for (Value c : v.children()) walk(c, seen);
        if (v.is_list()) numbers(v);
    }
}

// The numbers the lines side by side write in one slot, side by side in it
// too: the bits they cover together (Accesses::together); and the stores that
// aren't, with those beside them, one of the whole word (whole_word).
void Accesses::numbers(Value lines) {
    auto store = [](Value l) { return l.is(Op::STORE, 4) && l[0].is_small() && l[1].is_small(); };
    const std::span<const Value> ls = lines.args();
    for (usize i = 0; i < ls.size();) {
        if (!store(ls[i])) {
            ++i;
            continue;
        }
        SmallVec<Value, 8> parts, all;
        for (const Value slot = ls[i][2]; i < ls.size() && store(ls[i]) && ls[i][2] == slot; ++i) {
            all.push_back(ls[i]);
            if (ls[i][3].is_int()) parts.push_back(ls[i]);
        }
        auto by_offset = [](Value a, Value b) { return a[1].small_val() < b[1].small_val(); };
        std::stable_sort(all.begin(), all.end(), by_offset);
        i64 at = 0;
        for (Value l : all) at = l[1].small_val() == at && l[0].small_val() > 0 ? at + l[0].small_val() : -1;
        if (at != 256)
            for (Value l : all) add(Access{l[0], l[1], l[2]}, Written::No, true, false, {0, 0}, true);
        std::stable_sort(parts.begin(), parts.end(), by_offset);
        for (usize a = 0; a < parts.size();) {
            usize b = a + 1;
            i64 end = parts[a][1].small_val() + parts[a][0].small_val();
            for (; b < parts.size() && parts[b][1].small_val() == end; ++b) end += parts[b][0].small_val();
            const Range r{parts[a][1].small_val(), end};
            for (; a < b; ++a) add(Access{parts[a][0], parts[a][1], parts[a][2]}, Written::Const, true, false, r);
        }
    }
}

bool cut_in_fields(Value v, Value slot) {
    const simplify::EffectSummary& s = simplify::summary(v);
    if (s.control || (s.reads & simplify::S_GAS)) return false;
    if (!(s.reads & simplify::S_STORAGE)) return true;
    if ((s.reads_any & simplify::S_STORAGE) || s.stor_reads.nil()) return false;
    const Value whole = mk(Op::STORAGE, small(256), small(0), slot.is(Op::LOC, 1) ? slot[0] : slot);
    for (Value r : s.stor_reads.args())
        if (simplify::storage_may_alias(r, whole) != Tri::False) return false;
    return true;
}

void Accesses::find(Value trace) {
    Memo<Value, u8> seen;
    walk(trace, seen);
}

// ---- words of data ---------------------------------------------------------------------

bool is_bytes_expr(Value v) noexcept { return v.is_bytes() || (v.is_expr() && info(v.op()).sort == Sort::Bytes); }

Value word(Value e) {
    if (e.is(Op::SIZED, 2) && is_small(e[0], 32) && !is_bytes_expr(e[1])) return e[1];
    return e;
}

bool is_word(Value e) { return e.is(Op::SIZED, 2) && is_small(e[0], 32) && !is_bytes_expr(e[1]); }

bool from_calldata(Value e) {
    for (int depth = 0; depth < 64; ++depth) {
        if (e.is(Op::CALLDATALOAD) || e.is_name(NameKind::PARAM)) return true;
        if (!e.is(Op::MASK_SHL, 4)) return false;
        e = e[3];
    }
    return false;
}

// ---- the hash table --------------------------------------------------------------------
// keccak(w32(n)) n < DATA_SLOTS, keccak(w32(k) ++ w32(n)) (the key first)
// and keccak(w32(n) ++ w32(k)) (the slot first) k < MAP_KEYS, n < MAP_SLOTS:
// one table keyed by the order of the hash, sorted by (hash, order, n, key),
// key -1 for keccak(n) - made at build time (htab_gen.hpp, by
// tools/gen_storage_htab.cpp with exec's keccak, as the asm's
// tools/gen_htab.c), not by every process at its first lookup (~15 ms).

namespace {

constexpr u32 DATA_SLOTS = 4096, MAP_KEYS = 16, MAP_SLOTS = 64;
constexpr u32 MAX_DELTA = 1u << 16;

static_assert(htab::DATA_SLOTS == DATA_SLOTS && htab::MAP_KEYS == MAP_KEYS && htab::MAP_SLOTS == MAP_SLOTS &&
              htab::COUNT == DATA_SLOTS + 2 * MAP_KEYS * MAP_SLOTS);

Word256 hash_of(const htab::Entry& e) noexcept { return Word256{{e.limb[0], e.limb[1], e.limb[2], e.limb[3]}}; }

HashHit hit_of(const htab::Entry& e, u32 delta) noexcept {
    HashHit h;
    h.n = e.n;
    if (e.key >= 0) h.key = u32(e.key);
    h.delta = delta;
    return h;
}

}  // namespace

HashHits hash_constant(const Word256& c) {
    const std::span<const htab::Entry> t(htab::table);
    // the last entry whose hash is <= c (python's bisect_right of (c, "~"))
    auto it = std::upper_bound(t.begin(), t.end(), c, [](const Word256& x, const htab::Entry& e) { return x < hash_of(e); });
    if (it == t.begin()) return {};
    const Word256 h = hash_of(*std::prev(it));
    const auto du = pan::sub(c, h).as_u64();
    if (!du || *du >= MAX_DELTA) return {};
    // (the entries of that hash: keccak(n), the same in either order; a
    // mapping's element in its order - both when the hash is of both)
    HashHits r;
    for (; it != t.begin() && hash_of(*std::prev(it)) == h; --it) {
        const htab::Entry& e = *std::prev(it);
        if (e.key < 0) {
            r.key_first = r.slot_first = hit_of(e, u32(*du));
        } else {
            (e.slot_first ? r.slot_first : r.key_first) = hit_of(e, u32(*du));
        }
    }
    return r;
}

std::vector<HashEntry> hash_table_entries() {
    std::vector<HashEntry> res;
    for (const htab::Entry& e : htab::table) res.push_back(HashEntry{hash_of(e), hit_of(e, 0), e.slot_first != 0});
    return res;
}

std::optional<HashHit> hash_constant(const Word256& c, const Orders& orders, Value h, bool* slot_first) {
    const HashHits hits = hash_constant(c);
    // (keccak(n) is in both orders: no order)
    const bool by_slot = hits.slot_first && (!hits.key_first || (hits.slot_first->key && orders.slot_first(h)));
    if (slot_first) *slot_first = by_slot && hits.slot_first->key;
    return by_slot ? hits.slot_first : hits.key_first;
}

// ---- linear, packed ------------------------------------------------------------------------

namespace {

std::optional<u32> log2_of(i64 n) {
    if (n <= 0 || (n & (n - 1))) return std::nullopt;
    return u32(std::countr_zero(u64(n)));
}

}  // namespace

Lin linear(Value e) {
    check_stack();
    if (e.is_int()) return Lin{Value(), EvmInt(0), EvmInt(e)};
    if (e.is(Op::ADD)) {
        EvmInt c(0);
        SmallVec<Value, 8> rest;
        for (Value t : e.args()) {
            if (t.is_int())
                c = c + EvmInt(t);
            else
                rest.push_back(t);
        }
        if (rest.size() == 1) {
            Lin l = linear(rest[0]);
            l.c = l.c + c;
            return l;
        }
        if (rest.empty()) return Lin{Value(), EvmInt(0), c};
        return Lin{alg::add(rest.span()), EvmInt(1), c};
    }
    if (e.is(Op::MUL, 2) && e[0].is_int()) {
        const EvmInt s(e[0]);
        if (s.sign() > 0) return Lin{e[1], s, EvmInt(0)};
    }
    if (auto m = alg::as_mask(e); m && m->concrete()) {
        // x's field times 2^p (p = off + shl > 0): the field is the index
        const i64 size = m->isize(), off = m->ioff(), shl = m->ishl();
        const i64 p = off + shl;
        if (size > 0 && off >= 0 && p > 0 && p < 256) {
            if (off == 0 && size + shl >= 256) return Lin{m->x, EvmInt::pow2(u64(p)), EvmInt(0)};
            return Lin{alg::mask(size, off, -off, m->x), EvmInt::pow2(u64(p)), EvmInt(0)};
        }
    }
    return Lin{e, EvmInt(1), EvmInt(0)};
}

Value packed(Value e, Value off, Value width_v) {
    const auto width = small_of(width_v);
    if (!width || *width <= 0 || *width > 256) return Value();
    const i64 per = 256 / *width;
    const auto lp = log2_of(per), lw = log2_of(*width);
    if (!lp || !lw || per < 2) return Value();
    if (off.is_int()) {
        const auto o = small_of(off);
        if (!o) return Value();
        if (e.is_int()) {
            const EvmInt ei(e);
            if (*o % *width == 0 && *o >= 0 && ei.sign() >= 0 && ei.fits_i64() && ei.to_i64() < (i64(1) << 40))
                return mk_int(ei.to_i64() * per + *o / *width);
        }
        return Value();
    }
    // off = (x % per) * width, e = x / per: off is a field of some y moved to
    // the bit lw - y's bits [o, o + a) - and x a field of y from o (python's
    // MASK_SHL(a, 0, lw, x) when x is all of y; the algebra makes one mask of
    // a mask of a field: uint16 fields of a word as indexes), checked by
    // making both again from x
    const i64 LP = i64(*lp), LW = i64(*lw);
    // (x a field of the storage, read in two: its low bits, the ones above)
    if (const alg::MaskShl low = alg::mask_view(off); low.concrete() && low.ioff() == 0 && low.ishl() == LW && low.isize() >= LP)
        if (const Value y = low.x; y.is(Op::STORAGE, 3) && is_small(y[0], LP) && y[1].is_small() && e.is(Op::STORAGE, 3) &&
                                   e[2] == y[2] && is_small(e[1], y[1].small_val() + LP) && e[0].is_small() && e[0].small_val() > 0)
            return mk(Op::STORAGE, small(e[0].small_val() + LP), y[1], y[2]);
    const auto m = alg::as_mask(off);
    if (!m || !m->concrete() || m->ioff() + m->ishl() != LW || m->isize() <= 0 || m->isize() > LP) return Value();
    const i64 a = m->isize(), o = m->ioff();
    const Value y = m->x;
    auto made = [&](Value x) { return alg::mask(LP, 0, LW, x) == off && alg::mask(256 - LP, LP, -LP, x) == e; };
    if (o == 0 && a == LP && made(y)) return y;
    if (a < LP) {
        const Value x = alg::mask(a, o, -o, y);
        if (is_small(e, 0) && made(x)) return x;
        return Value();
    }
    const alg::MaskShl ev = alg::mask_view(e);
    if (ev.concrete() && ev.x == y && ev.ioff() == o + LP && ev.ishl() == -(o + LP) && ev.isize() > 0 &&
        ev.isize() + LP + o <= 256) {
        const Value x = alg::mask(ev.isize() + LP, o, -o, y);
        if (made(x)) return x;
    }
    return Value();
}

// ---- parse --------------------------------------------------------------------------------

namespace {

// python ("off", path, e) folded by steps(): a slot after the root another
// root, offsets one after the other one
std::optional<Path> off_path(std::optional<Path> p, Value e) {
    if (!p) return std::nullopt;
    if (p->steps.empty() && e.is_int()) {
        p->root = pan::add(p->root, Word256::from_value(e));
        return p;
    }
    if (!p->steps.empty() && p->steps.back().kind == Step::Kind::Off) {
        p->steps.back().e = alg::add(p->steps.back().e, e);
        return p;
    }
    p->steps.push_back(Step{Step::Kind::Off, e, false});
    return p;
}

std::optional<Path> hash_path(const HashHit& h, bool slot_first) {
    Path p;
    p.root = Word256::of(h.n);
    if (h.key)
        p.steps.push_back(Step{Step::Kind::Map, small(i64(*h.key)), false, slot_first});
    else
        p.steps.push_back(Step{Step::Kind::Data, Value(), false});
    return p;
}

}  // namespace

std::optional<Path> Parser::parse(Value idx) {
    check_stack();
    if (const u32* k = memo_.find(idx)) return paths_[*k];
    std::optional<Path> r = compute(idx);
    memo_.put(idx, u32(paths_.size()));
    paths_.push_back(r);
    return r;
}

std::optional<std::pair<Path, u32>> Parser::hashed(const Word256& c, Value at) {
    bool slot_first = false;
    if (const auto h = hash_constant(c, orders_, at, &slot_first)) return std::make_pair(*hash_path(*h, slot_first), h->delta);
    const std::optional<OwnHit> h = own_ ? own_->find(c) : std::optional<OwnHit>();
    if (!h) return std::nullopt;
    // (the slot an element itself - a mapping in a mapping's element: its path)
    std::optional<Path> p = parse(h->slot.to_value());
    if (!p) return std::nullopt;
    p->steps.push_back(h->key ? Step{Step::Kind::Map, h->key->to_value(), false, h->slot_first}
                              : Step{Step::Kind::Data, Value(), false});
    return std::make_pair(std::move(*p), h->delta);
}

namespace {

// the zeroes of several words side by side - of `sha3(Bytes(64, 0))`, the
// element 0 of a mapping at 0 -
bool zero_words(Value p) {
    return p.is(Op::SIZED, 2) && p[0].is_small() && is_small(p[1], 0) && p[0].small_val() > 32 && p[0].small_val() <= 256 &&
           p[0].small_val() % 32 == 0;
}

}  // namespace

std::optional<Path> Parser::compute(Value idx0) {
    Value idx = word(idx0);
    if (held_) {
        // (a variable that is a place: the place; one plus a constant that
        // is a variable plus another: the variable's place)
        if (const Value v = held_->value(idx); !v.nil()) return parse(v);
        if (const Value u = held_->unmoved(idx); u != idx) return parse(u);
    }
    if (idx.is_int()) {
        const Word256 c = Word256::from_value(idx);
        if (auto h = hashed(c, idx)) return h->second ? off_path(std::move(h->first), small(h->second)) : std::move(h->first);
        return Path{c, {}};
    }
    if (idx.is(Op::LOC, 1) && idx[0].is_int()) {
        // (a bytes' slot: the same place as the number - an element too)
        const Word256 c = Word256::from_value(idx[0]);
        if (own_ && !hash_constant(c, orders_, idx[0], nullptr))
            if (auto h = hashed(c, idx[0])) return h->second ? off_path(std::move(h->first), small(h->second)) : std::move(h->first);
        return Path{c, {}};
    }
    if (idx.is(Op::LENGTH, 1)) {
        std::optional<Path> inner = parse(idx[0]);
        if (!inner) return std::nullopt;
        inner->steps.push_back(Step{Step::Kind::Blen, Value(), false});
        return inner;
    }
    if (idx.is(Op::SHA3)) {
        std::span<const Value> parts = idx.args();
        if (parts.size() == 1 && parts[0].is(Op::DATA)) parts = parts[0].args();
        if (parts.empty()) return std::nullopt;
        if (seeded_)
            if (const auto s = seeded_->find(idx)) return Path{*s, {}};
        // (... each word of them: the same bytes)
        SmallVec<Value, 8> words;
        if (std::any_of(parts.begin(), parts.end(), zero_words)) {
            for (Value p : parts)
                for (i64 n = zero_words(p) ? p[0].small_val() / 32 : 1, i = 0; i < n; ++i)
                    words.push_back(zero_words(p) ? mk(Op::SIZED, small(32), small(0)) : p);
            parts = words.span();
        }
        if (parts.size() == 1 && is_word(parts[0])) {
            std::optional<Path> inner = parse(parts[0]);
            if (!inner) return std::nullopt;
            inner->steps.push_back(Step{Step::Kind::Data, Value(), false});
            return inner;
        }
        // (the order this hash is read in: decide_orders')
        const bool slot_first = orders_.slot_first(idx);
        const Value slot = slot_first ? parts.front() : parts.back();
        const std::span<const Value> key = slot_first ? parts.subspan(1) : parts.first(parts.size() - 1);
        if (!is_word(slot)) return std::nullopt;
        std::optional<Path> inner = parse(slot);
        if (const Value w = word(slot); !inner && (w.is_name(NameKind::TMP) || w.is_name(NameKind::LOOP)))
            inner = Path{{}, {Step{Step::Kind::Off, w, false}}, true};
        if (!inner) return std::nullopt;
        if (key.size() == 1 && is_word(key[0]))
            inner->steps.push_back(Step{Step::Kind::Map, word(key[0]), false, slot_first});
        else
            inner->steps.push_back(Step{Step::Kind::Map, mk(Op::DATA, key), true, slot_first});
        return inner;
    }
    if (idx.is(Op::ADD)) {
        SmallVec<Value, 8> terms;
        for (Value t : idx.args()) {
            if (t.is(Op::ADD))
                for (Value u : t.args()) terms.push_back(u);
            else
                terms.push_back(t);
        }
        SmallVec<usize, 4> bases;
        for (usize k = 0; k < terms.size(); ++k)
            if (terms[k].is(Op::SHA3) || (held_ && held_->hashed(terms[k])) ||
                (terms[k].is_int() && hashed(Word256::from_value(terms[k]), terms[k])))
                bases.push_back(k);
        if (bases.size() == 1) {
            const Value base = terms[bases[0]];
            SmallVec<Value, 8> rest;
            for (usize k = 0; k < terms.size(); ++k)
                if (k != bases[0]) rest.push_back(terms[k]);
            std::optional<Path> p;
            if (base.is_int()) {
                auto h = hashed(Word256::from_value(base), base);
                p = std::move(h->first);
                if (h->second) rest.push_back(small(h->second));
            } else {
                p = parse(base);
            }
            if (!p) return std::nullopt;
            const Value e = rest.size() > 1 ? alg::add(rest.span()) : rest[0];
            if (p->steps.empty() && !base.is_int()) {
                // (a slot hashed of constants, seeded_: what lies from it on is
                // one place's, not variables of their own at the slots after it)
                p->steps.push_back(Step{Step::Kind::Off, e, false});
                return p;
            }
            return off_path(std::move(p), e);
        }
        if (bases.empty()) {
            SmallVec<usize, 2> consts;
            for (usize k = 0; k < terms.size(); ++k)
                if (terms[k].is_int()) consts.push_back(k);
            if (consts.size() == 1) {
                const Word256 c = Word256::from_value(terms[consts[0]]);
                SmallVec<Value, 8> rest;
                for (usize k = 0; k < terms.size(); ++k)
                    if (k != consts[0]) rest.push_back(terms[k]);
                const Value e = rest.size() > 1 ? alg::add(rest.span()) : rest[0];
                return off_path(Path{c, {}}, e);
            }
        }
        return std::nullopt;
    }
    // a slot computed from a param: the element of an array at 0 where the
    // code bounds it (an index), else the place a storage pointer the
    // function is given points at (analyse.cpp's pointers_: no array at 0)
    if (from_calldata(idx)) return off_path(Path{Word256{}, {}}, idx);
    return std::nullopt;
}

}  // namespace pan::storage::detail
