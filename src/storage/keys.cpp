// The variables of slots as variables of their keys (keys.hpp).
#include "storage/keys.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <vector>

#include "algebra/construct.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"
#include "storage/held.hpp"
#include "storage/internal.hpp"
#include "storage/webs.hpp"

namespace pan::storage::detail {

namespace {

// a variable the lines set
bool variable(Value v) { return v.is_name(NameKind::TMP) || v.is_name(NameKind::LOOP); }

// ---- the values of the variables ----------------------------------------------------------

// What the lines of a trace set each variable to, and what that says of it.
class Values {
public:
    // held: the tags of the slots asked about (a tagged trace's)
    Values(Value trace, const Held& held) : held_(held) { collect(trace); }

    struct Sets {
        std::vector<Value> values;
        bool other = false;   // by a call too, a precompile: no value of ours
        bool hashes = true;   // each of them a hash
    };
    const Sets* of(Value name) const {
        const u32* k = at_.find(name);
        return k ? &all_[*k - 1] : nullptr;
    }
    // a hash a slot of data is counted from: one, or a variable of hashes only
    bool based(Value t) const {
        if (t.is(Op::SHA3)) return true;
        const Sets* s = variable(t) ? of(t) : nullptr;
        return s && s->hashes && !s->other;
    }
    // whether a variable is a place of the storage each time it is set: a hash,
    // a sum over one, such a variable (its own steps aside: `t = t + 2`)
    bool place(Value name) const {
        check_stack();
        if (!held_.value(name).nil()) return held_.hashed(name);
        if (const u8* p = places_.find(name)) return *p == 2;
        // (one being looked at: none meanwhile)
        places_.put(name, 1);
        const Sets* s = of(name);
        bool some = false, all = s && !s->other;
        for (usize i = 0; all && i < s->values.size(); ++i) {
            const Value v = s->values[i];
            auto one = [&](Value t) { return t.is(Op::SHA3) || (variable(t) && t != name && place(t)); };
            if (v == name || (v.is(Op::ADD) && std::ranges::count(v.args(), name))) continue;
            some = all = v.is(Op::ADD) ? std::ranges::any_of(v.args(), one) : one(v);
        }
        places_.put(name, some && all ? 2 : 1);
        return some && all;
    }
    // the order a place is hashed in - the slot first, or the key -, where the
    // words of a hash it is counted from show it: one of them a number or a
    // hash, the other neither
    std::optional<bool> slot_first(Value e) const {
        check_stack();
        e = word(e);
        if (variable(e)) {
            if (const Value v = held_.value(e); !v.nil()) return slot_first(v);
            if (const u8* o = orders_.find(e)) return *o ? std::optional<bool>(*o == 2) : std::nullopt;
            orders_.put(e, 0);
            std::optional<bool> r;
            if (const Sets* s = of(e))
                for (usize i = 0; !r && i < s->values.size(); ++i) r = slot_first(s->values[i]);
            orders_.put(e, !r ? 0 : *r ? 2 : 1);
            return r;
        }
        auto first_of = [&](std::span<const Value> parts) {
            std::optional<bool> r;
            for (usize i = 0; !r && i < parts.size(); ++i)
                if (const Value w = word(parts[i]); w.is(Op::SHA3) || variable(w)) r = slot_first(w);
            return r;
        };
        if (e.is(Op::ADD)) return first_of(e.args());
        if (!e.is(Op::SHA3) || e.size() == 0) return std::nullopt;
        const Value d = e.size() == 1 && e[0].is(Op::DATA) ? e[0] : e;
        if (d.size() == 2) {
            auto slot = [](Value p) { return is_word(p) && (word(p).is_int() || word(p).is(Op::SHA3)); };
            if (slot(d[0]) != slot(d[1])) return slot(d[0]);
        }
        return first_of(d.args());
    }

private:
    Sets& sets(Value name) {
        bool ins = false;
        u32& k = at_.slot(name, &ins);
        if (ins) {
            all_.emplace_back();
            k = u32(all_.size());
        }
        return all_[k - 1];
    }
    void collect(Value v) {
        check_stack();
        if (v.is_list()) {
            if (!collected_.add(v)) return;
            poll();
            for (Value l : v.args()) collect(l);
            return;
        }
        if (!v.is_expr() || info(v.op()).sort != Sort::Line) return;
        if (v.is(Op::SETVAR, 2)) {
            Sets& s = sets(v[0]);
            if (std::find(s.values.begin(), s.values.end(), v[1]) == s.values.end()) s.values.push_back(v[1]);
            s.hashes = s.hashes && v[1].is(Op::SHA3);
            return;
        }
        // (a call's results, a precompile's: no value of ours)
        auto drop = [&](Value n) {
            if (n.is_name()) sets(n).other = true;
        };
        if (v.is(Op::PRECOMPILED) && v.size() > 1) drop(v[1]);
        if (const Value names = v.is(Op::INTERNAL) && v.size() > 2 ? v[2] : Value(); names.is_list())
            for (Value n : names.args()) drop(n);
        for (Value c : v.args())
            if (c.is_list()) collect(c);
    }

    const Held& held_;
    MemoSet<Value> collected_;
    std::vector<Sets> all_;
    Memo<Value, u32> at_;                 // a variable -> its index in all_ + 1
    mutable Memo<Value, u8> places_, orders_;
};

// ---- the hashes of a slot ---------------------------------------------------------------

// the word 32 bytes of a hash's data are: w of SIZED(32, w); 32 bytes of the
// memory, of the calldata, of what a call returned, themselves. NIL: none
Value word_of(Value part) {
    if (is_word(part)) return part[1];
    if (part.is(Op::SIZED, 2) && is_small(part[0], 32)) part = part[1];
    const bool range = part.is(Op::MEM) || part.is(Op::CALLDATA_BYTES) || part.is(Op::RETURNDATA_BYTES);
    return range && mem::width_u64(part) == std::optional<u64>(32) ? part : Value();
}

// ... two parts of a hash's data are: zeroes, then as many bytes of the
// memory or the calldata as fill a word (an address read from the memory: 12
// and 20): those bytes, as a number
Value word_of(Value zeroes, Value bytes) {
    if (!zeroes.is(Op::SIZED, 2) || !zeroes[0].is_small() || !is_small(zeroes[1], 0)) return Value();
    if (!bytes.is(Op::MEM) && !bytes.is(Op::CALLDATA_BYTES)) return Value();
    const std::optional<u64> n = mem::width_u64(bytes);
    return n && *n > 0 && *n < 32 && zeroes[0].small_val() == 32 - i64(*n) ? bytes : Value();
}

// the two words a mapping's element is hashed from, a key and a slot: the
// slot the one that is a constant, a hash or a sum over one, the last first -
// a variable otherwise; none of these, a word the function is given, whole: a
// library's storage pointer. A variable that is a place each time it is set
// (vars: its values) is one as a hash is: beside a constant - keccak(0 . _8),
// _8 a mapping's in a mapping's element -, the slot in the order of the hash
// it holds. nullopt: not such a hash. (other: where either may be the slot,
// the other reading)
struct Element {
    Value data;          // the hash's parts (it, or its DATA)
    usize key, slot;     // their places in it
    usize keys = 1;      // the parts the key is of
    Value word;          // the key as a word
};
std::optional<Element> element_hash(Value e, const Values* vars = nullptr, bool other = false) {
    if (!e.is(Op::SHA3) || e.size() == 0) return std::nullopt;
    const Value d = e.size() == 1 && e[0].is(Op::DATA) ? e[0] : e;
    auto slot = [&](Value w) {
        if (!is_word(w)) return 0;
        w = word(w);
        if (w.is_int() || w.is(Op::SHA3)) return 2;
        if (w.is(Op::ADD))
            for (Value t : w.args())
                if (t.is(Op::SHA3) || variable(t)) return 2;
        return !variable(w) ? 0 : vars && vars->place(w) ? 2 : 1;
    };
    auto given = [](Value w) { return is_word(w) && (word(w).is_name(NameKind::PARAM) || word(w).is(Op::CALLDATALOAD)); };
    if (d.size() == 3) {
        if (other) return std::nullopt;
        // (a key of two parts)
        for (const bool pointer : {false, true}) {
            auto is_slot = [&](Value w) { return pointer ? given(w) : slot(w) != 0; };
            if (const Value w = word_of(d[0], d[1]); !w.nil() && is_slot(d[2])) return Element{d, 0, 2, 2, w};
            if (const Value w = word_of(d[1], d[2]); !w.nil() && is_slot(d[0])) return Element{d, 1, 0, 2, w};
        }
        return std::nullopt;
    }
    if (d.size() != 2 || word_of(d[0]).nil() || word_of(d[1]).nil()) return std::nullopt;
    int first = slot(d[0]), last = slot(d[1]);
    if (first == 0 && last == 0 && !other) {
        first = given(d[0]);
        last = given(d[1]);
    }
    if (other ? last == 0 || first == 0 : last == 0 && first == 0) return std::nullopt;
    bool key_first = last >= first;
    if (vars && first == 2 && last == 2)
        for (const usize i : {usize(1), usize(0)})
            if (const Value w = word(d[i]); variable(w)) {
                key_first = !vars->slot_first(w).value_or(false);
                break;
            }
    return key_first != other ? Element{d, 0, 1, 1, word_of(d[0])} : Element{d, 1, 0, 1, word_of(d[1])};
}

// the hash with `n` parts of its data from the one at `at` on as `part`
Value with_part(Value hash, usize at, Value part, usize n = 1) {
    const bool data = hash.size() == 1 && hash[0].is(Op::DATA);
    const Value d = data ? hash[0] : hash;
    SmallVec<Value, 3> parts;
    for (usize i = 0; i < d.size(); ++i) {
        if (i == at) parts.push_back(part);
        else if (i < at || i >= at + n) parts.push_back(d[i]);
    }
    return data ? mk(Op::SHA3, mk(Op::DATA, parts.span())) : mk(Op::SHA3, parts.span());
}

// a place with one of the keys it is made of left out: `form` with the hole
// where `key` was; a step (of a variable that walks an array): `key` what it
// adds to the index the variable `from` is
struct Form {
    Value form, key;
    Value from = Value();
    bool other = false;  // read in the other way a hash of it has (element_hash)
};

// the forms of a place, the outermost key's first: a mapping's key, an
// array's index, those of the slot it is hashed from (where either word of a
// hash may be the slot, in both readings: the values of a variable show which)
void forms_of(Value e, Value hole, const Values& vars, std::vector<Form>& out) {
    check_stack();
    auto inside = [&](Value part, auto&& whole) {
        const usize n = out.size();
        forms_of(part, hole, vars, out);
        for (usize i = n; i < out.size(); ++i) out[i].form = whole(out[i].form);
    };
    if (e.is(Op::SHA3)) {
        if (element_hash(e, &vars)) {
            for (const bool other : {false, true})
                if (const auto h = element_hash(e, &vars, other)) {
                    const usize n = out.size();
                    out.push_back(Form{with_part(e, h->key, mk(Op::SIZED, small(32), hole), h->keys), h->word});
                    const Value slot = h->data[h->slot];
                    inside(slot[1], [&](Value x) { return with_part(e, h->slot, mk(Op::SIZED, slot[0], x)); });
                    for (usize i = n; other && i < out.size(); ++i) out[i].other = true;
                }
        } else if (const Value d = e.size() == 1 && e[0].is(Op::DATA) ? e[0] : e; d.size() == 1) {
            const Value part = d[0];
            if (is_word(part)) inside(part[1], [&](Value x) { return with_part(e, 0, mk(Op::SIZED, part[0], x)); });
        } else if (d.size() > 2) {
            // (several words hashed with a constant slot, first or last: each
            // one a key, the others as they are)
            auto constant = [](Value w) { return is_word(w) && w[1].is_int(); };
            const usize last = d.size() - 1, slot = constant(d[last]) ? last : 0;
            bool words = constant(d[slot]);
            for (Value w : d.args()) words = words && !word_of(w).nil();
            for (usize i = 0; words && i <= last; ++i)
                if (i != slot) out.push_back(Form{with_part(e, i, mk(Op::SIZED, small(32), hole)), word_of(d[i])});
        }
        return;
    }
    if (!e.is(Op::ADD)) return;
    // (the data of an array, one hash, plus an index)
    Value base;
    SmallVec<Value, 8> rest;
    for (Value t : e.args()) {
        if (t.is(Op::SHA3)) {
            if (!base.nil()) return;
            base = t;
        } else {
            rest.push_back(t);
        }
    }
    if (base.nil()) return;
    const Value past = alg::add(rest.span());
    if (const Lin l = linear(past); !l.stride.is_zero() && !l.index.nil()) {
        const Value i = l.stride == EvmInt(1) ? hole : mk(Op::MUL, l.stride.value(), hole);
        out.push_back(Form{alg::add({l.c.value(), i, base}), l.index});
    }
    inside(base, [&](Value x) { return alg::add(past, x); });
}

// About how many characters a key prints in - its operations, its words, the
// keys of the places it reads -: what a slot written out repeats.
i64 text_width(Value v) {
    check_stack();
    auto all = [](std::span<const Value> vs, i64 each) {
        i64 n = 0;
        for (Value x : vs) n += each + text_width(x);
        return n;
    };
    if (v.is_small()) {
        i64 n = v.small_val() < 0 ? 2 : 1;
        for (i64 x = v.small_val(); x > 9 || x < -9; x /= 10) ++n;
        return n;
    }
    if (v.is_int()) {
        // (in hexadecimal: 0x, its digits)
        const Word256 w = Word256::from_value(v);
        i64 digits = 1;
        for (int i = 3; i >= 0; --i)
            if (w.limb[usize(i)] != 0) {
                digits = 16 * i + (67 - i64(std::countl_zero(w.limb[usize(i)]))) / 4;
                break;
            }
        return 2 + digits;
    }
    if (v.is_name()) return variable(v) ? 4 : 8;
    if (!(v.is_expr() || v.is_list())) return 6;
    if (v.is_leaf()) return v.op() == Op::CALLER ? 6 : 12;
    switch (v.op()) {
        case Op::SIZED:
        case Op::DATA:
            return text_width(v[v.size() - 1]);
        case Op::MASK_SHL:
            return 9 + text_width(v[v.size() - 1]);
        case Op::MEM:
        case Op::CALLDATALOAD:
            return 5 + text_width(v[0]);
        case Op::RANGE:
            return text_width(v[0]);
        case Op::RETURNDATA_BYTES:
            return 24;
        case Op::STORAGE: {
            // (name[key].field_N)
            i64 n = 10 + (v.size() == 3 && (!is_small(v[0], 256) || !is_small(v[1], 0)) ? 9 : 0);
            for (Value e = v[v.size() - 1];;) {
                e = word(e);
                if (const auto h = element_hash(e)) {
                    n += 2 + text_width(h->word);
                    e = h->data[h->slot];
                    continue;
                }
                if (e.is(Op::ADD, 2) && e[0].is_small()) {
                    n += 9;
                    e = e[1];
                    continue;
                }
                if (e.is_int()) return n;
                return n + text_width(e);
            }
        }
        default:
            return (v.is(Op::ADD) || v.is(Op::MUL) ? 0 : 6) + all(v.args(), 3);
    }
}

// a key that long is a variable of its own where the code had one for the
// slot; one that reads the storage - an access in an access' brackets -, that
// long; one read from the memory, any
constexpr i64 kLongKey = 28, kNestedKey = 20;
bool long_key(Value key) {
    const u32 reads = simplify::summary(key).reads;
    return (reads & simplify::S_MEM) || text_width(key) >= (reads & simplify::S_STORAGE ? kNestedKey : kLongKey);
}

// ---- the trace --------------------------------------------------------------------------

// whether the value of a SETVAR is read as a slot: a place put in another
// variable - that one's reads are the slot's
bool place_set(Value v) { return v.is_name() || v.is(Op::SHA3) || v.is(Op::ADD); }

// The parts of v, each with whether it is read as an access' slot - all of it,
// a term of it, the slot of a hash there - or as anything else; slot: v is one
// itself. (No SETVAR: its name is no part.) Given back: what they are the
// parts of, v or the data of the hash it is.
template <class F>
Value each_part(Value v, bool slot, const Values& vars, F&& f) {
    if (v.is_list()) {
        for (Value c : v.args()) f(c, false);
        return v;
    }
    auto parts = [&](Value of, auto&& is_slot) {
        for (usize i = 0; i < of.size(); ++i) f(of[u32(i)], is_slot(i));
        return of;
    };
    if (!slot) {
        // (a range's first slot and its end; a slot marked among the values)
        if (v.is(Op::SLOTS_TO, 2)) return parts(v, [](usize) { return true; });
        const usize at = v.is(Op::STORAGE, 3) || v.is(Op::STORE, 4)                               ? 2
                         : v.is(Op::STORAGE_RANGE) || v.is(Op::STORE_RANGE) || v.is(Op::LOC, 1) ? 0
                                                                                                  : ~usize(0);
        return parts(v, [&](usize i) { return i == at; });
    }
    if (is_word(v)) return parts(v, [](usize i) { return i == 1; });
    if (v.is(Op::LENGTH, 1) || v.is(Op::LOC, 1)) return parts(v, [](usize) { return true; });
    if (v.is(Op::ADD)) {
        // (a variable beside a hash is an index)
        const bool based = std::ranges::any_of(v.args(), [](Value t) { return t.is(Op::SHA3); });
        return parts(v, [&](usize i) { return v[u32(i)].is(Op::SHA3) || (v[u32(i)].is_name() && !based); });
    }
    if (const auto h = element_hash(v, &vars)) return parts(h->data, [&](usize i) { return i == h->slot; });
    if (v.is(Op::SHA3) && v.size() == 1 && !v[0].is(Op::DATA)) return parts(v, [](usize) { return true; });
    return parts(v, [](usize) { return false; });
}

// the names in e as they are read: `in`, in the slot of an access, or `out`,
// in anything else
class Reads {
public:
    explicit Reads(const Values& vars) : vars_(vars) {}
    // (in, out: called with each name, once at least)
    template <class I, class O>
    void visit(Value v, bool slot, I&& in, O&& out) {
        check_stack();
        if (v.is_name()) {
            slot ? in(v) : out(v);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !(slot ? slots_ : seen_).add(v)) return;
        poll();
        if (v.is(Op::SETVAR, 2)) {
            visit(v[1], place_set(v[1]), in, out);
            return;
        }
        each_part(v, slot, vars_, [&](Value p, bool s) { visit(p, s, in, out); });
    }

private:
    const Values& vars_;
    MemoSet<Value> seen_, slots_;
};

// the variables of the slots of one place, set to slots and to one another
struct Slot {
    std::vector<Value> names;
    bool walks = false;                   // they go from element to element (`t = t + 2`)
    std::vector<Value> sets;              // the values their SETVARs give them, but one another
    std::vector<std::vector<Form>> of;    // the forms of each
    std::vector<usize> shared;            // the forms all of them share: their index
    usize at = 0;                         // the one tried, in `shared`
    bool dropped = false;
    u32 slots = 0, others = 0;            // the lines that read them in slots, elsewhere

    Value form() const { return of[0][shared[at]].form; }
    bool has(Value name) const { return std::find(names.begin(), names.end(), name) != names.end(); }
};

class Carry {
public:
    // together: a variable set to another - `s = _33`, `_12 = s` - carries its
    // key with it, one form for both; else each on its own. whole: those that
    // are an access' slot, nothing added
    Carry(Value trace, const Values& vars, std::span<const Value> names, const MemoSet<Value>& whole, bool together, const Webs& webs)
        : trace_(trace), values_(vars), webs_(webs), whole_(whole), hole_(Value::name(NameKind::TMP, next_name({&trace, 1}))) {
        for (Value n : names) add(n);
        std::vector<usize> group(vars_.size());
        for (usize i = 0; i < group.size(); ++i) group[i] = i;
        for (usize i = 0; together && i < vars_.size(); ++i) {
            const Values::Sets* sets = values_.of(vars_[i]);
            for (usize k = 0; sets && k < sets->values.size(); ++k) {
                const Value v = sets->values[k];
                if (!variable(v) || !values_.of(v) || base_in(*sets, v)) continue;
                const usize j = add(v);
                if (j == group.size()) group.push_back(j);
                const usize a = group[i], b = group[j];
                for (usize& g : group)
                    if (g == a) g = b;
            }
        }
        std::vector<usize> at(vars_.size(), ~usize(0));
        for (usize i = 0; i < vars_.size(); ++i) {
            usize& g = at[group[i]];
            if (g == ~usize(0)) {
                g = slots_.size();
                slots_.emplace_back();
            }
            slots_[g].names.push_back(vars_[i]);
            slot_.push_back(g);
        }
    }
    Value run() {
        for (Slot& s : slots_) {
            for (Value n : s.names) {
                const Values::Sets* sets = values_.of(n);
                if (!sets || sets->other) s.dropped = true;
                for (usize k = 0; !s.dropped && k < sets->values.size(); ++k) {
                    const Value v = sets->values[k];
                    if (!s.has(v) && std::find(s.sets.begin(), s.sets.end(), v) == s.sets.end()) s.sets.push_back(v);
                }
            }
            if (s.dropped || s.sets.empty()) {
                s.dropped = true;
                continue;
            }
            // (a hash set to it and to itself plus a constant, no index: no key)
            if (index_forms(s, true)) {
                share(s);
            } else {
                for (Value v : s.sets) forms_of(v, hole_, values_, s.of.emplace_back());
                share(s);
                if (s.shared.empty() && index_forms(s, false)) share(s);
            }
            // (the longest key first: what the reads would repeat; one read from
            // the memory before any other)
            auto longest = [&](usize i) {
                i64 n = 0;
                for (const std::vector<Form>& o : s.of)
                    n = std::max(n, text_width(o[i].key) + (simplify::summary(o[i].key).reads & simplify::S_MEM ? 1000 : 0));
                return n;
            };
            std::stable_sort(s.shared.begin(), s.shared.end(), [&](usize a, usize b) { return longest(a) > longest(b); });
            s.dropped = s.shared.empty();
        }
        drop_others();
        // (a form a line changes between a SETVAR and a read: the next)
        for (;;) {
            if (!any()) return trace_;
            failed_.assign(slots_.size(), false);
            State env(vars_.size(), false);
            lost_ = false;
            walk(trace_, env);
            bool again = false;
            for (usize i = 0; i < slots_.size(); ++i) {
                if (slots_[i].dropped || !failed_[i]) continue;
                again = true;
                if (++slots_[i].at == slots_[i].shared.size()) slots_[i].dropped = true;
            }
            if (!again && !cycle()) break;
        }
        return rewrite(trace_, false);
    }
    // whether the trace run() gave has slots marked among its values
    bool marks() const noexcept { return marks_; }

private:
    // the variables whose form is no longer the value they took, by a line since
    using State = std::vector<bool>;

    // whether one of the values is v, a hash, plus something: the data's slot
    // the others are counted from (`_2 = _3` on a path, `_2 = _3 + n` on
    // another), no companion of theirs
    bool base_in(const Values::Sets& sets, Value v) const {
        return values_.based(v) && std::any_of(sets.values.begin(), sets.values.end(), [&](Value x) {
                   return x.is(Op::ADD) && std::find(x.args().begin(), x.args().end(), v) != x.args().end();
               });
    }
    // the index of a variable in vars_, put there
    usize add(Value name) {
        bool ins = false;
        u32& i = index_.slot(name, &ins);
        if (ins) {
            i = u32(vars_.size());
            vars_.push_back(name);
        }
        return i;
    }

    bool any() const {
        return std::any_of(slots_.begin(), slots_.end(), [](const Slot& s) { return !s.dropped; });
    }
    Slot* slot(Value name) {
        const u32* i = index_.find(name);
        return i ? &slots_[slot_[*i]] : nullptr;
    }
    // the forms every value of the variable has: those of each value are left
    // these, in one order
    void share(Slot& s) const {
        s.shared.clear();
        if (s.of.empty()) return;
        std::vector<std::vector<Form>> of(s.of.size());
        for (const Form& f : s.of[0]) {
            if (!readable(f.form, s)) continue;
            std::vector<Form> each;
            for (const std::vector<Form>& o : s.of) {
                const auto it = std::find_if(o.begin(), o.end(), [&](const Form& x) { return x.form == f.form; });
                if (it == o.end()) break;
                each.push_back(*it);
            }
            if (each.size() != s.of.size()) continue;
            s.shared.push_back(of[0].size());
            for (usize i = 0; i < of.size(); ++i) of[i].push_back(each[i]);
        }
        s.of = std::move(of);
        // (the other reading of a hash only where a value of the variable has
        // it as its own, or no form of the values' own is shared)
        auto own = [&](usize i) { return std::ranges::any_of(s.of, [&](const std::vector<Form>& o) { return !o[i].other; }); };
        if (std::ranges::any_of(s.shared, own)) std::erase_if(s.shared, [&](usize i) { return !own(i); });
    }
    // what a form reads may be read again at another line: no gas, no
    // memory where the trace asks the memory's size
    bool readable(Value form, const Slot& s) const {
        const simplify::EffectSummary& r = simplify::summary(form);
        if (r.control || (r.reads & (simplify::S_GAS | simplify::S_MSIZE)) || (r.reads_any & simplify::S_VARS)) return false;
        if ((r.reads & simplify::S_MEM) && trace_.has_flags(F_MSIZE)) return false;
        if (!r.var_reads.nil())
            for (Value n : r.var_reads.args())
                if (s.has(n)) return false;
        return true;
    }

    // the data's slot a number is, or lies a little past: keccak(n), a hash the
    // compiler made, and the rest
    static std::optional<std::pair<Value, EvmInt>> data_slot(const EvmInt& c) {
        const HashHits h = hash_constant(Word256::from_int(c));
        if (!h.key_first || h.key_first->key) return std::nullopt;
        return std::make_pair(mk(Op::SHA3, mk(Op::SIZED, small(32), small(i64(h.key_first->n)))), EvmInt(i64(h.key_first->delta)));
    }

    // A variable that is a slot of one array's data each time it is set is the
    // index of its element: T = keccak(2) + c + 3 * hole, 3 the greatest
    // divisor of its indexes' coefficients and of its steps. One that walks
    // the array (walking): set to a slot of it, `t = keccak(2) + 3 * k`, `t =
    // 159`, then to itself (or to another of its variables) plus what it
    // steps by, `t = t + 3`, `t = t + n`.
    // One that doesn't: the array's first slot on a path, one at an index on
    // another - `t = keccak(2)`, `t = keccak(2) + n`. false: another kind of
    // variable (walking: no step; else no index, no two such slots); s.of is
    // left empty where its values share no such T.
    bool index_forms(Slot& s, bool walking) {
        const EvmInt one(1);
        EvmInt g(0);
        auto divide = [&](EvmInt x) {
            if (x.sign() < 0) x = -x;
            while (!x.is_zero()) {
                const EvmInt m = pymod(g, x);
                g = x;
                x = m;
            }
        };
        struct Start {
            Value base, index;  // NIL: none
            EvmInt stride, c;
            Value from;  // a step: the variable it steps from
        };
        std::vector<Start> starts;
        std::optional<EvmInt> first;  // (the first start's constant)
        bool walks = false, indexed = false;
        // (a number is a slot, where the walk starts, of a variable that is one
        // itself: `t = 159`, stor[t]; not the index beside a constant slot,
        // `t = 1`, stor[t + 51])
        const bool slot = std::any_of(s.names.begin(), s.names.end(), [&](Value n) { return whole_.contains(n); });
        for (Value v : s.sets) {
            Value base, self;
            bool two = false;
            SmallVec<Value, 8> rest;
            auto term = [&](Value t) {
                if (s.has(t)) {
                    two = two || !self.nil();
                    self = t;
                } else if (values_.based(t)) {
                    two = two || !base.nil();
                    base = t;
                } else {
                    rest.push_back(t);
                }
            };
            if (v.is(Op::ADD))
                for (Value t : v.args()) term(t);
            else
                term(v);
            Lin l = linear(rest.size() > 0 ? alg::add(rest.span()) : small(0));
            if (self.nil() && base.nil())
                if (const auto h = data_slot(l.c)) {
                    base = h->first;
                    l.c = h->second;
                }
            // (no slot of data: a number plus an index, two hashes; itself
            // plus a hash)
            if (two || (!self.nil() && (!base.nil() || rest.empty())) ||
                (self.nil() && base.nil() && (!walking || !l.index.nil() || !slot)))
                return false;
            if (!l.index.nil()) {
                indexed = true;
                divide(l.stride);
            }
            if (!self.nil()) {
                walks = true;
                divide(l.c);
            } else if (!walking) {
                if (first) divide(l.c - *first);
                else first = l.c;
            }
            starts.push_back(Start{base, l.index, l.stride, l.c, self});
        }
        // (slots a constant apart, no index in any: a member of a struct on a
        // path, another on the next - no element of it says that)
        if (walks != walking || (!walking && !indexed) || g.is_zero()) return false;
        // T, from the first start; the same for each
        s.walks = walking;
        s.of.clear();
        Value form;
        std::vector<std::vector<Form>> of;
        for (const Start& a : starts) {
            auto index = [&](const EvmInt& c) {
                const Value k = floordiv(c, g).value();
                return a.index.nil() ? k : alg::add(alg::mul(floordiv(a.stride, g).value(), a.index), k);
            };
            if (!a.from.nil()) {
                of.push_back({Form{Value(), index(a.c), a.from}});
                continue;
            }
            // (a number: the slot the walk starts at, its element 0)
            const EvmInt off = a.base.nil() ? a.c : pymod(a.c, g);
            const Value at = g == one ? hole_ : mk(Op::MUL, g.value(), hole_);
            const Value t = a.base.nil() ? alg::add(off.value(), at) : alg::add({off.value(), at, a.base});
            if (!form.nil() && form != t) return true;
            form = t;
            of.push_back({Form{t, a.base.nil() ? small(0) : index(a.c), Value()}});
        }
        if (form.nil()) return true;
        for (std::vector<Form>& o : of) o[0].form = form;
        s.of = std::move(of);
        return true;
    }

    // whether a place is an element of a mapping, or a member of one: a line
    // that takes its slot for something else - the scratch word of a hash to
    // come, `mem[32] = _4 + 3` - can name it, `mem[32] = stor5[_4].field_768.slot`
    bool element(const Slot& s) const {
        Value f = s.form();
        if (f.is(Op::ADD, 2) && f[0].is_int()) f = f[1];
        return !s.walks && element_hash(f, &values_);
    }
    // A variable stays where the lines that read it elsewhere are too many for
    // its slots, by what each of them is written with then: the place's name,
    // an element's. Another place - an array's data at an index - is a hash
    // there: as many such lines as slots, or a hash too long for them (a
    // constant's 64 digits in it, in the bounds of a loop), and it stays. One
    // that walks an array has such a read by nature, the loop's end: as many
    // are fine, and a longer one.
    void drop_others() {
        constexpr i64 kNamed = 72, kWorth = 12, kWalk = 36;  // the characters a slot named is worth
        count(trace_);
        for (Slot& s : slots_) {
            if (s.dropped) continue;
            if (element(s)) {
                const i64 each = text_width(mk(Op::STORAGE, small(256), small(0), s.form())) + 5;
                s.dropped = s.slots == 0 || i64(s.others) * each > kNamed * i64(s.slots);
                continue;
            }
            const bool most = s.walks ? s.others > s.slots : s.others >= s.slots;
            s.dropped = most || i64(s.others) * text_width(s.form()) > (s.walks ? kWalk : kWorth) * i64(s.slots);
        }
    }
    // the lines that read each variable in slots, and in anything else
    void count(Value t) {
        check_stack();
        if (!t.is_list()) return;
        for (Value l : t.args()) {
            poll();
            if (l.is(Op::ASM)) continue;
            Reads reads(values_);
            MemoSet<Value> in, out;
            auto visit = [&](Value v) {
                reads.visit(v, false, [&](Value n) { in.add(n); }, [&](Value n) { out.add(n); });
            };
            bool nested = false;
            if (l.is_expr())
                for (Value a : l.args()) nested = nested || a.is_list();
            if (nested) {
                for (Value a : l.args())
                    if (a.is_list() && (a.is_trace() || l.is(Op::WHILE))) count(a);
                    else visit(a);
            } else {
                visit(l);
            }
            // (a line once for the variables of one place)
            for (const bool slots : {true, false}) {
                std::vector<Slot*> read;
                (slots ? in : out).each([&](Value n) {
                    if (Slot* s = slot(n); s && std::find(read.begin(), read.end(), s) == read.end()) read.push_back(s);
                });
                for (Slot* s : read) ++(slots ? s->slots : s->others);
            }
        }
    }

    // ---- the walk: where a form is no more the value its variable took

    void read(Value e, const State& env) {
        if (!e.has_flags(F_VAR)) return;
        const simplify::EffectSummary& r = simplify::summary(e);
        const bool all = r.reads_any & simplify::S_VARS;
        for (usize i = 0; i < vars_.size(); ++i) {
            const usize g = slot_[i];
            if (slots_[g].dropped || failed_[g] || (!env[i] && !lost_)) continue;
            bool in = all;
            if (!in && !r.var_reads.nil())
                for (Value n : r.var_reads.args()) in = in || n == vars_[i];
            if (in) failed_[g] = true;
        }
    }
    // whether a line may change what a form reads: a variable of it - under
    // the name another web of it has too, which is one name once they return
    bool changed(const LineWrites& w, Value form) const {
        if (w.changes(Value(), form)) return true;
        const simplify::EffectSummary& r = simplify::summary(form);
        if (!r.var_reads.nil())
            for (Value n : r.var_reads.args())
                for (Value o : webs_.others(n))
                    if (w.changes(o, small(0))) return true;
        return false;
    }
    void kill(State& env, Value line) {
        const LineWrites w(line);
        if (!w.any()) return;
        for (usize g = 0; g < slots_.size(); ++g) {
            if (slots_[g].dropped || !changed(w, slots_[g].form())) continue;
            for (usize i = 0; i < vars_.size(); ++i)
                if (slot_[i] == g) env[i] = true;
        }
    }
    // the variables a list of SETVARs sets: theirs again - but where another
    // of the list changes what the form reads (both orders: at once, in turn)
    void set(State& env, Value sets) {
        kill(env, sets);
        const LineWrites w(sets);
        for (Value l : sets.args())
            if (l.is(Op::SETVAR, 2))
                if (const u32* i = index_.find(l[0]); i && !slots_[slot_[*i]].dropped)
                    env[*i] = changed(w, slots_[slot_[*i]].form());
    }
    void walk(Value t, State& env) {
        if (!t.is_trace()) return;
        check_stack();
        for (Value l : t.args()) {
            poll();
            line(l, env);
        }
    }
    static void meet(State& a, const State& b) {
        for (usize i = 0; i < a.size(); ++i) a[i] = a[i] || b[i];
    }
    void line(Value l, State& env) {
        if (!l.is_expr() || l.is(Op::ASM)) return;
        if ((l.is(Op::IF) || l.is(Op::MERGED_IF)) && l.size() >= 2) {
            read(l[0], env);
            State a = env, b = env;
            walk(l[1], a);
            if (l.size() > 2) walk(l[2], b);
            const bool ae = simplify::ends(l[1]), be = l.size() > 2 && simplify::ends(l[2]);
            if (ae) {
                env = std::move(b);
            } else {
                if (!be) meet(a, b);
                env = std::move(a);
            }
            return;
        }
        if (l.is(Op::WHILE, 4)) {
            read(l[3], env);
            if (l[3].is_list()) set(env, l[3]);
            // (what any iteration changes, at each one's start and past the
            // loop; a variable set in an iteration is its form till a line
            // changes it)
            kill(env, l);
            read(l[0], env);
            State in = env;
            walk(l[1], in);
            return;
        }
        if (l.is(Op::SETVAR, 2)) {
            read(l[1], env);
            kill(env, l);
            if (const u32* i = index_.find(l[0]); i && !slots_[slot_[*i]].dropped) env[*i] = false;
            return;
        }
        bool nested = l.is(Op::LABEL);
        for (Value a : l.args()) nested = nested || (a.is_trace() && !l.is(Op::CONTINUE));
        if (nested) {
            // (a raw trace's label: the lines after it run again)
            lost_ = true;
            read(l, env);
            return;
        }
        // (a continue's setvars at once: every value, then the variables)
        read(l, env);
        kill(env, l);
    }

    // ---- the trace rewritten

    // two places' variables each in the other's form: one of them stays
    bool cycle() {
        for (Slot& s : slots_) {
            if (s.dropped) continue;
            std::vector<const Slot*> path{&s};
            if (reaches(s.form(), path)) {
                s.dropped = true;
                return true;
            }
        }
        return false;
    }
    bool reaches(Value form, std::vector<const Slot*>& path) {
        check_stack();
        const simplify::EffectSummary& r = simplify::summary(form);
        if (r.var_reads.nil()) return false;
        for (Value n : r.var_reads.args()) {
            const Slot* s = slot(n);
            if (!s || s->dropped) continue;
            if (std::find(path.begin(), path.end(), s) != path.end()) return true;
            path.push_back(s);
            if (reaches(s->form(), path)) return true;
            path.pop_back();
        }
        return false;
    }
    Value filled(Value form, Value name) {
        check_stack();
        if (form == hole_) return name;
        if (form.is_name() || !(form.is_expr() || form.is_list()) || !form.has_flags(F_VAR)) return form;
        SmallVec<Value, 8> args;
        for (Value a : form.args()) args.push_back(filled(a, name));
        return form.is(Op::ADD) ? alg::add(args.span()) : mk_like(form, args.span());
    }
    // v with the variables read as what they are now. in_slot: v is an access'
    // slot, or a part of one; among the values, an element's slot is marked as
    // one, LOC(slot): the analysis names the place it is
    Value rewrite(Value v, bool in_slot) {
        check_stack();
        auto mark = [&](Value at) {
            marks_ = true;
            return mk(Op::LOC, at);
        };
        if (v.is_name()) {
            Slot* s = slot(v);
            if (!s || s->dropped) return v;
            Value r;
            if (const Value* m = read_as_.find(v)) {
                r = *m;
            } else {
                r = filled(rewrite(s->form(), true), v);
                read_as_.put(v, r);
            }
            return in_slot || !element(*s) ? r : mark(r);
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return v;
        Memo<Value, Value>& memo = in_slot ? slot_memo_ : memo_;
        if (const Value* m = memo.find(v)) return *m;
        poll();
        Value r = v;
        if (v.is(Op::SETVAR, 2)) {
            Value x = v[1];
            if (Slot* s = slot(v[0]); s && !s->dropped) {
                // (another of its variables: its key as it is; an index plus
                // what it steps by)
                if (!s->has(x)) {
                    const usize k = usize(std::find(s->sets.begin(), s->sets.end(), x) - s->sets.begin());
                    const Form& f = s->of[k][s->shared[s->at]];
                    x = f.from.nil() ? rewrite(f.key, false) : alg::add(rewrite(f.key, false), f.from);
                }
            } else {
                x = rewrite(x, place_set(x));
            }
            r = mk(Op::SETVAR, v[0], x);
        } else if (const auto h = in_slot ? std::optional<Element>() : element_hash(v, &values_);
                   h && rewrite(h->data[h->slot], true) != h->data[h->slot]) {
            // (an element of such a place)
            r = mark(rewrite(v, true));
        } else {
            SmallVec<Value, 8> args;
            bool changed = false;
            const Value of = each_part(v, in_slot, values_, [&](Value p, bool s) {
                const Value n = rewrite(p, s);
                changed |= n != p;
                args.push_back(n);
            });
            if (changed) {
                r = of.is(Op::ADD) ? alg::add(args.span()) : mk_like(of, args.span());
                if (of != v) r = mk(Op::SHA3, r);
                // (a member of such a place)
                if (!in_slot && of.is(Op::ADD) && r.is(Op::ADD, 2) && r[0].is_int() && r[1].is(Op::LOC, 1)) r = mark(alg::add(r[0], r[1][0]));
            }
        }
        if (r != v && v.is_expr() && info(v.op()).sort == Sort::Line) cx().pcs.inherit(r, v);
        memo.put(v, r);
        return r;
    }

    Value trace_;
    const Values& values_;
    const Webs& webs_;
    const MemoSet<Value>& whole_;
    Value hole_;
    std::vector<Value> vars_;    // the variables of slots
    std::vector<usize> slot_;    // ... the place each is of, in slots_
    std::vector<Slot> slots_;
    Memo<Value, u32> index_;     // a variable -> its index in vars_
    std::vector<bool> failed_;
    bool lost_ = false, marks_ = false;
    Memo<Value, Value> memo_, slot_memo_, read_as_;
};

// each name in v read, once
template <class F>
void each_name(Value v, MemoSet<Value>& seen, F&& f) {
    check_stack();
    if (v.is_name()) {
        if (seen.add(v)) f(v);
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
    if (v.is(Op::SETVAR, 2)) {
        each_name(v[1], seen, f);
        return;
    }
    for (Value c : v.children()) each_name(c, seen, f);
}

// the variables the slots of a trace's accesses are left with, tagged: what
// no place stands for
void raw_names(Value slot, const Held& held, const Values& vars, MemoSet<Value>& seen, std::vector<Value>& out) {
    check_stack();
    Value e = word(slot);
    if (e.is_name()) {
        if (!seen.add(e)) return;
        if (const Value v = held.value(e); !v.nil()) raw_names(v, held, vars, seen, out);
        else if (variable(e)) out.push_back(e);
        return;
    }
    if (!e.is_expr() || !e.has_flags(F_VAR) || !seen.add(e)) return;
    if (e.is(Op::LENGTH, 1) || e.is(Op::LOC, 1)) {
        raw_names(e[0], held, vars, seen, out);
    } else if (e.is(Op::ADD)) {
        const bool based = std::any_of(e.args().begin(), e.args().end(), [&](Value t) { return t.is(Op::SHA3) || held.hashed(t); });
        for (Value t : e.args())
            if (t.is(Op::SHA3) || (t.is_name() && (!based || held.hashed(t)))) raw_names(t, held, vars, seen, out);
    } else if (const auto h = element_hash(e, &vars)) {
        raw_names(h->data[h->slot], held, vars, seen, out);
    } else if (e.is(Op::SHA3) && e.size() == 1 && !e[0].is(Op::DATA)) {
        raw_names(e[0], held, vars, seen, out);
    }
}

// the slots of the ranges the lines write, both ends of those that have two
void range_slots(Value v, MemoSet<Value>& seen, std::vector<Value>& out) {
    check_stack();
    if (!(v.is_list() || (v.is_expr() && info(v.op()).sort == Sort::Line)) || !v.has_flags(F_WRITES) || !seen.add(v)) return;
    if (v.is(Op::STORE_RANGE, 3)) {
        out.push_back(v[0]);
        if (v[1].is(Op::SLOTS_TO, 2)) out.push_back(v[1][1]);
        return;
    }
    for (Value c : v.args()) range_slots(c, seen, out);
}

// whether a slot is hashed with bytes of the memory that are no word: a key
// of so many bytes, the hash of some as a key
bool memory_bytes(Value e) {
    check_stack();
    if (e.is(Op::ADD)) return std::any_of(e.args().begin(), e.args().end(), memory_bytes);
    if (!e.is(Op::SHA3) || !(simplify::summary(e).reads & simplify::S_MEM)) return false;
    if (const auto h = element_hash(e)) return memory_bytes(h->word) || memory_bytes(word(h->data[h->slot]));
    const Value d = e.size() == 1 && e[0].is(Op::DATA) ? e[0] : e;
    return d.size() != 1 || !is_word(d[0]) || memory_bytes(word(d[0]));
}

}  // namespace

MemoSet<Value> memory_slots(Value trace) {
    MemoSet<Value> res;
    if (!trace.is_trace() || !trace.has_flags(F_VAR)) return res;
    Memo<Value, u32> lines;  // such a variable -> the lines that read it
    usize any = 0;
    auto each = [&](auto&& self, Value t, auto&& f) -> void {
        check_stack();
        for (Value l : t.args()) {
            poll();
            f(l);
            if (l.is_expr() && !l.is(Op::ASM))
                for (Value a : l.args())
                    if (a.is_trace()) self(self, a, f);
        }
    };
    each(each, trace, [&](Value l) {
        if (!l.is(Op::SETVAR, 2) || !variable(l[0]) || !memory_bytes(l[1])) return;
        lines.slot(l[0]);
        ++any;
    });
    if (any == 0) return res;
    each(each, trace, [&](Value l) {
        if (!l.is_expr() || l.is(Op::ASM)) return;
        MemoSet<Value> seen;
        auto read = [&](Value n) {
            if (u32* k = lines.find(n); k && ++*k == 2) res.add(n);
        };
        for (usize i = l.is(Op::SETVAR, 2) ? 1 : 0; i < l.size(); ++i)
            if (!l[u32(i)].is_trace()) each_name(l[u32(i)], seen, read);
    });
    return res;
}

Value carry_keys(Value given, bool* marks) {
    constexpr int kRounds = 4;
    if (!given.is_trace() || !given.has_flags(F_STORAGE | F_WRITES) || !given.has_flags(F_VAR)) return given;
    // (the loops' variables each by a name of its own)
    Webs webs(given);
    Value trace = webs.trace();
    for (int i = 0; i < kRounds; ++i) {
        if (!trace.has_flags(F_VAR)) break;
        Held held({&trace, 1});
        Accesses own;
        const Value tagged = held.tagged(trace);
        const Values vars(trace, held);
        own.find(tagged);
        std::vector<Value> names, ranges;
        MemoSet<Value> seen, lines, whole;
        auto slot = [&](Value e) {
            raw_names(e, held, vars, seen, names);
            if (const Value w = word(e); w.is_name()) whole.add(w);
        };
        for (usize k = 0; k < own.size(); ++k) slot(own[k].idx);
        range_slots(tagged, lines, ranges);
        for (Value r : ranges) slot(r);
        // (a place of a long key: written out at each access, where the
        // variable takes it once)
        for (u32 k = 0; k < held.count(); ++k) {
            const Value tag = held.tag(k), var = held.variable(tag);
            if (seen.contains(var)) continue;
            std::vector<Form> forms;
            forms_of(held.untagged(held.value(tag)), var, vars, forms);
            if (std::any_of(forms.begin(), forms.end(), [](const Form& f) { return !f.other && long_key(f.key); })) {
                seen.add(var);
                names.push_back(var);
            }
        }
        if (names.empty()) break;
        Value n = trace;
        for (const bool together : {true, false}) {
            Carry carry(trace, vars, names, whole, together, webs);
            n = carry.run();
            if (marks && carry.marks()) *marks = true;
            if (n != trace) break;
        }
        if (n == trace) break;
        trace = n;
    }
    // (nothing carried: the trace as it was)
    return trace == webs.trace() ? given : webs.restored(trace);
}

}  // namespace pan::storage::detail
