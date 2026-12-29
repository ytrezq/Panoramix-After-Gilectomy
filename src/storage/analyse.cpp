// The storage analysis of a contract (storage.hpp; python storage.py's
// rewrite_functions, Storage, narrow, checked_below, var_values,
// index_like, getter_path, rewrite_accesses, rewrite_raw).
#include <algorithm>
#include <bit>
#include <functional>
#include <map>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/masks.hpp"
#include "analysis/traits.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/platform.hpp"
#include "sigdb.hpp"
#include "storage/check.hpp"
#include "storage/computed.hpp"
#include "storage/ends.hpp"
#include "storage/getters.hpp"
#include "storage/held.hpp"
#include "storage/internal.hpp"
#include "storage/keys.hpp"
#include "storage/lengths.hpp"
#include "storage/names.hpp"
#include "storage/parts.hpp"
#include "storage/regroup.hpp"
#include "storage/storage.hpp"
#include "storage/stores.hpp"
#include "storage/webs.hpp"

namespace pan::storage {

namespace detail {

namespace {

void check_deadline(i64 deadline) {
    poll();
    if (deadline && platform::monotonic_ns() > deadline)
        throw Timeout("the post-processing and the text took more than 3 minutes");
}

// ---- a rewrite of every expression of traces ------------------------------------------------

// The lines of traces with their operands rewritten: traces line by line,
// lists item by item, expressions by exp() (memoized), lines by line().
class TraceMap {
public:
    virtual ~TraceMap() = default;

    Value trace(Value t) {
        check_stack();
        if (!t.is_trace()) return t;
        if (const Value* m = traces_.find(t)) return *m;
        SmallVec<Value, 32> lines;
        bool changed = false;
        for (Value l : t.args()) {
            poll();
            // (an ASM line - --verbose's instruction and stack - stays as it is)
            const Value nl = l.is(Op::ASM) ? l : line(l);
            changed |= nl != l;
            lines.push_back(nl);
        }
        const Value r = changed ? mk_trace(lines.span()) : t;
        traces_.put(t, r);
        return r;
    }

protected:
    virtual Value exp(Value e) = 0;

    virtual Value line(Value l) { return operands(l); }

    // l with its operands rewritten
    Value operands(Value l) {
        if (!l.is_expr()) return any(l);
        SmallVec<Value, 8> ops;
        bool c = false;
        for (Value a : l.args()) {
            const Value na = any(a);
            c |= na != a;
            ops.push_back(na);
        }
        if (!c) return l;
        const Value r = mk_like(l, ops.span());
        cx().pcs.inherit(r, l);
        return r;
    }

    Value any(Value v) {
        check_stack();
        if (v.is_trace()) return trace(v);
        if (v.is_list()) {
            SmallVec<Value, 8> items;
            bool c = false;
            for (Value x : v.args()) {
                const Value nx = any(x);
                c |= nx != x;
                items.push_back(nx);
            }
            return c ? mk_list(items.span()) : v;
        }
        if (v.is_expr() && info(v.op()).sort == Sort::Line) return line(v);
        if (v.is_expr()) return exp(v);
        return v;
    }

    // e with its children through exp (none changed: e)
    Value children(Value e) {
        SmallVec<Value, 8> ops;
        bool c = false;
        for (Value a : e.args()) {
            const Value na = a.is_expr() ? exp(a) : any(a);
            c |= na != a;
            ops.push_back(na);
        }
        return c ? mk_like(e, ops.span()) : e;
    }

private:
    Memo<Value, Value> traces_;
};

// the `size` bits at off, computed at runtime, of a slot counted from an
// array's first one - its data's, a hash, or (fixed) a constant slot -: an
// element of it, that has the rest of its index in the slot (packed)
bool packed_element(Value slot, Value off, Value size, bool fixed = false) {
    if (!slot.is(Op::ADD) || off.is_int()) return false;
    bool start = false;
    SmallVec<Value, 8> rest;
    for (Value t : slot.args()) {
        if (!start && (t.is(Op::SHA3) || (fixed && t.is_int()))) start = true;
        else rest.push_back(t);
    }
    return start && !rest.empty() && !packed(alg::add(rest.span()), off, size).nil();
}

// python narrow(): a read of the storage as wide as what's used of it - of
// Mask(32, 72, storage(104, 0, x)), the bits 72 to 104: storage(32, 72, x) << 72
class Narrow final : public TraceMap {
public:
    Value exp(Value e) override {
        check_stack();
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        if (const Value* m = memo_.find(e)) return *m;
        Value r = children(e);
        const auto m = alg::as_mask(r);
        if (m && m->size.is_small() && m->off.is_small() && m->x.is(Op::STORAGE, 3) && m->x[0].is_small() &&
            m->x[1].is_small()) {
            const i64 size = m->size.small_val(), moff = m->off.small_val();
            const i64 s_size = m->x[0].small_val(), s_off = m->x[1].small_val();
            const bool word_times = s_size == 256 && s_off == 0 && moff == 0 && is_small(m->shl, 256 - size) && size % 8;
            if (0 < size && 0 <= moff && moff + size <= s_size && !(size == s_size && moff == 0) && !word_times &&
                s_off >= 0 && s_off + moff < 256) {
                const Value shl = moff ? alg::add(m->shl, small(moff)) : m->shl;
                r = alg::mask(small(size), small(0), shl, mk(Op::STORAGE, small(size), small(s_off + moff), m->x[2]));
            }
        } else if (m && m->size.is_small() && !m->off.is_int() && word_read(m->x) && m->size.small_val() > 0 &&
                   m->size.small_val() <= 256 && in_word(m->off) &&
                   (m->shl == alg::mul(small(-1), m->off) || (minus(m->shl, m->off) && value_at(m->x[2], m->off, m->size)))) {
            // the bits at an offset computed at runtime (below 256) moved to
            // the bit 0: a read of them (python's VM made it so)
            r = mk(Op::STORAGE, m->size, m->off, m->x[2]);
        } else if (m && m->size.is_small() && is_small(m->off, 0) && is_small(m->shl, 0) && m->x.is(Op::SHR, 2) &&
                   word_read(m->x[1]) && value_at(m->x[1][2], m->x[0], m->size)) {
            // ... the word moved by it, then the low ones, an element's - so
            // none of them is from past the word (c00994's uint16[2]:
            // `stor[3 + i / 16] >> 16 * (i % 16)`)
            r = mk(Op::STORAGE, m->size, m->x[0], m->x[1][2]);
        }
        if (r.is(Op::ADD)) r = word_of_fields(r);
        memo_.put(e, r);
        return r;
    }

private:
    static bool word_read(Value v) { return v.is(Op::STORAGE, 3) && is_small(v[0], 256) && is_small(v[1], 0); }
    // shl is -off: as the algebra makes it, or around an offset just narrowed
    // (an index that is a field of the storage: CryptoKitties' cooldowns[kitty.cooldownIndex])
    static bool minus(Value shl, Value off) {
        return shl == alg::mul(small(-1), off) || (shl.is(Op::MUL, 2) && is_small(shl[0], -1) && shl[1] == off);
    }
    // ... of an array of packed values: bytes, no flags the code counts in a
    // word by itself (`(bits[i / 256] >> i % 256) % 2`, its arithmetic)
    static bool value_at(Value slot, Value off, Value size) {
        return size.small_val() >= 8 && packed_element(slot, off, size, true);
    }
    // v below 256 (2^k x below 2^(k + the bits of x))
    static bool in_word(Value v) {
        const auto up = v.is(Op::MUL, 2) ? alg::to_exp2(v[0]) : std::nullopt;
        return up ? *up + alg::max_bits(v[1]) <= 8 : alg::max_bits(v) <= 8;
    }
    // the fields of an element's word added up, each where it is in it and all
    // of them (cash and managed changed by one addition of the packed word):
    // the word. A constant slot's stay the variables they are.
    static Value word_of_fields(Value sum) {
        auto field = [](Value t) -> std::optional<Access> {
            Value x = t;
            i64 at = 0;
            if (t.is(Op::MUL, 2)) {
                const auto up = alg::to_exp2(t[0]);
                if (!up) return std::nullopt;
                at = i64(*up);
                x = t[1];
            }
            if (!x.is(Op::STORAGE, 3) || !x[0].is_small() || !is_small(x[1], at) || x[2].is_int()) return std::nullopt;
            return Access{x[0], x[1], x[2]};
        };
        SmallVec<Value, 4> tried;
        for (Value t : sum.args()) {
            const auto a = field(t);
            if (!a || std::find(tried.begin(), tried.end(), a->idx) != tried.end()) continue;
            tried.push_back(a->idx);
            std::vector<std::pair<i64, i64>> bits;  // (its first, its number of them)
            SmallVec<Value, 8> rest;
            for (Value u : sum.args())
                if (const auto b = field(u); b && b->idx == a->idx) bits.emplace_back(b->off.small_val(), b->size.small_val());
                else rest.push_back(u);
            std::sort(bits.begin(), bits.end());
            i64 end = 0;
            for (const auto& [off, size] : bits) end = off == end && size > 0 ? end + size : -1;
            if (bits.size() < 2 || end != 256) continue;
            rest.push_back(mk(Op::STORAGE, small(256), small(0), a->idx));
            return word_of_fields(alg::add(rest.span()));
        }
        return sum;
    }

    Memo<Value, Value> memo_;
};

// the parts of a hash's data (a hash of a DATA: its elements)
std::span<const Value> hash_parts(Value h) {
    std::span<const Value> parts = h.args();
    if (parts.size() == 1 && parts[0].is(Op::DATA)) parts = parts[0].args();
    return parts;
}

// A word of the storage, or its bits from one on, times 2^k is the low 256 - k
// of them, moved to the top (a bytes20 at the bit 0, as the code returns one):
// that field, where the code has another that starts right after it, or reads or
// writes it itself elsewhere. Else it may be a number's product: the word. The
// bits from one on, and-ed with a constant, are the low ones it has: the
// narrowest field from there that the code reads or writes itself. In an
// array's data, the low bits as wide as an element packed there are one.
class LowFields final : public TraceMap {
public:
    explicit LowFields(const Accesses& all) {
        for (usize i = 0; i < all.size(); ++i) {
            const auto size = small_of(all[i].size), off = small_of(all[i].off);
            if (size && *size > 0 && !off && of_data(all[i].idx)) elements_.push_back(*size);
            if (!size || !off || *size <= 0 || *off < 0) continue;
            if (*off > 0) starts_.add(at(all[i].idx, *off));
            bool ins = false;
            u32& k = fields_.slot(at(all[i].idx, *off), &ins);
            if (ins) {
                sizes_.emplace_back();
                k = u32(sizes_.size() - 1);
            }
            sizes_[k].push_back(*size);
        }
    }
    Value exp(Value e) override {
        check_stack();
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        if (const Value* m = memo_.find(e)) return *m;
        Value r = children(e);
        // (the bits of it the operation keeps: the low n)
        auto low = [&](Value x) -> std::optional<Access> {
            if (!x.is(Op::STORAGE, 3) || !x[0].is_small() || !x[1].is_small() || x[1].small_val() < 0) return std::nullopt;
            return Access{x[0], x[1], x[2]};
        };
        if (r.is(Op::MUL, 2)) {
            const auto a = low(r[1]);
            if (const auto up = alg::to_exp2(r[0]); a && up && *up > 0 && *up < 256) {
                const i64 n = 256 - i64(*up), off = a->off.small_val();
                if (n < a->size.small_val() && (starts_.contains(at(a->idx, off + n)) || field(*a, n) == n ||
                                                (off == 0 && of_data(a->idx) && std::ranges::count(elements_, n))))
                    r = alg::mask(small(n), small(0), small(i64(*up)), mk(Op::STORAGE, small(n), a->off, a->idx));
            }
        } else if (r.is(Op::SAR, 2)) {
            // (its high bits as a signed number, a field of their own)
            const auto a = low(r[1]);
            const auto k = small_of(r[0]);
            if (a && k && is_small(a->size, 256) && is_small(a->off, 0) && *k > 0 && *k < 256 && *k % 8 == 0 &&
                starts_.contains(at(a->idx, *k)))
                r = alg::signextend(small((256 - *k) / 8 - 1), mk(Op::STORAGE, small(256 - *k), r[0], a->idx));
        } else if (r.is(Op::SIGNEXTEND, 2)) {
            r = alg::signextend(r[0], r[1]);
        } else if (r.is(Op::MASK_SHL, 4) && r[3].is(Op::SIGNEXTEND, 2) && is_small(r[1], 0) && r[0].is_small() && r[2].is_small() &&
                   r[3][0].is_small() && r[0].small_val() <= 8 * (r[3][0].small_val() + 1)) {
            // (the low bits of a signed number: its field's)
            r = alg::mask(r[0], r[1], r[2], r[3][1]);
        } else if (const auto [x, m] = and_constant(r); !x.nil()) {
            const auto a = low(x);
            if (a && !m.is_zero() && a->size.small_val() < 256)
                if (const i64 n = field(*a, i64(bit_length(m))); n < a->size.small_val())
                    r = alg::band(mk(Op::STORAGE, small(n), a->off, a->idx), m.to_value());
        }
        memo_.put(e, r);
        return r;
    }

private:
    static Key2 at(Value slot, i64 off) { return Key2{slot.raw(), small(off).raw()}; }
    static u32 bit_length(const Word256& w) {
        for (int i = 3; i >= 0; --i)
            if (w.limb[i]) return u32(64 * i + 64 - std::countl_zero(w.limb[i]));
        return 0;
    }
    // a slot of an array's data: the hash of a word, what is from it on
    static bool of_data(Value slot) {
        const Value w = word(slot);
        auto data = [](Value t) {
            if (!t.is(Op::SHA3)) return false;
            const std::span<const Value> parts = hash_parts(t);
            return parts.size() == 1 && is_word(parts[0]);
        };
        return data(w) || (w.is(Op::ADD) && std::ranges::any_of(w.args(), data));
    }
    // the size of the smallest access that starts where a does and has n bits
    // or more (a's own at the most)
    i64 field(const Access& a, i64 n) const {
        i64 best = a.size.small_val();
        if (const u32* k = fields_.find(at(a.idx, a.off.small_val())))
            for (i64 s : sizes_[*k])
                if (s >= n) best = std::min(best, s);
        return best;
    }
    MemoSet<Key2> starts_;  // (a slot, the first bit of a field of it)
    std::vector<i64> elements_;  // the sizes of the elements of arrays packed in slots
    Memo<Key2, u32> fields_;  // ... -> the sizes of the accesses from it on: its index
    std::vector<std::vector<i64>> sizes_;
    Memo<Value, Value> memo_;
};

// Whether variables, each with an expression, are read where the expression
// is what it was at the line that set them: a forward walk of the structured
// trace, a line that may change what the expression reads the end of that, a
// loop's lines counted whole at its head.
class SameAtUses {
public:
    void add(Value name, Value e) { items_.push_back(Item{name, e}); }
    bool any() const noexcept { return !items_.empty(); }
    void walk(Value trace) {
        Env env(items_.size(), false);
        walk(trace, env);
    }
    bool same(Value name) const noexcept {
        return std::ranges::any_of(items_, [&](const Item& i) { return i.name == name && i.same; });
    }

private:
    struct Item {
        Value name, e;
        bool same = true;
    };
    using Env = std::vector<bool>;  // per variable: set, its expression the same since

    void read(Value v, const Env& env) {
        if (!v.has_flags(F_VAR)) return;
        const simplify::EffectSummary& r = simplify::summary(v);
        for (usize i = 0; i < items_.size(); ++i) {
            if (env[i] && !lost_) continue;
            bool in = r.reads_any & simplify::S_VARS;
            if (!in && !r.var_reads.nil()) in = std::ranges::count(r.var_reads.args(), items_[i].name);
            if (in) items_[i].same = false;
        }
    }
    void kill(Env& env, Value line) {
        const LineWrites w(line);
        if (!w.any()) return;
        for (usize i = 0; i < items_.size(); ++i)
            if (env[i] && w.changes(items_[i].name, items_[i].e)) env[i] = false;
    }
    void walk(Value t, Env& env) {
        check_stack();
        if (!t.is_trace()) return;
        for (Value l : t.args()) {
            poll();
            if (l.is_expr() && !l.is(Op::ASM)) line(l, env);
        }
    }
    void line(Value l, Env& env) {
        if ((l.is(Op::IF) || l.is(Op::MERGED_IF)) && l.size() >= 2) {
            read(l[0], env);
            Env a = env, b = env;
            walk(l[1], a);
            if (l.size() > 2) walk(l[2], b);
            if (simplify::ends(l[1])) a = b;
            else if (l.size() < 3 || !simplify::ends(l[2]))
                for (usize i = 0; i < a.size(); ++i) a[i] = a[i] && b[i];
            env = std::move(a);
            return;
        }
        if (l.is(Op::WHILE, 4)) {
            read(l[3], env);
            kill(env, l);
            read(l[0], env);
            Env in = env;
            walk(l[1], in);
            return;
        }
        // (a line of lines this walk doesn't know: they may run again)
        lost_ = lost_ || l.is(Op::LABEL) || (!l.is(Op::CONTINUE) && std::ranges::any_of(l.args(), [](Value a) { return a.is_trace(); }));
        read(l.is(Op::SETVAR, 2) ? l[1] : l, env);
        kill(env, l);
        if (l.is(Op::SETVAR, 2)) {
            const LineWrites w(l);
            for (usize i = 0; i < items_.size(); ++i)
                if (items_[i].name == l[0]) env[i] = !w.changes(Value(), items_[i].e);
        }
    }
    std::vector<Item> items_;
    bool lost_ = false;
};

// A word of the storage a variable holds, every use of which is the same
// field of it moved to the bit 0 - or tested where it is, zero or not (`not
// Mask(8, 64, _7)`) - at a constant offset, or at one computed at runtime
// that the call fixes (its calldata, constants) or that no line changes from
// the set to the uses (the last element's of a packed array, by its length):
// the variable is
// that field - read narrow, the variable of the slot it is (`_1 = stor[0]`,
// then `address(_1)`: `_1 = owner`), the element of a packed array, taken
// before the slot changes (a swap, an event's old owner) - and the uses the
// variable. The value is the same: the field of the word the variable took,
// at the offset the uses take, which is the same at the set as at the uses.
class NarrowVars final : public TraceMap {
public:
    explicit NarrowVars(Value trace) {
        Memo<Value, u8> seen;
        collect(trace, seen);
        SameAtUses at_uses;
        for (Info& i : infos_) {
            i.ok = !i.bad && i.value.is(Op::STORAGE, 3) && is_small(i.value[0], 256) && is_small(i.value[1], 0) &&
                   !i.size.nil() && i.size.is_small();
            i.fixed = i.ok && stable(i.off);
            if (i.ok && !i.fixed && packed_element(i.value[2], i.off, i.size)) at_uses.add(i.name, i.off);
        }
        if (at_uses.any()) at_uses.walk(trace);
        for (Info& i : infos_) i.ok = i.ok && (i.fixed || at_uses.same(i.name));
    }
    bool any() const noexcept {
        for (const Info& i : infos_)
            if (i.ok) return true;
        return false;
    }

    Value exp(Value e) override {
        check_stack();
        if (!e.is_expr() || !e.has_flags(F_VAR)) return e;
        if (const Value* m = memo_.find(e)) return *m;
        Value r;
        if (e.is(Op::MASK_SHL, 4) && narrowed(e[3])) r = e[3];
        else if ((e.is(Op::ISZERO, 1) || e.is(Op::BOOL, 1)) && in_place(e[0]) && narrowed(e[0][3])) r = mk(e.op(), e[0][3]);
        else r = children(e);
        memo_.put(e, r);
        return r;
    }
    Value line(Value l) override {
        const Info* i = l.is(Op::SETVAR, 2) ? narrowed(l[0]) : nullptr;
        if (!i) return operands(l);
        const Value r = mk(Op::SETVAR, l[0], alg::mask(i->size, i->off, moved(i->off), exp(l[1])));
        cx().pcs.inherit(r, l);
        return r;
    }

private:
    struct Info {
        Value name, value, size, off;  // what it is set to; the field its uses take
        bool bad = false, ok = false, fixed = false;
    };

    // what moves a field at off to the bit 0
    static Value moved(Value off) { return off.is_small() ? small(-off.small_val()) : alg::mul(small(-1), off); }
    // a field of a variable where it is in it, whole: zero when it is, moved
    // to the bit 0 or not
    static bool in_place(Value v) {
        return v.is(Op::MASK_SHL, 4) && v[3].is_name(NameKind::TMP) && v[0].is_small() && v[1].is_small() && is_small(v[2], 0) &&
               v[0].small_val() > 0 && v[1].small_val() >= 0 && v[0].small_val() + v[1].small_val() <= 256;
    }
    // a use that takes the field (size, off) of a variable
    void take(Value name, Value size, Value off) {
        Info& i = info(name);
        if (i.size.nil()) {
            i.size = size;
            i.off = off;
        } else if (i.size != size || i.off != off) {
            i.bad = true;
        }
    }

    Info& info(Value name) {
        bool ins = false;
        u32& k = index_.slot(name, &ins);
        if (ins) {
            infos_.emplace_back().name = name;
            k = u32(infos_.size());
        }
        return infos_[k - 1];
    }
    const Info* narrowed(Value name) const {
        if (!name.is_name(NameKind::TMP)) return nullptr;
        const u32* k = index_.find(name);
        return k && infos_[*k - 1].ok ? &infos_[*k - 1] : nullptr;
    }
    // the same value wherever the call computes it: constants, its calldata
    static bool stable(Value v) {
        check_stack();
        if (v.is_int() || v.is_name(NameKind::PARAM)) return true;
        if (!v.is_expr()) return false;
        if (v.is(Op::CALLDATALOAD, 1)) return stable(v[0]);
        if (!alg::is_pure(v.op())) return false;
        for (Value c : v.args())
            if (!stable(c)) return false;
        return true;
    }
    void collect(Value v, Memo<Value, u8>& seen) {
        check_stack();
        if (v.is_name(NameKind::TMP)) {
            info(v).bad = true;  // (a use that isn't the field)
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
        poll();
        if (v.is(Op::SETVAR, 2) && v[0].is_name(NameKind::TMP)) {
            Info& i = info(v[0]);
            if (!i.value.nil() && i.value != v[1]) i.bad = true;
            i.value = v[1];
            collect(v[1], seen);
            return;
        }
        if ((v.is(Op::ISZERO, 1) || v.is(Op::BOOL, 1)) && in_place(v[0])) {
            take(v[0][3], v[0][0], v[0][1]);
            return;
        }
        if (v.is(Op::MASK_SHL, 4) && v[3].is_name(NameKind::TMP)) {
            if (v[2] == moved(v[1])) take(v[3], v[0], v[1]);
            else info(v[3]).bad = true;
            for (usize k = 0; k < 3; ++k) collect(v[k], seen);
            return;
        }
        for (Value c : v.children()) collect(c, seen);
    }

    Memo<Value, u32> index_;  // name -> index + 1
    std::vector<Info> infos_;
    Memo<Value, Value> memo_;
};

// ---- what the code checks: python checked_below, var_values, points, index_like -------------------

// x -> the least bound n of the checks `x < n` (numbers), or none (any bound)
struct Bounded {
    std::vector<std::pair<Value, std::optional<EvmInt>>> list;
    Memo<Value, u32> map;  // x -> index + 1
    const std::optional<EvmInt>* find(Value x) const {
        if (const u32* k = map.find(x)) return &list[*k - 1].second;
        return nullptr;
    }
    bool contains(Value x) const { return map.find(x) != nullptr; }
};

bool reverts(Value branch) {
    return branch.is_trace() && branch.size() == 1 && (branch[0].is(Op::REVERT) || branch[0].is(Op::INVALID));
}

void bounded_add(Bounded& res, Value cond, bool numbers) {
    while (cond.is(Op::ISZERO, 1) && cond[0].is(Op::ISZERO, 1)) cond = cond[0][0];
    struct Pat {
        bool neg;   // under an ISZERO
        Op op;
        bool x_first;
        i64 delta;
    };
    static constexpr Pat pats[] = {
        {false, Op::LT, true, 0}, {false, Op::GT, false, 0}, {false, Op::LE, true, 1}, {false, Op::GE, false, 1},
        {true, Op::GE, true, 0},  {true, Op::LE, false, 0},  {true, Op::GT, true, 1},  {true, Op::LT, false, 1},
    };
    for (const Pat& p : pats) {
        Value c = cond;
        if (p.neg) {
            if (!c.is(Op::ISZERO, 1)) continue;
            c = c[0];
        }
        if (!c.is(p.op, 2)) continue;
        const Value x = p.x_first ? c[0] : c[1];
        const Value n = p.x_first ? c[1] : c[0];
        if (x.is_int()) continue;
        if (!numbers) {
            bool ins = false;
            u32& k = res.map.slot(x, &ins);
            if (ins) {
                res.list.emplace_back(x, std::nullopt);
                k = u32(res.list.size());
            } else {
                res.list[k - 1].second.reset();
            }
            continue;
        }
        if (!n.is_int()) continue;
        const EvmInt b = EvmInt(n) + EvmInt(p.delta);
        if (!(b.sign() > 0 && b < EvmInt::pow2(32))) continue;
        bool ins = false;
        u32& k = res.map.slot(x, &ins);
        if (ins) {
            res.list.emplace_back(x, b);
            k = u32(res.list.size());
        } else if (auto& cur = res.list[k - 1].second; cur && b < *cur) {
            cur = b;
        }
    }
}

void bounded_visit(Bounded& res, Value t, bool loops, bool numbers) {
    check_stack();
    if (!t.is_trace()) return;
    for (Value l : t.args()) {
        poll();
        if (l.is(Op::IF, 3)) {
            if (reverts(l[2])) bounded_add(res, l[0], numbers);
            if (reverts(l[1])) bounded_add(res, mk(Op::ISZERO, l[0]), numbers);
            bounded_visit(res, l[1], loops, numbers);
            bounded_visit(res, l[2], loops, numbers);
        } else if (l.is(Op::WHILE, 4)) {
            if (loops) bounded_add(res, l[0], numbers);
            bounded_visit(res, l[1], loops, numbers);
        }
    }
}

Bounded checked_below(Value trace, bool loops, bool numbers) {
    Bounded b;
    bounded_visit(b, trace, loops, numbers);
    return b;
}

// a variable -> the values it is set to (setvars, a loop's first values, its steps)
struct VarValues {
    std::vector<std::pair<Value, std::vector<Value>>> list;
    Memo<Value, u32> map;
    const std::vector<Value>* find(Value v) const {
        if (const u32* k = map.find(v)) return &list[*k - 1].second;
        return nullptr;
    }
    void add(Value name, Value e) {
        bool ins = false;
        u32& k = map.slot(name, &ins);
        if (ins) {
            list.emplace_back(name, std::vector<Value>{});
            k = u32(list.size());
        }
        list[k - 1].second.push_back(e);
    }
};

void values_visit(VarValues& res, Value lines) {
    check_stack();
    if (!lines.is_list()) return;
    for (Value l : lines.args()) {
        poll();
        if (l.is(Op::SETVAR, 2)) {
            res.add(l[0], l[1]);
        } else if (l.is(Op::IF, 3)) {
            values_visit(res, l[1]);
            values_visit(res, l[2]);
        } else if (l.is(Op::WHILE, 4)) {
            values_visit(res, l[1]);
            values_visit(res, l[3]);
        } else if (l.is(Op::CONTINUE, 2)) {
            values_visit(res, l[1]);
        }
    }
}

bool is_var(Value v) noexcept {
    if (!v.is_name()) return false;
    switch (v.name_kind()) {
        case NameKind::TMP:
        case NameKind::LOOP:
        case NameKind::MSIZE_VAR:
        case NameKind::PRECOMPILE:
            return true;
        default:
            return false;
    }
}

// whether v may be a slot a storage pointer holds: a hash, a big number, a
// word of the memory (where solidity keeps them)
bool points(Value v, Memo<Value, u8>& seen) {
    check_stack();
    if (v.is_int()) {
        const EvmInt n(v);
        return !(-EvmInt::pow2(32) < n && n < EvmInt::pow2(32));
    }
    if (v.is(Op::SHA3) || v.is(Op::MEM)) return true;
    if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return false;
    for (Value c : v.children())
        if (points(c, seen)) return true;
    return false;
}

struct Known {
    Bounded bounded;
    VarValues values;
    MemoSet<Value> scaled;  // the variables a constant is multiplied with
};

// the variables under a product by a constant, an index' stride: `32 * _4`,
// `6 * _4 + 23` - no pointer is
void scaled_visit(Value v, bool loops, MemoSet<Value>& seen, MemoSet<Value>& out) {
    check_stack();
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || v.is(Op::ASM) || !seen.add(v)) return;
    poll();
    if (v.is(Op::MUL, 2) || v.is(Op::MASK_SHL, 4)) {
        const Lin l = linear(v);
        if (!l.index.nil() && is_var(l.index) && (loops || !l.index.is_name(NameKind::LOOP)) && EvmInt(1) < l.stride &&
            l.stride < EvmInt::pow2(32))
            out.add(l.index);
    }
    for (Value c : v.children()) scaled_visit(c, loops, seen, out);
}

// a variable every value of which is c + S x, S > 1 (through copies of
// variables): the address of an element of more than one slot (Vyper keeps
// its DynArray's new element's so), no index
bool element_pointer(Value e, const Known& k, std::vector<Value>& seen) {
    check_stack();
    if (!is_var(e)) return false;
    const std::vector<Value>* vs = k.values.find(e);
    if (!vs || vs->empty()) return false;
    seen.push_back(e);
    bool all = true, one = false;
    for (Value v : *vs) {
        if (is_var(v)) {
            // (a variable set to itself, or to one being looked at: no other
            // value)
            if (std::find(seen.begin(), seen.end(), v) != seen.end()) continue;
            all = element_pointer(v, k, seen);
        } else {
            const Lin l = linear(v);
            all = !l.index.nil() && EvmInt(1) < l.stride;
        }
        if (!all) break;
        one = true;
    }
    seen.pop_back();
    return all && one;
}

// A word the function is reached with, as a slot: a param, a word of the
// calldata, the caller, the origin - or bits of one moved (an address of
// one, `p << 96`: a mask, a product by a power of two)
bool input_word(Value e) {
    for (int depth = 0; depth < 64; ++depth) {
        if (e.is(Op::CALLDATALOAD) || e.is_name(NameKind::PARAM) || e.is(Op::CALLER) || e.is(Op::ORIGIN)) return true;
        if (e.is(Op::MASK_SHL, 4)) {
            e = e[3];
        } else if (e.is(Op::MUL, 2) && e[0].is_int()) {
            const Word256 c = Word256::from_value(e[0]);
            if (std::popcount(c.limb[0]) + std::popcount(c.limb[1]) + std::popcount(c.limb[2]) + std::popcount(c.limb[3]) != 1)
                return false;
            e = e[1];
        } else {
            return false;
        }
    }
    return false;
}

// Whether e - what a slot adds to a small constant root - is a storage
// pointer the function is reached with: such a word, a sum with one among
// its terms (the pointer plus an offset the code computes), a variable every
// value of which is one or the variable itself plus what it adds (a loop
// stepping from the pointer: no value of its own). What the code does with
// its input - a slot - not what a compiler passes.
enum class Input : u8 { No, Self, Yes };

Input input_pointer(Value e, const Known& k, std::vector<Value>& seen) {
    check_stack();
    if (input_word(e)) return Input::Yes;
    if (e.is(Op::ADD)) {
        Input r = Input::No;
        for (Value t : e.args())
            if (!t.is_int()) r = std::max(r, input_pointer(t, k, seen));
        return r;
    }
    if (!is_var(e)) return Input::No;
    // (a variable being looked at: its other values decide)
    if (std::find(seen.begin(), seen.end(), e) != seen.end()) return Input::Self;
    const std::vector<Value>* vs = k.values.find(e);
    if (!vs || vs->empty()) return Input::No;
    seen.push_back(e);
    Input r = Input::Self;
    for (Value v : *vs) {
        const Input i = input_pointer(v, k, seen);
        if (i == Input::No) {
            r = Input::No;
            break;
        }
        r = std::max(r, i);
    }
    seen.pop_back();
    return r;
}

// What a slot b the code computes is, as the place of what is at b + k (k a
// member's offset): a hash - of one word, the data of an array or a bytes
// (Data); of more, the value of a mapping (Keyed) -, the bits of one from a
// bit on kept in place (Keyed: a namespace's base, keccak(..) & ~0xff), or a
// variable all of whose values are (through copies; the least of them):
// the base of a struct the code computes, no index of anything. Else None.
enum class Base : u8 { None, Data, Keyed };

Base base_of(Value e, const Known& k, std::vector<Value>& seen) {
    check_stack();
    if (e.is(Op::SHA3)) {
        std::span<const Value> parts = e.args();
        if (parts.size() == 1 && parts[0].is(Op::DATA)) parts = parts[0].args();
        return parts.size() > 1 ? Base::Keyed : Base::Data;
    }
    if (const auto m = alg::as_mask(e); m && m->concrete()) {
        if (m->ishl() != 0 || m->ioff() <= 0 || m->ioff() + m->isize() != 256) return Base::None;
        return base_of(m->x, k, seen) == Base::None ? Base::None : Base::Keyed;
    }
    if (!is_var(e)) return Base::None;
    const std::vector<Value>* vs = k.values.find(e);
    if (!vs || vs->empty()) return Base::None;
    seen.push_back(e);
    Base r = Base::Keyed;
    bool one = false;
    for (Value v : *vs) {
        // (a variable set to itself, or to one being looked at: no other value;
        // plus something, the next struct of an array walked)
        auto looked_at = [&](Value x) { return is_var(x) && std::find(seen.begin(), seen.end(), x) != seen.end(); };
        if (looked_at(v) || (v.is(Op::ADD) && std::any_of(v.args().begin(), v.args().end(), looked_at))) continue;
        r = std::min(r, base_of(v, k, seen));
        one = true;
        if (r == Base::None) break;
    }
    seen.pop_back();
    return one ? r : Base::None;
}

bool index_like(Value e, const Known& k, std::vector<Value>& seen, bool scales = true) {
    check_stack();
    if (e.is_int()) {
        const EvmInt n(e);
        return -EvmInt::pow2(32) < n && n < EvmInt::pow2(32);
    }
    if (is_var(e)) {
        if (std::find(seen.begin(), seen.end(), e) != seen.end() || (scales && k.scaled.contains(e))) return true;
        const std::vector<Value>* vs = k.values.find(e);
        if (vs)
            for (Value v : *vs) {
                Memo<Value, u8> s;
                if (points(v, s)) return false;
            }
        if (k.bounded.contains(e)) return true;
        if (!vs || vs->empty()) return false;
        seen.push_back(e);
        bool all = true;
        for (Value v : *vs)
            if (!index_like(v, k, seen, scales)) {
                all = false;
                break;
            }
        seen.pop_back();
        return all;
    }
    if (k.bounded.contains(e)) return true;
    switch (e.op()) {
        case Op::MUL:
            // (elements of several slots each)
            if (e[0].is_small() && e[0].small_val() > 1 && e[0].small_val() < (i64(1) << 32)) return true;
            [[fallthrough]];
        case Op::ADD:
        case Op::DIV:
            for (Value t : e.args())
                if (!index_like(t, k, seen, scales)) return false;
            return true;
        case Op::MOD:
            return true;
        case Op::MASK_SHL:
            if (e.size() == 4 && e[0].is_small() && e[1].is_small() && e[2].is_small())
                return e[0].small_val() <= 64 || index_like(e[3], k, seen, scales);
            return false;
        case Op::STORAGE:
            // (a field as small, read narrow: `cooldowns[kitty.cooldownIndex]`)
            return e.size() == 3 && e[0].is_small() && e[0].small_val() <= 64;
        default:
            return false;
    }
}

// ---- the order of each hash: read per access, not per contract ------------------------------------
//
// A mapping's element is at keccak(key . slot), or at keccak(slot . key) -
// the slot first: which, is each mapping's own, read from the hashes of its
// accesses (a contract may hash some places slot first and others key
// first: nothing is assumed of the compiler). A hash keccak(p0 ... pn)
// reads key first when its last word pn is the slot, slot first when its
// first word p0 is. How much a word is a slot (its rank):
//   2  a slot: a constant (LOC, a constant plus what holds no hash), a hash
//      the paths read (a sum over one), a variable holding a hash's place
//      (each of its values one: a counter is none, whatever its numbers)
//   1  a value of the calldata (the paths read it as an element of an array
//      at 0): a slot only where a code takes a storage pointer as a param
//   0  no slot: not a word, nothing the paths read
// A hash with one word a slot and the other not, or only a param, is read
// so (keccak(caller . 3), keccak(3 . x) of a param x, the slot then 4 bytes).
// With both words slots it is ambiguous - keccak(1 . h) is the element 1 of
// the mapping at h (m[x][1]) or the element h of the mapping at 1
// (m[digest]) - and decided by its family: the order the hashes read so
// show at either reading's slot (keccak(x . 2) read key first: the mapping
// at 2 hashes key first); else by the most of the hashes read so; else key
// first - what the contract's hashes show, never a language (the metadata
// names one: nothing decides from it). A constant of both orders of the hash
// table (keccak(a . b), a and b < 16) is such a tie, and so are two params.
// A param against no slot is no evidence: read in the order of the ties -
// but against a word that can't be a slot, narrower than one (an address, a
// uint16: masked, or checked to be), the param is: a storage pointer the
// function is given, `reserves[asset]` in a library, keccak(address(p3) .
// p1). Where the code has such pointers, a hash of one with anything else is
// a tie too, keccak(0 . p1) among them: the element 0 of its mapping, not
// the mapping at 0 slot first. So is a constant's with a variable that is one
// of several (`m = flag ? 65 : 7`): the key, or the slot of one of two
// mappings.

// a constant of both orders of the hash table, of a mapping's key in each:
// its two readings (key first, slot first)
std::optional<std::pair<HashHit, HashHit>> both_tables(Value c) {
    if (!c.is_int()) return std::nullopt;
    const HashHits h = hash_constant(Word256::from_value(c));
    if (!h.key_first || !h.slot_first || !h.key_first->key || !h.slot_first->key) return std::nullopt;
    return std::make_pair(*h.key_first, *h.slot_first);
}

// the place a mapping is at, without its keys and indexes (the family of a
// hash: the hashes of one mapping's elements)
struct FamilyStep {
    u8 kind = 0;
    bool slot_first = false, bytes_key = false, var = false;  // var: an offset of an index
    Word256 c{};                                              // an offset's constant
    auto operator<=>(const FamilyStep&) const = default;
};
struct Family {
    Word256 root{};
    std::vector<FamilyStep> steps;
    auto operator<=>(const Family&) const = default;
};

Family family_of(const Path& p) {
    Family f;
    f.root = p.root;
    for (const Step& s : p.steps) {
        FamilyStep k;
        k.kind = u8(s.kind);
        k.slot_first = s.slot_first;
        k.bytes_key = s.bytes_key;
        if (s.kind == Step::Kind::Off) {
            const Lin l = linear(s.e);
            k.var = !l.stride.is_zero();
            k.c = Word256::from_int(l.c);
        }
        f.steps.push_back(k);
    }
    return f;
}

class OrderFinder {
public:
    // held: a tag of a slot's variable read as what it holds
    explicit OrderFinder(const Held* held) : held_(held) {}
    // the hashes and the constants of both orders the paths of the accesses
    // may read, and their orders
    void decide(std::span<const Value> traces, Orders& out) {
        // each function's accesses ranked with its own variables (a name is
        // its function's: another function's of the same name holds other
        // values); a hash several read, each word its least rank
        for (Value t : traces) {
            poll();
            Accesses all;
            all.find(t);
            values_ = VarValues{};
            values_visit(values_, t);
            seen_.clear();
            keys_.clear();
            ranks_.clear();
            locations_.clear();
            narrow_.clear();
            checked(t);
            for (usize i = 0; i < all.size(); ++i) reach(all[i].idx);
            MemoSet<Value> in;
            ranges(t, in);
        }
        // (the storage pointers among the params)
        MemoSet<Value> pointers;
        for (const Found& f : found_) {
            // (`seen[keccak(id . n . user)]`: the hash is a key, id no slot)
            if (f.h.is_int() || !f.slot) continue;
            const std::span<const Value> parts = hash_parts(f.h);
            if (f.rk == 1 && f.rs < 2 && f.narrow_first && !f.narrow_last) pointers.add(word(parts.back()));
            if (f.rs == 1 && f.rk < 2 && f.narrow_last && !f.narrow_first) pointers.add(word(parts.front()));
        }
        auto pointed = [&](Value h) {
            const std::span<const Value> parts = hash_parts(h);
            return !pointers.empty() && (pointers.contains(word(parts.back())) || pointers.contains(word(parts.front())));
        };
        // read by the ranks
        std::vector<Value> ties;
        i64 key_first = 0, slot_first = 0;
        for (const Found& fh : found_) {
            poll();
            const Value h = fh.h;
            if (h.is_int()) {
                ties.push_back(h);
                continue;
            }
            const i32 rk = fh.rk, rs = fh.rs;
            if (fh.slot && rk < 2 && rs < 2 && fh.narrow_first != fh.narrow_last && (fh.narrow_first ? rk : rs) == 1) {
                // (the pointer the slot)
                out.set(h, fh.narrow_last);
                ++(fh.narrow_last ? slot_first : key_first);
                decided_.push_back(h);
                continue;
            }
            if ((rk == 2 && rs == 2) || (rk == 1 && rs == 1) || pointed(h) || (rs == 2 && fh.chosen_last) ||
                (rk == 2 && fh.chosen_first)) {
                ties.push_back(h);
                continue;
            }
            if (std::max(rk, rs) < 2) continue;  // (no evidence: the ties' order)
            out.set(h, rs == 2);
            ++(rs == 2 ? slot_first : key_first);
            decided_.push_back(h);
        }
        out.fallback = slot_first > key_first;
        if (ties.empty()) return;
        // the families: the places of the decided hashes' slots, in their orders
        std::map<Family, u8> facts;  // 1: key first, 2: slot first, 3: both
        std::vector<std::pair<Value, bool>> made;
        {
            // (the ties read in the fallback's order meanwhile)
            Parser parser(out, nullptr, held_);
            auto place = [&](Value slot) -> std::optional<Family> {
                if (!is_word(slot)) return std::nullopt;
                std::optional<Path> p;
                try {
                    p = parser.parse(slot);
                } catch (const Error&) {
                    return std::nullopt;
                }
                if (!p || p->reference) return std::nullopt;
                return family_of(*p);
            };
            for (Value h : decided_) {
                const std::span<const Value> parts = hash_parts(h);
                const bool sf = out.slot_first(h);
                if (const auto f = place(sf ? parts.front() : parts.back())) facts[*f] |= sf ? 2 : 1;
            }
            auto fact = [&](const std::optional<Family>& f) -> u8 {
                if (!f) return 0;
                const auto it = facts.find(*f);
                return it == facts.end() ? 0 : it->second;
            };
            for (Value h : ties) {
                poll();
                u8 fk = 0, fs = 0;
                if (const auto b = both_tables(h)) {
                    fk = fact(Family{Word256::of(b->first.n), {}});
                    fs = fact(Family{Word256::of(b->second.n), {}});
                } else {
                    const std::span<const Value> parts = hash_parts(h);
                    fk = fact(place(parts.back()));
                    fs = fact(place(parts.front()));
                }
                // (the reading whose slot's family hashes in its order, the
                // other's not in its own)
                const bool by_key = fk == 1, by_slot = fs == 2;
                made.emplace_back(h, by_key != by_slot ? by_slot : out.fallback);
            }
        }
        for (const auto& [h, sf] : made) out.set(h, sf);
    }

private:
    // a hash, its words' ranks (the least of the functions that read it)
    struct Found {
        Value h;
        bool slot = true;  // read as a slot in one of them; not: the key of a mapping whose slot is known, each time
        i32 rk = 0, rs = 0;
        bool narrow_first = false, narrow_last = false;  // no slot, in each of the functions
        bool chosen_first = false, chosen_last = false;  // one of several constants, in one of them
    };
    void found(const Found& n) {
        bool ins = false;
        u32& k = found_at_.slot(n.h, &ins);
        if (ins) {
            found_.push_back(n);
            k = u32(found_.size());
            return;
        }
        Found& f = found_[k - 1];
        f.slot = f.slot || n.slot;
        f.rk = std::min(f.rk, n.rk);
        f.rs = std::min(f.rs, n.rs);
        f.narrow_first = f.narrow_first && n.narrow_first;
        f.narrow_last = f.narrow_last && n.narrow_last;
        f.chosen_first = f.chosen_first || n.chosen_first;
        f.chosen_last = f.chosen_last || n.chosen_last;
    }

    // a word that is no slot: of 160 bits or fewer - masked so, the caller, a
    // field -, or a value of the calldata the function checks to be so
    // (`_param3 == address(_param3)`)
    bool narrow(Value part) const {
        if (!is_word(part)) return false;
        Value w = word(part);
        if (const Value v = value(w); !v.nil()) w = v;
        auto bits = [](Value v) { return v.is_expr() && alg::max_bits(v) <= 160; };
        // (a variable: each of its values)
        if (const std::vector<Value>* vs = is_var(w) ? values_.find(w) : nullptr) return !vs->empty() && std::ranges::all_of(*vs, bits);
        return narrow_.contains(w) || bits(w);
    }
    // a word that is one of several constants: a variable only numbers are put in
    bool chosen(Value part) const {
        if (!is_word(part)) return false;
        const std::vector<Value>* vs = is_var(word(part)) ? values_.find(word(part)) : nullptr;
        return vs && !vs->empty() && std::ranges::all_of(*vs, [](Value v) { return v.is_int(); });
    }
    // the values of the calldata the lines check to be narrow
    void checked(Value t) {
        check_stack();
        if (!t.is_trace()) return;
        for (Value l : t.args()) {
            poll();
            if (l.is(Op::IF) || l.is(Op::WHILE)) test(l[0]);
            if (l.is_expr() && !l.is(Op::ASM))
                for (Value a : l.args())
                    if (a.is_trace()) checked(a);
        }
    }
    void test(Value c) {
        check_stack();
        if (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
            test(c[0]);
        } else if (c.is(Op::AND) || c.is(Op::OR)) {
            for (Value x : c.args()) test(x);
        } else if (c.is(Op::EQ, 2)) {
            for (const auto& [x, m] : {std::pair{c[0], c[1]}, std::pair{c[1], c[0]}})
                if (m.is(Op::MASK_SHL, 4) && m[3] == x && from_calldata(x) && alg::max_bits(m) <= 160) narrow_.add(x);
        } else if (const auto m = alg::as_mask(c); m && m->concrete() && from_calldata(m->x)) {
            // (its bits from 160 on, or from lower, are zero: `not Mask(96, 160, _param1)`)
            if (m->ioff() > 0 && m->ioff() <= 160 && m->ioff() + m->isize() == 256) narrow_.add(m->x);
        }
    }

    // the slots the ranges of v start at, and end at: `stor[sha3(5, _3) len 5] = 0`
    void ranges(Value v, MemoSet<Value>& in) {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_STORAGE | F_WRITES) || v.is(Op::ASM) || !in.add(v)) return;
        poll();
        if (v.is(Op::STORAGE_RANGE, 2) || v.is(Op::STORE_RANGE, 3)) reach(v[0]);
        for (Value c : v.args()) {
            if (c.is(Op::SLOTS_TO, 2))
                for (Value s : c.args()) reach(s);
            ranges(c, in);
        }
    }

    // the hashes parse() may read in idx: its slots, the bases of its sums,
    // the words of its data - each once a function, inner ones first; again
    // for one that is a slot, met as a key before (slot)
    void reach(Value idx, bool slot = true) {
        check_stack();
        const Value w = word(idx);
        if (!(slot ? seen_ : keys_).add(w)) return;
        if (const Value v = value(w); !v.nil()) {
            reach(v, slot);
            return;
        }
        if (w.is_int()) {
            if (both_tables(w)) found(Found{w, slot, 2, 2});
            return;
        }
        if (w.is(Op::LENGTH, 1)) {
            reach(w[0], slot);
            return;
        }
        if (w.is(Op::SHA3)) {
            const std::span<const Value> parts = hash_parts(w);
            if (parts.empty()) return;
            if (parts.size() == 1) {
                if (is_word(parts[0])) reach(parts[0], slot);
                return;
            }
            // (the one of the two that is a slot, where the ranks say which)
            const i32 rk = slot_rank(parts.back()), rs = slot_rank(parts.front());
            if (is_word(parts.back())) reach(parts.back(), slot && !(rs == 2 && rk < 2));
            if (is_word(parts.front())) reach(parts.front(), slot && !(rk == 2 && rs < 2));
            found(Found{w, slot, rk, rs, narrow(parts.front()), narrow(parts.back()), chosen(parts.front()), chosen(parts.back())});
            return;
        }
        if (w.is(Op::ADD))
            for (Value t : w.args()) {
                if (t.is(Op::ADD))
                    for (Value u : t.args()) reach(u, slot);
                else
                    reach(t, slot);
            }
    }

    // how much a part of a hash is a slot (above)
    i32 slot_rank(Value part) {
        if (!is_word(part)) return 0;
        return rank(word(part));
    }
    i32 rank(Value w) {
        check_stack();
        if (const u8* r = ranks_.find(w)) return *r - 1;
        // (a variable being looked at: no slot meanwhile)
        ranks_.put(w, 1);
        i32 r = 0;
        if (const Value v = value(w); !v.nil()) {
            r = rank(v);
        } else if (w.is_int() || (w.is(Op::LOC, 1) && w[0].is_int())) {
            r = 2;
        } else if (w.is(Op::SHA3)) {
            const std::span<const Value> parts = hash_parts(w);
            if (parts.size() == 1)
                r = slot_rank(parts[0]);
            else if (parts.size() > 1)
                // (a mapping's at a slot a variable is one of: read, by its reference)
                r = chosen(parts.back()) || chosen(parts.front()) ? 2 : std::max(slot_rank(parts.back()), slot_rank(parts.front()));
        } else if (w.is(Op::ADD)) {
            // (as parse() reads a sum: one base - a hash, a constant of the
            // tables - plus the rest, or one constant plus the rest)
            SmallVec<Value, 8> terms;
            for (Value t : w.args()) {
                if (t.is(Op::ADD))
                    for (Value u : t.args()) terms.push_back(u);
                else
                    terms.push_back(t);
            }
            usize bases = 0, consts = 0;
            Value base;
            for (Value t : terms) {
                const bool table = t.is_int() && bool(hash_constant(Word256::from_value(t)));
                if (t.is(Op::SHA3) || table || (held_ && held_->hashed(t))) {
                    ++bases;
                    base = t;
                } else if (t.is_int()) {
                    ++consts;
                }
            }
            if (bases == 1) {
                r = rank(base);
            } else if (bases == 0 && consts == 1) {
                // (a fixed array's element at the constant - x - 1 is no
                // element of an array at 2^256 - 1; a sum's constants are
                // signed: a base past 2^255 is a big negative one)
                r = 2;
                for (Value t : terms)
                    if (t.is_int() && EvmInt(t).sign() < 0 && -EvmInt::pow2(64) < EvmInt(t)) r = 0;
            }
        } else if (is_var(w)) {
            // (a slot only when it holds a hash's place: a counter is none,
            // whatever its numbers)
            r = location(w) ? 2 : 0;
        } else if (from_calldata(w)) {
            r = 1;
        }
        ranks_.put(w, u8(r + 1));
        return r;
    }
    // a hash's place - an element of a mapping, of an array - as the paths
    // read it: a hash of a slot, a sum over one, a constant of the hash tables,
    // a variable each value of which is one
    bool location(Value w) {
        check_stack();
        if (const u8* l = locations_.find(w)) return *l == 2;
        // (a variable being looked at: none meanwhile)
        locations_.put(w, 1);
        bool l = false;
        if (const Value v = value(w); !v.nil()) {
            l = location(v);
        } else if (w.is(Op::SHA3)) {
            l = rank(w) == 2;
        } else if (w.is_int()) {
            l = bool(hash_constant(Word256::from_value(w)));
        } else if (w.is(Op::ADD)) {
            SmallVec<Value, 8> terms;
            for (Value t : w.args()) {
                if (t.is(Op::ADD))
                    for (Value u : t.args()) terms.push_back(u);
                else
                    terms.push_back(t);
            }
            usize bases = 0;
            Value base;
            for (Value t : terms)
                if (t.is(Op::SHA3) || (held_ && held_->hashed(t)) || (t.is_int() && location(t))) {
                    ++bases;
                    base = t;
                }
            l = bases == 1 && location(base);
        } else if (is_var(w)) {
            if (const std::vector<Value>* vs = values_.find(w); vs && !vs->empty()) {
                l = true;
                for (Value v : *vs) l = l && location(word(v));
            }
        }
        locations_.put(w, l ? 2 : 1);
        return l;
    }

    // what a tag holds; NIL: none
    Value value(Value w) const { return held_ ? held_->value(w) : Value(); }

    const Held* held_;
    VarValues values_;           // the function's
    MemoSet<Value> seen_, keys_;  // the function's: the words read as slots, as keys
    Memo<Value, u8> ranks_;      // a word -> its rank + 1 (the function's)
    Memo<Value, u8> locations_;  // a word -> 2 a location, 1 not (the function's)
    MemoSet<Value> narrow_;      // the values of the calldata it checks to be narrower than a word
    std::vector<Found> found_;
    Memo<Value, u32> found_at_;  // a hash -> its index in found_ + 1
    std::vector<Value> decided_;
};

// ---- the analysis ---------------------------------------------------------------------------------

struct Fn {
    FunctionInfo* info;
    Value trace;         // being rewritten
    u32 tag0 = 0, tag1 = 0;  // its tags (Held): [tag0, tag1)
    bool marks = false;      // it has slots marked among its values (carry_keys)
};

// The lines of a trace each word of the storage is read or written in, a
// line once (an if's and a loop's own expressions: the lines under them are
// lines of their own), counted to the first of the word's accesses in the
// line - what the type of a slot weighs the kinds of its accesses by: the
// sum over a kind's accesses is the number of the (line, word) pairs it
// has, however a word's bits were split in accesses.
class LineCounts {
public:
    LineCounts(const Accesses& acc, std::vector<u32>& lines) : acc_(acc), lines_(lines) {}
    void trace(Value t) {
        check_stack();
        if (!t.is_trace()) return;
        for (Value l : t.args()) {
            poll();
            if (!l.is_expr() || l.is(Op::ASM) || !seen_lines_.add(l)) continue;
            in_.clear();
            many_.clear();
            Memo<Value, u8> seen;
            if (l.is(Op::STORE, 4)) note(Access{l[0], l[1], l[2]});
            for (Value a : l.args()) exp(a, seen);
            std::sort(in_.begin(), in_.end());
            in_.erase(std::unique(in_.begin(), in_.end()), in_.end());
            words_.clear();
            for (usize i : in_) {
                const u64 w = acc_[i].idx.raw();
                if (std::find(words_.begin(), words_.end(), w) != words_.end()) continue;
                words_.push_back(w);
                lines_[i] += std::find(many_.begin(), many_.end(), i) != many_.end() ? 2 : 1;
            }
            for (Value a : l.args())
                if (a.is_trace()) trace(a);
        }
    }

private:
    void note(const Access& a) {
        if (const auto i = acc_.index(a)) in_.push_back(*i);
    }
    // (r12) the words of the slots from one on, as many as something says: two
    // lines, what the copy of a bytes' or an array's data printed before it was
    // one - its first word, then the others
    void note(const Access& a, Value count) {
        const usize n = in_.size();
        note(a);
        if (!count.is_int() && in_.size() > n) many_.push_back(in_.back());
    }
    void exp(Value v, Memo<Value, u8>& seen) {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || v.is_trace() || !v.has_flags(F_STORAGE) || v.is(Op::ASM) || !seen.add(v)) return;
        if (v.is(Op::STORAGE, 3)) {
            note(Access{v[0], v[1], v[2]});
        } else if (const auto a = words_access(v)) {
            const Value words = v[2];
            note(*a, words[1]);
            for (Value c : words.children()) exp(c, seen);
            return;
        } else if (v.is(Op::STORAGE_RANGE, 2)) {
            note(Access{Value::small(256), Value::small(0), v[0]}, v[1]);
        }
        for (Value c : v.children()) exp(c, seen);
    }
    const Accesses& acc_;
    std::vector<u32>& lines_;
    std::vector<usize> in_, many_;
    std::vector<u64> words_;
    Memo<Value, u8> seen_lines_;
};

// a placeholder variable (python's ("sv", None)): the shape of a form only
constexpr u32 NO_VAR = 0xffffffffu;

class FormRewrite;

class Analysis {
public:
    Analysis(std::vector<Fn>& fns, std::span<const FunctionInfo> internals, const ContractShared& shared,
             Parser& parser, Held& held, const ComputedSlots& computed, const Options& opts)
        : fns_(fns),
          internals_(internals),
          shared_(shared),
          parser_(parser),
          held_(held),
          computed_(computed),
          opts_(opts),
          layout_(std::make_shared<StorageLayout>()),
          types_(layout_->types) {}

    std::shared_ptr<StorageLayout> run();

private:
    struct Root {
        std::vector<RootAccess> accs;
        std::optional<u32> type;
        std::optional<std::vector<Range>> fields;
        i64 slots = 0;  // the slots from its own on, never accessed alone (Accesses::side): an array's in its place
    };

    std::optional<Path> place_of(Value slot);
    // ---- python Storage.__init__ ----
    void find_accesses();
    void type_roots();
    void fixed_lengths_and_moves();
    std::optional<u64> fixed_length(const Word256& root, const StorageType& t);
    void merge_struct_arrays();
    bool array_in_place(const Word256& n, Root& r);
    void stored_arrays();
    std::optional<Path> element_at(const Word256& n);
    void find_bytes_getters();
    void names();
    std::optional<Word256> returned_struct(Value trace);
    std::optional<Word256> returned_slots(Value trace);
    // ---- forms ----
    Value form(Value size, Value off, Value idx, bool write);
    Value path_form(const Path& p, i64 size, Value off, bool words = false);
    Value range_place(Value slot);
    Value word_place(const Access& a);
    Value member_form(const Access& a);
    Value pointer_form(const Access& a);
    Value typed_form(const Access& a, bool write);
    Value joined_form(const Access& a);
    Value slot_place(Value slot);
    Value text_form(Value slot, Value word);
    Value slots_named(Value trace, usize fn);
    Base offset_base(Value e, usize access);
    bool input_pointer_in(Value e, usize access);
    bool index_in_loops(Value slot, u32 fn, bool scales = true);
    // what a getter's access is of its root's variable
    enum class Of : u8 {
        None,    // no value of it by the function's params, or one a member holds
        Element, // the variable's value, an element
        Member,  // the bits of a struct's member
    };
    struct Read {
        Of of = Of::None;
        u8 keys = 0;  // the keys (indexes) from the variable to the element
        u32 bit = 0;  // Member: its first bit from the element's
    };
    Read getter_path(std::optional<u32> t, std::span<const Step> sts, i64 size, Value off, bool array = false);
    bool only_member(const Root& r, const Read& m, i64 size);
    Value rewrite(Value trace, bool marks = false);
    Value getter_trace(usize fn);

    std::vector<Fn>& fns_;
    std::span<const FunctionInfo> internals_;
    const ContractShared& shared_;
    Parser& parser_;
    Held& held_;  // the variables of the traces' slots (each trace tagged by it)
    const ComputedSlots& computed_;  // the slots of the traces that were computed of constants
    const Options& opts_;
    std::shared_ptr<StorageLayout> layout_;
    Types types_;

    Accesses accesses_;
    std::vector<std::vector<u32>> where_;          // per access: the functions it is in
    std::vector<std::unique_ptr<Known>> known_;    // per function, made when asked
    // ... with a name for each web of its loops' variables (webs.hpp): the
    // slots of its accesses, as each loop reads them
    struct ByWebs {
        Known known;
        Memo<Value, u32> at;                    // a slot -> its index in slots + 1
        std::vector<std::vector<Value>> slots;
    };
    std::vector<std::unique_ptr<ByWebs>> by_webs_;
    std::vector<std::optional<Path>> steps_;       // per access (python self.steps)
    // per access at b + k - b the base of a struct the code computes (Keyed),
    // 0 < k < 2^16: (b, k), printed as member k of the struct at b when raw
    struct Member {
        Value base;
        u32 k = 0;
    };
    std::vector<Member> members_;
    // per access whose slot is k + p, k < 2^16 its root and p a storage
    // pointer the function is reached with (input_pointer), or - a mapping's
    // element's - one a variable holds: its path, the place it is at from the
    // pointer on (no variable at k: pointer_form)
    std::vector<std::optional<Path>> pointers_;
    std::map<Word256, Root> roots_;                // python by_root, types, fields
    std::map<Word256, i64> stored_;                // a constant slot several are stored from at once -> how many (Accesses::stored)
    std::map<Word256, u64> lengths_;               // python self.lengths
    std::optional<Turns> turns_;                   // (made for the first array of no length)
    std::vector<std::optional<std::pair<Value, Value>>> bytes_getters_;  // per function: (key, trace)
    std::map<Word256, u32> var_of_root_;
    std::map<std::pair<Word256, std::pair<i64, i64>>, u32> var_of_field_;
    Memo<Key3, Value> forms_read_, forms_write_;
    std::unique_ptr<Checker> checker_;
    std::unique_ptr<FormRewrite> rewriter_;

    const Known& known(u32 fn) {
        if (!known_[fn]) {
            auto k = std::make_unique<Known>();
            bounded_visit(k->bounded, fns_[fn].trace, true, false);
            values_visit(k->values, fns_[fn].trace);
            MemoSet<Value> seen;
            // (the loops' variables: by their webs, index_in_loops)
            scaled_visit(fns_[fn].trace, false, seen, k->scaled);
            // (a tag of its slots' variables: the one value it stands for)
            for (u32 i = fns_[fn].tag0; i < fns_[fn].tag1; ++i) k->values.add(held_.tag(i), held_.value(held_.tag(i)));
            known_[fn] = std::move(k);
        }
        return *known_[fn];
    }
};

// the path of a slot of the contract's variables; none: raw, or a mapping's
// element at a slot nothing says (Path::reference)
std::optional<Path> Analysis::place_of(Value slot) {
    try {
        std::optional<Path> p = parser_.parse(slot);
        if (p && !p->reference) return p;
    } catch (const Error&) {  // (python logs the exception: the access is raw)
    }
    return std::nullopt;
}

// the base of a struct e is, or holds as a term (b + i: what is at b, at i
// from it), in every function the access is in: the least of them
Base Analysis::offset_base(Value e, usize access) {
    if (access >= where_.size() || where_[access].empty()) return Base::None;
    Base r = Base::Keyed;
    for (u32 f : where_[access]) {
        const Known& k = known(f);
        std::vector<Value> seen;
        Base b = Base::None;
        if (e.is(Op::ADD)) {
            for (Value t : e.args()) {
                seen.clear();
                b = std::max(b, base_of(t, k, seen));
            }
        } else {
            b = base_of(e, k, seen);
        }
        r = std::min(r, b);
        if (r == Base::None) break;
    }
    return r;
}

// Whether what the slot adds to its root is an index in each loop of the
// function that reads the access: the loops number their variables from the
// same first one, so that the index `t` of a loop is a hash, or a position of
// the memory, in the next - of its name's values, not of its own.
bool Analysis::index_in_loops(Value slot, u32 fn, bool scales) {
    if (!by_webs_[fn]) {
        by_webs_[fn] = std::make_unique<ByWebs>();
        ByWebs& w = *by_webs_[fn];
        Webs webs(fns_[fn].trace);
        if (webs.lost()) return false;
        bounded_visit(w.known.bounded, webs.trace(), true, false);
        values_visit(w.known.values, webs.trace());
        MemoSet<Value> seen;
        scaled_visit(webs.trace(), true, seen, w.known.scaled);
        Accesses own;
        own.find(webs.trace());
        for (usize i = 0; i < own.size(); ++i) {
            bool ins = false;
            u32& k = w.at.slot(webs.restored(own[i].idx), &ins);
            if (ins) {
                w.slots.emplace_back();
                k = u32(w.slots.size());
            }
            w.slots[k - 1].push_back(own[i].idx);
        }
    }
    const ByWebs& w = *by_webs_[fn];
    const u32* k = w.at.find(slot);
    if (!k) return false;
    for (Value s : w.slots[*k - 1]) {
        const std::optional<Path> p = place_of(s);
        std::vector<Value> seen;
        if (!p || p->steps.empty() || p->steps[0].kind != Step::Kind::Off || !index_like(p->steps[0].e, w.known, seen, scales)) return false;
    }
    return true;
}

// e a storage pointer the function is reached with in every function the
// access is in
bool Analysis::input_pointer_in(Value e, usize access) {
    if (access >= where_.size() || where_[access].empty()) return false;
    for (u32 f : where_[access]) {
        std::vector<Value> seen;
        if (input_pointer(e, known(f), seen) != Input::Yes) return false;
    }
    return true;
}

void Analysis::find_accesses() {
    where_.clear();
    known_.clear();
    known_.resize(fns_.size());
    by_webs_.clear();
    by_webs_.resize(fns_.size());
    stored_.clear();
    for (u32 i = 0; i < fns_.size(); ++i) {
        Accesses own;
        own.find(fns_[i].trace);
        for (usize k = 0; k < own.size(); ++k) {
            const Access& a = own[k];
            accesses_.add(a, own.written(k), own.cut(k), own.read(k), own.together(k), !own.whole_word(k));
            if (own.packed(k)) accesses_.pack(a);
            if (own.computed(k)) accesses_.compute(a);
            if (!own.truth(k)) accesses_.number(a);
            accesses_.beside(a, own.side(k));
            if (own.span(k) > 1) accesses_.beside(a, own.span(k));  // (alone, or a number of them computed: so still)
            const usize at = *accesses_.index(a);
            if (where_.size() <= at) where_.resize(at + 1);
            if (where_[at].empty() || where_[at].back() != i) where_[at].push_back(i);
        }
        for (const Accesses::Stored& s : own.stored()) {
            const auto [it, first] = stored_.emplace(Word256::from_value(s.slot), s.slots);
            if (!first) it->second = it->second == Accesses::kMany || s.slots == Accesses::kMany ? Accesses::kMany : std::max(it->second, s.slots);
        }
    }
    where_.resize(accesses_.size());
    steps_.assign(accesses_.size(), std::nullopt);
    members_.assign(accesses_.size(), Member{});
    pointers_.assign(accesses_.size(), std::nullopt);
    std::vector<bool> pointer(accesses_.size(), false), element(accesses_.size(), false);
    for (usize i = 0; i < accesses_.size(); ++i) {
        poll();
        std::optional<Path> st;
        try {
            st = parser_.parse(accesses_[i].idx);
        } catch (const Error&) {  // (python logs the exception: the access is raw)
            st.reset();
        }
        // b + k, b the base of a struct the code computes - a hash, a
        // namespace's base, a variable holding one - and k a member's offset:
        // member k of the struct at b, never an element b of a fixed array at
        // k (`stor3[_24]`: no array at 3 the code has; the same base, one
        // struct). Raw - its member printed as one (member_form) where b is
        // a variable or a namespace's base; a hash written out keeps its
        // slot's sum, stor[h + k], as short (a variable that is such a base
        // plus a constant: the member counted from the base)
        if (const Value idx = held_.unmoved(accesses_[i].idx); idx.is(Op::ADD, 2) && !idx[1].is(Op::ADD) && !idx[1].is(Op::SHA3)) {
            const auto k = small_of(idx[0]);
            if (k && *k > 0 && *k < (i64(1) << 16) && offset_base(idx[1], i) == Base::Keyed)
                members_[i] = Member{idx[1], u32(*k)};
        }
        // (a mapping at a slot a variable holds, `m = flag ? a : b; m[k]`; one
        // that is such a struct's member: printed from there, pointer_form)
        if (st && !st->steps.empty() && st->steps[0].kind == Step::Kind::Off && !st->steps[0].e.is_int() &&
            (st->reference || (st->root < Word256::of(u64(1) << 16) && offset_base(st->steps[0].e, i) != Base::None))) {
            if (st->steps.size() > 1) pointers_[i] = std::move(st);
            continue;
        }
        if (st && !st->steps.empty() && st->steps[0].kind == Step::Kind::Off && !st->steps[0].e.is_int()) {
            // (an element's address - c + S x, S > 1 - plus a member's offset is
            // no index of an array at that offset, however bounded x is)
            bool any = false, sure = false, elem = false;
            for (u32 f : where_[i]) {
                std::vector<Value> seen;
                if (element_pointer(st->steps[0].e, known(f), seen)) {
                    elem = true;
                    break;
                }
                seen.clear();
                sure = sure || index_like(st->steps[0].e, known(f), seen, false) || index_in_loops(accesses_[i].idx, f, false);
                seen.clear();
                any = any || sure || index_like(st->steps[0].e, known(f), seen) || index_in_loops(accesses_[i].idx, f);
            }
            // (k + p, p a storage pointer the function is reached with - a
            // param, a word of the calldata, the caller, a loop stepping from
            // one -, no index: the place p points at, k from it - a struct's
            // member, a mapping at it -, never the element p of a fixed array
            // at k, `stor3[_param1]`, nor a variable at k: printed from the
            // pointer, pointer_form)
            if (!elem && !any && st->root < Word256::of(u64(1) << 16) && input_pointer_in(st->steps[0].e, i)) {
                pointers_[i] = std::move(st);
                continue;
            }
            // (past a slot that is a hash, x is no pointer: its index; one that
            // is so by what it is multiplied with alone may count the words of
            // what the variable there is the length of)
            if (elem) element[i] = true;
            if (elem || (!sure && st->root < Word256::of(u64(1) << 16))) pointer[i] = true;
        }
        steps_[i] = std::move(st);
    }
    // A slot plus what's no index (a storage pointer plus a member's offset,
    // a slot read from the calldata) is taken for an element of a fixed array
    // only where nothing else is: not to make the variable, the mapping or the
    // array at that slot an array of what it isn't - it's the slot it is then.
    std::vector<Word256> others;
    for (usize i = 0; i < accesses_.size(); ++i)
        if (steps_[i] && !pointer[i]) others.push_back(steps_[i]->root);
    std::sort(others.begin(), others.end());
    // (a member of an element whose address a variable holds - c + S x, S > 1
    // - is no element of an array at its offset: raw)
    for (usize i = 0; i < accesses_.size(); ++i)
        if (element[i] || (pointer[i] && std::binary_search(others.begin(), others.end(), steps_[i]->root)))
            steps_[i].reset();
    std::vector<u32> lines(accesses_.size(), 0);
    for (const Fn& f : fns_) {
        LineCounts lc(accesses_, lines);
        lc.trace(f.trace);
    }
    for (usize i = 0; i < accesses_.size(); ++i) {
        const Access& a = accesses_[i];
        if (steps_[i] && a.size.is_small())
            roots_[steps_[i]->root].accs.push_back(
                RootAccess{steps_[i]->steps, a.size, a.off, accesses_.written(i), lines[i], accesses_.cut(i), accesses_.read(i),
                           accesses_.together(i), accesses_.whole_word(i), accesses_.packed(i), accesses_.computed(i),
                           accesses_.truth(i), accesses_.side(i), accesses_.span(i)});
    }
}

// the slots a fixed array of so many elements takes
EvmInt array_slots(const Types& types, const StorageType& t, u64 length) {
    const u16 width = types.elem_width(t.elem);
    return width < 256 ? floordiv(EvmInt::from_u64(length) + EvmInt(i64(256 / width) - 1), EvmInt(i64(256 / width)))
                       : EvmInt::from_u64(length) * EvmInt::from_u64(t.stride);
}

// Whether the slot n is only ever read with those after it, never alone, and
// none of those is a variable of its own: an array in its place - the list
// that starts after its length, Harvest's rewardTokens; a fixed array copied
// whole -, of as many slots as the code takes at once, of values as wide as
// it reads them. Its type then, and its slots; else nothing is said.
bool Analysis::array_in_place(const Word256& n, Root& r) {
    i64 slots = 1, bits = 0;
    for (const RootAccess& a : r.accs) {
        const auto size = small_of(a.size);
        if (!a.steps.empty() || !is_small(a.off, 0) || !size || *size <= 0 || *size > 256 || (a.side <= 1 && a.side != Accesses::kMany)) return false;
        slots = slots == Accesses::kMany || a.side == Accesses::kMany ? Accesses::kMany : std::max(slots, a.side);
        bits = std::max(bits, *size);
    }
    if (slots == 1) return false;
    // (as many as the code computes: two at least)
    if (const auto next = roots_.upper_bound(n);
        next != roots_.end() && pan::sub(next->first, n) < Word256::of(slots == Accesses::kMany ? 2 : u64(slots)))
        return false;
    // (an array of values narrower than half a slot packs them: these are one a
    // slot, a uint256's)
    const u32 value = types_.value(u16(bits));
    r.type = types_.array(StorageType::Kind::Fixed, types_.elem_width(value) < 256 ? types_.value(256) : value, 1);
    r.slots = slots;
    return true;
}

// The slots stored at once from a constant one on that nothing else accesses,
// the rows of a `uint256[3][4]` stored one by one in a constructor: arrays in
// their place as well, past the slots of the variable before them.
void Analysis::stored_arrays() {
    for (const auto& [n, slots] : stored_) {
        if (roots_.count(n)) continue;
        if (const auto next = roots_.lower_bound(n); next != roots_.begin()) {
            const auto& [p, before] = *std::prev(next);
            const StorageType* t = before.type ? &types_[*before.type] : nullptr;
            // (a struct, a list of a number of slots not said: any of them)
            if (before.slots == Accesses::kMany || (t && t->kind == StorageType::Kind::Struct && !t->slots)) continue;
            u64 taken = t && t->kind == StorageType::Kind::Struct  ? *t->slots
                        : t && t->kind == StorageType::Kind::Fixed ? std::max(t->stride, u64(before.slots))
                                                                   : 1;
            if (pan::sub(n, p) < Word256::of(taken) || element_at(n)) continue;
        }
        Root r;
        RootAccess a;
        a.size = small(256);
        a.off = small(0);
        a.written = Written::Yes;
        a.read = false;
        a.side = slots;
        r.accs.push_back(std::move(a));
        if (array_in_place(n, r)) roots_.emplace(n, std::move(r));
    }
}

// The element that a constant slot of no variable is, of a fixed array before
// it whose length is known: a row of it copied, stored. nullopt: none.
std::optional<Path> Analysis::element_at(const Word256& n) {
    auto it = roots_.upper_bound(n);
    if (it == roots_.begin()) return std::nullopt;
    const auto& [p, r] = *--it;
    const auto length = lengths_.find(p);
    if (p == n || !r.type || types_[*r.type].kind != StorageType::Kind::Fixed || length == lengths_.end()) return std::nullopt;
    const auto d = pan::sub(n, p).as_u64();
    if (!d || !(EvmInt::from_u64(*d) < array_slots(types_, types_[*r.type], length->second))) return std::nullopt;
    return Path{p, {Step{Step::Kind::Off, mk_uint(*d), false}}};
}

void Analysis::type_roots() {
    for (auto& [n, r] : roots_) {
        poll();
        r.type.reset();
        r.fields.reset();
        r.slots = 0;
        bool direct = true, in_word = true;
        for (const RootAccess& a : r.accs) {
            if (!a.steps.empty() || !a.off.is_small()) direct = false;
            else if (a.off.small_val() < 0 || a.off.small_val() >= 256) in_word = false;
        }
        if (direct && !in_word) continue;  // (bits out of the word: raw, stor[slot])
        if (direct && array_in_place(n, r)) continue;
        if (direct) {
            auto read = [&](i64 s, i64 o) {
                for (const RootAccess& a : r.accs)
                    if (is_small(a.size, s) && is_small(a.off, o)) return true;
                return false;
            };
            if (read(1, 0) && read(7, 1) && read(255, 1)) {
                // (none of its data read: a bytes, or a string, only if its
                // length is read as theirs is - the lowest bit tells a short one,
                // whose length is the 7 bits from the bit 1, from a long one, the
                // bits from 1 on. A flag in the bit 0 of an uint8 and the 7 bits
                // above it are no bytes)
                r.type = types_.bytes();
                continue;
            }
            try {
                r.fields = fields_layout(r.accs);
            } catch (const Error&) {
                r.fields.reset();
            }
            continue;
        }
        try {
            r.type = type_of(types_, r.accs);
        } catch (const Error&) {  // (python logs it: the root has no type, its accesses raw)
            r.type.reset();
        }
    }
}

void Analysis::fixed_lengths_and_moves() {
    // root -> the length of the fixed array there, when the functions that
    // index it check the index is below a number first (and all the same)
    std::map<Word256, std::vector<EvmInt>> found;
    for (u32 fi = 0; fi < fns_.size(); ++fi) {
        const Bounded checked = checked_below(fns_[fi].trace, false, true);
        if (checked.list.empty()) continue;
        Accesses own;
        own.find(fns_[fi].trace);
        for (usize k = 0; k < own.size(); ++k) {
            const auto at = accesses_.index(own[k]);
            if (!at || !steps_[*at]) continue;
            const Path& st = *steps_[*at];
            if (st.steps.empty() || st.steps[0].kind != Step::Kind::Off || st.steps[0].e.is_int()) continue;
            const auto rit = roots_.find(st.root);
            if (rit == roots_.end() || !rit->second.type) continue;
            const StorageType& t = types_[*rit->second.type];
            if (t.kind != StorageType::Kind::Fixed) continue;
            const Access& a = own[k];
            const Value e = st.steps[0].e;
            Value i;
            if (types_.elem_width(t.elem) < 256 && a.size.is_small()) {
                i = packed(e, a.off, a.size);
            } else {
                const Lin l = linear(e);
                if (l.stride == EvmInt::from_u64(t.stride) && l.c.is_zero()) i = l.index;
            }
            if (i.nil()) continue;
            if (const auto* n = checked.find(i); n && *n) {
                auto& v = found[st.root];
                if (std::find(v.begin(), v.end(), **n) == v.end()) v.push_back(**n);
            }
        }
    }
    for (const auto& [n, ls] : found)
        if (ls.size() == 1)
            if (const auto u = ls[0].to_u64()) lengths_[n] = *u;
    // ... or, none checked, as many as the code takes at once from the first
    // on, the array passed whole: `stor158[0 len 9]`, an address[9]
    for (const auto& [n, r] : roots_) {
        if (!r.type || r.slots || lengths_.count(n) || types_[*r.type].kind != StorageType::Kind::Fixed) continue;
        const StorageType& t = types_[*r.type];
        if (types_.elem_width(t.elem) < 256) continue;  // (packed: the last slot may hold fewer)
        i64 span = 1;
        for (const RootAccess& a : r.accs)
            if (a.steps.empty()) span = std::max(span, a.span);
        if (const auto s = stored_.find(n); s != stored_.end()) span = std::max(span, s->second);
        if (u64(span) > t.stride && u64(span) % t.stride == 0) lengths_[n] = u64(span) / t.stride;
    }

    // the roots a getter returns, as a variable
    std::vector<Word256> named;
    for (Fn& f : fns_) {
        if (!f.info->getter) continue;
        const auto g = traits::getter_of(*f.info);
        if (!g) continue;
        Narrow nw;
        const auto ga = getter_access(*g, nw.exp(g->value));
        if (!ga || ga->root) continue;
        if (const auto at = accesses_.index(ga->access); at && steps_[*at] && steps_[*at]->steps.empty())
            named.push_back(steps_[*at]->root);
    }
    // the fixed arrays whose length the functions check: the slots after the
    // first are theirs, not other variables - but the ones a getter returns
    bool moved = false;
    for (const auto& [n, length] : lengths_) {
        const auto rit = roots_.find(n);
        if (rit == roots_.end() || !rit->second.type) continue;
        const StorageType t = types_[*rit->second.type];
        if (t.kind != StorageType::Kind::Fixed) continue;
        const EvmInt slots = array_slots(types_, t, length);
        std::vector<Word256> moving;
        for (const auto& [r, root] : roots_) {
            if (r <= n) continue;
            const Word256 d = pan::sub(r, n);
            const auto du = d.as_u64();
            if (!du || !(EvmInt::from_u64(*du) < slots)) continue;
            if ((root.fields || root.slots) && std::find(named.begin(), named.end(), r) == named.end()) moving.push_back(r);
        }
        for (const Word256& r : moving) {
            const u64 d = *pan::sub(r, n).as_u64();
            const Value off = mk_uint(d);
            for (auto& st : steps_)
                if (st && st->root == r && st->steps.empty()) {
                    st->root = n;
                    st->steps.push_back(Step{Step::Kind::Off, off, false});
                }
            auto it = roots_.find(r);
            for (RootAccess& a : it->second.accs) {
                a.steps.insert(a.steps.begin(), Step{Step::Kind::Off, off, false});
                roots_[n].accs.push_back(a);
            }
            roots_.erase(it);
            moved = true;
        }
    }
    if (moved) type_roots();
}

// The length of the fixed array at root, when the code says it: its checks of
// the indexes (lengths_) - or (r12) the turns of the loops that read it, where
// every other access is one of the words they go through: Vyper's copy of a
// string's slots, `i = 0; while True: .. stor[4 + i] ..; if i + 1 != 5: i = i +
// 1, continue; break`.
std::optional<u64> Analysis::fixed_length(const Word256& root, const StorageType& t) {
    if (t.kind != StorageType::Kind::Fixed) return std::nullopt;
    if (const auto it = lengths_.find(root); it != lengths_.end()) return it->second;
    if (t.stride != 1 || types_.elem_width(t.elem) != 256) return std::nullopt;
    if (!turns_) {
        turns_.emplace();
        for (const Fn& f : fns_) turns_->find(f.trace);
    }
    u64 turns = 0, last = 0;  // the words the loops go through; the last one read by its number
    for (usize i = 0; i < accesses_.size(); ++i) {
        if (!steps_[i] || steps_[i]->root != root || steps_[i]->steps.empty()) continue;
        const Step& s = steps_[i]->steps[0];
        if (s.kind != Step::Kind::Off) return std::nullopt;
        const Lin l = linear(s.e);
        if (l.index.nil()) {
            const auto at = l.c.to_u64();
            if (!at) return std::nullopt;
            last = std::max(last, *at);
        } else {
            const auto n = l.stride == EvmInt(1) && l.c.is_zero() ? turns_->below(accesses_[i], l.index) : std::nullopt;
            if (!n) return std::nullopt;
            turns = std::max(turns, *n);
        }
    }
    return turns > last ? std::optional(turns) : std::nullopt;
}

// The fields of an array of structs: python's storage gives each root a
// fixed array of its own, and an array of structs a compiler lays out from a
// slot (Vyper's DynArray of structs, after its length; its fixed arrays of
// them) becomes as many fixed arrays of the struct's stride S as it has
// fields read - and, where an element's index is written with an offset
// (8 n - 3: the element n - 1 of an array at 5), more of them below it,
// near 2^256 for the slots the sum wraps to. Each root of the stride whose S
// slots hold no other variable, lowest first, starts one array of structs
// of S slots: the roots of its first element (of all of them when the code
// checks the indexes against a length) and those within S below it are
// moved there with their offset (the slot the same: r + e = r0 + (r - r0) +
// e), and the stride's roots past 2^255 when it has one such array - the
// forms find the elements' indexes and the fields. A fixed array of words
// inside an element (a field's words a loop reads with a counter of its
// own: no form of the struct's) is raw; one inside a fixed array of words
// whose length the code checks is its own. A recognition of the code's
// slots: every form is proven its access's (check.cpp), raw where it isn't.
void Analysis::merge_struct_arrays() {
    const Word256 half = pan::shl(Word256::of(255), Word256::of(1));
    std::map<u64, std::vector<Word256>> groups;  // (each in ascending order: roots_' order)
    std::vector<Word256> words, blocks;
    for (const auto& [r, root] : roots_) {
        if (root.type && types_[*root.type].kind == StorageType::Kind::Fixed) {
            const StorageType& t = types_[*root.type];
            if (t.stride > 1) {
                groups[t.stride].push_back(r);
                continue;
            }
            // (one in its place is a variable, no field's words)
            if (!root.slots && types_.elem_width(t.elem) == 256 && types_[t.elem].kind == StorageType::Kind::Value) {
                words.push_back(r);
                continue;
            }
        }
        blocks.push_back(r);
    }
    // r's offset from the start r0 of an array of S slots an element - as a
    // signed int Value
    auto offset_of = [&](const Word256& r, const Word256& r0) {
        return EvmInt(pan::sub(r, r0).to_value()).to_signed().value();
    };
    // the accesses of root r as root r0's: the offset first, or added to it
    auto move = [&](const Word256& r, const Word256& r0) {
        const Value d = offset_of(r, r0);
        auto shift = [&](std::vector<Step>& steps) {
            if (!steps.empty() && steps[0].kind == Step::Kind::Off)
                steps[0].e = alg::add(steps[0].e, d);
            else
                steps.insert(steps.begin(), Step{Step::Kind::Off, d, false});
        };
        for (auto& st : steps_)
            if (st && st->root == r) {
                st->root = r0;
                shift(st->steps);
            }
        auto it = roots_.find(r);
        for (RootAccess& a : it->second.accs) {
            shift(a.steps);
            roots_[r0].accs.push_back(a);
        }
        roots_.erase(it);
    };
    auto drop = [&](const Word256& r) {
        for (auto& st : steps_)
            if (st && st->root == r) st.reset();
        roots_.erase(r);
    };
    bool moved = false;
    // a fixed array of words whose length the code checks: the roots inside
    // it typed fixed arrays of words are its own, an index with an offset
    for (const Word256& c : words) {
        const auto it = lengths_.find(c);
        if (it == lengths_.end() || it->second < 2 || it->second >= (u64(1) << 32) || !roots_.count(c)) continue;
        const Word256 last = pan::add(c, Word256::of(it->second));
        if (last < c) continue;
        for (const Word256& r : words)
            if (c < r && r < last && roots_.count(r)) {
                move(r, c);
                moved = true;
            }
    }
    for (const auto& [stride, rs] : groups) {
        const Word256 S = Word256::of(stride);
        std::vector<Word256> blocking = blocks;  // (the other strides' roots too)
        for (const auto& [s2, rs2] : groups)
            if (s2 != stride) blocking.insert(blocking.end(), rs2.begin(), rs2.end());
        std::vector<Word256> starts, assigned;
        auto is_assigned = [&](const Word256& r) { return std::find(assigned.begin(), assigned.end(), r) != assigned.end(); };
        for (const Word256& c : rs) {
            if (!(c < half) || is_assigned(c)) continue;
            const Word256 end = pan::add(c, S);
            if (end < c) continue;
            bool free = true;
            for (const Word256& b : blocking)
                if (!(b < c) && b < end) free = false;
            if (!free) continue;
            starts.push_back(c);
            assigned.push_back(c);
            // the roots of its elements - the first, all of them when the
            // code checks the indexes against a length - and those within S
            // below it (an index written with an offset), unless another
            // start's already
            Word256 last = end;
            if (const auto it = lengths_.find(c); it != lengths_.end() && it->second > 1 && it->second < (u64(1) << 32)) {
                const Word256 span = pan::add(c, pan::mul(S, Word256::of(it->second)));
                if (!(span < c)) last = span;
            }
            for (const Word256& r : rs) {
                if (!(r < half) || is_assigned(r)) continue;
                const bool above = !(r < c) && r < last;
                const bool below = r < c && !(r < (c < S ? Word256{} : pan::sub(c, S)));
                if (!above && !below) continue;
                move(r, c);
                assigned.push_back(r);
                moved = true;
            }
            // the fixed arrays of words within its first element: no form of
            // the struct's - raw
            for (const Word256& r : words)
                if (!(r < c) && r < end && roots_.count(r)) {
                    drop(r);
                    moved = true;
                }
        }
        // the roots past 2^255 (a negative offset's sum), within 2^16
        // elements below the one array of the stride
        if (starts.size() == 1) {
            const Word256 c = starts[0];
            const Word256 far = pan::sub(c, pan::mul(S, Word256::of(u64(1) << 16)));
            auto near_below = [&](const Word256& r) { return !(r < half) && !(r < far) && !(far < half); };
            for (const Word256& r : rs)
                if (!(r < half) && near_below(r) && roots_.count(r)) {
                    move(r, c);
                    moved = true;
                }
            for (const Word256& r : words)
                if (!(r < half) && near_below(r) && roots_.count(r)) {
                    drop(r);
                    moved = true;
                }
        }
    }
    if (moved) type_roots();
}

// a key the call gives, or its low bits, those of a signed one too:
// tickBitmap(int16)
bool given_key(Value e) { return from_calldata(e.is(Op::SIGNEXTEND, 2) ? e[1] : e); }

// a mapping's key that is bytes of the calldata: text(node, key)'s string
bool calldata_bytes(Value key) {
    const simplify::EffectSummary& r = simplify::summary(key);
    return key.is(Op::DATA) && r.reads == simplify::S_CALLDATA && r.control == 0;
}

// python getter_path
// (array: of an array, or of a bytes, returned whole - what is at its length)
Analysis::Read Analysis::getter_path(std::optional<u32> t, std::span<const Step> sts, i64 size, Value off, bool array) {
    if (!t || (types_[*t].kind == StorageType::Kind::Bytes && sts.empty())) return Read{};
    const Value f = detail::form(FormCtx{types_}, sv_form(NO_VAR), *t, sts, size, off);
    if (!f.is(Op::ST, 3)) return Read{};
    Value loc = f[1];
    if (array) {
        if (!loc.is(Op::SL, 1) && !loc.is(Op::SBL, 1)) return Read{};
        loc = loc[0];
    }
    std::vector<Value> keys;
    // (what a member of a struct holds - the element of its mapping, of its
    // array, the length of its bytes - names the member, not the variable)
    const bool member = loc.is(Op::SF, 2);
    const i64 bit = member && loc[1].is_small() ? loc[1].small_val() : 0;
    if (member) loc = loc[0];
    if (loc.is(Op::SBL, 1) && !sts.empty() && sts.back().kind == Step::Kind::Blen) loc = loc[0];
    while (!loc.is(Op::SV)) {
        if (!loc.is(Op::SI, 2)) return Read{};
        keys.push_back(loc[1]);
        loc = loc[0];
    }
    for (usize i = 0; i < keys.size(); ++i) {
        if (!given_key(keys[i]) && !calldata_bytes(keys[i])) return Read{};
        for (usize j = 0; j < i; ++j)
            if (keys[j] == keys[i]) return Read{};
    }
    if (bit < 0 || bit > i64(~u32(0)) || keys.size() > 255) return Read{};
    return Read{member ? Of::Member : Of::Element, u8(keys.size()), u32(bit)};
}

// the code reads and writes nothing of the struct m is a member of but m -
// and what its members that are mappings or arrays hold, which the getter of
// the whole struct has no place for: proposalVoteTally(id) returns the count
// of the struct, not its two mappings (c00711)
bool Analysis::only_member(const Root& r, const Read& m, i64 size) {
    auto held = [](Value loc) {
        bool in = false;
        for (; loc.is(Op::SI, 2) || loc.is(Op::SL, 1) || (loc.is(Op::SF, 2) && in); loc = loc[0]) {
            if (loc.is(Op::SF, 2)) return true;
            in = true;
        }
        return false;
    };
    for (const RootAccess& a : r.accs) {
        const auto s = small_of(a.size);
        const Value f = s ? detail::form(FormCtx{types_}, sv_form(NO_VAR), *r.type, a.steps, *s, a.off) : Value();
        if (f.is(Op::ST, 3) && held(f[1])) continue;
        if (!f.is(Op::ST, 3) || *s != size || !f[1].is(Op::SF, 2) || !is_small(f[1][1], m.bit)) return false;
        u8 keys = 0;
        for (Value l = f[1][0]; l.is(Op::SI, 2); l = l[0]) ++keys;
        if (keys != m.keys) return false;
    }
    return true;
}

void Analysis::find_bytes_getters() {
    bytes_getters_.assign(fns_.size(), std::nullopt);
    if (!opts_.bytes_getters) return;
    for (usize fi = 0; fi < fns_.size(); ++fi) {
        const FunctionInfo& f = *fns_[fi].info;
        if (!f.read_only || f.kind != FunctionInfo::Kind::Selector) continue;
        check_deadline(opts_.deadline_ns);
        // (the trace machine runs it: its variables as they are)
        const Value plain = held_.untagged(fns_[fi].trace);
        // the slots whose bytes length it reads (python: the first three)
        std::vector<Value> keys;
        {
            Memo<Value, u8> seen;
            // (pre-order, as python's find_f_list)
            auto visit = [&](auto&& self, Value v) -> void {
                check_stack();
                if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_STORAGE) || v.is(Op::ASM) || !seen.add(v)) return;
                if (v.is(Op::STORAGE, 3)) {
                    Value k;
                    if (v[2].is(Op::LENGTH, 1))
                        k = v[2][0];
                    else if (is_small(v[0], 1) && is_small(v[1], 0))
                        k = v[2];
                    if (!k.nil() && k.is(Op::LOC, 1)) k = k[0];
                    if (!k.nil() && std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
                }
                for (Value c : v.children()) self(self, c);
            };
            visit(visit, plain);
        }
        if (keys.size() > 3) keys.resize(3);
        for (Value key : keys) {
            if (key.is_int()) key = mk(Op::LOC, key);
            const Access length{small(256), small(0), mk(Op::LENGTH, key)};
            std::optional<Path> st;
            if (const auto at = accesses_.index(length)) {
                st = steps_[*at];
            } else {
                st = place_of(length.idx);
                accesses_.add(length, Written::No);
                steps_.push_back(st);
                where_.emplace_back();
            }
            if (!st) continue;
            const auto rit = roots_.find(st->root);
            if (rit == roots_.end() || !rit->second.type) continue;
            const Value f_len =
                detail::form(FormCtx{types_}, sv_form(NO_VAR), *rit->second.type, st->steps, 256, small(0));
            if (!(f_len.is(Op::ST, 3) && is_small(f_len[0], 256) && f_len[1].is(Op::SBL, 1) && is_small(f_len[2], 256)))
                continue;
            BytesTail bt(f, internals_, &shared_, opts_.deadline_ns);
            const Value t = bt.find(plain, key);
            if (!t.nil()) {
                bytes_getters_[fi] = std::make_pair(key, t);
                break;
            }
        }
    }
}

// the read of the storage a word returned is, or is a cast of; NIL: none
Value storage_word(Value e) {
    e = word(e);
    while (e.is(Op::BOOL, 1) || e.is(Op::SIGNEXTEND, 2) || e.is(Op::MASK_SHL, 4)) e = e[e.size() - 1];
    return e.is(Op::STORAGE, 3) ? e : Value();
}

// the one RETURN of a trace, any depth; NIL: none, two
Value only_return(Value trace) {
    SmallVec<Value, 2> returns;
    Memo<Value, u8> seen;
    auto find = [&](auto&& self, Value t) -> void {
        check_stack();
        if (!t.is_list() || returns.size() > 1 || !seen.add(t)) return;
        for (Value l : t.args()) {
            if (l.is(Op::RETURN, 1)) returns.push_back(l);
            if (l.is_expr() && !l.is(Op::ASM))
                for (Value a : l.args())
                    if (a.is_trace()) self(self, a);
        }
    };
    find(find, trace);
    return returns.size() == 1 ? returns[0] : Value();
}

// The array in its place - at a constant slot, its slots one after the other
// (array_in_place), or indexed there - that is all a function returns, every
// slot of it or a list of so many: getCases(), rewardTokens(). Its getter
// then. nullopt: none, some of its slots only.
std::optional<Word256> Analysis::returned_slots(Value trace) {
    const Value ret = only_return(trace);
    if (ret.nil()) return std::nullopt;
    Value range;
    bool other = false;
    auto part = [&](Value e) {
        if (e.is(Op::WORDS, 3)) e = e[2];
        if (e.is_int()) return;
        if (e.is(Op::STORAGE_RANGE, 2) && e[0].is_int() && range.nil()) range = e;
        else other = true;
    };
    const Value data = word(ret[0]);
    for (Value e : data.is(Op::DATA) ? data.args() : std::span<const Value>(&data, 1)) {
        e = word(e);
        if (!e.is(Op::ARR)) {
            part(e);
            continue;
        }
        for (u32 i = 1; i < e.size(); ++i) part(e[i]);
    }
    if (range.nil() || other) return std::nullopt;
    const std::optional<Path> p = place_of(range[0]);
    const auto it = p && p->steps.empty() ? roots_.find(p->root) : roots_.end();
    if (it == roots_.end() || !it->second.type) return std::nullopt;
    const StorageType& t = types_[*it->second.type];
    if (t.kind != StorageType::Kind::Fixed) return std::nullopt;
    if (range[1].is_int()) {
        const auto length = lengths_.find(p->root);
        const EvmInt slots = length != lengths_.end() ? array_slots(types_, t, length->second) : EvmInt(it->second.slots);
        if (EvmInt(range[1]) != slots) return std::nullopt;
    }
    return p->root;
}

// The variable a function returns members of one element of: the root of two
// words or more its one RETURN gives - each a read of the storage, or a cast
// of one - that are members of the same struct, at keys of its calldata
// (services(id), getService(id) through the memory): the struct's getter.
// The words it computes, its arrays, other variables' say nothing. nullopt:
// none - one member, two elements, two returns, an element that a member's
// own mapping holds (getReceipt(id, voter)).
std::optional<Word256> Analysis::returned_struct(Value trace) {
    const Value ret = only_return(trace);
    const Value data = ret.nil() ? ret : word(ret[0]);
    if (!data.is(Op::DATA)) return std::nullopt;
    std::optional<Path> element;
    std::vector<std::pair<Value, Value>> members;  // (the member's slot from the element's, its bit)
    for (Value e : data.args()) {
        const Value w = storage_word(e);
        if (w.nil()) continue;
        std::optional<Path> p = place_of(w[2]);
        if (!p || p->steps.empty()) continue;  // (a variable's own word)
        Value at = small(0);
        if (const Step& last = p->steps.back(); last.kind == Step::Kind::Off && last.e.is_int() && p->steps.size() > 1) {
            at = last.e;
            p->steps.pop_back();
        }
        // (an element at a key read from the storage is another's: the pool of
        // a position; a constant number of slots before another hash, what a
        // member holds)
        bool own = true;
        for (const Step& s : p->steps)
            own = own && (s.kind == Step::Kind::Data || (s.kind != Step::Kind::Blen && given_key(s.e)));
        if (!own) continue;
        if (element && !(*element == *p)) return std::nullopt;
        element = p;
        const std::pair<Value, Value> m{at, w[1]};
        if (std::find(members.begin(), members.end(), m) == members.end()) members.push_back(m);
    }
    return members.size() >= 2 ? std::optional<Word256>(element->root) : std::nullopt;
}

void Analysis::names() {
    // the getters' names: ("root", n) / ("field", n, off, end) -> (selector, strip)
    struct Name {
        u32 selector;
        bool strip;
        u8 rank = 0;
    };
    std::map<Word256, Name> root_names;
    // the members of the structs of a root's variable a getter returns
    std::map<Word256, std::vector<NamedMember>> members;
    // (a mapping of structs: named after the getter of the whole struct
    // before the one of an element; the getter of one member names the
    // member, NamedMember)
    auto name_root = [&](const Word256& n, Name name, u8 rank) {
        name.rank = rank;
        const auto [it, first] = root_names.emplace(n, name);
        if (!first && rank < it->second.rank) it->second = name;
    };
    std::map<std::pair<Word256, std::pair<i64, i64>>, Name> field_names;
    const sigdb::Database* db = shared_.db;
    // the getters by selector (the functions' ids): the first getter of a
    // variable names it (storage.hpp StorageVar; python sorts the functions
    // by their names' text instead - rule 1: no ordering by text here)
    struct Named {
        std::string_view name;
        usize fi;
        std::optional<Word256> root;  // a struct's getter, an array's in its place: the root of its variable
    };
    std::vector<Named> order;
    for (usize fi = 0; fi < fns_.size() && db; ++fi) {
        const FunctionInfo& f = *fns_[fi].info;
        if (f.kind != FunctionInfo::Kind::Selector || f.name_unfit) continue;
        const auto e = db->function(f.selector);
        if (!e || !e->known()) continue;
        if (f.getter || bytes_getters_[fi]) order.push_back(Named{e->name(), fi, std::nullopt});
        if (f.read_only && !bytes_getters_[fi]) {
            std::optional<Word256> root = returned_struct(fns_[fi].trace);
            if (!root) root = returned_slots(fns_[fi].trace);
            if (root) order.push_back(Named{e->name(), fi, root});
        }
    }
    std::stable_sort(order.begin(), order.end(), [&](const Named& a, const Named& b) {
        return fns_[a.fi].info->selector < fns_[b.fi].info->selector;
    });
    for (const Named& nmd : order) {
        const usize fi = nmd.fi;
        const FunctionInfo& f = *fns_[fi].info;
        const std::string_view nm = nmd.name;
        const GetterName gn = getter_name(std::span<const u8>(reinterpret_cast<const u8*>(nm.data()), nm.size()));
        if (!gn.good) continue;
        const Name name{f.selector, gn.strip};
        if (nmd.root) {
            name_root(*nmd.root, name, 0);
            continue;
        }
        if (bytes_getters_[fi]) {
            const Access length{small(256), small(0), mk(Op::LENGTH, bytes_getters_[fi]->first)};
            const auto at = accesses_.index(length);
            if (!at || !steps_[*at]) continue;
            const Path& p = *steps_[*at];
            const auto rit = roots_.find(p.root);
            if (rit != roots_.end() && getter_path(rit->second.type, p.steps, 256, small(0)).of != Of::None) name_root(p.root, name, 1);
            continue;
        }
        const auto g = traits::getter_of(f);
        if (!g) continue;
        Narrow nw;
        const Value returned = nw.exp(g->value);
        const auto ga = getter_access(*g, returned);
        if (!ga) continue;
        // (hashes of one slot in what it returns: two or more parts that are
        // words of the storage, arrays or bytes in the ABI's encoding, none of
        // what a struct's member holds - a mapping's, a struct's: the first of
        // those the function returns, returned_struct, at its own keys -; or
        // one, the variable's whole value or an element's: a list of them,
        // after the getter of one, accountAssets(user, i) before
        // getAssetsIn(user); last, several lists as long as one, their
        // elements made of its: getPoolTokenInfo's four after getPoolTokens,
        // c00434)
        if (ga->root) {
            // (a list beside its length, getInstancesForAgentId(service, agent):
            // one part)
            SmallVec<Value, 8> words;
            usize arrays = 0;
            bool nested = false, value = false;
            for (Value e : g->value.args()) {
                const bool array = e.is(Op::ARR) && e.size() >= 2;  // (its data in one piece, or its bytes and the zeroes after them)
                const Value w = storage_word(array ? e[0] : e);
                if (w.nil()) continue;
                arrays += array;
                if (std::find(words.begin(), words.end(), w) == words.end()) words.push_back(w);
                std::optional<Path> p = place_of(w[2]);
                if (!p) continue;
                const auto rit = roots_.find(p->root);
                value = value || (p->root == ga->slot && rit != roots_.end() && w[0].is_small() &&
                                  getter_path(rit->second.type, p->steps, w[0].small_val(), w[1], array).of == Of::Element);
                if (!p->steps.empty() && p->steps.back().kind == Step::Kind::Blen) p->steps.pop_back();
                for (usize i = 1; i + 1 < p->steps.size(); ++i)
                    nested = nested || (p->steps[i].kind == Step::Kind::Off && p->steps[i].e.is_int() &&
                                        p->steps[i - 1].kind == Step::Kind::Map);
            }
            const usize parts = words.size();
            const bool lists = parts == 1 && arrays >= 2;  // (several as long as one)
            if (lists || parts >= 2 ? !nested : value) name_root(ga->slot, name, lists ? 3 : parts >= 2 ? 1 : 2);
            continue;
        }
        const Access& a = ga->access;
        const auto at = accesses_.index(a);
        const std::optional<Path> st = at ? steps_[*at] : place_of(a.idx);
        if (!st) continue;
        const auto rit = roots_.find(st->root);
        // (package 18) the truth of a value wider than a byte that the code
        // writes with computed values - a set's positions, a supply, an
        // owner, a time - is no read of it: its getter (contains, exists,
        // isOperation) names it not. A byte, or a word the code sets to
        // constants only (a flag), is a truth value's own; r12: or one set to
        // truth values, 0 or 1 (setBoolean(slot, value)), which `== 1` tells
        // as well: Harvest's sell, pausedInvesting, in 74 contracts.
        if (const bool one = returned.is(Op::EQ, 2); one || (returned.is(Op::BOOL, 1) && !(a.size.is_small() && a.size.small_val() <= 8)))
            if (rit == roots_.end() || std::ranges::any_of(rit->second.accs, [&](const RootAccess& r) {
                    return (one ? r.written != Written::No : r.written == Written::Yes) && !r.truth && r.size == a.size && r.off == a.off;
                }))
                continue;
        if (rit != roots_.end() && rit->second.fields && st->steps.empty()) {
            // (a field is bits known: not the bits of an access at a place
            // computed at runtime, a byte of the slot by an index)
            if (a.off.is_small() && a.size.is_small())
                field_names.emplace(std::make_pair(st->root, std::make_pair(a.off.small_val(), a.off.small_val() + a.size.small_val())),
                                    name);
        } else if (a.size.is_small() && rit != roots_.end()) {
            const i64 size = a.size.small_val();
            const Read read = getter_path(rit->second.type, st->steps, a.size.small_val(), a.off);
            if (read.of == Of::Element || (read.of == Of::Member && only_member(rit->second, read, size))) {
                name_root(st->root, name, 1);
            } else if (read.of == Of::Member && gn.member) {
                std::vector<NamedMember>& of = members[st->root];
                const bool known = std::ranges::any_of(of, [&](const NamedMember& m) {
                    return m.keys == read.keys && m.bit == read.bit && m.size == size;
                });
                if (!known) of.push_back(NamedMember{read.bit, u16(size), read.keys, gn.strip, f.selector});
            }
        }
    }
    // the getter of a variable's low bits, where the code reads no others of
    // it apart: an address in a slot written whole, `address(storB531)` - NIL:
    // none
    auto low_getter = [&](const Word256& n, const Range& v, std::span<const RootAccess> accs) -> const Name* {
        for (auto it = field_names.lower_bound({n, {v.off, 0}}); it != field_names.end(); ++it) {
            const auto& [off, end] = it->first.second;
            if (it->first.first != n || off != v.off || end >= v.end) return nullptr;
            const bool others = std::ranges::any_of(accs, [&](const RootAccess& a) {
                if (!a.read || !a.size.is_small() || !a.off.is_small()) return a.read;
                const i64 lo = a.off.small_val(), hi = lo + a.size.small_val();
                return lo < v.end && v.off < hi && !(lo <= v.off && v.end <= hi) && !(v.off <= lo && hi <= end);
            });
            if (!others) return &it->second;
        }
        return nullptr;
    };
    auto root_of = [&](const Word256& n) { return parser_.seeded() ? parser_.seeded()->root_of(n) : std::nullopt; };
    // the variables, by slot then offset
    for (const auto& [n, r] : roots_) {
        if (r.fields) {
            for (const Range& fr : *r.fields) {
                StorageVar v;
                v.slot = n;
                v.root_of = root_of(n);
                v.computed = computed_.origin(n);
                v.off = u16(fr.off);
                v.type = types_.value(u16(fr.end - fr.off));
                const auto it = field_names.find({n, {fr.off, fr.end}});
                if (const Name* g = it != field_names.end() ? &it->second : low_getter(n, fr, r.accs)) {
                    v.getter = g->selector;
                    v.strip_get = g->strip;
                }
                var_of_field_[{n, {fr.off, fr.end}}] = u32(layout_->vars.size());
                layout_->vars.push_back(v);
            }
        } else if (r.type) {
            StorageVar v;
            v.slot = n;
            v.root_of = root_of(n);
            v.computed = computed_.origin(n);
            v.type = *r.type;
            if (const auto length = fixed_length(n, types_[*r.type])) {
                StorageType t = types_[*r.type];
                t.length = length;
                v.type = types_.intern(t);
            } else if (r.slots > 1) {
                // (as many as the code takes at once)
                StorageType t = types_[*r.type];
                t.length = u64(r.slots);
                v.type = types_.intern(t);
            }
            if (const auto it = root_names.find(n); it != root_names.end()) {
                v.getter = it->second.selector;
                v.strip_get = it->second.strip;
            }
            if (const auto it = members.find(n); it != members.end()) {
                v.named = it->second;
                std::ranges::sort(v.named, [](const NamedMember& a, const NamedMember& b) {
                    return std::tie(a.keys, a.bit, a.size) < std::tie(b.keys, b.bit, b.size);
                });
            }
            var_of_root_[n] = u32(layout_->vars.size());
            layout_->vars.push_back(v);
        }
    }
}

// python Storage.path_form
Value Analysis::path_form(const Path& p, i64 size, Value off, bool words) {
    const FormCtx c{types_, words};
    const auto rit = roots_.find(p.root);
    if (rit == roots_.end()) return Value();
    const Root& r = rit->second;
    if (r.fields) {
        if (!p.steps.empty() || !off.is_small()) return Value();
        const i64 o = off.small_val();
        for (const Range& fr : *r.fields)
            if (fr.off <= o && o + size <= fr.end) {
                const u32 var = var_of_field_.at({p.root, {fr.off, fr.end}});
                return detail::form(c, sv_form(var), types_.value(u16(fr.end - fr.off)), {}, size, small(o - fr.off));
            }
        return Value();
    }
    const auto vit = var_of_root_.find(p.root);
    if (vit == var_of_root_.end()) return Value();
    return detail::form(c, sv_form(vit->second), *r.type, p.steps, size, off);
}

// The element of an array - one slot an element -, of a fixed one, the word of
// a bytes a range of slots starts at (a copy, a delete of its data):
// SI(array, i), or, where its elements are packed or of several slots, the word
// of its data, SW(array, i), as that of a struct: proven to be at the slot
// (check_range). NIL: none.
Value Analysis::range_place(Value slot) {
    std::optional<Path> p = place_of(slot);
    if (!p) return Value();
    if (p->steps.empty() && !roots_.count(p->root))
        if (auto in = element_at(p->root)) p = std::move(in);
    for (const bool words : {false, true}) {
        const Value f = path_form(*p, 256, small(0), words);
        if (f.is(Op::ST, 3) && (f[1].is(Op::SI, 2) || f[1].is(Op::SW, 2)) && checker_->check_range(*layout_, f[1], slot)) return f[1];
    }
    return Value();
}

// The place of the whole word at the slot of an access, from its path: what a
// write of bits at an offset computed at runtime reads and sets. NIL: the slot.
Value Analysis::word_place(const Access& a) {
    const auto at = accesses_.index(a);
    if (!at || !steps_[*at]) return Value();
    const Value f = path_form(*steps_[*at], 256, small(0));
    return f.is(Op::ST, 3) && is_small(f[0], 256) && checker_->check_slot(*layout_, f[1], a.idx) ? f[1] : Value();
}

// A raw access at b + k, b the base of a struct the code computes - a
// variable holding a mapping value's slot, a namespace's base (members_): the
// bits of member k of the struct at b - stor[b].field_N, N = 256 k + its
// offset, numbered as the members of a struct a variable holds are
// (name[key].field_N) - checked as any form; NIL: none
Value Analysis::member_form(const Access& a) {
    const auto at = accesses_.index(a);
    if (!at || *at >= members_.size() || members_[*at].base.nil()) return Value();
    const auto size = small_of(a.size), off = small_of(a.off);
    if (!size || !off || *size <= 0 || *off < 0 || *off >= 256 || *off + *size > 256) return Value();
    const Member& m = members_[*at];
    const Value f = st_form(*size, mk(Op::SF, mk(Op::SR, m.base), small(256 * i64(m.k) + *off)), 256 - *off);
    return checker_->check(*layout_, f, a) ? f : Value();
}

// An access at a storage pointer - one the function is reached with, one a
// variable holds (pointers_): from stor[p + k] - the slot the pointer and the
// root make, as the code adds them - the path's steps after it: the element
// of a mapping hashed key first, stor[p + k][key] (a place of no type
// indexed: locate's), a member of it at an offset, .field_N with N its bits
// from the element's base (the numbers a typed struct's members have), again.
// NIL - raw - for the slot itself, whose raw form is stor[p + k] already, and
// for what no place of no type says: an array's or a bytes' data, a mapping
// hashed slot first, an offset the code computes. Checked as any form.
Value Analysis::pointer_form(const Access& a) {
    const auto at = accesses_.index(a);
    if (!at || *at >= pointers_.size() || !pointers_[*at]) return Value();
    const auto size = small_of(a.size), off = small_of(a.off);
    if (!size || !off || *size <= 0 || *off < 0 || *off >= 256 || *off + *size > 256) return Value();
    const Path& p = *pointers_[*at];
    const Value e = p.steps[0].e;
    Value loc = mk(Op::SR, p.root == Word256{} ? e : alg::add(e, p.root.to_value()));
    i64 member = 0;  // (the member's bits from the element's base)
    bool element = false;
    for (usize j = 1; j < p.steps.size(); ++j) {
        const Step& s = p.steps[j];
        if (s.kind == Step::Kind::Map && !s.slot_first) {
            if (member) loc = mk(Op::SF, loc, small(member));
            member = 0;
            loc = mk(Op::SI, loc, s.e);
            element = true;
        } else if (s.kind == Step::Kind::Off && element && member == 0 && s.e.is_small() && s.e.small_val() > 0 &&
                   s.e.small_val() < (i64(1) << 16)) {
            member = 256 * s.e.small_val();
        } else {
            return Value();
        }
    }
    if (!element) return Value();
    const i64 n = member + *off;
    const Value f = n == 0 ? st_form(*size, loc, 256) : st_form(*size, mk(Op::SF, loc, small(n)), 256 - n % 256);
    return checker_->check(*layout_, f, a) ? f : Value();
}

// the form of an access's path, checked; NIL: none
Value Analysis::typed_form(const Access& a, bool write) {
    const Value size = a.size, off = a.off;
    Value f;
    if (const auto at = accesses_.index(a); at && steps_[*at] && size.is_small()) {
        f = path_form(*steps_[*at], size.small_val(), off);
        if (write && f.is(Op::MASK_SHL, 4) && f[3].is(Op::ST, 3) && off.is_small() && off.small_val() > 0 && off.small_val() < 256) {
            // some bits of a variable at the bit 0 of its slot, of an element
            // that has a slot (checked below, as any form)
            const Value loc = f[3][1];
            const u32 var = loc.is(Op::SV, 1) ? loc[0].name_id() : 0;
            if (loc.is(Op::SI, 2) || (loc.is(Op::SV, 1) && var < layout_->vars.size() && layout_->vars[var].off == 0))
                f = st_form(size.small_val(), mk(Op::SF, loc, off), 256 - off.small_val());
        }
        if (!f.nil() && write && !f.is(Op::ST)) f = Value();
        // (bits at an offset computed at runtime: of the word they are in)
        if (f.nil() && !write && !off.is_small())
            if (const Value w = path_form(*steps_[*at], 256, small(0)); w.is(Op::ST, 3) && is_small(w[0], 256))
                f = alg::mask(size, off, alg::mul(small(-1), off), w);
        if (!f.nil() && !checker_->check(*layout_, f, a)) f = Value();
    }
    return f;
}

// A read of the bits that two of the variables of a slot are side by side, or
// three - a struct's word tested at once, a value of the source packed by hand
// and returned -: each moved above the one below it, or-ed, `stor13 |
// stor13_160 << 160 != 1`; each checked. NIL: a bit of it is no variable's, or
// a part of one's, or more than three.
Value Analysis::joined_form(const Access& a) {
    if (!a.size.is_small() || !a.off.is_small()) return Value();
    const std::optional<Path> p = place_of(a.idx);
    const auto rit = p && p->steps.empty() ? roots_.find(p->root) : roots_.end();
    if (rit == roots_.end() || !rit->second.fields) return Value();
    const i64 off = a.off.small_val(), end = off + a.size.small_val();
    SmallVec<Value, 4> terms;
    i64 at = off;
    for (const Range& f : *rit->second.fields) {
        if (f.off != at || f.end > end) continue;
        const Access part{small(f.end - f.off), small(f.off), a.idx};
        const Value v = path_form(*p, f.end - f.off, part.off);
        if (v.nil() || terms.size() == 3 || !checker_->check(*layout_, v, part)) return Value();
        terms.push_back(f.off == off ? v : alg::mul(EvmInt::pow2(u64(f.off - off)).value(), v));
        at = f.end;
    }
    return at == end && terms.size() > 1 ? alg::bor(terms.span()) : Value();
}

// python Storage.form: the printed access, checked, else raw; NIL for a
// write: the whole word (set with the bits around kept)
Value Analysis::form(Value size, Value off, Value idx, bool write) {
    const Key3 key{size.raw(), off.raw(), idx.raw()};
    Memo<Key3, Value>& memo = write ? forms_write_ : forms_read_;
    if (const Value* m = memo.find(key)) return m->is_none() ? Value() : *m;
    poll();
    const Access a{size, off, idx};
    Value f = typed_form(a, write);
    if (f.nil()) f = pointer_form(a);
    if (f.nil()) f = member_form(a);
    if (f.nil() && !write) f = joined_form(a);
    if (f.nil()) f = write ? raw_target(size, off, idx) : raw_read(size, off, idx);
    // (a NIL target: the whole word - kept NIL in the memo, the slot made again)
    memo.put(key, f.nil() ? None : f);
    return f;
}

// (r12) The bytes of a string by its slot, SALL(SR(k)) (simplify's: the memory
// they were copied to), as the read of its length: an access like the others
// for the passes that find the slots, type them, tag their variables; the place
// that length is of, once it has one (FormRewrite)
class StringReads final : public TraceMap {
public:
    Value exp(Value e) override {
        check_stack();
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        if (const Value* m = memo_.find(e)) return *m;
        Value r;
        if (e.is(Op::SALL, 1) && e[0].is(Op::SR, 1))
            r = mk(Op::SALL, mk(Op::STORAGE, small(256), small(0), mk(Op::LENGTH, exp(e[0][0]))));
        else
            r = children(e);
        memo_.put(e, r);
        return r;
    }

private:
    Memo<Value, Value> memo_;
};

// python rewrite_accesses with Storage.form
class FormRewrite final : public TraceMap {
public:
    // form: the form of an access; range: the place a range of slots starts
    // at, word: that of the whole word at an access' slot, NIL: its slot;
    // place: the one a slot is (slot_place); text: what a word stored at a
    // slot writes there, SET(SALL(place), bytes) (text_form)
    explicit FormRewrite(std::function<Value(Value, Value, Value, bool)> form, std::function<Value(Value)> range = {},
                         std::function<Value(const Access&)> word = {}, std::function<Value(Value)> place = {},
                         std::function<Value(Value, Value)> text = {})
        : form_(std::move(form)), range_(std::move(range)), word_(std::move(word)), place_(std::move(place)), text_(std::move(text)) {}
    // marks: the traces to come have slots marked among their values, LOC(slot)
    void marks(bool m) noexcept { marks_ = m; }
    Value exp(Value e) override {
        check_stack();
        if (!e.is_expr() || !e.has_flags(u8(marks_ ? F_STORAGE | F_VAR : F_STORAGE))) return e;
        if (const Value* m = memo_.find(e)) return *m;
        Value r;
        if (e.is(Op::STORAGE, 3)) {
            const Value f = form_(e[0], e[1], e[2], false);
            r = exp(f);
        } else if (e.is(Op::SALL, 1) && e[0].is(Op::STORAGE, 3) && e[0][2].is(Op::LENGTH, 1)) {
            const Value f = exp(e[0]), k = e[0][2][0];
            r = mk(Op::SALL, f.is(Op::ST, 3) && f[1].is(Op::SBL, 1) ? f[1][0] : mk(Op::SR, exp(k.is(Op::LOC, 1) ? k[0] : k)));
        } else if (e.is(Op::STORAGE_RANGE, 2)) {
            r = mk(Op::STORAGE_RANGE, first(e[0]), any(e[1]));
        } else if (marks_ && e.is(Op::LOC, 1)) {
            r = marked(e[0]);
        } else {
            r = children(e);
        }
        memo_.put(e, r);
        return r;
    }
    Value line(Value l) override {
        if (marks_ && l.is(Op::SETVAR, 2) && l[1].is(Op::LOC, 1)) {
            const Value r = mk(Op::SETVAR, l[0], marked(l[1][0]));
            cx().pcs.inherit(r, l);
            return r;
        }
        if (l.is(Op::STORE_RANGE, 3)) {
            const Value from = first(l[0]);
            Value n = l[1];
            if (n.is(Op::SLOTS_TO, 2)) {
                // (up to another element of the same array: the two of them;
                // else the number the code has)
                const Value to = from.is(Op::SI, 2) || from.is(Op::SW, 2) ? first(n[1]) : Value();
                n = !to.nil() && to.is(from.op(), 2) && to[0] == from[0] ? mk(Op::SLOTS_TO, from, to) : any(slots_between(n[0], n[1]));
            } else {
                n = any(n);
            }
            const Value r = mk(Op::STORE_RANGE, from, n, any(l[2]));
            if (r != l) cx().pcs.inherit(r, l);
            return r;
        }
        if (!l.is(Op::STORE, 4)) return operands(l);
        const Value size = l[0], off = l[1], idx = l[2], val = l[3];
        if (const Value text = text_ && is_small(size, 256) && is_small(off, 0) ? text_(idx, val) : Value(); !text.nil()) {
            const Value r = mk(Op::SET, children(text[0]), text[1]);
            cx().pcs.inherit(r, l);
            return r;
        }
        Value target = form_(size, off, idx, true);
        Value r;
        if (!target.nil() && target.is(Op::ST, 3) && target[0].is_small() &&
            !(target[1].is(Op::SF, 2) && !target[1][1].is_small())) {
            r = mk(Op::SET, exp(target), exp(val));
        } else {
            // bits at an offset computed at runtime: the whole word
            const Value at = word_ ? word_(Access{size, off, idx}) : Value();
            const Value whole = st_form(256, at.nil() ? raw_place(idx.is(Op::LOC, 1) ? idx[0] : idx) : at, 256);
            const Value ones = Word256{{~u64(0), ~u64(0), ~u64(0), ~u64(0)}}.to_value();
            const Value mask = alg::mask(size, small(0), off, ones);
            const Value merged = alg::bor(alg::band(whole, alg::bnot(mask)), alg::mask(size, small(0), off, val));
            r = mk(Op::SET, exp(whole), exp(merged));
        }
        cx().pcs.inherit(r, l);
        return r;
    }
private:
    // where a range starts
    Value first(Value slot) {
        Value p = range_ ? range_(slot) : Value();
        if (p.nil()) p = data_place(slot);
        return p.nil() ? any(slot) : children(p);
    }
    // a slot among the values: that of the place it is, stor3[_param1].slot;
    // no place: the number
    Value marked(Value slot) {
        const Value p = place_ ? place_(slot) : Value();
        return p.nil() ? any(slot) : mk(Op::SLOT_OF, children(p));
    }
    std::function<Value(Value, Value, Value, bool)> form_;
    std::function<Value(Value)> range_;
    std::function<Value(const Access&)> word_;
    std::function<Value(Value)> place_;
    std::function<Value(Value, Value)> text_;
    bool marks_ = false;
    Memo<Value, Value> memo_;
};

// SALL(SR(key)) -> SALL(loc), any depth (the tail of a bytes getter)
class SallMap final : public TraceMap {
public:
    SallMap(Value key, Value loc) : key_(key), loc_(loc) {}
    Value exp(Value e) override {
        check_stack();
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        if (e.is(Op::SALL, 1) && e[0].is(Op::SR, 1) && e[0][0] == key_) return mk(Op::SALL, loc_);
        if (const Value* m = memo_.find(e)) return *m;
        const Value r = children(e);
        memo_.put(e, r);
        return r;
    }

private:
    Value key_, loc_;
    Memo<Value, Value> memo_;
};

// (marks: the trace has slots marked among its values)
Value Analysis::rewrite(Value trace, bool marks) {
    if (!rewriter_)
        rewriter_ = std::make_unique<FormRewrite>(
            [this](Value size, Value off, Value idx, bool write) { return form(size, off, idx, write); },
            [this](Value slot) { return range_place(slot); }, [this](const Access& a) { return word_place(a); },
            [this](Value slot) { return slot_place(slot); }, [this](Value slot, Value word) { return text_form(slot, word); });
    rewriter_->marks(marks);
    return rewriter_->trace(trace);
}

// The place of the contract's variables a slot is, from its first bit on:
// stor3[_param1], proven to be at it. NIL: none.
Value Analysis::slot_place(Value slot) {
    const std::optional<Path> p = place_of(slot);
    const auto rit = p ? roots_.find(p->root) : roots_.end();
    if (rit == roots_.end()) return Value();
    Value loc;
    if (const auto& fields = rit->second.fields) {
        if (!p->steps.empty() || fields->empty() || (*fields)[0].off != 0) return Value();
        loc = sv_form(var_of_field_.at({p->root, {0, (*fields)[0].end}}));
    } else {
        const Value f = path_form(*p, 256, small(0));
        if (!f.is(Op::ST, 3)) return Value();
        // (an array's length, a struct's first word: at the place's slot)
        loc = f[1];
        if (loc.is(Op::SL, 1) || (loc.is(Op::SF, 2) && is_small(loc[1], 0))) loc = loc[0];
    }
    return checker_->check_slot(*layout_, loc, slot) ? loc : Value();
}

// SET(SALL(loc), bytes) for a number stored at the slot of a bytes or a
// string, loc, that is one of 1 to 31 bytes as it is kept (short_bytes):
// `name[all] = 'ostiumLP'`. loc is proven to be at the slot, the word is the
// number bit for bit. NIL: another place, another number.
Value Analysis::text_form(Value slot, Value word) {
    const Value bytes = short_bytes(word);
    std::optional<Path> p = bytes.nil() ? std::nullopt : place_of(slot);
    if (!p) return Value();
    p->steps.push_back(Step{Step::Kind::Blen, Value(), false});
    const Value length = path_form(*p, 256, small(0));
    if (!length.is(Op::ST, 3) || !length[1].is(Op::SBL, 1)) return Value();
    const Value loc = length[1][0];
    return checker_->check_slot(*layout_, loc, slot) ? mk(Op::SET, mk(Op::SALL, loc), bytes) : Value();
}

// A function's rewritten trace whose raw accesses take their slots from
// variables, `stor[_24].field_160`: what such a variable is set to - or one it
// is a copy of -, where it is the slot of a place, as that - `_24 =
// stor3[_param1].slot`, and stor4's on the other path: a storage pointer of
// the source, which mapping it is of and the key. A number is one where it is
// the slot of a variable each time the variable is set, and nothing is added
// to it (`_2 = 65`, stor[_2][user]); else it may be an index.
Value Analysis::slots_named(Value trace, usize fn) {
    if (!trace.has_flags(F_VAR)) return trace;
    struct Pointer {
        Value name;
        bool index = false;  // something is added to it, another takes its value
    };
    std::vector<Pointer> pointers;
    auto add = [&](Value name, bool index) {
        for (Pointer& p : pointers)
            if (p.name == name) {
                p.index = p.index || index;
                return;
            }
        pointers.push_back(Pointer{name, index});
    };
    MemoSet<Value> seen;
    auto find = [&](auto&& self, Value v) -> void {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || v.is(Op::ASM) || !seen.add(v)) return;
        poll();
        if (v.is(Op::SR, 1)) {
            const bool sum = v[0].is(Op::ADD, 2) && v[0][0].is_int();
            const Value x = sum ? v[0][1] : v[0];
            if (const Value held = held_.variable(x); !held.nil()) add(held, sum);
            else if (is_var(x)) add(x, sum);
        }
        for (Value c : v.children()) self(self, c);
    };
    find(find, trace);
    if (pointers.empty()) return trace;
    const VarValues& values = known(u32(fn)).values;
    MemoSet<Value> slots, numbers;
    for (usize i = 0; i < pointers.size(); ++i) {
        const Pointer p = pointers[i];
        const std::vector<Value>* set = values.find(p.name);
        if (!set) continue;
        slots.add(p.name);
        for (Value x : *set)
            if (is_var(x)) add(x, true);
        if (!p.index && std::ranges::all_of(*set, [&](Value x) { return x.is_int() && !slot_place(x).nil(); })) numbers.add(p.name);
    }
    // (each marked where it is set, by what its own variables hold there)
    const MemoSet<Value> raw = memory_slots(fns_[fn].trace);
    const Value marked = held_.marked(fns_[fn].trace, slots, numbers, &raw);
    return marked == fns_[fn].trace ? trace : rewrite(marked, true);
}

// python Storage.getter_trace: a bytes getter's trace, `return name[all]`
Value Analysis::getter_trace(usize fi) {
    if (!bytes_getters_[fi]) return Value();
    const auto& [key, trace] = *bytes_getters_[fi];
    const Value f_len = form(small(256), small(0), mk(Op::LENGTH, key), false);
    if (!(f_len.is(Op::ST, 3) && is_small(f_len[0], 256) && f_len[1].is(Op::SBL, 1) && is_small(f_len[2], 256)))
        return Value();
    SallMap sm(key, f_len[1][0]);
    return rewrite(sm.trace(trace));
}

std::shared_ptr<StorageLayout> Analysis::run() {
    const i64 deadline = opts_.deadline_ns;
    find_accesses();
    check_deadline(deadline);
    type_roots();
    check_deadline(deadline);
    fixed_lengths_and_moves();
    check_deadline(deadline);
    merge_struct_arrays();
    check_deadline(deadline);
    stored_arrays();
    check_deadline(deadline);
    find_bytes_getters();
    check_deadline(deadline);
    names();
    checker_ = std::make_unique<Checker>(&held_);
    for (usize fi = 0; fi < fns_.size(); ++fi) {
        check_deadline(deadline);
        Fn& f = fns_[fi];
        const u32 tags = held_.count();
        const Value g = getter_trace(fi);
        f.trace = held_.untagged(g.nil() ? slots_named(rewrite(f.trace, f.marks), fi) : g);
        if (f.tag0 != f.tag1) f.trace = held_.without_unread(f.trace, f.tag0, f.tag1);
        if (tags != held_.count()) f.trace = held_.without_unread(f.trace, tags, held_.count());
    }
    return layout_;
}

}  // namespace

void decide_orders(std::span<const Value> traces, Orders& out, const Held* held) { OrderFinder(held).decide(traces, out); }

// the traces of the functions and internal functions to rewrite
std::vector<Fn> functions_of(std::span<FunctionInfo> functions, std::span<FunctionInfo> internals) {
    std::vector<Fn> fns;
    for (FunctionInfo& f : functions)
        if (!f.problem && f.trace.is_trace()) fns.push_back(Fn{&f, f.trace});
    for (FunctionInfo& f : internals)
        if (!f.problem && f.trace.is_trace()) fns.push_back(Fn{&f, f.trace});
    return fns;
}

}  // namespace detail

std::shared_ptr<const StorageLayout> analyse(std::span<FunctionInfo> functions, std::span<FunctionInfo> internals,
                                             const ContractShared& shared, const Options& opts) {
    using namespace detail;
    std::vector<Fn> fns = functions_of(functions, internals);
    // python narrow, then the order each hash of the accesses is read in
    // (decide_orders: per access, not per contract, from what the hashes'
    // words show - never from a language). A mapping's type has its
    // accesses' order (an access hashed in another order is raw); the typed
    // forms are executed by the trace machine in it.
    ComputedSlots computed;
    for (Fn& f : fns) f.trace = StringReads().trace(f.trace);
    for (Fn& f : fns) {
        // (the slots computed of constants: numbers)
        f.trace = computed.trace(f.trace);
        // (the whole slots written as their fields, by the path's tests)
        f.trace = split_stores(f.trace);
        // (a word a variable holds whose uses all take one field of it: that field)
        NarrowVars nv(f.trace);
        if (nv.any()) f.trace = nv.trace(f.trace);
    }
    {
        Narrow nw;
        for (Fn& f : fns) f.trace = nw.trace(f.trace);
        Accesses all;
        for (const Fn& f : fns) all.find(f.trace);
        LowFields lf(all);
        for (Fn& f : fns) f.trace = lf.trace(f.trace);
    }
    // (the length of a bytes, decoded by two arms; the slots of a range up to
    // another, its two ends)
    for (Fn& f : fns) f.trace = name_ends(join_lengths(f.trace));
    check_deadline(opts.deadline_ns);
    // (a variable of slots no place stands for where it is read: its key's)
    for (Fn& f : fns) f.trace = carry_keys(f.trace, &f.marks);
    check_deadline(opts.deadline_ns);
    std::vector<Value> traces;
    for (const Fn& f : fns) traces.push_back(f.trace);
    // the variables the accesses' slots go through, as what they hold there
    Held held(traces);
    for (usize i = 0; i < fns.size(); ++i) {
        fns[i].tag0 = held.count();
        // (a slot hashed with bytes of the memory, read by several lines: as it is)
        const MemoSet<Value> raw = memory_slots(fns[i].trace);
        traces[i] = fns[i].trace = held.tagged(fns[i].trace, &raw, fns[i].marks);
        fns[i].tag1 = held.count();
    }
    check_deadline(opts.deadline_ns);
    Orders orders;
    // the slots the contract hashed in advance, those it hashes of constants
    // alone (hashed.cpp): both parsers'
    OwnHashes own;
    SeededSlots seeded;
    {
        decide_orders(traces, orders, &held);
        Accesses all;
        for (Fn& f : fns) all.find(f.trace);
        own = own_hashes(all, traces, shared.code, orders, &held);
        seeded = SeededSlots(all);
        check_deadline(opts.deadline_ns);
        Parser parser(orders, &own, &held, &seeded);
        // the stores of whole variables
        std::vector<u32> lines(all.size(), 0);
        for (const Fn& f : fns) LineCounts(all, lines).trace(f.trace);
        Regroup rg(all, lines, parser);
        for (Fn& f : fns) f.trace = rg.trace(f.trace);
        // (the words of slots of several the code's variables hold)
        for (usize i = 0; i < fns.size(); ++i) traces[i] = fns[i].trace;
        u32 next = std::max(next_name(traces), held.tag(held.count()).name_id());
        for (Fn& f : fns) f.trace = split_words(f.trace, rg, next);
        held.past(next);
    }
    check_deadline(opts.deadline_ns);
    Parser parser(orders, &own, &held, &seeded);
    Analysis a(fns, internals, shared, parser, held, computed, opts);
    std::shared_ptr<StorageLayout> layout = a.run();
    // (every trace made: swapped in)
    for (Fn& f : fns) f.info->trace = f.trace;
    return layout;
}

std::shared_ptr<const StorageLayout> rewrite_raw(std::span<FunctionInfo> functions, std::span<FunctionInfo> internals) {
    using namespace detail;
    std::vector<Fn> fns = functions_of(functions, internals);
    FormRewrite rw([](Value size, Value off, Value idx, bool write) {
        return write ? raw_target(size, off, idx) : raw_read(size, off, idx);
    });
    for (Fn& f : fns) f.trace = rw.trace(f.trace);
    for (Fn& f : fns) f.info->trace = f.trace;
    return std::make_shared<StorageLayout>();
}

}  // namespace pan::storage
