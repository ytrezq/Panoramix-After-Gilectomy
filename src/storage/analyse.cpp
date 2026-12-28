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
#include "storage/getters.hpp"
#include "storage/internal.hpp"
#include "storage/names.hpp"
#include "storage/regroup.hpp"
#include "storage/storage.hpp"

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
        } else if (m && m->size.is_small() && !m->off.is_int() && m->x.is(Op::STORAGE, 3) && is_small(m->x[0], 256) &&
                   is_small(m->x[1], 0) && m->size.small_val() > 0 && m->size.small_val() <= 256 &&
                   m->shl == alg::mul(small(-1), m->off) && alg::max_bits(m->off) <= 8) {
            // the bits at an offset computed at runtime (below 256) moved to
            // the bit 0: a read of them (python's VM made it so)
            r = mk(Op::STORAGE, m->size, m->off, m->x[2]);
        }
        memo_.put(e, r);
        return r;
    }

private:
    Memo<Value, Value> memo_;
};

// A word of the storage a variable holds, every use of which is the same
// field of it moved to the bit 0 at an offset computed at runtime that the
// call fixes (its calldata, constants): the variable is that field - read
// narrow, the element of a packed array it is, taken before the slot
// changes (a swap) - and the uses the variable. The value is the same: the
// field of the word the variable took, at the offset the uses take, which
// is the same at the set as at the uses.
class NarrowVars final : public TraceMap {
public:
    explicit NarrowVars(Value trace) {
        Memo<Value, u8> seen;
        collect(trace, seen);
        for (Info& i : infos_)
            i.ok = !i.bad && i.value.is(Op::STORAGE, 3) && is_small(i.value[0], 256) && is_small(i.value[1], 0) &&
                   !i.size.nil() && i.size.is_small() && !i.off.is_int() && stable(i.off) &&
                   i.shl == alg::mul(small(-1), i.off);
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
        const Info* i = e.is(Op::MASK_SHL, 4) ? narrowed(e[3]) : nullptr;
        const Value r = i ? e[3] : children(e);
        memo_.put(e, r);
        return r;
    }
    Value line(Value l) override {
        const Info* i = l.is(Op::SETVAR, 2) ? narrowed(l[0]) : nullptr;
        if (!i) return operands(l);
        const Value r = mk(Op::SETVAR, l[0], alg::mask(i->size, i->off, i->shl, exp(l[1])));
        cx().pcs.inherit(r, l);
        return r;
    }

private:
    struct Info {
        Value value, size, off, shl;  // what it is set to; the field its uses take
        bool bad = false, ok = false;
    };

    Info& info(Value name) {
        bool ins = false;
        u32& k = index_.slot(name, &ins);
        if (ins) {
            infos_.emplace_back();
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
        if (v.is(Op::MASK_SHL, 4) && v[3].is_name(NameKind::TMP)) {
            Info& i = info(v[3]);
            if (i.size.nil()) {
                i.size = v[0];
                i.off = v[1];
                i.shl = v[2];
            } else if (i.size != v[0] || i.off != v[1] || i.shl != v[2]) {
                i.bad = true;
            }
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
};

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
        // (a variable set to itself, or to one being looked at: no other value)
        if (is_var(v) && std::find(seen.begin(), seen.end(), v) != seen.end()) continue;
        r = std::min(r, base_of(v, k, seen));
        one = true;
        if (r == Base::None) break;
    }
    seen.pop_back();
    return one ? r : Base::None;
}

// The variables a function sets to one hash its whole call long - every
// SETVAR of it the same hash of what doesn't change during a call (the
// constants, the params and the calldata, the caller, the call's value, the
// block's; pure operations and hashes of those; such variables): wherever
// it is read, the variable is that hash. In a slot, the path of the slot it
// is - `stor[_181]`, _181 = keccak(_param3 . 260), is stor260[_param3]'s.
class Fixed {
public:
    Fixed(Value trace, const Orders& orders) : orders_(orders) {
        Memo<Value, u8> seen;
        collect(trace, seen);
    }

    // idx with such variables replaced by their hashes where they are its
    // slot - the slot of a hash (its last part read key first, its first
    // read slot first: the order decide_orders read it in; the only one),
    // the terms of a sum - the keys as they are; idx when none
    Value slot(Value idx) {
        check_stack();
        if (const Value* m = slots_.find(idx)) return *m;
        Value r = idx;
        if (idx.is(Op::SIZED, 2) && is_small(idx[0], 32) && !is_bytes_expr(idx[1])) {
            if (const Value x = slot(idx[1]); x != idx[1]) r = mk(Op::SIZED, idx[0], x);
        } else if (idx.is_name(NameKind::TMP)) {
            if (const Value h = hash_of(idx); !h.nil()) r = slot(h);
        } else if (idx.is(Op::LENGTH, 1)) {
            if (const Value x = slot(idx[0]); x != idx[0]) r = mk(Op::LENGTH, x);
        } else if (idx.is(Op::ADD)) {
            SmallVec<Value, 8> terms;
            bool changed = false;
            for (Value t : idx.args()) {
                const Value x = slot(t);
                changed |= x != t;
                terms.push_back(x);
            }
            if (changed) r = alg::add(terms.span());
        } else if (idx.is(Op::SHA3) && idx.size() > 0) {
            const bool data = idx.size() == 1 && idx[0].is(Op::DATA);
            const Value d = data ? idx[0] : idx;
            if (d.size() > 0) {
                const usize at = d.size() == 1 || !orders_.slot_first(idx) ? d.size() - 1 : 0;
                if (const Value x = slot(d[at]); x != d[at]) {
                    SmallVec<Value, 8> parts;
                    for (usize i = 0; i < d.size(); ++i) parts.push_back(i == at ? x : d[i]);
                    r = data ? mk(Op::SHA3, mk(Op::DATA, parts.span())) : mk(Op::SHA3, parts.span());
                }
            }
        }
        slots_.put(idx, r);
        return r;
    }

private:
    // what the trace sets its variables to: every SETVAR (lines, and the
    // setvars of loops, labels, gotos); a variable a call's results or a
    // precompile's set has no value of ours (None among its values)
    void collect(Value v, Memo<Value, u8>& seen) {
        check_stack();
        if (v.is_list()) {
            if (!seen.add(v)) return;
            for (Value l : v.args()) collect(l, seen);
            return;
        }
        if (!v.is_expr() || info(v.op()).sort != Sort::Line) return;
        if (v.is(Op::SETVAR, 2)) {
            vv_.add(v[0], v[1]);
            return;
        }
        if (v.is(Op::PRECOMPILED) && v.size() > 1) vv_.add(v[1], None);
        if (const Value names = v.is(Op::INTERNAL) && v.size() > 2 ? v[2] : Value(); names.is_list())
            for (Value n : names.args()) vv_.add(n, None);
        for (Value c : v.args())
            if (c.is_list()) collect(c, seen);
    }

    // the hash a variable is its whole call long, NIL: none
    Value hash_of(Value var) {
        const Value v = value_of(var);
        return !v.nil() && v.is(Op::SHA3) ? v : Value();
    }

    // the value a variable is its whole call long (every SETVAR of it the
    // same value of what doesn't change during a call), NIL: none
    Value value_of(Value var) {
        if (const Value* m = values_.find(var)) return m->is_none() ? Value() : *m;
        if (std::find(busy_.begin(), busy_.end(), var) != busy_.end()) return Value();
        Value r;
        if (const std::vector<Value>* vs = vv_.find(var); vs && !vs->empty()) {
            busy_.push_back(var);
            const Value v = (*vs)[0];
            bool one = true;
            for (Value w : *vs) one = one && w == v;
            if (one && !v.is_none() && fixed(v)) r = v;
            busy_.pop_back();
        }
        values_.put(var, r.nil() ? None : r);
        return r;
    }

    // e is made of what doesn't change during a call
    bool fixed(Value e) {
        check_stack();
        if (e.is_int() || e.is_bool() || e.is_bytes() || e.is_name(NameKind::PARAM)) return true;
        if (e.is_name(NameKind::TMP)) return !value_of(e).nil();
        if (e.is_leaf()) {
            switch (e.op()) {
                case Op::ADDRESS:
                case Op::ORIGIN:
                case Op::CALLER:
                case Op::CALLVALUE:
                case Op::CALLDATASIZE:
                case Op::CODESIZE:
                case Op::GASPRICE:
                case Op::COINBASE:
                case Op::TIMESTAMP:
                case Op::NUMBER:
                case Op::DIFFICULTY:
                case Op::GASLIMIT:
                case Op::CHAINID:
                case Op::BASEFEE:
                case Op::BLOBBASEFEE:
                    return true;
                default:
                    return false;
            }
        }
        if (!e.is_expr()) return false;
        switch (e.op()) {
            case Op::SHA3:
            case Op::DATA:
            case Op::SIZED:
            case Op::CALLDATALOAD:
            case Op::CALLDATA_BYTES:
                break;
            default:
                if (!alg::is_pure(e.op())) return false;
        }
        for (Value a : e.args())
            if (!fixed(a)) return false;
        return true;
    }

    VarValues vv_;
    const Orders& orders_;
    Memo<Value, Value> slots_, values_;
    std::vector<Value> busy_;  // (the variables being looked at: one of them has no value)
};

bool index_like(Value e, const Known& k, std::vector<Value>& seen) {
    check_stack();
    if (e.is_int()) {
        const EvmInt n(e);
        return -EvmInt::pow2(32) < n && n < EvmInt::pow2(32);
    }
    if (is_var(e)) {
        if (std::find(seen.begin(), seen.end(), e) != seen.end()) return true;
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
            if (!index_like(v, k, seen)) {
                all = false;
                break;
            }
        seen.pop_back();
        return all;
    }
    if (k.bounded.contains(e)) return true;
    switch (e.op()) {
        case Op::ADD:
        case Op::MUL:
        case Op::DIV:
            for (Value t : e.args())
                if (!index_like(t, k, seen)) return false;
            return true;
        case Op::MOD:
            return true;
        case Op::MASK_SHL:
            if (e.size() == 4 && e[0].is_small() && e[1].is_small() && e[2].is_small())
                return e[0].small_val() <= 64 || index_like(e[3], k, seen);
            return false;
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
// A param against no slot is no evidence: read in the order of the ties.

// the parts of a hash's data (a hash of a DATA: its elements)
std::span<const Value> hash_parts(Value h) {
    std::span<const Value> parts = h.args();
    if (parts.size() == 1 && parts[0].is(Op::DATA)) parts = parts[0].args();
    return parts;
}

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
            ranks_.clear();
            locations_.clear();
            for (usize i = 0; i < all.size(); ++i) reach(all[i].idx);
        }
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
            if ((rk == 2 && rs == 2) || (rk == 1 && rs == 1)) {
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
            Parser parser(out);
            auto place = [&](Value slot) -> std::optional<Family> {
                if (!is_word(slot)) return std::nullopt;
                std::optional<Path> p;
                try {
                    p = parser.parse(slot);
                } catch (const Error&) {
                    return std::nullopt;
                }
                if (!p) return std::nullopt;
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
        i32 rk = 0, rs = 0;
    };
    void found(Value h, i32 rk, i32 rs) {
        bool ins = false;
        u32& k = found_at_.slot(h, &ins);
        if (ins) {
            found_.push_back(Found{h, rk, rs});
            k = u32(found_.size());
            return;
        }
        Found& f = found_[k - 1];
        f.rk = std::min(f.rk, rk);
        f.rs = std::min(f.rs, rs);
    }

    // the hashes parse() may read in idx: its slots, the bases of its sums,
    // the words of its data - each once a function, inner ones first
    void reach(Value idx) {
        check_stack();
        const Value w = word(idx);
        if (!seen_.add(w)) return;
        if (w.is_int()) {
            if (both_tables(w)) found(w, 2, 2);
            return;
        }
        if (w.is(Op::LENGTH, 1)) {
            reach(w[0]);
            return;
        }
        if (w.is(Op::SHA3)) {
            const std::span<const Value> parts = hash_parts(w);
            if (parts.empty()) return;
            if (parts.size() == 1) {
                if (is_word(parts[0])) reach(parts[0]);
                return;
            }
            if (is_word(parts.back())) reach(parts.back());
            if (is_word(parts.front())) reach(parts.front());
            found(w, slot_rank(parts.back()), slot_rank(parts.front()));
            return;
        }
        if (w.is(Op::ADD))
            for (Value t : w.args()) {
                if (t.is(Op::ADD))
                    for (Value u : t.args()) reach(u);
                else
                    reach(t);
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
        if (w.is_int() || (w.is(Op::LOC, 1) && w[0].is_int())) {
            r = 2;
        } else if (w.is(Op::SHA3)) {
            const std::span<const Value> parts = hash_parts(w);
            if (parts.size() == 1)
                r = slot_rank(parts[0]);
            else if (parts.size() > 1)
                r = std::max(slot_rank(parts.back()), slot_rank(parts.front()));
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
                if (t.is(Op::SHA3) || table) {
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
        if (w.is(Op::SHA3)) {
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
                if (t.is(Op::SHA3) || (t.is_int() && location(t))) {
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

    VarValues values_;           // the function's
    MemoSet<Value> seen_;        // the function's
    Memo<Value, u8> ranks_;      // a word -> its rank + 1 (the function's)
    Memo<Value, u8> locations_;  // a word -> 2 a location, 1 not (the function's)
    std::vector<Found> found_;
    Memo<Value, u32> found_at_;  // a hash -> its index in found_ + 1
    std::vector<Value> decided_;
};

// ---- the analysis ---------------------------------------------------------------------------------

struct Fn {
    FunctionInfo* info;
    Value trace;  // being rewritten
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
                ++lines_[i];
            }
            for (Value a : l.args())
                if (a.is_trace()) trace(a);
        }
    }

private:
    void note(const Access& a) {
        if (const auto i = acc_.index(a)) in_.push_back(*i);
    }
    void exp(Value v, Memo<Value, u8>& seen) {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || v.is_trace() || !v.has_flags(F_STORAGE) || v.is(Op::ASM) || !seen.add(v)) return;
        if (v.is(Op::STORAGE, 3)) note(Access{v[0], v[1], v[2]});
        else if (v.is(Op::STORAGE_RANGE, 2)) note(Access{Value::small(256), Value::small(0), v[0]});
        for (Value c : v.children()) exp(c, seen);
    }
    const Accesses& acc_;
    std::vector<u32>& lines_;
    std::vector<usize> in_;
    std::vector<u64> words_;
    Memo<Value, u8> seen_lines_;
};

// a placeholder variable (python's ("sv", None)): the shape of a form only
constexpr u32 NO_VAR = 0xffffffffu;

class FormRewrite;

class Analysis {
public:
    Analysis(std::vector<Fn>& fns, std::span<const FunctionInfo> internals, const ContractShared& shared,
             Parser& parser, const Options& opts)
        : fns_(fns),
          internals_(internals),
          shared_(shared),
          parser_(parser),
          opts_(opts),
          layout_(std::make_shared<StorageLayout>()),
          types_(layout_->types) {}

    std::shared_ptr<StorageLayout> run();

private:
    // ---- python Storage.__init__ ----
    void find_accesses();
    void type_roots();
    void fixed_lengths_and_moves();
    std::optional<u64> fixed_length(const Word256& root, const StorageType& t);
    void merge_struct_arrays();
    void find_bytes_getters();
    void names();
    // ---- forms ----
    Value form(Value size, Value off, Value idx, bool write);
    Value path_form(const Path& p, i64 size, Value off);
    Value member_form(const Access& a);
    Value pointer_form(const Access& a);
    Value typed_form(const Access& a, bool write);
    Base offset_base(Value e, usize access);
    bool input_pointer_in(Value e, usize access);
    bool getter_path(std::optional<u32> t, std::span<const Step> sts, i64 size, Value off);
    Value rewrite(Value trace);
    Value getter_trace(usize fn);

    struct Root {
        std::vector<RootAccess> accs;
        std::optional<u32> type;
        std::optional<std::vector<Range>> fields;
    };

    std::vector<Fn>& fns_;
    std::span<const FunctionInfo> internals_;
    const ContractShared& shared_;
    Parser& parser_;
    const Options& opts_;
    std::shared_ptr<StorageLayout> layout_;
    Types types_;

    Accesses accesses_;
    std::vector<std::vector<u32>> where_;          // per access: the functions it is in
    std::vector<std::unique_ptr<Known>> known_;    // per function, made when asked
    std::vector<std::optional<Path>> steps_;       // per access (python self.steps)
    // per access at b + k - b the base of a struct the code computes (Keyed),
    // 0 < k < 2^16: (b, k), printed as member k of the struct at b when raw
    struct Member {
        Value base;
        u32 k = 0;
    };
    std::vector<Member> members_;
    // per access whose slot is k + p, k < 2^16 its root and p a storage
    // pointer the function is reached with (input_pointer): its path, the
    // place it is at from the pointer on (no variable at k: pointer_form)
    std::vector<std::optional<Path>> pointers_;
    // per function: an access through variables holding a hash their whole
    // call long -> the access at the slot it is (its index in accesses_ + 1)
    std::vector<Memo<Key3, u32>> aliases_;
    usize cur_fn_ = ~usize(0);  // (the function being rewritten)
    std::map<Word256, Root> roots_;                // python by_root, types, fields
    std::map<Word256, u64> lengths_;               // python self.lengths
    std::optional<Turns> turns_;                   // (made for the first array of no length)
    std::vector<std::optional<std::pair<Value, Value>>> bytes_getters_;  // per function: (key, trace)
    std::map<Word256, u32> var_of_root_;
    std::map<std::pair<Word256, std::pair<i64, i64>>, u32> var_of_field_;
    Memo<Key3, Value> forms_read_, forms_write_, aliased_read_, aliased_write_;
    std::unique_ptr<Checker> checker_;
    std::unique_ptr<FormRewrite> rewriter_;

    const Known& known(u32 fn) {
        if (!known_[fn]) {
            auto k = std::make_unique<Known>();
            bounded_visit(k->bounded, fns_[fn].trace, true, false);
            values_visit(k->values, fns_[fn].trace);
            known_[fn] = std::move(k);
        }
        return *known_[fn];
    }
};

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
    aliases_.clear();
    aliases_.resize(fns_.size());
    auto add = [&](const Access& a, Written w, u32 fn) {
        accesses_.add(a, w);
        const usize at = *accesses_.index(a);
        if (where_.size() <= at) where_.resize(at + 1);
        if (where_[at].empty() || where_[at].back() != fn) where_[at].push_back(fn);
        return at;
    };
    for (u32 i = 0; i < fns_.size(); ++i) {
        Accesses own;
        own.find(fns_[i].trace);
        Fixed fixed(fns_[i].trace, parser_.orders());
        for (usize k = 0; k < own.size(); ++k) {
            add(own[k], own.written(k), i);
            // (through variables holding a hash their whole call long: also
            // the access at the slot it is, its path the types' - the forms
            // print it where it is typed, the access as it is elsewhere)
            const Access& a = own[k];
            if (const Value idx = fixed.slot(a.idx); idx != a.idx) {
                const usize at = add(Access{a.size, a.off, idx}, own.written(k), i);
                aliases_[i].put(a.key(), u32(at + 1));
            }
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
        // slot's sum, stor[h + k], as short
        if (const Value idx = word(accesses_[i].idx); idx.is(Op::ADD, 2) && !idx[1].is(Op::ADD) && !idx[1].is(Op::SHA3)) {
            const auto k = small_of(idx[0]);
            if (k && *k > 0 && *k < (i64(1) << 16) && offset_base(idx[1], i) == Base::Keyed)
                members_[i] = Member{idx[1], u32(*k)};
        }
        if (st && !st->steps.empty() && st->steps[0].kind == Step::Kind::Off && !st->steps[0].e.is_int() &&
            st->root < Word256::of(u64(1) << 16) && offset_base(st->steps[0].e, i) != Base::None) {
            steps_[i].reset();
            continue;
        }
        if (st && !st->steps.empty() && st->steps[0].kind == Step::Kind::Off && !st->steps[0].e.is_int()) {
            // (an element's address - c + S x, S > 1 - plus a member's offset is
            // no index of an array at that offset, however bounded x is)
            bool any = false, elem = false;
            for (u32 f : where_[i]) {
                std::vector<Value> seen;
                if (element_pointer(st->steps[0].e, known(f), seen)) {
                    elem = true;
                    break;
                }
                seen.clear();
                any = any || index_like(st->steps[0].e, known(f), seen);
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
            if (elem) element[i] = true;
            if (elem || !any) pointer[i] = true;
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
                RootAccess{steps_[i]->steps, a.size, a.off, accesses_.written(i), lines[i]});
    }
}

void Analysis::type_roots() {
    for (auto& [n, r] : roots_) {
        poll();
        r.type.reset();
        r.fields.reset();
        bool direct = true, in_word = true;
        for (const RootAccess& a : r.accs) {
            if (!a.steps.empty() || !a.off.is_small()) direct = false;
            else if (a.off.small_val() < 0 || a.off.small_val() >= 256) in_word = false;
        }
        if (direct && !in_word) continue;  // (bits out of the word: raw, stor[slot])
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
        const u16 width = types_.elem_width(t.elem);
        const EvmInt slots = width < 256 ? floordiv(EvmInt::from_u64(length) + EvmInt(i64(256 / width) - 1),
                                                    EvmInt(i64(256 / width)))
                                         : EvmInt::from_u64(length) * EvmInt::from_u64(t.stride);
        std::vector<Word256> moving;
        for (const auto& [r, root] : roots_) {
            if (r <= n) continue;
            const Word256 d = pan::sub(r, n);
            const auto du = d.as_u64();
            if (!du || !(EvmInt::from_u64(*du) < slots)) continue;
            if (root.fields && std::find(named.begin(), named.end(), r) == named.end()) moving.push_back(r);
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
            if (types_.elem_width(t.elem) == 256 && types_[t.elem].kind == StorageType::Kind::Value) {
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

// python getter_path
bool Analysis::getter_path(std::optional<u32> t, std::span<const Step> sts, i64 size, Value off) {
    if (!t || (types_[*t].kind == StorageType::Kind::Bytes && sts.empty())) return false;
    const Value f = detail::form(FormCtx{types_}, sv_form(NO_VAR), *t, sts, size, off);
    if (!f.is(Op::ST, 3)) return false;
    Value loc = f[1];
    std::vector<Value> keys;
    if (loc.is(Op::SBL, 1) && !sts.empty() && sts.back().kind == Step::Kind::Blen) loc = loc[0];
    while (!loc.is(Op::SV)) {
        if (loc.is(Op::SI, 2))
            keys.push_back(loc[1]);
        else if (!loc.is(Op::SF, 2))
            return false;
        loc = loc[0];
    }
    for (usize i = 0; i < keys.size(); ++i) {
        if (!from_calldata(keys[i])) return false;
        for (usize j = 0; j < i; ++j)
            if (keys[j] == keys[i]) return false;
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
        // the slots whose bytes length it reads (python: the first three)
        std::vector<Value> keys;
        {
            Memo<Value, u8> seen;
            std::vector<Value> todo{fns_[fi].trace};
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
            visit(visit, fns_[fi].trace);
        }
        if (keys.size() > 3) keys.resize(3);
        for (Value key : keys) {
            if (key.is_int()) key = mk(Op::LOC, key);
            const Access length{small(256), small(0), mk(Op::LENGTH, key)};
            std::optional<Path> st;
            if (const auto at = accesses_.index(length)) {
                st = steps_[*at];
            } else {
                try {
                    st = parser_.parse(length.idx);
                } catch (const Error&) {
                    continue;
                }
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
            const Value t = bt.find(fns_[fi].trace, key);
            if (!t.nil()) {
                bytes_getters_[fi] = std::make_pair(key, t);
                break;
            }
        }
    }
}

void Analysis::names() {
    // the getters' names: ("root", n) / ("field", n, off, end) -> (selector, strip)
    struct Name {
        u32 selector;
        bool strip;
    };
    std::map<Word256, Name> root_names;
    std::map<std::pair<Word256, std::pair<i64, i64>>, Name> field_names;
    const sigdb::Database* db = shared_.db;
    // the getters by selector (the functions' ids): the first getter of a
    // variable names it (storage.hpp StorageVar; python sorts the functions
    // by their names' text instead - rule 1: no ordering by text here)
    struct Named {
        std::string_view name;
        usize fi;
    };
    std::vector<Named> order;
    for (usize fi = 0; fi < fns_.size() && db; ++fi) {
        const FunctionInfo& f = *fns_[fi].info;
        if (f.kind != FunctionInfo::Kind::Selector || f.name_unfit) continue;
        if (!f.getter && !bytes_getters_[fi]) continue;
        const auto e = db->function(f.selector);
        if (!e || !e->known()) continue;
        order.push_back(Named{e->name(), fi});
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
        if (bytes_getters_[fi]) {
            const Access length{small(256), small(0), mk(Op::LENGTH, bytes_getters_[fi]->first)};
            const auto at = accesses_.index(length);
            if (!at || !steps_[*at]) continue;
            const Path& p = *steps_[*at];
            const auto rit = roots_.find(p.root);
            if (rit != roots_.end() && getter_path(rit->second.type, p.steps, 256, small(0)))
                root_names.emplace(p.root, name);
            continue;
        }
        const auto g = traits::getter_of(f);
        if (!g) continue;
        Narrow nw;
        const Value returned = nw.exp(g->value);
        const auto ga = getter_access(*g, returned);
        if (!ga) continue;
        if (ga->root) {
            root_names.emplace(ga->slot, name);
            continue;
        }
        const Access& a = ga->access;
        std::optional<Path> st;
        if (const auto at = accesses_.index(a))
            st = steps_[*at];
        else
            try {
                st = parser_.parse(a.idx);
            } catch (const Error&) {
                continue;
            }
        if (!st) continue;
        const auto rit = roots_.find(st->root);
        // (package 18) the truth of a value wider than a byte that the code
        // writes with computed values - a set's positions, a supply, an
        // owner, a time - is no read of it: its getter (contains, exists,
        // isOperation) names it not. A byte, or a word the code sets to
        // constants only (a flag), is a truth value's own.
        if (returned.is(Op::BOOL, 1) && !(a.size.is_small() && a.size.small_val() <= 8) &&
            (rit == roots_.end() || std::ranges::any_of(rit->second.accs, [&](const RootAccess& r) {
                 return r.written == Written::Yes && r.size == a.size && r.off == a.off;
             })))
            continue;
        if (rit != roots_.end() && rit->second.fields && st->steps.empty()) {
            // (a field is bits known: not the bits of an access at a place
            // computed at runtime, a byte of the slot by an index)
            if (a.off.is_small() && a.size.is_small())
                field_names.emplace(std::make_pair(st->root, std::make_pair(a.off.small_val(), a.off.small_val() + a.size.small_val())),
                                    name);
        } else if (a.size.is_small() && rit != roots_.end() &&
                   getter_path(rit->second.type, st->steps, a.size.small_val(), a.off)) {
            root_names.emplace(st->root, name);
        }
    }
    // the variables, by slot then offset
    for (const auto& [n, r] : roots_) {
        if (r.fields) {
            for (const Range& fr : *r.fields) {
                StorageVar v;
                v.slot = n;
                v.off = u16(fr.off);
                v.type = types_.value(u16(fr.end - fr.off));
                if (const auto it = field_names.find({n, {fr.off, fr.end}}); it != field_names.end()) {
                    v.getter = it->second.selector;
                    v.strip_get = it->second.strip;
                }
                var_of_field_[{n, {fr.off, fr.end}}] = u32(layout_->vars.size());
                layout_->vars.push_back(v);
            }
        } else if (r.type) {
            StorageVar v;
            v.slot = n;
            v.type = *r.type;
            if (const auto length = fixed_length(n, types_[*r.type])) {
                StorageType t = types_[*r.type];
                t.length = length;
                v.type = types_.intern(t);
            }
            if (const auto it = root_names.find(n); it != root_names.end()) {
                v.getter = it->second.selector;
                v.strip_get = it->second.strip;
            }
            var_of_root_[n] = u32(layout_->vars.size());
            layout_->vars.push_back(v);
        }
    }
}

// python Storage.path_form
Value Analysis::path_form(const Path& p, i64 size, Value off) {
    const FormCtx c{types_};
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

// An access at a storage pointer the function is reached with (pointers_):
// from stor[p + k] - the slot the pointer and the root make, as the code
// adds them - the path's steps after it: the element of a mapping hashed
// key first, stor[p + k][key] (a place of no type indexed: locate's), a
// member of it at an offset, .field_N with N its bits from the element's
// base (the numbers a typed struct's members have), again. NIL - raw -
// for the slot itself, whose raw form is stor[p + k] already, and for what
// no place of no type says: an array's or a bytes' data, a mapping hashed
// slot first, an offset the code computes. Checked as any form.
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
        if (write && f.is(Op::MASK_SHL, 4) && f[3].is(Op::ST, 3) && f[3][1].is(Op::SV, 1) && off.is_small()) {
            // some bits of a variable at the bit 0 of its slot
            const u32 var = f[3][1][0].name_id();
            if (var < layout_->vars.size() && layout_->vars[var].off == 0 && off.small_val() > 0 && off.small_val() < 256)
                f = st_form(size.small_val(), mk(Op::SF, f[3][1], off), 256 - off.small_val());
        }
        if (!f.nil() && write && !f.is(Op::ST)) f = Value();
        if (!f.nil() && !checker_->check(*layout_, f, a)) f = Value();
    }
    return f;
}

// python Storage.form: the printed access, checked, else raw; NIL for a
// write: the whole word (set with the bits around kept)
Value Analysis::form(Value size, Value off, Value idx, bool write) {
    const Key3 key{size.raw(), off.raw(), idx.raw()};
    // (through variables holding a hash their whole call long - in the
    // function being rewritten: the form of the slot it is, where typed)
    if (cur_fn_ < aliases_.size())
        if (const u32* k = aliases_[cur_fn_].find(key)) {
            const Access& b = accesses_[*k - 1];
            Memo<Key3, Value>& am = write ? aliased_write_ : aliased_read_;
            Value t;
            if (const Value* m = am.find(b.key())) {
                t = m->is_none() ? Value() : *m;
            } else {
                t = typed_form(b, write);
                if (t.nil()) t = pointer_form(b);
                am.put(b.key(), t.nil() ? None : t);
            }
            if (!t.nil()) return t;
        }
    Memo<Key3, Value>& memo = write ? forms_write_ : forms_read_;
    if (const Value* m = memo.find(key)) return m->is_none() ? Value() : *m;
    poll();
    const Access a{size, off, idx};
    Value f = typed_form(a, write);
    if (f.nil()) f = member_form(a);
    if (f.nil()) f = pointer_form(a);
    if (f.nil()) f = write ? raw_target(size, off, idx) : raw_read(size, off, idx);
    // (a NIL target: the whole word - kept NIL in the memo, the slot made again)
    memo.put(key, f.nil() ? None : f);
    return f;
}

// python rewrite_accesses with Storage.form
class FormRewrite final : public TraceMap {
public:
    explicit FormRewrite(std::function<Value(Value, Value, Value, bool)> form) : form_(std::move(form)) {}
    Value exp(Value e) override {
        check_stack();
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        if (const Value* m = memo_.find(e)) return *m;
        Value r;
        if (e.is(Op::STORAGE, 3)) {
            const Value f = form_(e[0], e[1], e[2], false);
            r = exp(f);
        } else {
            r = children(e);
        }
        memo_.put(e, r);
        return r;
    }
    Value line(Value l) override {
        if (!l.is(Op::STORE, 4)) return operands(l);
        const Value size = l[0], off = l[1], idx = l[2], val = l[3];
        Value target = form_(size, off, idx, true);
        Value r;
        if (!target.nil() && target.is(Op::ST, 3) && target[0].is_small() &&
            !(target[1].is(Op::SF, 2) && !target[1][1].is_small())) {
            r = mk(Op::SET, exp(target), exp(val));
        } else {
            // bits at an offset computed at runtime: the whole word
            const Value whole = st_form(256, mk(Op::SR, idx.is(Op::LOC, 1) ? idx[0] : idx), 256);
            const Value ones = Word256{{~u64(0), ~u64(0), ~u64(0), ~u64(0)}}.to_value();
            const Value mask = alg::mask(size, small(0), off, ones);
            const Value merged = alg::bor(alg::band(whole, alg::bnot(mask)), alg::mask(size, small(0), off, val));
            r = mk(Op::SET, exp(whole), exp(merged));
        }
        cx().pcs.inherit(r, l);
        return r;
    }
private:
    std::function<Value(Value, Value, Value, bool)> form_;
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

Value Analysis::rewrite(Value trace) {
    if (!rewriter_)
        rewriter_ = std::make_unique<FormRewrite>(
            [this](Value size, Value off, Value idx, bool write) { return form(size, off, idx, write); });
    return rewriter_->trace(trace);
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
    find_bytes_getters();
    check_deadline(deadline);
    names();
    checker_ = std::make_unique<Checker>();
    for (usize fi = 0; fi < fns_.size(); ++fi) {
        check_deadline(deadline);
        // (a function's own forms: its variables', through its aliases_)
        cur_fn_ = fi;
        rewriter_.reset();
        const Value g = getter_trace(fi);
        fns_[fi].trace = g.nil() ? rewrite(fns_[fi].trace) : g;
    }
    cur_fn_ = ~usize(0);
    return layout_;
}

}  // namespace

void decide_orders(std::span<const Value> traces, Orders& out) { OrderFinder().decide(traces, out); }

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
    for (Fn& f : fns) {
        // (a word a variable holds whose uses all take one field of it: that field)
        NarrowVars nv(f.trace);
        if (nv.any()) f.trace = nv.trace(f.trace);
    }
    {
        Narrow nw;
        for (Fn& f : fns) f.trace = nw.trace(f.trace);
    }
    check_deadline(opts.deadline_ns);
    Orders orders;
    // the slots the contract hashed in advance (hashed.cpp): both parsers'
    OwnHashes own;
    {
        std::vector<Value> traces;
        for (const Fn& f : fns) traces.push_back(f.trace);
        decide_orders(traces, orders);
        Accesses all;
        for (Fn& f : fns) all.find(f.trace);
        {
            std::vector<Value> traces2;
            for (const Fn& f : fns) traces2.push_back(f.trace);
            own = own_hashes(all, traces2, shared.code, orders);
        }
        check_deadline(opts.deadline_ns);
        Parser parser(orders, &own);
        // the stores of whole variables
        Regroup rg(all, parser);
        for (Fn& f : fns) f.trace = rg.trace(f.trace);
    }
    check_deadline(opts.deadline_ns);
    Parser parser(orders, &own);
    Analysis a(fns, internals, shared, parser, opts);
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
