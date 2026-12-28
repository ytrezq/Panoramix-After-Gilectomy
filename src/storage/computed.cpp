// The slots computed of constants alone (computed.hpp).
#include "storage/computed.hpp"

#include <algorithm>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/masks.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "storage/check.hpp"
#include "storage/held.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

// how far past such a slot a constant is one of its members
constexpr u64 kMembers = u64(1) << 16;

class Slots {
public:
    Slots(Value trace, std::vector<std::pair<Word256, Value>>& found) : found_(found) {
        collect(trace);
        MemoSet<Value> seen;
        accesses(trace, seen);
    }

    // v with the slots of its accesses, any depth
    Value walk(Value v) {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_STORAGE | F_WRITES | F_VAR) || v.is(Op::ASM)) return v;
        if (const Value* m = memo_.find(v)) return *m;
        poll();
        const usize at = slot_at(v);
        SmallVec<Value, 16> ops;
        bool changed = false;
        for (usize i = 0; i < v.size(); ++i) {
            Value n = walk(v[i]);
            if (i == at) n = slot(n, false);
            if (n.is(Op::SLOTS_TO, 2)) n = mk(Op::SLOTS_TO, slot(n[0], false), slot(n[1], false));
            // (what a slot's variable is set to: but a constant itself, as written)
            if (const u8* m = i == 1 && v.is(Op::SETVAR, 2) ? through_.find(v[0]) : nullptr; m && !known(n)) n = slot(n, *m == kWord);
            changed |= n != v[i];
            ops.push_back(n);
        }
        const Value r = !changed ? v : v.is_trace() ? mk_trace(ops.span()) : v.is_list() ? mk_list(ops.span()) : mk_like(v, ops.span());
        if (r != v && v.is_expr() && info(v.op()).sort == Sort::Line) cx().pcs.inherit(r, v);
        memo_.put(v, r);
        return r;
    }
    // the variables a slot was read through
    const MemoSet<Value>& read() const noexcept { return read_; }

private:
    // the operand of an access or of a range that is its slot
    static usize slot_at(Value v) {
        if (v.is(Op::STORAGE, 3) || v.is(Op::STORE, 4)) return 2;
        return v.is(Op::STORAGE_RANGE, 2) || v.is(Op::STORE_RANGE, 3) ? 0 : ~usize(0);
    }
    // a value a variable is set to (None: one that is not ours)
    void set(Value name, Value v) {
        bool ins = false;
        u32& k = sets_.slot(name, &ins);
        if (ins) {
            values_.emplace_back();
            k = u32(values_.size() - 1);
        }
        std::vector<Value>& vs = values_[k];
        if (std::find(vs.begin(), vs.end(), v) == vs.end()) vs.push_back(v);
    }
    void collect(Value v) {
        check_stack();
        if (v.is_list()) {
            if (!seen_.add(v)) return;
            poll();
            for (Value l : v.args()) collect(l);
            return;
        }
        if (!v.is_expr() || info(v.op()).sort != Sort::Line || v.is(Op::ASM)) return;
        if (v.is(Op::SETVAR, 2)) {
            set(v[0], v[1]);
            return;
        }
        // (a call's results, a precompile's, the bytes returned: no value of ours)
        if (v.is(Op::PRECOMPILED) && v.size() > 1 && v[1].is_name()) set(v[1], None);
        if (v.is(Op::SETBYTES) && v[0].is_name()) set(v[0], None);
        if (const Value names = v.is(Op::INTERNAL) && v.size() > 2 ? v[2] : Value(); names.is_list())
            for (Value n : names.args())
                if (n.is_name()) set(n, None);
        for (Value c : v.args())
            if (c.is_list()) collect(c);
    }
    // the one value it is set to; NIL: several, one that is not ours
    Value value_of(Value name) const {
        const u32* k = sets_.find(name);
        return k && values_[*k].size() == 1 && !values_[*k][0].is_none() ? values_[*k][0] : Value();
    }
    // the variables the slots of the accesses are read through
    void accesses(Value v, MemoSet<Value>& seen) {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_STORAGE | F_WRITES) || v.is(Op::ASM) || !seen.add(v)) return;
        poll();
        const usize at = slot_at(v);
        if (at < v.size()) through(v[at], kSlot);
        for (Value c : v.args()) {
            if (c.is(Op::SLOTS_TO, 2))
                for (Value s : c.args()) through(s, kSlot);
            accesses(c, seen);
        }
    }
    void through(Value e, u8 as) {
        check_stack();
        if (e.is_name()) {
            if (const u8* m = through_.find(e); m && *m >= as) return;
            through_.put(e, as);
            if (const u32* k = sets_.find(e))
                for (Value v : values_[*k]) through(v, as);
            return;
        }
        if (!e.is_expr() || !e.has_flags(F_VAR)) return;
        if (e.is(Op::LOC, 1) || e.is(Op::LENGTH, 1)) {
            through(e[0], as);
        } else if (e.is(Op::SHA3)) {
            const std::span<const Value> parts = e.size() == 1 && e[0].is(Op::DATA) ? e[0].args() : e.args();
            for (Value p : parts)
                if (is_word(p)) through(p[1], kWord);
        } else if (e.is(Op::ADD)) {
            for (Value t : e.args()) through(t, past(e) ? kSlot : as);
        }
    }
    // a sum with a number in it: a hash plus a number is no key
    static bool past(Value sum) {
        return std::any_of(sum.args().begin(), sum.args().end(), [](Value t) { return t.is_int(); });
    }

    // the slot e, what is made of constants alone as numbers. hashed: e is a
    // word of a hash, where a text's hash is a key
    Value slot(Value e, bool hashed) {
        check_stack();
        if (e.is_name()) {
            const Value v = value_of(e);
            if (v.nil() || !known(v)) return e;
            const Value n = slot(v, hashed);
            if (!n.is_int()) return e;
            read_.add(e);
            return n;
        }
        if (!e.is_expr()) return e;
        if (e.is(Op::LOC, 1) || e.is(Op::LENGTH, 1)) {
            const Value n = slot(e[0], hashed);
            return n == e[0] ? e : mk(e.op(), n.is_int() && e.is(Op::LENGTH) ? mk(Op::LOC, n) : n);
        }
        if (e.is(Op::SHA3)) {
            const bool data = e.size() == 1 && e[0].is(Op::DATA);
            const std::span<const Value> parts = data ? e[0].args() : e.args();
            if (parts.empty()) return e;
            if (!is_word(parts.front()) && !is_word(parts.back())) return hashed ? e : number(e);
            // (a mapping's element, an array's data: the paths')
            SmallVec<Value, 4> ps;
            for (Value p : parts) ps.push_back(is_word(p) ? mk(Op::SIZED, p[0], slot(p[1], true)) : p);
            if (std::equal(ps.begin(), ps.end(), parts.begin())) return e;
            return data ? mk(Op::SHA3, mk(Op::DATA, ps.span())) : mk(Op::SHA3, ps.span());
        }
        if (e.is(Op::ADD)) {
            SmallVec<Value, 8> terms;
            for (Value t : e.args()) terms.push_back(slot(t, hashed && !past(e)));
            if (std::equal(terms.begin(), terms.end(), e.args().begin())) return e;
            const Value n = alg::add(terms.span());
            if (n.is_int()) note(Word256::from_value(n), expanded(e));
            return n;
        }
        // (few of its bits, `bytes4(sha3('f()'))`, are a key)
        if (const auto m = alg::as_mask(e); hashed && m && m->concrete() && m->isize() <= 160) return e;
        return number(e);
    }

    // whether v is made of constants alone, the hash of some of them
    bool known(Value v) {
        bool hash = false;
        return constant(v, hash) && hash;
    }
    bool constant(Value v, bool& hash) {
        check_stack();
        if (v.is_int() || v.is_bytes()) return true;
        if (v.is_name()) {
            const Value x = value_of(v);
            // (a variable being looked at: set from itself)
            if (x.nil() || std::find(looked_at_.begin(), looked_at_.end(), v) != looked_at_.end()) return false;
            looked_at_.push_back(v);
            const bool r = constant(x, hash);
            looked_at_.pop_back();
            return r;
        }
        if (!v.is_expr() || v.is_leaf()) return false;
        if (v.is(Op::SHA3)) hash = true;
        else if (!v.is(Op::SIZED) && !v.is(Op::DATA) && !alg::is_pure(v.op())) return false;
        for (Value a : v.args())
            if (!constant(a, hash)) return false;
        return true;
    }
    // v with its variables as the values they are set to
    Value expanded(Value v) {
        check_stack();
        if (v.is_name()) {
            read_.add(v);
            return expanded(value_of(v));
        }
        if (!v.is_expr() || !v.has_flags(F_VAR)) return v;
        SmallVec<Value, 8> args;
        for (Value a : v.args()) args.push_back(expanded(a));
        return mk_like(v, args.span());
    }
    // the number e is, noted with what it is computed from; e: it is none
    Value number(Value e) {
        if (!known(e)) return e;
        const Value x = expanded(e), n = folded_.constant(x);
        if (n.nil()) return e;
        note(Word256::from_value(n), x);
        return n;
    }
    void note(const Word256& n, Value from) {
        if (std::none_of(found_.begin(), found_.end(), [&](const auto& f) { return f.first == n; })) found_.emplace_back(n, from);
    }

    std::vector<std::pair<Word256, Value>>& found_;
    Memo<Value, u32> sets_;  // a variable -> its index in values_
    std::vector<std::vector<Value>> values_;
    // a variable the slots are read through: a word of their hashes only (its
    // text's hash a key), the slot itself or a term of it
    static constexpr u8 kWord = 1, kSlot = 2;
    Memo<Value, u8> through_;
    MemoSet<Value> seen_, read_;
    std::vector<Value> looked_at_;
    Memo<Value, Value> memo_;
    Checker folded_;
};

}  // namespace

Value ComputedSlots::trace(Value t) {
    if (!t.is_trace() || !t.has_flags(F_STORAGE | F_WRITES)) return t;
    Slots s(t, found_);
    const Value r = s.walk(t);
    return r == t ? t : without_unread(r, s.read());
}

Value ComputedSlots::origin(const Word256& slot) const {
    const std::pair<Word256, Value>* best = nullptr;
    u64 past = kMembers;
    for (const auto& f : found_)
        if (const auto d = pan::sub(slot, f.first).as_u64(); d && *d < past) {
            best = &f;
            past = *d;
        }
    if (!best) return Value();
    return past ? mk(Op::ADD, mk_uint(past), best->second) : best->second;
}

}  // namespace pan::storage::detail
