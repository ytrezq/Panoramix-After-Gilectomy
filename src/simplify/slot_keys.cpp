// The keys of a storage slot that a variable holds (r12).
//
//     Subtraction storage s = subtractions[action.service][action.id];
//
// The slot is a hash of two words of the storage, held in a variable of the
// code's while the lines after it write the storage: its value can't stand where
// the variable is read - the action's service may be another by then -, and the
// text named a place by its hash, `stor[_18].field_256`. Each such word is a
// variable now, set right before the slot's:
//
//     _7 = address(stor6[k].field_0)
//     _8 = stor6[k].field_512
//     _18 = sha3(_8, sha3(_7, 4) + 2)
//
// The same values: each word is read where the hash read it, nothing between. The
// hash is made of variables alone, that nothing sets again: cleanup_vars writes
// it where its variable is read (it keeps the keys' names: RunFlags::kept_tmps),
// and the storage's forms read the mapping, `stor4[_7].field_512[_8].field_256`.
//
// Only for a variable set in one place - another is no one slot -, that slots of
// the storage read, still there once the rounds are done: where nothing writes
// the storage between, they put the hash where it is read. And only for one that
// is a slot itself, or a part of one. A hash that is a key - `approvedHashes[
// owner][_6]`, _6 the hash of a transaction with its nonce, a hash of more than
// a key and a slot - says no more written out than its name does, and is written
// out at each line that reads it.
#include <algorithm>
#include <unordered_map>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/memo.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

namespace {

class SlotKeys {
public:
    Value run(Value trace) {
        MemoSet<Value> seen;
        read(trace, seen);
        if (slots_.empty()) return trace;
        for (const u32 id : run_flags().installed_tmps) used_.push_back(id);
        if (run_flags().entry_lines.is_list()) read(run_flags().entry_lines, seen);
        std::sort(used_.begin(), used_.end());
        count_sets(trace);
        return lines(trace);
    }

private:
    // the variables v reads, those that slots of the storage read among them
    void read(Value v, MemoSet<Value>& seen) {
        if (v.is_name(NameKind::TMP)) {
            used_.push_back(v.name_id());
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
        check_stack();
        if (v.is(Op::STORAGE, 3) || v.is(Op::STORE, 4))
            slot(v[2]);
        else if (v.is(Op::STORAGE_RANGE) || v.is(Op::STORE_RANGE) || v.is(Op::LENGTH))
            slot(v[0]);
        for (Value a : v.args()) read(a, seen);
    }
    // the variables of the slot v: itself, a place counted from one, the words
    // of a mapping's hash (a key and a slot, whichever the first) or an array's
    void slot(Value v) {
        if (v.is_name(NameKind::TMP)) {
            slots_.add(v);
            return;
        }
        if (!v.is_expr() || !v.has_flags(F_VAR)) return;
        check_stack();
        if (v.is(Op::ADD)) {
            for (Value a : v.args()) slot(a);
        } else if (const auto ws = words(v); ws.size() == 1 || ws.size() == 2) {
            for (Value w : ws) slot(w);
        }
    }
    // the words a hash is made of, each a whole one (none: it isn't)
    static SmallVec<Value, 4> words(Value h) {
        SmallVec<Value, 4> r;
        if (!h.is(Op::SHA3)) return r;
        const std::span<const Value> parts = h.size() == 1 && h[0].is(Op::DATA) ? h[0].args() : h.args();
        for (Value p : parts) {
            if (!p.is(Op::SIZED, 2) || p[0] != Value::small(32)) return {};
            r.push_back(p[1]);
        }
        return r;
    }
    // a slot by its form: a number, a hash of a slot, with a key or not, a place
    // counted from one
    static bool is_slot(Value v) {
        if (v.is_int()) return true;
        if (!v.is_expr()) return false;
        check_stack();
        if (v.is(Op::ADD)) return hashed(v) && std::any_of(v.args().begin(), v.args().end(), [](Value a) { return a.is(Op::SHA3) && is_slot(a); });
        const auto ws = words(v);
        return (ws.size() == 1 || ws.size() == 2) && std::any_of(ws.begin(), ws.end(), is_slot);
    }
    // the places each variable is set in (a loop's own: more than one)
    void count_sets(Value v) {
        if (!(v.is_list() || (v.is_expr() && has(v.op(), LINE)))) return;
        check_stack();
        if (v.is(Op::SETVAR, 2)) {
            ++sets_[v[0].raw()];
            return;
        }
        const bool loop = v.is(Op::WHILE, 4) || v.is(Op::CONTINUE, 2);
        for (Value a : v.children()) {
            if (loop && a.is_list() && !a.is_trace())
                for (Value s : a.args())
                    if (s.is(Op::SETVAR, 2)) sets_[s[0].raw()] += 2;
            count_sets(a);
        }
    }

    Value lines(Value t) {
        if (!t.is_list() || !t.has_flags(F_STORAGE)) return t;
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        for (Value l : t.args()) {
            poll();
            Value r = l;
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3))
                r = mk_like(l, std::span<const Value>({l[0], lines(l[1]), lines(l[2])}));
            else if (l.is(Op::WHILE, 4))
                r = mk_like(l, std::span<const Value>({l[0], lines(l[1]), l[2], l[3]}));
            else if (l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && slots_.contains(l[0]) && sets_[l[0].raw()] == 1 &&
                     !l[1].has_flags(F_MEM | F_MSIZE | F_STATE) && is_slot(l[1])) {
                keys_.clear();
                const Value h = keyed(l[1]);
                for (const auto& [name, word] : keys_) {
                    out.push_back(mk(Op::SETVAR, name, word));
                    cx().pcs.inherit(out.back(), l);
                }
                if (h != l[1]) r = mk(Op::SETVAR, l[0], h);
            }
            if (r != l) {
                cx().pcs.inherit(r, l);
                changed = true;
            }
            out.push_back(r);
        }
        return changed ? mk_trace(out.span()) : t;
    }
    // the slot h, a hash or a sum of one, with each word of the storage its
    // hashes read as a name (keys_: the names made for this line)
    Value keyed(Value h) {
        if (!h.is_expr() || !h.has_flags(F_STORAGE)) return h;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        const auto part = [&](Value p) {
            if (!p.is(Op::SIZED, 2) || p[0] != Value::small(32) || !p[1].is_expr()) return p;
            const Value w = p[1], n = hashed(w) ? keyed(w) : w.has_flags(F_STORAGE) ? name_of(w) : w;
            return n == w ? p : mk(Op::SIZED, p[0], n);
        };
        for (Value a : h.args()) {
            Value n = a;
            if (h.is(Op::ADD)) {
                if (hashed(a)) n = keyed(a);
            } else if (h.is(Op::SHA3) && a.is(Op::DATA)) {
                SmallVec<Value, 8> parts;
                for (Value p : a.args()) parts.push_back(part(p));
                n = mk_like(a, parts.span());
            } else if (h.is(Op::SHA3)) {
                n = part(a);
            }
            changed |= n != a;
            args.push_back(n);
        }
        return !changed ? h : h.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(h, args.span());
    }
    static bool hashed(Value v) {
        return v.is(Op::SHA3) || (v.is(Op::ADD) && std::any_of(v.args().begin(), v.args().end(), [](Value a) { return a.is(Op::SHA3); }));
    }
    Value name_of(Value word) {
        for (const auto& [name, w] : keys_)
            if (w == word) return name;
        while (std::binary_search(used_.begin(), used_.end(), next_)) ++next_;
        const Value name = Value::name(NameKind::TMP, next_);
        std::vector<u32>& kept = run_flags().kept_tmps;
        kept.insert(std::lower_bound(kept.begin(), kept.end(), next_), next_);
        ++next_;
        keys_.push_back({name, word});
        return name;
    }

    MemoSet<Value> slots_;                     // the variables slots read
    std::unordered_map<u64, u32> sets_;
    std::vector<u32> used_;                    // the ids of the trace's variables, sorted
    u32 next_ = 1;
    std::vector<std::pair<Value, Value>> keys_;
};

}  // namespace

Value name_slot_keys(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_STORAGE) || !trace.has_flags(F_VAR)) return trace;
    return SlotKeys().run(trace);
}

}  // namespace pan::simplify
