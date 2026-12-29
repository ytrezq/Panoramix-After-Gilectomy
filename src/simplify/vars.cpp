// cleanup_vars (python simplify.cleanup_vars / replace_var, asm
// simplify_vars.s), as two walks of the structured trace instead of a
// rewrite of the rest of the trace per variable:
//
//  1. forward, with an environment: what each variable is known to hold at
//     this point (its value, an expression to evaluate here instead) - a
//     SETVAR's value (not past MAX_EXP_SIZE, not reading the variable
//     itself), dropped where a line may change what the value reads or sets
//     the variable again (effects.hpp); the expressions read with the
//     variables known replaced (python replace_var). An IF: each branch from
//     the environment before it, after it what the branches that go on
//     agree on; a WHILE: inside it and after it, what the loop changes
//     nowhere; a LABEL (raw traces): from it on, what the lines after it
//     (run again by a GOTO) change nowhere.
//  2. backward, the variables live (read later on some path): a SETVAR of a
//     variable no one reads after it dropped (python: kept only while the
//     rest of the trace mentions it). Loops: at a CONTINUE / GOTO, every
//     variable the loop reads anywhere is live - at a WHILE's, the least set
//     holding what follows it, what its condition reads and what the body
//     reads before it sets it with that set at its CONTINUEs (the body
//     walked from below until it holds; a few walks at most). The reads are counted
//     exactly: where a summary's list of variables was capped, its parts'.
//
// Sound by construction: a value replaces a variable only where the SETVAR
// is the one that set it on every path, and nothing between changed what the
// value reads.
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"
#include "simplify/live.hpp"
#include "simplify/simplify.hpp"

#include <algorithm>
#include <bit>
#include <functional>
#include <map>
#include <memory_resource>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/factor.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "loops/internal.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"

namespace pan::simplify {

namespace {

bool is_var(Value v) {
    if (!v.is_name()) return false;
    switch (v.name_kind()) {
        case NameKind::TMP:
        case NameKind::LOOP:
        case NameKind::MSIZE_VAR:
        case NameKind::PRECOMPILE:
        case NameKind::SAFEMATH_PARAM: return true;
        default: return false;
    }
}

// ---- the environment ------------------------------------------------------------------

struct Entry {
    Value name, value;
    u32 reads;           // summary(value).reads (and deps'): a quick test before affects()
    bool named = false;  // the variable keeps its name (named_value): its value isn't put in its place
    // the values the words at constant places the value reads were written
    // with where it was set (NIL: none - written_deps): the entry holds
    // while nothing changes what they read either
    Value deps = Value();
    // (r6 40, naming: a word of memory a variable of the trace holds - put
    // only where a write's whole value is that word read again: held)
    bool whole = false;
    // (r6 43, naming: such a word read inside a memory place or hashed - its
    // reads written as the variable where it holds: Forward::name_buffer_words)
    bool word = false;
    // (r6 47: the variable stands in the bytes the printer decodes, its
    // value elsewhere - Forward::data_word)
    bool data = false;
    // (r12: a whole entry's word with the names of sums as their values - what
    // a read of it is compared with, Env::see_)
    Value seen = {};
    // (r12) a word of a buffer, or a hash, that the code reads again and again:
    // the variable's from the first line on that only the floors tell from it
    // (Forward::read_again)
    bool kept = false;
    // (r12: the value as its line has it, where that is a place from another
    // variable - `_130 = _125 + 100`, the value `mem[64] + 100` while _125
    // still reads as the word it was set to -: the variable's value once a
    // write may have changed the word; NIL: none - Env::from)
    Value from = Value();
    // (r12: a whole entry's bytes of memory end at this constant past this
    // place - NIL: none -: Env::slice_of)
    Value end = Value();
    i64 end_at = 0;
    bool slices = false;
};

// (r12) a place as what it is without its constant (NIL: a constant alone)
// and the constant
std::pair<Value, i64> without_constant(Value v) {
    if (v.is_small()) return {Value(), v.small_val()};
    if (v.is(Op::ADD) && v.size() > 1 && v[0].is_small()) return {alg::sub(v, v[0]), v[0].small_val()};
    return {v, 0};
}

Value put_back(Value v, const std::unordered_map<u64, Value>& back, Memo<Value, Value>& memo);

class Env {
public:
    explicit Env(std::pmr::memory_resource* r) : e_(r) {}
    Env(const Env& o)
        : e_(o.e_, o.e_.get_allocator()), any_named_(o.any_named_), any_word_(o.any_word_), any_end_(o.any_end_), see_(o.see_) {}
    Env& operator=(const Env& o) {
        e_.assign(o.e_.begin(), o.e_.end());
        any_named_ = o.any_named_;
        any_word_ = o.any_word_;
        see_ = o.see_;
        any_end_ = o.any_end_;
        return *this;
    }

    // (r12, naming) how a place is compared: the names of sums as their values
    // (Forward::see_through). The sum named in one line and written out in
    // another is one place - `_47 = mem[_20 + 384]`, _20 = _14 + _46, and the
    // word read again at `_14 + _46 + 384`, which took a name of its own.
    // (outlives the environment and its copies)
    void compare_as(const std::function<Value(Value)>* see) { see_ = see; }

    // the value that stands for the variable (none for a named one)
    const Value* find(Value name) const {
        auto it = lower(name);
        return it != e_.end() && it->name == name && !it->named ? &it->value : nullptr;
    }
    // the value a named variable holds (none: not one)
    const Value* named_of(Value name) const {
        auto it = lower(name);
        return it != e_.end() && it->name == name && it->named && !it->whole ? &it->value : nullptr;
    }
    // the deps of the value that stands for the variable (NIL: none)
    Value deps_of(Value name) const {
        auto it = lower(name);
        return it != e_.end() && it->name == name && !it->named ? it->deps : Value();
    }
    // (whole: an entry only `held` reads - r6 40; word: one whose reads
    // are written as its name - r6 43)
    void set(Value name, Value value, bool named = false, Value deps = Value(), bool whole = false, bool word = false) {
        auto it = lower(name);
        const u32 reads = summary(value).reads | (deps.nil() ? 0u : summary(deps).reads);
        const Entry x{name, value, reads, named || whole, deps, whole, whole && word, false, whole ? as_seen(value) : Value()};
        if (it != e_.end() && it->name == name)
            *it = x;
        else
            e_.insert(it, x);
        any_named_ = any_named_ || (named && !whole);
        any_word_ = any_word_ || (whole && word);
    }
    // (r12: Entry::kept)
    void keep(Value name) {
        auto it = lower(name);
        if (it != e_.end() && it->name == name) it->kept = true;
    }
    // (r12) name's entry, a whole one, holds the bytes of memory its value
    // reads - a word, or fewer: the low bytes of name (Forward::low_slice)
    void ends_at(Value name) {
        auto it = lower(name);
        if (it == e_.end() || it->name != name || !it->whole) return;
        set_end(*it);
        any_end_ = true;
    }
    // (r12) the variable that holds the n bytes of memory at place, and
    // how many bytes of it are below them (NIL: none)
    std::pair<Value, i64> slice_of(Value place, i64 n) const {
        const auto [base, at] = without_constant(place);
        for (const Entry& x : e_) {
            if (!x.slices || x.end != base) continue;
            const i64 below = x.end_at - at - n;
            if (below >= 0 && below + n <= x.value[0][1].small_val()) return {x.name, below};
        }
        return {Value(), 0};
    }
    bool any_end() const { return any_end_; }
    // the named variables known here (their values)
    template <class F>
    void each_named(F&& f) const {
        if (!any_named_) return;
        for (const Entry& x : e_)
            if (x.named && !x.whole) f(x.name, x.value);
    }
    // the variable of a whole entry that holds the word read `value` here
    // (NIL: none), its place as its line has it or not (Entry::from)
    Value held(Value value) const {
        const Value seen = as_seen(value);
        for (const Entry& x : e_)
            if (x.whole && (x.seen == seen || x.from == value)) return x.name;
        return Value();
    }
    // (r12) another variable than `name` set to value, which still has it here
    // (NIL: none)
    Value holder(Value value, Value name) const {
        for (const Entry& x : e_)
            if (!x.whole && x.value == value && x.name != name) return x.name;
        return Value();
    }
    // (r6 43) the variable of a word entry that holds the word read `value`
    // here (NIL: none); a whole entry's reads written as its name from here
    // on (word_of)
    Value word_of(Value value) const {
        if (!any_word_) return Value();
        value = as_seen(value);
        for (const Entry& x : e_)
            if (x.word && x.seen == value) return x.name;
        return Value();
    }
    void activate(Value name) {
        auto it = lower(name);
        if (it != e_.end() && it->name == name && it->whole) {
            it->word = true;
            any_word_ = true;
        }
    }
    bool any_word() const { return any_word_; }
    // (r6 47) the entry of name stands as its variable in the bytes the
    // printer decodes (data); whether it does
    void mark_data(Value name) {
        auto it = lower(name);
        if (it != e_.end() && it->name == name) it->data = true;
    }
    bool data(Value name) const {
        auto it = lower(name);
        return it != e_.end() && it->name == name && it->data;
    }
    void erase(Value name) {
        auto it = lower(name);
        if (it != e_.end() && it->name == name) e_.erase(it);
    }
    // (r12) name was set to `v` as its line has it (Entry::from)
    void from(Value name, Value v) {
        auto it = lower(name);
        if (it != e_.end() && it->name == name && it->value != v) it->from = v;
    }
    // the entries a line (its summary) may make wrong: the variables it sets,
    // the values whose reads it may change (the memory decided with the
    // floors that hold where the line's writes are: simplify/floor.hpp)
    // (seen, see: the line again with the names of sums as their values,
    // and the entries' values so - see_through: an entry the line doesn't
    // change read either way stays)
    // (r12) (tested: the floors with the conditions of the path, asked for
    // where the line writes memory an entry's value may read by the floors
    // alone; named: the floors of the lines as they are named, for the line
    // so - Forward::Path -, asked for where those above don't say)
    void kill(const EffectSummary& s, const alg::Facts* floors = nullptr, const EffectSummary* seen = nullptr,
              const std::function<Value(Value)>* see = nullptr, const std::function<const alg::Facts*()>* tested = nullptr,
              const std::function<const alg::Facts*()>* named = nullptr) {
        if (!s.writes || e_.empty()) return;
        const auto alters = [&](const EffectSummary& v) {
            if (!changes(s, v, floors)) return false;
            const alg::Facts* n = named ? (*named)() : nullptr;
            return !n || changes(s, v, n);
        };
        const auto wrong = [&](const Entry& x) {
            // (r12: past a loop that sets dozens of names, the lines read the
            // variables as the code did - what they were set to, written out in
            // each line of such a stretch of code, are its long lines)
            if (s.writes & S_VARS) {
                if ((s.writes_any & S_VARS) || (!s.var_writes.nil() && s.var_writes.size() > kMaxPlaces)) return true;
                if (!s.var_writes.nil())
                    for (Value w : s.var_writes.args())
                        if (w == x.name) return true;
            }
            if (!(s.writes & x.reads)) return false;
            // (r6 39) the values written into the scratch words the value
            // reads (deps): a line that changes them makes the entry wrong
            if (!x.deps.nil() && alters(summary(x.deps))) return true;
            // (r6 44) a value read from a mapping's (an array's) slot stays
            // its variable's past a store into another mapping's slot - the
            // two told apart by their hashes' bytes alone (hashed_apart):
            // the variable names the value as read before the stores, as
            // the texts had it (c00799's `_59 = stor10[_param1][_param2]
            // .length`, c00678's buffer base past agentParams[serviceId]'s
            // array), not the read written out in each line past them (the
            // long lines of a storage range's slot read four times); the
            // memory pass and the conditions know the slot unchanged
            // (r12: as past a write that only the floors tell from what the value
            // reads, where the code reads it again: read_again)
            if (!alters(summary(x.value))) return stores_hashed_apart(s, summary(x.value)) || (x.kept && changes(s, summary(x.value)));
            const EffectSummary& v = summary(seen && see ? (*see)(x.value) : x.value);
            if (seen && !changes(*seen, v, floors)) return false;
            if (!tested || !(s.writes & x.reads & S_MEM)) return true;
            const alg::Facts* f = (*tested)();
            return !f || changes(seen ? *seen : s, v, f);
        };
        std::erase_if(e_, [&](Entry& x) {
            // (r12: the form its line has says the value while nothing since
            // set what it reads - whether the value still reads the same or not)
            if (!x.from.nil() && alters(summary(x.from))) x.from = Value();
            if (!wrong(x)) return false;
            if (x.from.nil()) return true;
            const Entry was = x;
            x = Entry{x.name, x.from, summary(x.from).reads};
            if (was.whole) {
                x.named = x.whole = true;
                x.seen = as_seen(x.value);
                x.word = was.word;
                x.data = was.data;
                if (was.slices) set_end(x);
            }
            return wrong(x);
        });
    }
    // what both say (a value reading words at constant places that the
    // paths wrote with other values - deps - is no value both say: the
    // memory pass, which reads the words as what was written, reads them
    // nowhere past the join)
    void meet(const Env& o) {
        std::erase_if(e_, [&](Entry& x) {
            auto it = o.lower(x.name);
            // (r12: a value one path only still has as the word it reads: the
            // form both have, made of variables)
            if (it != o.e_.end() && it->name == x.name && it->value != x.value) {
                const Value both = x.from == it->value || (!x.from.nil() && x.from == it->from) ? x.from
                                   : it->from == x.value                                       ? x.value
                                                                                               : Value();
                if (both.nil() || x.named || it->named) return true;
                x = Entry{x.name, both, summary(both).reads};
                return false;
            }
            if (it != o.e_.end() && it->name == x.name && it->from != x.from) x.from = Value();
            return it == o.e_.end() || it->name != x.name || it->value != x.value || it->named != x.named ||
                   it->deps != x.deps || it->whole != x.whole || it->data != x.data;
        });
        // (r6 43: a word entry on one path only is a whole entry past the join)
        for (Entry& x : e_)
            if (x.word && !o.lower(x.name)->word) x.word = false;
    }
    bool empty() const { return e_.empty(); }
    void clear() { e_.clear(); }

private:
    std::pmr::vector<Entry>::iterator lower(Value name) {
        return std::lower_bound(e_.begin(), e_.end(), name,
                                [](const Entry& a, Value n) { return a.name.raw() < n.raw(); });
    }
    std::pmr::vector<Entry>::const_iterator lower(Value name) const {
        return std::lower_bound(e_.begin(), e_.end(), name,
                                [](const Entry& a, Value n) { return a.name.raw() < n.raw(); });
    }
    Value as_seen(Value v) const { return see_ ? (*see_)(v) : v; }
    static void set_end(Entry& x) {
        std::tie(x.end, x.end_at) = without_constant(x.value[0][0]);
        x.end_at += x.value[0][1].small_val();
        x.slices = true;
    }
    std::pmr::vector<Entry> e_;
    bool any_named_ = false;  // (a named entry was set: each_named has something to see)
    bool any_word_ = false;   // (a word entry was set or activated: word_of has something to see)
    bool any_end_ = false;    // (an entry has an end: slice_of has something to see)
    const std::function<Value(Value)>* see_ = nullptr;
};

// ---- the values that keep their variable's name ---------------------------------------------

// a term rounded to whole words (ceil32, floor32: a mask clearing the low 5 bits)
bool rounded_term(Value t) { return t.is(Op::MASK_SHL, 4) && t[1] == Value::small(5); }

// a term of a sum of positions: a name, a leaf (return_data.size...), a read
// of memory, calldata, storage or (r12) of what a call returned (a length), a
// mask of one (ceil32...) - not a product of words (arithmetic)
bool position_term(Value t) {
    return t.is_name() || t.is_leaf() || t.is(Op::MEM) || t.is(Op::CALLDATALOAD) || t.is(Op::STORAGE) ||
           t.is(Op::RETURNDATA_BYTES) || t.is(Op::MASK_SHL);
}

// A sum of positions long enough that a variable set to it reads better as
// its name than as the sum written out wherever it is read: three terms or
// more, two of them rounded to words, or five - the base of a buffer the
// code allocated past others (ceil32(len_1) + ceil32(len_2) + 32 * n + 192).
bool long_sum(Value v) {
    if (!v.is(Op::ADD)) return false;
    const alg::Linear l = alg::linear(v);
    u32 rounded = 0;
    for (const alg::LinTerm& t : l.terms) {
        if (!position_term(t.term)) return false;
        rounded += rounded_term(t.term);
    }
    return l.terms.size() >= 3 && (rounded >= 2 || l.terms.size() >= 5);
}

// v reads memory at a place that isn't a constant (an allocated buffer's), or
// as many bytes as no constant says (r12: a buffer's too where its pointer is
// known, `sha3(mem[160 len mem[128]])`, a batch's hash)
bool reads_buffer(Value v) {
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM)) return false;
    if (v.is(Op::MEM, 1) && !(v[0].is(Op::RANGE, 2) && v[0][0].is_small() && v[0][1].is_small())) return true;
    for (Value a : v.args())
        if (reads_buffer(a)) return true;
    return false;
}

// The part of a sum of n terms that a variable names (naming): a long sum,
// or, where the sum had terms left out (a loop's counter: read where it is),
// two terms or more, one of them rounded - what the lines that read it
// repeat around those terms
bool base_sum(Value b, usize n) {
    if (long_sum(b)) return true;
    if (!b.is(Op::ADD)) return false;
    const alg::Linear l = alg::linear(b);
    if (l.terms.size() < 2 || l.terms.size() >= n) return false;
    u32 rounded = 0;
    for (const alg::LinTerm& t : l.terms) {
        if (!position_term(t.term)) return false;
        rounded += rounded_term(t.term);
    }
    return rounded >= 1;
}

// v hashes memory the trace doesn't know: the hash keeps its variable's
// name, not written out wherever it is read. buffer: only a buffer's
// (sha3(mem[p len n]), p or n not a constant) - the rounds' (the scratch
// words a mapping's slot is hashed from are the memory pass's to read as the
// key and the slot: named while they aren't, a slot's variable would stay
// where they are later); else any (the final naming: what is left unread)
bool raw_hash(Value v, bool buffer = false) {
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM)) return false;
    if (v.is(Op::SHA3))
        for (Value a : v.args())
            if (buffer ? reads_buffer(a) : a.has_flags(F_MEM)) return true;
    for (Value a : v.args())
        if (raw_hash(a, buffer)) return true;
    return false;
}

// a read of the word at a constant address (the free memory pointer...), or
// (r12) of a number that is the low bytes of one: `mem[332 len 20]`, an address
// kept in an array at 320 (not the first bytes of a word, a bytes4 its readers
// hold moved to the top: they are what has the name)
bool word_read(Value v) {
    if (!v.is(Op::MEM, 1) || !v[0].is(Op::RANGE, 2) || !v[0][0].is_small() || !v[0][1].is_small()) return false;
    const i64 at = v[0][0].small_val(), n = v[0][1].small_val();
    return n == 32 || (n > 0 && n < 32 && at >= 0 && (n >= 20 || (at + n) % 32 == 0));
}

// a variable set to v keeps its name: v isn't put where it is read (naming:
// a read of the word at a constant address too - where the variable holds
// it, `_45` for `mem[64]`: the buffer's base named as the code took it)
bool named_value(Value v) { return long_sum(v) || raw_hash(v) || word_read(v); }

// a name the memory pass made for a loop's last write (RunFlags::kept_tmps):
// read where its value holds too - the write in the loop -, as itself
bool kept_tmp(Value n) {
    const std::vector<u32>& k = run_flags().kept_tmps;
    return n.is_name(NameKind::TMP) && !k.empty() && std::binary_search(k.begin(), k.end(), n.name_id());
}

// (r12) a variable two paths met in, each with the same value (RunFlags::met_tmps)
bool met_tmp(Value n) {
    const std::vector<u32>& k = run_flags().met_tmps;
    return n.is_name(NameKind::TMP) && !k.empty() && std::binary_search(k.begin(), k.end(), n.name_id());
}

// ---- forward: substitution ----------------------------------------------------------------

// (r12) x where v is its absolute value as arithmetic, (x >>' 255) ^ (x + (x >>'
// 255)), which the text says in one word, `abs(x)` (NIL: not one)
Value abs_of(Value v) {
    if (!v.is(Op::XOR, 2)) return Value();
    for (u32 i = 0; i < 2; ++i) {
        const Value sign = v[i];
        if (sign.is(Op::SAR, 2) && sign[0] == Value::small(255) && v[1 - i] == alg::add(sign[1], sign)) return sign[1];
    }
    return Value();
}

// (r12) A choice the code makes without a branch, b ^ (a ^ b) * c: the text says it `a
// if c else b`, `min(a, b)`, `b or a` (output.hpp choice_of), each of its words once -
// the node holds b twice, and c the ones it compares again. words: those the text
// has; false when v is no such choice.
bool choice_words(Value v, SmallVec<Value, 4>& words) {
    if (!v.is(Op::XOR, 2)) return false;
    for (u32 k = 0; k < 2; ++k) {
        const Value b = v[k], m = v[1 - k];
        if (!m.is(Op::MUL)) continue;
        for (u32 i = 0; i < m.size(); ++i) {
            const Value f = m[i];
            const bool x = f.is(Op::XOR, 2);
            const Value a = f == b ? Value::small(0) : x && f[0] == b ? f[1] : x && f[1] == b ? f[0] : Value();
            if (a.nil()) continue;
            words.push_back(a);
            words.push_back(b);
            for (u32 j = 0; j < m.size(); ++j) {
                Value c = m[j];
                while (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1)) c = c[0];
                const bool said = c == a || c == b || (c.is_expr() && c.size() == 2 && ((c[0] == a && c[1] == b) || (c[0] == b && c[1] == a)));
                if (j != i && !said) words.push_back(c);
            }
            return true;
        }
    }
    return false;
}

// the reads of each variable of the trace (its SETVARs' own names not ones), a
// choice's words once each
void count_all_reads(Value v, std::unordered_map<u64, u32>& n) {
    if (v.is_name()) {
        ++n[v.raw()];
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return;
    // (r12: as the text reads it, once: a word named for the three reads of its
    // absolute value alone is one read, the word's own - c01040's `_54 =
    // mem[_27 + 96]`, then `.. - abs(_54)`)
    if (const Value x = abs_of(v); !x.nil()) {
        count_all_reads(x, n);
        return;
    }
    if (v.is(Op::SETVAR, 2)) {
        count_all_reads(v[1], n);
        return;
    }
    if (SmallVec<Value, 4> words; choice_words(v, words)) {
        for (Value w : words) count_all_reads(w, n);
        return;
    }
    for (Value a : v.args()) count_all_reads(a, n);
}

// The reads of each variable in the bytes the printer decodes, by its name's raw
struct DataReads {
    // (r6 47) those reads, and those of them that are positions past it - a value
    // `x + c`, c a constant, not in the place or the length of a read of memory
    std::unordered_map<u64, u32> all, positions;
    // (r12) the variables read there by their first bytes, the rest 0: a bytes4,
    // `Mask(32, 224, _7)`
    std::unordered_set<u64> tops;
    // (r12) and those that are the length of what follows them there
    // (data_length_vars)
    std::unordered_set<u64> lengths;
};
// (r6 47) the reads of each variable in the bytes the printer decodes (a
// call's, a log's, a return's, a revert's data): Forward::data_word
void count_data_vars(Value e, bool place, DataReads& n) {
    if (e.is_name()) {
        ++n.all[e.raw()];
        return;
    }
    if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return;
    check_stack();
    if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2)) {
        count_data_vars(e[0][0], true, n);
        count_data_vars(e[0][1], true, n);
        return;
    }
    if (e.is(Op::MASK_SHL, 4) && e[3].is_name() && e[2] == Value::small(0) && e[0].is_small() && e[1].is_small() && e[1].small_val() > 0 &&
        e[0].small_val() % 8 == 0 && e[0].small_val() + e[1].small_val() == 256)
        n.tops.insert(e[3].raw());
    if (!place && e.is(Op::ADD)) {
        bool c = false;
        for (Value a : e.args()) c = c || a.is_int();  // (the sum's constant: never 0)
        if (c)
            for (Value a : e.args())
                if (a.is_name()) ++n.positions[a.raw()];
    }
    for (Value a : e.args()) count_data_vars(a, place, n);
}
// (r12) the variables those bytes hold as a word right before a read of as many
// bytes, or words: the length of a bytes or an array and its content
bool mentions(Value e, Value name) {
    if (e == name) return true;
    if (!e.is_expr() || !e.has_flags(F_VAR)) return false;
    check_stack();
    for (Value a : e.args())
        if (mentions(a, name)) return true;
    return false;
}
void data_length_vars(Value e, std::unordered_set<u64>& out) {
    if (!e.is(Op::DATA)) return;
    for (u32 i = 0; i < e.size(); ++i) {
        const Value a = e[i], b = i + 1 < e.size() ? e[i + 1] : Value();
        if (a.is(Op::DATA)) data_length_vars(a, out);
        if (b.nil() || !a.is(Op::SIZED, 2) || a[0] != Value::small(32) || !a[1].is_name(NameKind::TMP) || b.is(Op::SIZED)) continue;
        if (const auto w = mem::width_of(b); w && mentions(*w, a[1])) out.insert(a[1].raw());
    }
}
void count_data_reads(Value t, DataReads& n) {
    if (!t.is_list() || !t.has_flags(F_VAR)) return;
    check_stack();
    for (Value l : t.args()) {
        if (!l.is_expr() || !l.has_flags(F_VAR)) continue;
        (void)map_line_exprs(l, [&](Value e, Pos pos) {
            if (pos == Pos::Bytes) {
                count_data_vars(e, false, n);
                data_length_vars(e, n.lengths);
            }
            return e;
        });
        for (u32 i = 0; i < l.size(); ++i)
            if (l[i].is_list() && arg_kind(l.op(), i) == Arg::Trace) count_data_reads(l[i], n);
    }
}

// ---- naming: what a long line repeats ----------------------------------------------------

// A line that would print longer than kLongLine (its indent counted) gets
// the parts it repeats named, the one that saves the most characters first,
// until it prints in kShortLine or fewer, or repeats none
// (Forward::name_long).
constexpr u32 kLongLine = 240;   // (output: readability's long lines)
constexpr u32 kShortLine = 200;
constexpr u32 kWideLine = 180;   // (r12) a line that reads a power reads its name (wide_powers)
constexpr u32 kMinPart = 12;     // the narrowest part named
constexpr u32 kNameWidth = 5;    // a name's (_123)
constexpr u32 kMaxNames = 8;     // the names one line gets, at most
constexpr u32 kMostNames = 32;   // those one still twice as long as a long line gets
constexpr u32 kMinKey = 40;      // the narrowest storage key named though read once
constexpr u32 kMinHash = 20;     // the narrowest hash the lines that read it name (name_hashes)
constexpr u32 kWideHash = 100;   // the narrowest hash named where no other is (wide_named)
constexpr u32 kMinWord = 40;     // the narrowest word of calldata named in a place (name_buffer_words)
constexpr u32 kMinTwice = 24;    // - in a line that would print long, where it reads it twice
constexpr u64 kMaxWidth = 1u << 24;

// about the characters an integer prints with (output/text.cpp
// pretty_num: hex bytes past 2^150, decimal below - a whole number of days,
// of hours as one, output/exp.cpp print_word: `3650000 * 24 * 3600`)
u32 int_width(Value v) {
    const auto decimal = [](u64 bits) { return u32(std::min<u64>(bits * 30103 / 100000 + 1, 78)); };
    if (v.is_small() && v.small_val() > 3600 && v.small_val() % 3600 == 0) {
        const u64 n = u64(v.small_val());
        const bool days = n > 86400 && n % 86400 == 0;
        const u64 k = n / (days ? 86400 : 3600);
        if (k <= ~u32{0}) return decimal(u64(std::bit_width(k))) + (days ? 12 : 7);
    }
    const EvmInt x(v);
    const u64 bits = x.bit_length();
    if (x.sign() >= 0 && bits > 150) return u32(2 + 2 * ((bits + 7) / 8));
    return decimal(bits) + (x.sign() < 0);
}

// (faithful) a number just below 2^256 as the negative the printer shows
// (output/exp.cpp display_int: past -(2**66); `-1`, not 32 bytes of ff)
u32 shown_int_width(Value v) {
    const EvmInt x(v);
    if (x.sign() > 0 && x.bit_length() == 256) {
        const u64 bits = (EvmInt::pow2(256) - x).bit_length();
        if (bits <= 66) return u32(bits * 30103 / 100000 + 2);
    }
    return int_width(v);
}

// About the characters an expression prints with (output/exp.cpp's forms,
// roughly: a storage slot as the names it gets, `mem[p]`, `cd[p]`, a mask
// as `uint128(x)`...): what decides that a line is long.
//
// `faithful`: nearer to the text for numbers, hashes and storage places - a
// number near 2^256 as its negative, a hash's parts as they print (a word
// as it is, other bytes as `Bytes(n, x)`), a place as `stor5[key].field_48`
// (the first measure counts more for them; the lines the long pass names by
// it stay the same). What decides that a line is long enough for its
// storage keys to be named.
class Widths {
public:
    explicit Widths(bool faithful = false) : faithful_(faithful) {}
    u32 of(Value e) {
        if (e.is_int()) return faithful_ ? shown_int_width(e) : int_width(e);
        if (e.is_name()) return 6;
        if (e.is_leaf()) return 12;
        if (!(e.is_expr() || e.is_list())) return 4;
        if (const u32* w = memo_.find(e)) return *w;
        check_stack();
        const u32 w = u32(std::min<u64>(compute(e), kMaxWidth));
        memo_.put(e, w);
        return w;
    }

private:
    u64 sum(Value e, u64 sep) {
        u64 w = 0;
        for (Value a : e.args()) w += of(a);
        return w + (e.size() > 1 ? sep * (e.size() - 1) : 0);
    }
    // what a mask prints around its value: `address(x)`, `x >> 96`,
    // `floor32(x)` - a field of a word more: `uint64(x >> 155)`,
    // `Mask(33, 58, x) >> 58`
    static u64 mask_width(Value e) {
        if (!e[0].is_small() || !e[1].is_small() || !e[2].is_small()) return 9;
        const i64 bits = e[0].small_val(), at = e[1].small_val(), moved = e[2].small_val();
        if (at <= 0 || moved != -at || bits + at == 256) return 9;
        return bits % 8 == 0 ? 16 : 23;
    }
    // a slot as its names print (stor3[k].field_128, reserveData[k]...)
    u64 slot(Value s) {
        if (s.is_int()) return 10;
        if (s.is(Op::ADD, 2) && s[0].is_int()) return slot(s[1]) + 10;
        if (s.is(Op::SHA3)) {
            u64 w = 8;
            for (Value a : s.args()) w += a.is_int() ? 0 : (a.is(Op::SHA3) ? slot(a) : of(a)) + 2;
            return w;
        }
        return of(s) + 6;
    }
    u64 compute(Value e) {
        if (e.is_list()) return sum(e, 2);
        const u32 n = e.size();
        if (faithful_) {
            if (e.is(Op::SIZED, 2)) return e[0] == Value::small(32) ? u64(of(e[1])) : u64(of(e[1])) + 9 + of(e[0]);
            if (e.is(Op::STORAGE, 3)) return place(e[2]) + (e[0] == Value::small(256) ? 0 : 9);
            if (e.is(Op::SHA3) && n == 1 && e[0].is(Op::DATA)) return sum(e[0], 2) + 6;
        }
        switch (e.op()) {
            case Op::ADD:
            case Op::MUL:
            case Op::AND:
            case Op::OR:
            case Op::XOR: return sum(e, 3) + 2;
            case Op::SUB:
            case Op::DIV:
            case Op::SDIV:
            case Op::MOD:
            case Op::SMOD:
            case Op::LT:
            case Op::GT:
            case Op::SLT:
            case Op::SGT:
            case Op::LE:
            case Op::GE:
            case Op::SLE:
            case Op::SGE:
            case Op::EQ:
            case Op::SHL:
            case Op::SHR:
            case Op::SAR: return sum(e, 4) + 2;
            case Op::EXP: return sum(e, 2);
            case Op::ISZERO:
            case Op::NOT: return sum(e, 0) + 4;
            case Op::MASK_SHL: return n == 4 ? u64(of(e[3])) + mask_width(e) : sum(e, 2) + 6;
            case Op::RANGE: return n == 2 && e[1] == Value::small(32) ? u64(of(e[0])) : sum(e, 5);
            case Op::MEM: return sum(e, 0) + 5;
            case Op::CALLDATALOAD: return sum(e, 0) + 4;
            case Op::CALLDATA_BYTES: return sum(e, 5) + 11;
            // (`address[](b)`)
            case Op::WORDS: return u64(of(e[2])) + 11;
            case Op::RETURNDATA_BYTES:
                return n == 3 ? u64(of(e[1])) + 22 + (e[2] == Value::small(32) ? 0 : u64(of(e[2])) + 5) : sum(e, 2) + 22;
            case Op::STORAGE: return n == 3 ? slot(e[2]) + (e[0] == Value::small(256) ? 0 : 9) : sum(e, 2) + 8;
            default: {
                const char* name = op_name(e.op());
                return sum(e, 2) + 2 + (name ? std::char_traits<char>::length(name) : 4);
            }
        }
    }
public:
    // (faithful) a storage place as it prints: a number's `stor5` (a slot
    // of many digits with them all, `stor[0x40c6..]` - what prints where
    // the storage's forms don't name the place: at most, where they do), a
    // mapping's keys in brackets after its slot's place (the slot: the part
    // of the hash that is a number, a hash or a sum - the last, or the
    // first), a field's or an element's offset after its hash's place
    u64 place(Value s) {
        check_stack();
        if (s.is(Op::SIZED, 2)) return place(s[1]);
        if (s.is_int()) return 4 + int_width(s);
        if (s.is(Op::ADD)) {
            u64 w = 0;
            bool base = false;
            for (Value t : s.args()) {
                if (t.is(Op::SHA3) && !base) {
                    w += place(t);
                    base = true;
                } else {
                    w += t.is_int() ? 7 + int_width(t) : u64(of(t)) + 2;
                }
            }
            return base ? w : w + 6;
        }
        if (s.is(Op::SHA3)) {
            std::span<const Value> parts = s.args();
            if (parts.size() == 1 && parts[0].is(Op::DATA)) parts = parts[0].args();
            if (parts.empty()) return 8;
            if (parts.size() == 1) return place(parts[0]);
            auto slot_part = [](Value p) {
                return p.is(Op::SIZED, 2) && p[0] == Value::small(32) && (p[1].is_int() || p[1].is(Op::SHA3) || p[1].is(Op::ADD));
            };
            const usize at = slot_part(parts.back()) ? parts.size() - 1 : slot_part(parts.front()) ? 0 : parts.size();
            u64 w = at < parts.size() ? place(parts[at]) : 6;
            for (usize i = 0; i < parts.size(); ++i)
                if (i != at) w += u64(of(parts[i])) + 2;
            return w;
        }
        return u64(of(s)) + 6;
    }

private:
    Memo<Value, u32> memo_;
    bool faithful_ = false;
};

// (r12) the variables of the lines of t set to a power whose exponent isn't a
// number, or to a value two paths met with (powers: with its width); and those
// of them a line reads that would print kWideLine characters or more with the
// value in the name's place
void collect_powers(Value t, Widths& widths, std::unordered_map<u64, u32>& powers) {
    if (!t.is_list() || !t.has_flags(F_VAR)) return;
    check_stack();
    for (Value l : t.args()) {
        if (l.is(Op::SETVAR, 2)) {
            if ((l[1].is(Op::EXP, 2) && !l[1][1].is_int()) || met_tmp(l[0])) powers[l[0].raw()] = widths.of(l[1]);
        } else if (l.is_expr()) {
            for (Value a : l.args()) collect_powers(a, widths, powers);
        }
    }
}
void wide_powers(Value t, Widths& widths, const std::unordered_map<u64, u32>& powers, std::unordered_set<u64>& out) {
    if (!t.is_list() || !t.has_flags(F_VAR)) return;
    check_stack();
    for (Value l : t.args()) {
        if (!l.is_expr() || !l.has_flags(F_VAR)) continue;
        u64 w = 0;
        SmallVec<Value, 8> read;
        for (Value a : l.args()) {
            if (a.is_trace()) {
                wide_powers(a, widths, powers, out);
                continue;
            }
            if (l.is(Op::SETVAR, 2) && a == l[0]) continue;
            w += widths.of(a);
            if (const EffectSummary& s = summary(a); !s.var_reads.nil())
                for (Value n : s.var_reads.args()) read.push_back(n);
        }
        for (Value n : read)
            if (const auto it = powers.find(n.raw()); it != powers.end() && w + it->second > kWideLine) out.insert(n.raw());
    }
}
void wide_powers(Value t, std::unordered_set<u64>& out) {
    Widths widths;
    std::unordered_map<u64, u32> powers;
    collect_powers(t, widths, powers);
    if (!powers.empty()) wide_powers(t, widths, powers, out);
}

class Forward {
public:
    explicit Forward(std::pmr::memory_resource* r) : res_(r) {}

    // (r12) v with the names of sums as their values, as this pass knows them
    // (see_through): how the environment compares places
    Value sums_seen(Value v) { return see_through(v); }

    // naming mode (name_values): the long sums of positions and the hashes of
    // memory a line reads get a variable set right before it, read there and
    // wherever it still holds that value after (`fresh`: the next unused name)
    bool naming = false;
    // with naming, the long lines' pass alone (name_long, after the other
    // names are made): the lines' variables neither put nor named, the
    // names put only in the words a name may stand in (goes_into)
    bool long_only = false;
    // with naming, the rounded bases' pass alone (name_rounded, after the
    // first names are made, before the long lines'): the lines' variables
    // neither put nor named; its names put where their values are
    bool rounded_only = false;
    // with naming, the hashes' pass alone (name_hashes, after the first
    // names are made, before the rounded bases'): a hash the lines read
    // gets a variable set before the first of them, read wherever it still
    // holds that value after (name_values puts back one fewer than two
    // lines read); the lines' variables neither put nor named - one set to
    // a hash is its name where it holds -, the names put where the hashes
    // are but in a storage slot, there in its keys alone (hash_named)
    bool hashes_only = false;
    // (r6 43) with naming, the words of buffers' pass alone (the last, after
    // the long lines'): the words of buffers a line reads in a memory place
    // or hashes named, their reads written as the names where they hold
    // (name_buffer_words); the lines as they are else
    bool words_only = false;
    bool calldata_only = false;  // (r12, words_only: the words of the calldata and of what the calls returned alone)
    // (r12: the variables whose values go where they are read, no other's -
    // hashes_once)
    const MemoSet<Value>* only = nullptr;
    std::function<Value()> fresh;
    std::function<Value()> fresh_word;  // (naming: a word's name, numbered at the end - name_values)
    std::function<Value()> fresh_hash;  // (hashes_only: a hash's name, numbered at the end - name_values)
    std::function<Value()> fresh_buf;   // (words_only: a word of a buffer's name, numbered at the end - name_values)
    // (hashes_only: the variable of the trace each name made stands for -
    // `_22 = _24`, its readers reading the name: the name takes its number)
    std::unordered_map<u64, Value> hash_alias;
    SmallVec<Value, 16> made;  // (the variables naming made)
    SmallVec<Value, 16> copied;  // (words_only: the variables word_copy made copies of another)
    SmallVec<Value, 16> made_sums;  // (those of them made for sums of positions: sum_name)
    // (r6 37: the sums the names of name_in and name_rounded stand for, by
    // name - shared by the passes of name_values: see_through)
    std::unordered_map<u64, Value>* made_values = nullptr;
    SmallVec<Value, 16> made_keys;  // (those made for storage keys: kept though read once)
    SmallVec<Value, 16> made_lengths;  // (r12: those of the lengths of a data line's bytes: likewise)
    // (hashes_only: those made for a loop's condition - its hashes no
    // iteration changes: kept where read twice, in one line or more)
    SmallVec<Value, 16> made_conds;
    // the variables read twice or more in the trace (named_hash)
    std::unordered_map<u64, u32> reads;
    // (r12: those set to a power that a wide line reads: wide_powers)
    std::unordered_set<u64> wide_reads;
    // the reads of each variable in the bytes the printer decodes (data_word)
    DataReads data_reads;

    // (rounded_only: the lengths of memory that two pointers are apart -
    // name_lengths)
    void lengths_of(Value trace) {
        MemoSet<Value> seen;
        const auto visit = [&](auto&& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
            check_stack();
            if (v.is(Op::RANGE, 2)) length_of(v);
            for (Value a : v.children()) self(self, a);
        };
        visit(visit, trace);
    }
    // the length of a range that is how far two places are, or that rounded up
    // (bytes copied in words)
    void length_of(Value range) {
        const Value n = range[1];
        if (places_apart(n))
            lengths_.add(n);
        else if (rounded_term(n) && n[2] == Value::small(0) && places_apart(n[3]))
            lengths_.add(alg::sub(n[3], Value::small(31)));
    }
    // (long_only, hashes_only: the arithmetic of the trace's checks,
    // before the walk; hashes_only: that of the bytes the printer decodes)
    void checks_of(Value trace) {
        collect_checked(trace);
        if (hashes_only) {
            collect_bytes_arith(trace);
            MemoSet<Value> seen;
            collect_slice_keys(trace, seen);
        }
    }

    // the walk of a whole trace, fl the floors before it
    Value start(Value trace, Env& env, alg::Facts& fl) {
        path_ = Path{{}, fl};
        return walk(trace, env, fl);
    }
    // the trace with the variables known replaced; env: at its end (the
    // paths that reach it); fl: the floors there (floor.hpp: the walk
    // carries them as the memory pass does)
    Value walk(Value trace, Env& env, alg::Facts& fl) {
        if (!trace.is_list()) return trace;
        check_stack();
        const u32 n = trace.size();
        SmallVec<Value, 32> out;
        frames_.push_back(Frame{&out, branch_check_, loop_body_});
        branch_check_ = Value();
        loop_body_ = false;
        bool changed = false;
        for (u32 i = 0; i < n; ++i) {
            poll();
            Value l = trace[i];
            SmallVec<Value, 4> before;
            if (!planned_.empty())
                if (const auto it = planned_.find({trace.raw(), i}); it != planned_.end()) {
                    name_hash_list(it->second.span(), {}, env, before);
                    for (Value b : before) cx().pcs.inherit(b, l);
                }
            Value r = words_only ? line_words(l, env, fl, trace, i, before) : line(l, env, fl, trace, i, before);
            if (words_only && !calldata_only && r.is(Op::RETURN, 1) && before.empty() && !out.empty()) r = returned_on_paths(r, out);
            if (r != l || !before.empty()) changed = true;
            for (Value b : before) out.push_back(b);
            out.push_back(r);
        }
        frames_.pop_back();
        return changed ? mk_trace(out.span()) : trace;
    }

private:
    // (r12, the words' last pass) What a function returns where its paths
    // meet, pages after they part: variables each path set, and a word of a
    // struct that is still in memory, `return mem[_11 + 480], _1103, _1104,
    // _1105` (c00768's request, its amount read once more). That word in a
    // variable as well, set on each path before the others - nothing is between
    // those and the return -: the return then says nothing of memory, a line the
    // folder may write at the end of a path (output/fold.cpp end_guard) and not
    // nest the other paths for. r: the RETURN; out: the lines before it.
    static constexpr u32 kPathLines = 32, kMaxPaths = 4;
    Value returned_on_paths(Value r, SmallVec<Value, 32>& out) {
        const Value d = r[0], x = out.back();
        if (!d.is(Op::DATA) || !(x.is(Op::IF, 3) || x.is(Op::MERGED_IF, 3)) || ends(x[1]) || ends(x[2])) return r;
        SmallVec<Value, 4> words;
        bool set = false;
        for (Value p : d.args()) {
            if (buffer_word(p)) {
                if (std::find(words.begin(), words.end(), p) == words.end()) words.push_back(p);
                continue;
            }
            if (!p.is(Op::SIZED, 2) || p[0] != Value::small(32) || p.has_flags(F_MEM)) return r;
            set = set || (p[1].is_name(NameKind::TMP) && sets(x[1], p[1]) && sets(x[2], p[1]));
        }
        if (words.empty() || !set || ways_on(x) > kMaxPaths || std::max(lines_in(x[1]), lines_in(x[2])) < kPathLines) return r;
        Value y = x;
        SmallVec<Value, 8> parts(d.args());
        for (Value w : words) {
            const Value k = fresh_buf ? fresh_buf() : fresh();
            y = set_on_paths(y, mk(Op::SETVAR, k, w));
            for (Value& p : parts)
                if (p == w) p = mk(Op::SIZED, Value::small(32), k);
        }
        cx().pcs.inherit(y, x);
        out.back() = y;
        const Value q = mk(Op::RETURN, mk_like(d, parts.span()));
        cx().pcs.inherit(q, r);
        return q;
    }
    static bool sets(Value t, Value v) {
        const EffectSummary& s = summary(t);
        if (!(s.writes & S_VARS)) return false;
        return (s.writes_any & S_VARS) || s.var_writes.nil() || std::find(s.var_writes.begin(), s.var_writes.end(), v) != s.var_writes.end();
    }
    // the lines of t, those of its branches and loops with them
    static u32 lines_in(Value t) {
        if (!t.is_list()) return 0;
        check_stack();
        u32 n = 0;
        for (Value l : t.args()) {
            ++n;
            if (l.is(Op::IF) || l.is(Op::MERGED_IF) || l.is(Op::WHILE))
                for (Value a : l.args()) n += lines_in(a);
        }
        return n;
    }
    // the ends of the paths that go on past the if x
    static u32 ways_on(Value x) {
        u32 n = 0;
        for (u32 b = 1; b < 3; ++b) {
            if (ends(x[b])) continue;
            const Value l = x[b].is_list() && x[b].size() ? x[b][x[b].size() - 1] : Value();
            n += l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3) ? ways_on(l) : 1;
        }
        return n;
    }
    // the if x with the line sv (a variable of its own set to a read) at the
    // end of each path that goes on, before the variables the path sets last
    static Value set_on_paths(Value x, Value sv) {
        check_stack();
        SmallVec<Value, 3> a(x.args());
        for (u32 b = 1; b < 3; ++b) {
            if (ends(x[b])) continue;
            SmallVec<Value, 32> lines;
            if (x[b].is_list()) lines.append(x[b].args());
            if (!lines.empty() && (lines.back().is(Op::IF, 3) || lines.back().is(Op::MERGED_IF, 3))) {
                const Value l = lines.back();
                lines.back() = set_on_paths(l, sv);
                cx().pcs.inherit(lines.back(), l);
            } else {
                usize at = lines.size();
                while (at > 0 && lines[at - 1].is(Op::SETVAR, 2) && !affects(lines[at - 1], sv[1])) --at;
                SmallVec<Value, 32> with(std::span<const Value>(lines.data(), at));
                with.push_back(sv);
                for (usize k = at; k < lines.size(); ++k) with.push_back(lines[k]);
                lines = std::move(with);
            }
            a[b] = mk_trace(lines.span());
        }
        return mk_like(x, a.span());
    }
    Value subst(Value e, const Env& env) {
        if (env.empty() || !e.has_flags(F_VAR)) return e;
        memo_.clear();
        return subst_rec(e, env);
    }
    Value subst_rec(Value e, const Env& env) {
        if (e.is_name()) {
            if (in_bytes_ && env.data(e)) return e;
            if (const Value* v = env.find(e)) return *v;
            return e;
        }
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
        if (const Value* r = memo_.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            Value n = subst_rec(a, env);
            if (n != a) changed = true;
            args.push_back(n);
        }
        Value r = changed ? mk_like_checked(e, args.span()) : e;
        memo_.put(e, r);
        return r;
    }
    Value subst_line(Value l, const Env& env) {
        if (env.empty()) return l;
        if (long_only) {
            // (the words a name may stand in: a STORE's value, not its
            // slot; not the byte strings the printer decodes)
            if (l.is(Op::STORE, 4)) {
                // (its slot: the keys variables hold, slot_put)
                const Value v = put(l[3], env), sl = slot_put(l[2], env);
                return v == l[3] && sl == l[2] ? l : mk_like_checked(l, std::array<Value, 4>{l[0], l[1], sl, v});
            }
            if (l.is(Op::STORE_RANGE) && l.size() > 2) {
                SmallVec<Value, 4> a(l.args());
                a[2] = put(l[2], env);
                return a[2] == l[2] ? l : mk_like_checked(l, a.span());
            }
            if (l.is(Op::SETVAR, 2)) {
                // (a variable set to a value named: its value, not the name -
                // no variable set to another)
                if (l[1].is(Op::STORAGE, 3)) {
                    const Value sl = slot_put(l[1][2], env);
                    return sl == l[1][2] ? l : mk(Op::SETVAR, l[0], mk(Op::STORAGE, l[1][0], l[1][1], sl));
                }
                if (!goes_into(l[1])) return l;
                SmallVec<Value, 8> a(l[1].args());
                bool changed = false;
                for (Value& x : a) {
                    const Value n = put(x, env);
                    changed |= n != x;
                    x = n;
                }
                return changed ? mk(Op::SETVAR, l[0], mk_like_checked(l[1], a.span())) : l;
            }
            return map_line_exprs(l, [&](Value e, Pos pos) { return pos == Pos::Bytes ? e : put(e, env); });
        }
        if (hashes_only) {
            // (a slot a line writes: its keys alone, hash_slot_put)
            if (l.is(Op::STORE, 4)) {
                const Value v = put(l[3], env), sl = hash_slot_put(l[2], env);
                return v == l[3] && sl == l[2] ? l : mk_like_checked(l, std::array<Value, 4>{l[0], l[1], sl, v});
            }
            if (l.is(Op::STORE_RANGE, 3)) {
                const Value sl = hash_slot_put(l[0], env), n = put(l[1], env), v = put(l[2], env);
                return sl == l[0] && n == l[1] && v == l[2] ? l : mk_like_checked(l, std::array<Value, 3>{sl, n, v});
            }
            // (not in the bytes the printer decodes - a call's, a log's, a
            // return's or a revert's data -: there a variable set to a name
            // made here only, as it, and a wide hash named - wide_named)
            return map_line_exprs(l, [&](Value e, Pos pos) {
                return pos == Pos::Bytes ? wide_named(alias_put(e, env), env) : put(e, env);
            });
        }
        if (words_only) {
            // (r6 43: not in the bytes the printer decodes; a variable set
            // to a word: its value as it is, its parts named)
            const u8 words = l.is(Op::SETVAR) ? 1 : 2;
            return map_line_exprs(l, [&](Value e, Pos pos) { return put(e, env, pos == Pos::Bytes ? 0 : words); });
        }
        return map_line_exprs(l, [&](Value e, Pos pos) {
            in_bytes_ = pos == Pos::Bytes;
            const Value r = put(e, env);
            in_bytes_ = false;
            return r;
        });
    }
    bool in_bytes_ = false;  // (subst_rec: in the bytes the printer decodes - Env::data)

    // e with the variables known replaced by their values, and the values of
    // the named ones written as their names (named_value: where they hold
    // them - the same entries, killed as the others)
    // (words, r6 43: the words of buffers named where they hold written as
    // their names - 2: e too, 1: in e only, 0: none - name_buffer_words)
    Value put(Value e, const Env& env, u8 words = 2) {
        if (long_only) return put_long(e, env);
        if (hashes_only) return put_hashes(e, env);
        if (words_only) {
            if (!words || !env.any_word()) return e;
            Memo<Value, Value> memo;
            return buffer_named(e, env, words == 2, memo);
        }
        Value r = subst(e, env);
        bool any = false;
        env.each_named([&](Value, Value) { any = true; });
        if (!any || !(r.is_expr() || r.is_list())) return r;
        // (the words' names first - `_8` for mem[64]: the sums named after
        // them are made of those names, `_9 = _8 + ceil32(n)`, and a line
        // reads the word)
        if (naming && !long_only && !rounded_only && r.has_flags(F_MEM)) {
            SmallVec<Value, 8> ws;  // (name, word read) pairs
            env.each_named([&](Value n, Value v) {
                if (word_read(v)) {
                    ws.push_back(n);
                    ws.push_back(v);
                }
            });
            if (!ws.empty()) {
                Memo<Value, Value> memo;
                r = words_named(r, ws.span(), memo);
            }
        }
        names_.clear();
        return named_rec(r, env);
    }
    // e with the reads of the words in ws (name, read pairs) as their names
    static Value words_named(Value e, std::span<const Value> ws, Memo<Value, Value>& memo) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return e;
        if (word_read(e)) {
            for (usize i = 0; i + 1 < ws.size(); i += 2)
                if (ws[i + 1] == e) return ws[i];
            return e;
        }
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = words_named(a, ws, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = !changed ? e : e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        memo.put(e, r);
        return r;
    }
    Value named_rec(Value e, const Env& env) {
        if (!(e.is_expr() || e.is_list())) return e;
        if (const Value* r = names_.find(e)) return *r;
        check_stack();
        Value x = as_named(e, env);
        if (x.is_expr() || x.is_list()) {
            SmallVec<Value, 8> args;
            bool changed = false;
            for (Value a : x.args()) {
                Value n = named_rec(a, env);
                if (n != a) changed = true;
                args.push_back(n);
            }
            if (changed) {
                x = mk_like_checked(x, args.span());
                // (r12) a sum whose terms read names now holds the value of a
                // name written with those: the base `_134 = p + ceil32(cd[_57 +
                // 36]) + ceil32(cd[_133 + 36])` of the allocation before, its
                // lengths read at the places `_57`, `_133` name
                if (x.is(Op::ADD)) x = as_named(x, env);
            }
        }
        names_.put(e, x);
        return x;
    }
    // (long_only) e with the long lines' names written where their values
    // are, in the words a name may stand in (goes_into: not in a storage
    // slot, a hash, a byte string)
    Value put_long(Value e, const Env& env) {
        bool any = false;
        env.each_named([&](Value, Value) { any = true; });
        if (!any || !e.is_expr()) return e;
        names_.clear();
        return named_long_rec(e, env);
    }
    Value named_long_rec(Value e, const Env& env) {
        if (!e.is_expr()) return e;
        if (const Value* r = names_.find(e)) return *r;
        check_stack();
        Value x = as_long_named(e, env);
        if (x.is(Op::STORAGE, 3)) {
            // (a storage read: its slot's keys variables hold, slot_put)
            const Value sl = slot_put(x[2], env);
            if (sl != x[2]) x = mk(Op::STORAGE, x[0], x[1], sl);
        } else if (x.is_expr() && goes_into(x)) {
            SmallVec<Value, 8> args;
            bool changed = false;
            for (Value a : x.args()) {
                Value n = named_long_rec(a, env);
                if (n != a) changed = true;
                args.push_back(n);
            }
            if (changed) x = mk_like_checked(x, args.span());
        }
        names_.put(e, x);
        return x;
    }
    // e as a named variable: its value itself, or a sum with all of that
    // value's terms, each with its coefficient - the variable plus the rest
    // (the value with the most terms); e itself when none. Again on the sum
    // it makes (r6 37): a name's value written with an earlier name - the
    // free pointer after each call, `_441 = _380 + ceil32(a) + ...`, the
    // next `_380 + ceil32(a) + ... + ceil32(b)` - holds the earlier name's
    // terms only once that name is put, so a sum reads the name of the
    // longest chain it holds (`_441 + ceil32(b)`, not `_380 + ...` written
    // out with one more term at each call: c00794, c00688); each step puts
    // one name for two terms or more. Whether such a sum is long is decided
    // on the sum it stands for (long_in)
    Value as_named(Value e, const Env& env) const {
        for (u32 step = 0; step < 64; ++step) {
            const Value x = as_named_once(e, env);
            if (x == e && e.is(Op::ADD))
                if (const Value m = as_multiple(e, env); !m.nil()) return m;
            if (x == e || !x.is(Op::ADD)) return x;
            e = x;
        }
        return e;
    }
    // (r12) A sum that is k times the value of a name: the algebra writes a
    // product with a sum out term by term, `_47 * _121 + _47 * _196 + _47 *
    // uint128(_6)`, and where the sum has a name, `_10`, it is `_47 * _10` -
    // equal modulo 2^256 whatever the values. The check of such a product
    // divides it by `_10` again (SafeMath.mul: the printer finds the product
    // of the two it divides). NIL when e is none. k: a factor of its first
    // term.
    static Value as_multiple(Value e, const Env& env) {
        if (!(e[0].is(Op::MUL) || e[e.size() - 1].is(Op::MUL))) return Value();
        const alg::Linear le = alg::linear(e);
        if (le.terms.size() < 2 || le.constant != Value::small(0)) return Value();
        const Value t0 = le.terms[0].term;
        SmallVec<Value, 4> ks;
        if (t0.is(Op::MUL))
            for (Value k : t0.args()) ks.push_back(k);
        else
            ks.push_back(t0);
        for (Value k : ks) {
            // (what each term is times k: its other factors, its coefficient)
            SmallVec<Value, 8> sum;
            for (const alg::LinTerm& t : le.terms) {
                SmallVec<Value, 4> rest{t.coeff};
                bool out = t.term == k;
                if (!out && t.term.is(Op::MUL))
                    for (Value x : t.term.args()) {
                        if (!out && x == k)
                            out = true;
                        else
                            rest.push_back(x);
                    }
                if (!out) break;
                sum.push_back(rest.size() == 1 ? rest[0] : alg::mul(rest.span()));
            }
            if (sum.size() != le.terms.size()) continue;
            const Value v = alg::add(sum.span());
            Value name;
            env.each_named([&](Value n, Value x) {
                if (x == v) name = n;
            });
            if (!name.nil()) return alg::mul(k, name);
        }
        return Value();
    }
    // (one step of as_named; a sum that holds a value's terms each with the
    // opposite coefficient reads minus its name, r6 37: a length `end - p`
    // written with p's terms, `_71 - _188 - ceil32(_19) - ... + 96`, is
    // `_71 - _71 + 96`, 96, once p's chain is put)
    // (r12: two names of one sum, its terms in two orders - a long line's part
    // named with a name in it, the next line's in normal form: the later one,
    // in the sum itself and in a longer one alike. An absolute value has both,
    // x + (x >>' 255) ^ x >>' 255: c00788's took `_74` in one and `_75` in the
    // other, no abs(x) any more.)
    Value as_named_once(Value e, const Env& env) const {
        Value name, value;
        usize most = 0;
        bool exact = false, minus = false;
        std::optional<alg::Linear> le, best;
        const auto one_sum = [](const alg::Linear& a, const alg::Linear& b) {
            return a.constant == b.constant && a.terms.size() == b.terms.size() &&
                   std::equal(a.terms.begin(), a.terms.end(), b.terms.begin(),
                              [](const alg::LinTerm& x, const alg::LinTerm& y) { return x.term == y.term && x.coeff == y.coeff; });
        };
        env.each_named([&](Value n, Value v) {
            if (!e.is(Op::ADD) || !v.is(Op::ADD)) {
                if (v == e && !exact) {
                    name = n;
                    exact = true;
                }
                return;
            }
            if (exact && v.size() != e.size()) return;
            if (!le) le = alg::linear(e);
            const alg::Linear lv = alg::linear(v);
            if (one_sum(lv, *le)) {
                name = n;
                exact = true;
                return;
            }
            if (exact) return;
            if (best && one_sum(lv, *best)) {
                name = n;
                value = v;
                return;
            }
            if (lv.terms.size() <= most || lv.terms.size() > le->terms.size()) return;
            bool plus = true, neg = true;
            const bool length = length_names_.contains(n);
            for (const alg::LinTerm& t : lv.terms) {
                const EvmInt c(le->coeff_of(t.term)), k(t.coeff);
                // (r12: a length two pointers are apart, past one of them once more -
                // `2 * _30 - _31 + 96`, the end of its copy: `_30 + _35 + 128`)
                plus = plus && (c == k || (length && c.sign() == k.sign() && (k.sign() > 0 ? k < c : c < k)));
                neg = neg && c == -k;
                if (!plus && !neg) return;
            }
            name = n;
            value = v;
            most = lv.terms.size();
            minus = !plus;
            best = lv;
        });
        if (name.nil()) return e;
        if (exact) return name;
        if (minus) return alg::sub(alg::add(e, value), name);
        return alg::add(name, alg::sub(e, value));
    }

    // (r6 37) v with the names of sums it reads written as their values (the
    // names in those too): the sum a line would print without the names -
    // what decides that a sum is long now that it reads the latest name of
    // its chain (as_named): `_441 + ceil32(b)` is the terms `_441` stands
    // for and one more
    static Value unfolded(Value v, const Env& env, u32 depth = 0) {
        if (!v.is(Op::ADD) || depth > 16) return v;
        check_stack();
        SmallVec<Value, 16> terms;
        bool changed = false;
        for (Value t : v.args()) {
            const Value* x = t.is_name() ? env.named_of(t) : nullptr;
            if (x && x->is(Op::ADD)) {
                terms.push_back(unfolded(*x, env, depth + 1));
                changed = true;
            } else {
                terms.push_back(t);
            }
        }
        return changed ? alg::add(terms.span()) : v;
    }
    // a long sum of positions (long_sum), as written or as the sum it
    // stands for (unfolded)
    static bool long_in(Value v, const Env& env) {
        if (long_sum(v)) return true;
        if (!v.is(Op::ADD)) return false;
        const Value u = unfolded(v, env);
        return u != v && long_sum(u);
    }

    // naming: what e (an expression a line reads) has that a variable should
    // name - the part of a long sum of positions that the loops' counters
    // don't make (long_sum, long_in), a hash of memory the trace doesn't
    // know (raw_hash); not a storage slot's (the storage's forms read its
    // sums)
    void candidates(Value e, SmallVec<Value, 4>& out, const Env& env) {
        if (!(e.is_expr() || e.is_list()) || e.is(Op::STORAGE)) return;
        check_stack();
        if (e.is(Op::SHA3) && raw_hash(e)) {
            if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
            return;
        }
        if (e.is(Op::RANGE, 2))
            if (const Value b = wide_place(e[0]); !b.nil() && std::find(out.begin(), out.end(), b) == out.end()) out.push_back(b);
        if (e.is(Op::ADD)) {
            const alg::Linear l = alg::linear(e);
            SmallVec<Value, 8> base;
            for (const alg::LinTerm& t : l.terms)
                if (!counts(t.term)) base.push_back(alg::mul(t.coeff, t.term));
            if (base.size() >= 2) {
                const Value b = alg::add(base.span());
                if ((base_sum(b, l.terms.size()) || long_in(b, env)) && std::find(out.begin(), out.end(), b) == out.end())
                    out.push_back(b);
                else if (base.size() == l.terms.size() && places_apart(l) && std::find(out.begin(), out.end(), e) == out.end())
                    out.push_back(e);
            }
        }
        for (Value a : e.args()) candidates(a, out, env);
    }
    // (r12) a length that is how far one place is from another: `_42 - _30 -
    // 32`, the bytes an encoder wrote from _30 to _42 less the word of their
    // length - what the code reads back from that word, once the walk knows
    // what it wrote there. The lines that read it again - the copy, the test of
    // its loop, the zeroes after it, the call - say it by a name, set where it
    // is first read (one line's reading alone: as it is - put_back_single).
    // Two variables, a place or a part of one each (scope_no_place), one less
    // the other, whatever is added to them; not the difference of two amounts.
    static bool places_apart(const alg::Linear& l) {
        u32 up = 0, down = 0;
        for (const alg::LinTerm& t : l.terms) {
            if (!t.term.is_name(NameKind::TMP)) continue;
            if (scope_no_place(t.term)) return false;
            if (t.coeff == Value::small(1))
                ++up;
            else if (t.coeff == Value::small(-1))
                ++down;
            else
                return false;
        }
        return up == 1 && down == 1;
    }
    // (r12) The base of a place of memory whose two terms print as wide as a
    // long sum's: past an array the code measured by where it ends, `_65 +
    // floor32(_71 - _65 + 31)`, or a number of words that is itself a chain of
    // reads - an array's length in the storage, its key written out. The code
    // read the free pointer there; its value known, each line past it held the
    // sum. NIL when the place p has none.
    static constexpr u64 kWidePlace = 64;
    Value wide_place(Value p) {
        if (!p.is(Op::ADD)) return Value();
        SmallVec<Value, 8> base;
        bool measured = false;
        for (const alg::LinTerm& t : alg::linear(p).terms) {
            if (counts(t.term)) continue;
            if (!position_term(t.term)) return Value();
            if (rounded_term(t.term) && t.term[3].is(Op::ADD)) {
                u32 names = 0;
                for (const alg::LinTerm& x : alg::linear(t.term[3]).terms) names += x.term.is_name();
                measured = measured || names >= 2;
            }
            base.push_back(alg::mul(t.coeff, t.term));
        }
        if (base.size() < 2) return Value();
        const Value b = alg::add(base.span());
        return measured || widths_.of(b) >= kWidePlace ? b : Value();
    }
    // v is made of a loop's counter - a variable that a loop around the line
    // changes: it reads the variable itself - `idx`, `32 * idx`, `ceil32(idx)` -,
    // not a word at a place the counter gives (r12: `ceil32(cd[_param1 + cd[32 *
    // idx + _param1 + 36] + 4])`, the length of the element an iteration
    // decodes: a length as any other for as long as the counter stands)
    // (r12) Past its loop a loop's variable is a value as any other - the
    // length of a number's text, its digits counted -, a term of the places
    // past the bytes it measures: part of their base. (raw_loop_: a raw
    // trace's lines, run again from a label: any of them)
    bool counts(Value v) const {
        if (v.is_name(NameKind::LOOP)) return raw_loop_ || std::find(counters_.begin(), counters_.end(), v) != counters_.end();
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return false;
        if (v.is_expr() && !v.is(Op::MASK_SHL) && read_like(v)) return false;
        for (Value a : v.args())
            if (counts(a)) return true;
        return false;
    }
    SmallVec<Value, 16> counters_;
    bool raw_loop_ = false;
    // naming: e's candidates named by variables set before the line (the
    // same value there: what the line reads is read before its effects)
    // (r12) - each with the floor it has: `mem[64] = _12 + 96` then leaves
    // the free pointer at least what the buffer `_12` is past was, and the
    // names of the words a write past it leaves as they are hold
    void name_in(Value e, Env& env, alg::Facts& fl, SmallVec<Value, 4>& before) {
        SmallVec<Value, 4> cs;
        candidates(e, cs, env);
        for (Value c : cs) {
            if (!movable(Value(), c)) continue;
            before.push_back(mk(Op::SETVAR, c.is(Op::ADD) ? sum_name(c) : fresh_made(c), c));
            env.set(before.back()[0], c, true);
            fl = floor_transfer(fl, before.back());
        }
    }
    // the name made for the value c
    Value fresh_made(Value c) {
        const Value k = fresh();
        made.push_back(k);
        if (made_values) (*made_values)[k.raw()] = c;
        return k;
    }
    // (r8) the name made for the sum of positions c (made_sums: set once
    // before an if where both branches name that sum first - hoist_names)
    Value sum_name(Value c) {
        const Value k = fresh_made(c);
        made_sums.push_back(k);
        return k;
    }
    // ---- naming: the words of memory read again and again (round 4) ----
    //
    // A read of the word at a constant address (the free memory pointer,
    // a length kept in memory) is a snapshot of state the lines after it
    // may change. The rounds write a variable set to one as the read where
    // the floors prove the word unchanged (cleanup_vars: the same expression
    // on every path, which the joins and the folder need); a reader of the
    // text can't see that proof. Here, at the end, the reads of one word
    // while it is unchanged get one name, set before the first: `_8 =
    // mem[64]`, `mem[_8] = 32`, `mem[s] = v - _8 - 64` - not `v - mem[64] -
    // 64`. A name read once is put back (name_values); past a write of the
    // word the name is its old value, the reads after it another.

    // v, a read of one word of memory wherever it is: a variable set to it
    // is the name of what was read there (`_52 = mem[_8 + 352]`, the
    // buffer at _8 written after it)
    static bool snapshot(Value v) {
        return v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][1] == Value::small(32);
    }

    // (r6 40) A variable of the trace set to a read of a word at a place
    // that isn't a constant stays as it is in the naming (above), and the
    // rounds put its value where the floors showed the word unchanged: a
    // write of the word the variable holds then printed as a copy of
    // memory - `_111 = mem[_97 + mem[_97 + 64] + 64]`, the free pointer
    // written, then `mem[_97 + ceil32(rds) + 64] = mem[_97 + mem[_97 + 64] +
    // 64]` where the code stores the length it read (aave's string
    // decoders; LibTransactionDecoder's bytes[]: an element loop that
    // reads as a copy loop). Where the variable still holds the word (the
    // env's whole entries, killed as any entry), the write is of that
    // variable - the same bytes, a word written - `mem[...] = _111`; only
    // as a write's whole value (a word read elsewhere reads as a value
    // already). l a SETMEM; itself when no variable holds its word.
    // (r12: `_1307 = mem[mem[64] + mem[mem[64] + 32]]`, then the free pointer
    // moved and `mem[... ] = mem[_1239 + mem[_1239 + 32]]`, _1239 the word it
    // had: the same place once both are read with the names that hold.)
    Value held_word(Value l, const Env& env) {
        if (!l[0].is(Op::RANGE, 2) || l[0][1] != Value::small(32) || !snapshot(l[1]) || word_read(l[1])) return l;
        Value n = env.held(l[1]);
        if (n.nil())
            if (const Value v = subst(l[1], env); v != l[1] && snapshot(v)) n = env.held(v);
        if (n.nil()) return l;
        const Value r = mk(Op::SETMEM, l[0], n);
        cx().pcs.inherit(r, l);
        return r;
    }

    // (r12) In the rounds too, where other lines read the variable: what a
    // write leaves in memory is then that variable's word for as long as
    // the place isn't written again, whatever is written where it was read -
    // `_23 = mem[_13 + k + 36]`, a returned string's length, `mem[_27] = _23`,
    // the string copied, `mem[_27]` read back: `_23`. As the read, `mem[_27] =
    // mem[_13 + k + 36]`, the walk forgets it where a write may change the
    // place it was read from: any write, before k is known to be small. (l:
    // what the line writes, a variable; v: its value.) Not a variable this
    // line alone reads: a word copied, what a loop's copy is made of.
    bool written_word(Value l, Value v) const {
        // (a word's 32 bytes: `sized 32 _23`)
        const auto word = [](Value x) { return x.is(Op::SIZED, 2) && x[0] == Value::small(32) ? x[1] : x; };
        l = word(l), v = word(v);
        if (!l.is_name(NameKind::TMP) || !snapshot(v) || word_read(v)) return false;
        const auto it = reads.find(l.raw());
        return it != reads.end() && it->second >= 2;
    }

    // (r6 43) The rounds put a variable's value wherever the floors show
    // its word unchanged (cleanup_vars): a word of a buffer read inside
    // another read's place - an ABI decoder's offsets, `_221 = mem[_219]`,
    // `_222 = mem[_219 + _221]` - then prints as reads nested in each
    // other, longer at each level (`mem[_219 + mem[_219] + mem[_219 +
    // mem[_219]]]`), and a word hashed - a mapping's key the code read from
    // a struct - as the raw bytes of memory (`stor8[concat(mem[_122 +
    // 32])]`). Here, at the end, such a word gets a name at the first line
    // that reads it so: the variable of the trace that holds it (a whole
    // entry), else one set before the line; its reads are written as the
    // name wherever it holds from there on (word entries, killed as any
    // entry: where the word or what its place reads may change, or the
    // variable is set again) - not in the bytes the printer decodes (a
    // call's, a log's, a return's or a revert's data). The same values:
    // what the rounds and the memory pass made of the lines is unchanged.
    // (r8) A word of a buffer read where a value stands - a test, an
    // operand - gets its name the same way (place_words): the floors the
    // joins keep since round 8 show a word unchanged more often, and each
    // reader of a variable set to it printed the read (Safe's
    // execTransaction: `mem[ceil32(signatures.length) + 672]` five times
    // where `_19` stood). A name read once in the end is put back, as the
    // others.

    // a read of a word of a buffer (32 bytes at a place that isn't a constant)
    static bool buffer_word(Value v) { return snapshot(v) && !word_read(v); }
    // a word of calldata at an offset that isn't a constant, printing wide
    // (a decoder's chain of offsets: `cd[_param1 + cd[32 * idx + _param1 +
    // 36] + 100]`)
    bool wide_cd(Value v) {
        return v.is(Op::CALLDATALOAD, 1) && !v[0].is_small() && widths_.of(v) >= kMinWord;
    }
    // (r12) - or of what a call returned, at such an offset: the decoder's,
    // one word of the data in the place of another
    // (`ext_call.return_data[ext_call.return_data[0]]`)
    static bool returned_word(Value v) {
        return v.is(Op::RETURNDATA_BYTES, 3) && v[2] == Value::small(32) && !v[1].is_small();
    }
    bool wide_returned(Value v) { return returned_word(v) && widths_.of(v) >= kMinWord; }
    // (r12) - or one at a constant offset that a place of the same data is made
    // of, an offset of the encoding: `ext_call.return_data[_13 +
    // ext_call.return_data[0] + 32]` in each line that reads a field of the
    // struct there, `_1` where the text had `_1 = mem[800]`, the word of the copy
    static bool returned_offset(Value v) {
        return v.is(Op::RETURNDATA_BYTES, 3) && v[2] == Value::small(32) && v[1].is_small();
    }
    // (r12) - or a length that a place of memory is made of, shorter than those:
    // of a string the calldata holds in a struct, `cd[_param1 + cd[_param1 + 644]
    // + 4]`, in each line that writes past its copy; or a word of the storage
    // under a key written out, `stor0[0xe504ae1f...]`
    static constexpr u32 kMinPlaceWord = 34;
    bool placed_word(Value v) {
        if (returned_offset(v)) return !calldata_only;
        if (v.is(Op::STORAGE, 3)) return !calldata_only && v[0] == Value::small(256) && (v[2].is_int() ? exact_ : widths_).of(v) >= kMinWord;
        return ((v.is(Op::CALLDATALOAD, 1) && !v[0].is_small()) || returned_word(v)) && widths_.of(v) >= kMinPlaceWord;
    }
    // (r12) - or of a buffer some bytes of which are known, the others read
    // beside them: an id whose sixteenth byte is its type, written there after
    // the hash, `mem[_4 + 352 len 15] << 136 | uint8(_param4) << 128 |
    // uint128(mem[_4 + 368 len 16])` - the key of each slot of an upkeep, where
    // the floors show that nothing the code writes later is in the word
    bool wide_parts(Value v) { return v.is(Op::OR) && reads_slices(v) && widths_.of(v) >= kMinWord; }
    static bool reads_slices(Value v) {
        if (!v.is_expr() || !v.has_flags(F_MEM)) return false;
        if (v.is(Op::MEM, 1))
            return v[0].is(Op::RANGE, 2) && !v[0][0].is_small() && v[0][1].is_small() && v[0][1].small_val() > 0 && v[0][1].small_val() < 32;
        if (!(v.is(Op::OR) || v.is(Op::MUL, 2) || v.is(Op::MASK_SHL, 4) || v.is(Op::SHL, 2))) return false;
        for (Value a : v.args())
            if (reads_slices(a)) return true;
        return false;
    }
    // (r12) an element of an array of the calldata, read at a loop's index,
    // where the memory pass read words back from the copies of such arrays: the
    // word of memory the code read once into a variable had that name, and
    // keeps it, `_149 = cd[32 * idx + _param2 + 36]`
    static bool element_cd(Value v) {
        return v.is(Op::CALLDATALOAD, 1) && run_flags().copied_words && at_turn(v[0]);
    }
    // v is a variable of a loop, or arithmetic on one (not on a word it places)
    static bool at_turn(Value v) {
        if (v.is_name(NameKind::LOOP)) return true;
        if (!v.is_expr() || !v.has_flags(F_VAR) || v.is(Op::MEM) || v.is(Op::STORAGE) || v.is(Op::CALLDATALOAD) || v.is(Op::SHA3)) return false;
        return std::any_of(v.args().begin(), v.args().end(), at_turn);
    }
    // a word a name stands for (name_buffer_words)
    bool named_word(Value v) {
        return (!calldata_only && (buffer_word(v) || wide_parts(v))) || wide_returned(v) || wide_cd(v) || element_cd(v);
    }
    // v may read one
    static bool reads_named(Value v) { return v.has_flags(F_MEM | F_CALLDATA | F_STATE | F_STORAGE); }
    // (r12) A narrower one that a line which would print long (kLongLine)
    // reads twice or more: named as the wide ones - the copy of an array
    // inside what encodes it, `mem[_25 + 2 * ceil32(n) + 1344 len ceil32(n) +
    // 416] = mem[_25 + ceil32(n) + 480 len ceil32(n) + 416]` with its length
    // n, `cd[_param1 + cd[_param1 + 100] + 4]`, four times (long_line_: the
    // line named is one; its words' places in it)
    Value long_line_;
    static bool any_cd(Value v) { return v.is(Op::CALLDATALOAD, 1) && !v[0].is_small(); }
    bool twice_in_long(Value v) {
        if (long_line_.nil() || !any_cd(v) || widths_.of(v) < kMinTwice) return false;
        Memo<Value, u32> memo;
        return times_in(long_line_, v, memo) > 1;
    }
    // the times v stands in e (kMaxTimes at most)
    static u32 times_in(Value e, Value v, Memo<Value, u32>& memo) {
        constexpr u32 kMaxTimes = 1u << 16;
        if (e == v) return 1;
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_CALLDATA)) return 0;
        if (const u32* n = memo.find(e)) return *n;
        check_stack();
        u32 n = 0;
        for (Value a : e.args()) n = std::min(kMaxTimes, n + times_in(a, v, memo));
        memo.put(e, n);
        return n;
    }
    // whether the line l prints longer than kLongLine, about
    bool prints_long(Value l) {
        u64 w = 2 + 4 * u64(depth_) + 3;
        for (Value a : l.args()) w += a.is_list() ? 0 : widths_.of(a);
        return w > kLongLine;
    }
    // (r6 46) the word of a buffer whose low n bytes (0 < n < 32) the read v
    // is - `mem[_155 + 876 len 20]`, the bytes of an address field of a
    // struct copied at the free pointer: the word at _155 + 864 -; NIL when
    // v is no such read
    static Value sliced_word(Value v) {
        if (!v.is(Op::MEM, 1) || !v[0].is(Op::RANGE, 2) || !v[0][1].is_small()) return Value();
        const i64 n = v[0][1].small_val();
        if (n <= 0 || n >= 32) return Value();
        const Value w = mk(Op::MEM, mk(Op::RANGE, alg::add(v[0][0], Value::small(n - 32)), Value::small(32)));
        return buffer_word(w) ? w : Value();
    }
    // (r6 46) in byte parts (a DATA's, a SHA3's), part i zeroes and part i +
    // 1 a word's low bytes with them reaching back to the word's start - the
    // word cast as a whole word, `Bytes(12, 0), mem[_155 + 876 len 20]` that
    // prints `address(mem[_155 + 864])` -: that word (NIL: none)
    static Value padded_word(std::span<const Value> parts, usize i) {
        if (i + 1 >= parts.size()) return Value();
        const Value z = parts[i], v = parts[i + 1];
        if (!z.is(Op::SIZED, 2) || !z[0].is_small() || z[1] != Value::small(0)) return Value();
        const Value w = sliced_word(v);
        return !w.nil() && z[0].small_val() >= 32 - v[0][1].small_val() ? w : Value();
    }
    // (r12) the word of a buffer v is the low bits of, `address(mem[_31 + 288])` (NIL:
    // none)
    static Value cast_word(Value v) {
        const bool cast = v.is(Op::MASK_SHL, 4) && v[1] == Value::small(0) && v[2] == Value::small(0) && buffer_word(v[3]);
        return cast ? v[3] : Value();
    }
    // v reads a word of a buffer
    static bool reads_buffer_word(Value v) {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM)) return false;
        if (buffer_word(v)) return true;
        for (Value a : v.args())
            if (reads_buffer_word(a)) return true;
        return false;
    }
    // The words of buffers e reads inside a memory place - a word's, a byte
    // string's, a write's (in: e is in one) - or hashes, the innermost
    // first. False when e reads a slice of fewer than 32 bytes at a place
    // that reads one (`mem[mem[t] len 1] << 248`, the top of a word: a form
    // of its own, the line left as the rounds wrote it).
    bool place_words(Value e, bool in, SmallVec<Value, 4>& out, MemoSet<Value>& seen_in, MemoSet<Value>& seen_out) {
        if (!(e.is_expr() || e.is_list()) || !reads_named(e)) return true;
        if (!(in ? seen_in : seen_out).add(e)) return true;
        check_stack();
        auto take = [&](Value w) {
            if (w.is(Op::SIZED, 2) && w[0] == Value::small(32)) w = w[1];
            if ((named_word(w) || twice_in_long(w)) && std::find(out.begin(), out.end(), w) == out.end()) out.push_back(w);
        };
        if (e.is(Op::MEM, 1)) {
            if (e[0].is(Op::RANGE, 2) && e[0][1].is_small() && e[0][1].small_val() < 32 && reads_buffer_word(e[0]))
                return false;
            if (!place_words(e[0], true, out, seen_in, seen_out)) return false;
        } else if (e.is(Op::RETURNDATA_BYTES, 3)) {
            // (r12: its place, the offsets it is made of)
            if (!place_words(e[1], true, out, seen_in, seen_out) || !place_words(e[2], in, out, seen_in, seen_out)) return false;
        } else {
            for (Value a : e.args()) {
                if (!place_words(a, in, out, seen_in, seen_out)) return false;
                if (e.is(Op::SHA3)) {
                    take(a);
                    // (r6 46: an operand that is a word's low bytes - an
                    // address hashed into a key: that word)
                    if (const Value w = sliced_word(a); !w.nil()) take(w);
                }
            }
        }
        // (r8) - and a word of a buffer read where a value stands (a test,
        // an operand): the rounds put the variable's read where it was read
        // wherever the floors showed the word unchanged - so that the memory
        // pass may read through it, on a path that knows more (a length a
        // check fixed) - and the reads it left are as many references to
        // memory as the variable had readers; named here, where a line
        // reads one (read once in the end: put back)
        // Not in a line the trace has twice or more (expr_words_) - the
        // lines two branches go on with, which the folder writes once after
        // the if when they are the same in both: a name one path holds for
        // the word and the other doesn't would make them two (aave311's
        // SupplyLogic: `mem[_8 + 896] = _34 + 1` on one path of a loop's
        // body, `mem[_8 + 896] = mem[_8 + 896] + 1` on three - the ending
        // the four shared split, the body nested three ifs deeper).
        // (r12) - and a word of calldata at an offset the calldata says, `cd[p +
        // cd[p + 32 * idx + 36] + 68]`, a field of an array's element: the
        // checks, the keys and the values read it where the code read the copy
        // it made of it in memory
        if (in && placed_word(e)) {
            if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
        } else if (in)
            take(e);
        else if (expr_words_ && named_word(e) && std::find(out.begin(), out.end(), e) == out.end())
            out.push_back(e);
        return true;
    }
    // (r8) the lines the trace holds in more than one place, and whether
    // the line now read may name the words of buffers it reads as values
    MemoSet<Value> repeated_lines_;
    bool expr_words_ = false;

public:
    void count_lines(Value trace) {
        repeated_lines(trace, repeated_lines_, false, [this](Value l) { count_sets(l); });
    }

private:
    // (r12) the variables the trace sets in one place, a SETVAR (sets_: 1)
    std::unordered_map<u64, u32> sets_;
    void count_sets(Value l) {
        if (l.is(Op::SETVAR, 2)) {
            ++sets_[l[0].raw()];
            return;
        }
        SmallVec<Value, 8> names, values;
        if (l.is(Op::WHILE, 4))
            setvars_of(l[3], names, values);
        else if (l.is(Op::IF) || l.is(Op::MERGED_IF) || l.is(Op::LOOP_PATH))
            return;
        else if (const EffectSummary& e = summary(l); !e.var_writes.nil())
            names.append(e.var_writes.args());
        for (Value n : names) sets_[n.raw()] += 2;
    }
    // (r12) line r, whose value a word's variable now stands in (from was the
    // value before), sets a name made for that value: what see_through reads
    // the name as, where the value reads no memory any more - the variables
    // new in it set in one place, what they are there is what they are
    // wherever the name is put
    void renew_made(Value r, Value from) {
        if (!made_values || !r.is(Op::SETVAR, 2) || r[1] == from) return;
        const auto it = made_values->find(r[0].raw());
        if (it == made_values->end() || it->second != from) return;
        const EffectSummary &s = summary(r[1]), &was = summary(from);
        if ((s.reads & S_MEM) || (s.reads_any & S_VARS)) return;
        if (!s.var_reads.nil())
            for (Value n : s.var_reads.args()) {
                bool old = false;
                if (!was.var_reads.nil())
                    for (Value x : was.var_reads.args()) old = old || x == n;
                if (!old && sets_[n.raw()] != 1) return;
            }
        it->second = r[1];
    }
    // l's words of buffers read as values get names (its own, or the names
    // that hold them): l stands once in the trace
    void expr_words_of(Value l) { expr_words_ = !repeated_lines_.contains(l); }
    // the words of buffers the line l (as the trace has it) reads in a
    // place or hashes (out; none when it reads a slice at such a place)
    void line_place_words(Value l, SmallVec<Value, 4>& out) {
        out.clear();
        if (!l.is_expr() || !reads_named(l) || !reads_words(l)) return;
        MemoSet<Value> si, so;
        bool ok = true;
        if (l.is(Op::SETMEM, 2)) {
            ok = place_words(l[0], true, out, si, so) && place_words(l[1], false, out, si, so);
            // (r6 46) a word's low bytes written whole - an address field of
            // a struct copied into a call's buffer, `mem[_2599 + 68] =
            // address(mem[_155 + 864])`: that word (named where a line
            // reads it again - the call's data: put back where read once)
            if (ok && !calldata_only && l[1].is(Op::DATA))
                for (usize i = 0; i + 1 < l[1].size(); ++i)
                    if (const Value w = padded_word(l[1].args(), i);
                        !w.nil() && std::find(out.begin(), out.end(), w) == out.end())
                        out.push_back(w);
            // (r12: or as a cast of the word)
            if (ok && !calldata_only && l[1].is(Op::SIZED, 2) && l[1][0] == Value::small(32))
                if (const Value w = cast_word(l[1][1]); !w.nil() && std::find(out.begin(), out.end(), w) == out.end()) out.push_back(w);
        } else {
            (void)map_line_exprs(l, [&](Value e, Pos pos) {
                if (ok && pos != Pos::Bytes) ok = place_words(e, false, out, si, so);
                return e;
            });
        }
        if (!ok) out.clear();
        // (a variable set to the word is its name - the entry the line makes
        // (line_words): no other is set before it)
        if (l.is(Op::SETVAR, 2) && named_word(l[1]))
            if (Value* at = std::find(out.begin(), out.end(), l[1]); at != out.end()) {
                SmallVec<Value, 4> rest;
                for (Value w : out)
                    if (w != l[1]) rest.push_back(w);
                out = rest;
            }
    }
    // those words named before l (anchor_: l); true when l reads one so -
    // its words of buffers written as the names that hold them
    bool name_buffer_words(Value l, Env& env, alg::Facts& fl, SmallVec<Value, 4>& before) {
        SmallVec<Value, 4> cs;
        expr_words_of(l);
        if (l.is(Op::SETMEM, 2) && prints_long(l)) long_line_ = l;
        line_place_words(l, cs);
        long_line_ = Value();
        expr_words_ = false;
        if (cs.empty()) return false;
        const usize n0 = before.size();
        for (Value c : cs) name_buffer_word(c, env, fl, before);
        for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
        return true;
    }
    // (data: a name for the bytes the printer decodes - data_names_)
    // (r12: a word of calldata's stands in them too: the same everywhere)
    void name_buffer_word(Value c, Env& env, alg::Facts& fl, SmallVec<Value, 4>& before, bool data = false) {
        data = data || c.is(Op::CALLDATALOAD);
        if (const Value n = env.word_of(c); !n.nil()) {
            if (data) data_names_.add(n);
            return;
        }
        if (const Value n = env.held(c); !n.nil()) {
            env.activate(n);
            if (data) data_names_.add(n);
            return;
        }
        if (!movable(Value(), c)) return;
        Value k;
        const Key2 key{c.raw(), anchor_.raw()};
        if (const Value* p = anchor_.nil() ? nullptr : word_names_.find(key)) {
            k = *p;
        } else {
            k = fresh_buf ? fresh_buf() : fresh();
            made.push_back(k);
            if (!anchor_.nil()) word_names_.put(key, k);
        }
        if (data) data_names_.add(k);
        Memo<Value, Value> memo;
        const Value sv = mk(Op::SETVAR, k, buffer_named(c, env, false, memo));
        before.push_back(sv);
        env.kill(summary(sv));
        env.set(k, c, true, Value(), true, true);
        if (c.is(Op::MEM, 1)) env.ends_at(k);
        fl = floor_transfer(fl, sv);
    }
    // e with the words of buffers the word entries hold written as their
    // names (top: e itself too; a name where bytes stand is their 32 bytes:
    // mk_like_checked keeps the width)
    // (slices: the low bytes of the words alone - r6 46, the bytes the
    // printer decodes)
    Value buffer_named(Value e, const Env& env, bool top, Memo<Value, Value>& memo, bool slices = false) {
        if (!(e.is_expr() || e.is_list()) || !reads_named(e)) return e;
        if (top && !slices && (named_word(e) || placed_word(e) || any_cd(e)))
            if (const Value n = env.word_of(e); !n.nil()) return n;
        // (r12) the low bytes of a word a call returned that a variable holds:
        // `require _14 == address(_14)`, a decoder's check of a value's type, not
        // `ext_call.return_data[_13 + _1 + 12 len 20]`
        if (top && !slices && e.is(Op::RETURNDATA_BYTES, 3) && e[2].is_small() && e[2].small_val() > 0 && e[2].small_val() < 32) {
            const Value w = mk(Op::RETURNDATA_BYTES, e[0], alg::add(e[1], Value::small(e[2].small_val() - 32)), Value::small(32));
            Value n = env.word_of(w);
            if (n.nil() && !w[1].is_small()) n = env.held(w);
            if (!n.nil()) return mk(Op::SIZED, e[2], n);
        }
        if (slices)
            if (const Value w = cast_word(e); !w.nil())
                if (const Value n = env.word_of(w); !n.nil()) return mk(Op::MASK_SHL, e[0], e[1], e[2], n);
        // (r6 46) a word's low bytes: the name's
        if (top)
            if (const Value w = sliced_word(e); !w.nil())
                if (const Value n = env.word_of(w); !n.nil()) return mk(Op::SIZED, e[0][1], n);
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        const std::span<const Value> parts = e.args();
        for (usize i = 0; i < parts.size(); ++i) {
            // (r6 46: in byte parts, a word cast whole - zeroes, then the
            // word's low bytes - is the name cast so: `address(_N)`; r12: in an
            // array's too)
            if (e.is(Op::DATA) || e.is(Op::SHA3) || e.is(Op::ARR))
                if (const Value w = padded_word(parts, i); !w.nil())
                    if (const Value k = env.word_of(w); !k.nil()) {
                        const i64 n = parts[i + 1][0][1].small_val(), z = parts[i][0].small_val() - (32 - n);
                        if (z > 0) args.push_back(mk(Op::SIZED, Value::small(z), Value::small(0)));
                        args.push_back(
                            mk(Op::SIZED, Value::small(32), mk(Op::MASK_SHL, Value::small(8 * n), Value::small(0), Value::small(0), k)));
                        changed = true;
                        ++i;
                        continue;
                    }
            const Value n = buffer_named(parts[i], env, true, memo, slices);
            changed |= n != parts[i];
            args.push_back(n);
        }
        const Value r = !changed ? e : e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        memo.put(e, r);
        return r;
    }

    // (r12) e with the words of the calldata a word entry holds written as its
    // name - `cd[_27 + _28 + _param1 + 36]`, the length of an array in an array,
    // named for the copy of its content - wherever a line reads them, a value or
    // the bytes the printer decodes: no name is made for those, and the same
    // chain of offsets printed whole in each of them (c00785: a dozen lines of
    // `ceil32(cd[_param1 + cd[32 * idx + _param1 + 36] + cd[...] + 36])`). Not
    // in the arithmetic of a check before the line, in which lot 8's SafeMath
    // finds the line's.
    Value calldata_named(Value e, const Env& env, Memo<Value, Value>& memo) const {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_CALLDATA)) return e;
        if (any_cd(e))
            if (const Value n = env.word_of(e); !n.nil()) return n;
        if (arith_op(e) && raw_checks_.contains(e)) return e;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = calldata_named(a, env, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = !changed ? e : e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        memo.put(e, r);
        return r;
    }

    // ---- naming: the words of buffers in the bytes the printer decodes (r8) ----
    //
    // The data of a call, a log, a return or a revert makes no name
    // (reads_words): a word of a buffer read there - a field of a struct a
    // call returned, the length of bytes it returned - printed as the raw
    // read wherever those bytes hold it. Two cases get the name the code
    // had for it (a variable set to the read, which the rounds put where it
    // was read once nothing wrote between the two):
    //  - a word the line's bytes read twice or more - a length, in its
    //    word and in the slice and the padding it measures: `return 32,
    //    mem[_7 + 128], ext_call.return_data[_7 + 32 len mem[_7 + 128]],
    //    Bytes(ceil32(mem[_7 + 128]) - mem[_7 + 128], 0)` is `return
    //    Array(len=_2, data=ext_call.return_data[_7 + 32 len _2])` once the
    //    length is a word the printer reads an array from;
    //  - a word both branches of an if read in such bytes before anything
    //    that may write it - the argument two calls share, read before the
    //    test: one name set before the if.
    // A name read once in the end is put back, as the others.
    MemoSet<Value> data_names_;  // (the names that stand in those bytes)
    // (r9) The variable of the trace that holds a word of a buffer where a
    // line's decoded bytes read it - the word the rounds wrote where the
    // variable was read, wherever the floors show it unchanged - stands in
    // those bytes, as where a value stands (place_words): c00683's call,
    // `args ..., 0, _102, mem[_18 + 196 len ...]` (an array's length, `_102
    // = mem[ceil32(_1) + 224]`), not `mem[ceil32(_1) + 224]` once round 8's
    // floors showed the word unchanged. Not in a line the trace has twice
    // (the endings two branches share: repeated_lines_).
    bool data_held_ = false;
    MemoSet<Value> raw_checks_;  // (r12: what the checks walked read, as this pass left it - operands_named)
    // (r12: what a function returns: any name's word)
    bool data_any_ = false;
    // the whole words of buffers the bytes of the data line l hold (out:
    // each once; times: how many places of those bytes read it)
    static void data_words(Value l, SmallVec<Value, 4>& out, SmallVec<u32, 4>& times) {
        if (!l.is_expr() || !reads_named(l) || reads_words(l)) return;
        SmallVec<Value, 4> whole;
        (void)map_line_exprs(l, [&](Value e, Pos pos) {
            if (pos != Pos::Bytes) return e;
            auto take = [&](Value w) {
                if (w.is(Op::SIZED, 2) && w[0] == Value::small(32)) w = w[1];
                if ((buffer_word(w) || returned_word(w)) && std::find(whole.begin(), whole.end(), w) == whole.end()) whole.push_back(w);
            };
            if (e.is(Op::DATA))
                for (Value a : e.args()) take(a);
            else
                take(e);
            return e;
        });
        for (Value w : whole) {
            u32 n = 0;
            (void)map_line_exprs(l, [&](Value e, Pos pos) {
                if (pos == Pos::Bytes) n += count_of(e, w);
                return e;
            });
            out.push_back(w);
            times.push_back(n);
        }
    }
    // (r12) the words of calldata at an offset the calldata says (wide_cd) that
    // those bytes read wherever it is - in a slice's offset, its length -, the
    // innermost first
    void data_cd_words(Value l, SmallVec<Value, 4>& out, SmallVec<u32, 4>& times) {
        if (!l.is_expr() || !l.has_flags(F_CALLDATA) || reads_words(l)) return;
        SmallVec<Value, 4> found;
        MemoSet<Value> seen;
        const auto find = [&](auto&& self, Value e) -> void {
            if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_CALLDATA) || !seen.add(e)) return;
            check_stack();
            for (Value a : e.args()) self(self, a);
            if (wide_cd(e)) found.push_back(e);
        };
        (void)map_line_exprs(l, [&](Value e, Pos pos) {
            if (pos == Pos::Bytes) find(find, e);
            return e;
        });
        for (Value w : found) {
            if (std::find(out.begin(), out.end(), w) != out.end()) continue;
            u32 n = 0;
            (void)map_line_exprs(l, [&](Value e, Pos pos) {
                if (pos == Pos::Bytes) n += count_of(e, w);
                return e;
            });
            out.push_back(w);
            times.push_back(n);
        }
    }
    static u32 count_of(Value e, Value w) {
        if (e == w) return 1;
        if (!(e.is_expr() || e.is_list()) || !reads_named(e)) return 0;
        check_stack();
        u32 n = 0;
        for (Value a : e.args()) n += count_of(a, w);
        return n;
    }
    // (r12) A name made for a line before - for a place it writes, a test - or a
    // variable of the trace that holds such a word stands in those bytes too,
    // wherever they read it: in a length or a place as well as whole
    // (c00593's getRewardsDistribution: `32 * _7 + 160` and `mem[_6 + 160 len
    // 32 * _7]` of the returned bytes, `_7` the length the lines before place
    // the array with), and at a constant address (`mem[t + 64 len t - _2]`, _2
    // the free pointer the bytes were put at). In a line the trace has in
    // more than one place, only
    // where each place has the same one: the first place walked says which; a
    // word another place has by another name, or by none, is noted (apart) and
    // the walk made again with the word left as it is in that line.
public:
    MemoSet<Key2> apart;        // (line, word): not named there
    bool walk_again = false;    // (one was found on this walk)
private:
    Value data_line_;           // (the line whose reads are named, as the trace has it)
    Memo<Key2, Value> first_names_;
    Value name_here(Value w, const Env& env) {
        const Value n = env.word_of(w);
        if (!n.nil() && (data_any_ || data_names_.contains(n))) return n;
        const Value h = n.nil() ? env.held(w) : n;
        return data_any_ ? h : in_each_place(w, h);
    }
    // (n: what holds the read w here, or NIL)
    Value in_each_place(Value w, Value n) {
        if (data_held_) return n;
        const Key2 key{data_line_.raw(), w.raw()};
        if (apart.contains(key)) return Value();
        const Value* first = first_names_.find(key);
        if (!first) {
            first_names_.put(key, n.nil() ? None : n);
            return n;
        }
        if (*first == None) return Value();  // (none there: none here)
        if (*first == n) return n;
        apart.add(key);
        walk_again = true;
        return Value();
    }
    // e with the words of buffers a data name holds here written as it
    // (r9: or the variable of the trace that holds the word here - data_held_;
    // r12: or another name - name_here)
    Value data_named(Value e, const Env& env, Memo<Value, Value>& memo) {
        if (!(e.is_expr() || e.is_list()) || !reads_named(e)) return e;
        if (snapshot(e)) {
            if (const Value n = name_here(e, env); !n.nil()) return n;
        } else if (const bool word = returned_word(e); word || e.is(Op::CALLDATALOAD, 1)) {
            // (one a call returned as the checks before the line read it, however
            // short: the operand of a product they check)
            if (const Value n = env.word_of(e); !n.nil() && (data_any_ || data_names_.contains(n) || (word && data_held_))) return n;
            if (data_held_ && (word || named_word(e)))
                if (const Value n = env.held(e); !n.nil()) return n;
        }
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = data_named(a, env, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = !changed ? e : e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        memo.put(e, r);
        return r;
    }
    // (r12) A word of those bytes that is computed from words of buffers - an
    // event's fee, `mem[_9 + 192] * _8 / 10^18 * mem[_9 + 256] / 10^18`, the
    // fields read before the writes the bytes are made of, which the floors
    // show left them - reads each as the name that holds it here, made by the
    // lines before (word_of) or the trace's (held): the arithmetic as the
    // line that wrote it has it. e: a word (not a place, nor bytes copied);
    // op: it is an operand, or a word of the line itself (a log's topic, a
    // call's address or value). Not in a line the trace has twice
    // (data_held_).
    Value operands_named(Value e, bool op, const Env& env) const {
        if (!e.is_expr() || !e.has_flags(F_MEM)) return e;
        if (op) {
            auto name_of = [&](Value w) {
                const Value n = env.word_of(w);
                return n.nil() ? env.held(w) : n;
            };
            if (buffer_word(e)) {
                const Value n = name_of(e);
                return n.nil() ? e : n;
            }
            // (a word's low bytes: the name's)
            if (const Value w = sliced_word(e); !w.nil()) {
                const Value n = name_of(w);
                return n.nil() ? e : mk(Op::MASK_SHL, Value::small(8 * e[0][1].small_val()), Value::small(0), Value::small(0), n);
            }
        }
        const bool word = info(e.op()).sort == Sort::Word || info(e.op()).sort == Sort::Bool;
        if (!(e.is(Op::DATA) || e.is(Op::SIZED, 2) || (word && alg::is_pure(e.op())))) return e;
        // (as it is where a check before it reads the same arithmetic so: lot
        // 8's SafeMath finds the one in the other)
        if (arith_op(e) && raw_checks_.contains(e)) return e;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (u32 i = 0; i < e.size(); ++i) {
            const Value a = e[i], n = e.is(Op::SIZED) && i == 0 ? a : operands_named(a, word, env);
            changed |= n != a;
            args.push_back(n);
        }
        if (!changed) return e;
        return e.is(Op::ADD) ? alg::add(args.span()) : e.is(Op::MUL) ? alg::mul(args.span()) : mk_like_checked(e, args.span());
    }
    // (r12) e with the words made of a buffer's bytes (wide_parts) written as the
    // names that hold them, in the data and the topics as well - the id an event
    // is about, the one the function returns: nothing is decoded from such a word
    Value bytes_named(Value e, const Env& env, Memo<Value, Value>& memo) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return e;
        if (wide_parts(e))
            if (const Value n = env.word_of(e); !n.nil()) return n;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = bytes_named(a, env, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = !changed ? e : e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        memo.put(e, r);
        return r;
    }
    // ---- naming: the bytes of a word a variable holds (r12) ----
    //
    // The rounds put the word where the variable set to it was read, and a
    // mask of a word of memory reads as the narrower slice: an address the
    // code keeps in `_26 = mem[32 * s + 160]` printed `mem[32 * s + 172 len
    // 20]` wherever it is tested, hashed or passed on. Where the variable
    // still holds the word (a whole entry), such a read is its low bytes,
    // `address(_26)`; bytes above them - a selector at the top of a word,
    // `mem[_11 + 32 len 4] << 224` - are its fields, `Mask(32, 224, _17)`.
    // Likewise those of a value that ends with a slice, a word
    // whose first bytes are known: `uint16(_7)` where `_7 = key.length << 56 |
    // uint56(mem[q + 192 len 7])`, not `mem[q + 197 len 2]`
    // (RSASHA256Algorithm's verify, a length read twenty times).

    // the bytes of memory the low bytes of v are: a read of at most 32 bytes
    // (v itself, a mask of its low bytes, an OR whose other parts leave its bits
    // zero); NIL: none
    static Value low_slice(Value v) {
        if (v.is(Op::MEM, 1)) {
            const bool ok = v[0].is(Op::RANGE, 2) && v[0][1].is_small() && v[0][1].small_val() > 0 && v[0][1].small_val() <= 32;
            return ok ? v : Value();
        }
        if (v.is(Op::MASK_SHL, 4)) {
            const alg::MaskShl m = alg::mask_view(v);
            if (!m.concrete() || m.ioff() != 0 || m.ishl() != 0 || m.isize() % 8 != 0) return Value();
            const Value w = low_slice(m.x);
            if (w.nil()) return w;
            const i64 n = w[0][1].small_val(), k = m.isize() / 8;
            return k >= n ? w : mk(Op::MEM, mk(Op::RANGE, alg::add(w[0][0], Value::small(n - k)), Value::small(k)));
        }
        if (!v.is(Op::OR)) return Value();
        Value w;
        for (Value a : v.args())
            if (const Value x = low_slice(a); !x.nil()) {
                if (!w.nil()) return Value();
                w = x;
            }
        if (w.nil()) return w;
        const i64 bits = 8 * w[0][1].small_val();
        for (Value a : v.args()) {
            if (low_slice(a) == w) continue;
            const alg::MaskShl m = alg::mask_view(a);
            const bool above = a.is_int() ? alg::mask(bits, 0, 0, a) == Value::small(0) : m.concrete() && m.lo() >= bits;
            if (!above) return Value();
        }
        return w;
    }
    // byte parts, zeroes and a variable's low bytes that make a word with the
    // last of them as that word: the variable cast; its high bytes and the
    // zeroes after them (tops: those parts, by their place) likewise
    static SmallVec<Value, 8> cast_words(const SmallVec<Value, 8>& parts, const SmallVec<u32, 4>& tops) {
        const auto zeros = [](Value z) {
            return z.is(Op::SIZED, 2) && z[0].is_small() && z[1] == Value::small(0) ? z[0].small_val() : 0;
        };
        SmallVec<Value, 8> out;
        i64 taken = 0;  // (of the next part, zeroes)
        for (u32 i = 0; i < parts.size(); ++i) {
            Value x = parts[i];
            if (taken) {
                if (zeros(x) == taken) {
                    taken = 0;
                    continue;
                }
                x = mk(Op::SIZED, Value::small(zeros(x) - taken), Value::small(0));
                taken = 0;
            }
            const i64 n = x.is(Op::SIZED, 2) && x[0].is_small() ? x[0].small_val() : 0;
            const i64 z = out.empty() ? 0 : zeros(out[out.size() - 1]);
            if (n > 0 && n < 32 && x[1].is_name() && z + n >= 32) {
                out.pop_back();
                if (z + n > 32) out.push_back(mk(Op::SIZED, Value::small(z + n - 32), Value::small(0)));
                out.push_back(mk(Op::SIZED, Value::small(32), alg::mask(8 * n, 0, 0, x[1])));
            } else if (n > 0 && n < 32 && i + 1 < parts.size() && zeros(parts[i + 1]) >= 32 - n &&
                       std::find(tops.begin(), tops.end(), i) != tops.end()) {
                taken = 32 - n;
                out.push_back(mk(Op::SIZED, Value::small(32), alg::mask(8 * n, 0, 8 * taken, x[1])));
            } else {
                out.push_back(x);
            }
        }
        return out;
    }
    Value low_named(Value e, Pos pos, const Env& env, Memo<Value, Value> (&memo)[2]) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return e;
        if (pos == Pos::Any) pos = mem::is_bytes(e) ? Pos::Bytes : Pos::Word;
        if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2) && e[0][1].is_small() && e[0][1].small_val() > 0 && e[0][1].small_val() < 32) {
            const i64 n = e[0][1].small_val();
            const auto [holds, below] = env.slice_of(e[0][0], n);
            if (const Value k = in_each_place(e, holds); !k.nil()) {
                // (as bytes, its low ones: the name, cast_words' to cast)
                if (pos == Pos::Bytes) return mk(Op::SIZED, e[0][1], below ? alg::mask(8 * n, 8 * below, -8 * below, k) : k);
                return alg::mask(8 * n, 8 * below, -8 * below, k);
            }
        }
        Memo<Value, Value>& m = memo[pos == Pos::Bytes];
        if (const Value* r = m.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        SmallVec<u32, 4> tops;  // (the parts now the high bytes of a variable)
        bool changed = false, arr = false;
        for (u32 i = 0; i < e.size(); ++i) {
            const Value n = low_named(e[i], e.is_list() ? Pos::Word : operand_pos(e.op(), i, e.size()), env, memo);
            if (n != e[i] && e[i].is(Op::MEM, 1) && n.is(Op::SIZED, 2) && !n[1].is_name()) tops.push_back(i);
            changed |= n != e[i];
            arr |= n.is(Op::ARR);
            args.push_back(n);
        }
        Value r = e;
        if (changed && (e.is(Op::DATA) || e.is(Op::SHA3)) && !arr) {
            const Value d = mem::concat(cast_words(args, tops).span());
            r = e.is(Op::DATA) ? d : d.is(Op::DATA) ? mk(Op::SHA3, d.args()) : mk(Op::SHA3, d);
        } else if (changed && e.is(Op::ARR) && args.size() > 2) {
            // (an array's data, past the words of its length)
            SmallVec<Value, 8> all, data;
            SmallVec<u32, 4> high;
            for (u32 i = 0; i < args.size(); ++i) (i < 2 ? all : data).push_back(args[i]);
            for (u32 i : tops)
                if (i >= 2) high.push_back(i - 2);
            for (Value x : cast_words(data, high)) all.push_back(x);
            r = mk_like_checked(e, all.span());
        } else if (changed) {
            r = e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        }
        m.put(e, r);
        return r;
    }
    // an expression, a line (its traces as they are, no WHILE) read so
    Value low_value(Value e, const Env& env) {
        if (!env.any_end() || !e.has_flags(F_MEM)) return e;
        Memo<Value, Value> memo[2];
        const Value r = low_named(e, Pos::Word, env, memo);
        return r == e ? e : simplify_word(r);
    }
    Value low_line(Value l, const Env& env) {
        if (!env.any_end() || !l.has_flags(F_MEM)) return l;
        Value r;
        if (l.is(Op::IF) || l.is(Op::MERGED_IF)) {
            const Value c = low_value(l[0], env);
            if (c == l[0]) return l;
            SmallVec<Value, 3> a(l.args());
            a[0] = c;
            r = mk_like(l, a.span());
        } else {
            Memo<Value, Value> memo[2];
            r = map_line_exprs(l, [&](Value e, Pos pos) { return low_named(e, pos, env, memo); });
            if (r == l) return l;
            if (const Value q = simplify_line(r); !q.nil()) r = q;
        }
        cx().pcs.inherit(r, l);
        if (!data_held_) repeated_lines_.add(r);
        return r;
    }

    // (r12) The bytes the printer decodes, 12 zero bytes then 20 of memory at
    // q in them - the word at q - 12 cast to an address, as the memory pass
    // writes it - as that word where the floors say q is at least 12:
    // `address(mem[_7 + ceil32(n) - 68])`, not `Bytes(12, 0), mem[_7 +
    // ceil32(n) - 56 len 20]`. (q a sum with 12 or more: the printer's own
    // reading, exp.cpp address_word_at.) The same bytes: the word's top 12
    // are masked off whatever memory holds there.
    Value address_words(Value d, const alg::Facts& fl) {
        if (!d.is_expr() || !d.has_flags(F_MEM) || !(d.is(Op::DATA) || d.is(Op::ARR))) return d;
        check_stack();
        SmallVec<Value, 8> out;
        bool changed = false;
        // q is at least 12 (what it is without its constant, where that is
        // less than none: a sum that doesn't wrap)
        const auto past = [&](Value q) {
            const auto [base, c] = without_constant(q);
            if (base.nil() || c >= 12) return false;
            return c < 0 ? alg::range(base, alg::Top::Memory, &fl).lo >= EvmInt(12 - c)
                         : alg::range(q, alg::Top::Memory, &fl).lo >= EvmInt(12);
        };
        for (u32 i = 0; i < d.size(); ++i) {
            const Value x = d[i], y = i + 1 < d.size() ? d[i + 1] : Value();
            // (an array's data past its length, the first)
            if ((i > 0 || d.is(Op::DATA)) && x.is(Op::SIZED, 2) && x[0] == Value::small(12) && x[1] == Value::small(0) && y.is(Op::MEM, 1) &&
                y[0].is(Op::RANGE, 2) && y[0][1] == Value::small(20) && past(y[0][0])) {
                const Value at = alg::sub(y[0][0], Value::small(12));
                const Value w = alg::mask(160, 0, 0, mk(Op::MEM, mk(Op::RANGE, at, Value::small(32))));
                // (the masked word as it is: not a form the algebra made another)
                if (w.is(Op::MASK_SHL, 4) && w[3].is(Op::MEM, 1)) {
                    out.push_back(mk(Op::SIZED, Value::small(32), w));
                    changed = true;
                    ++i;
                    continue;
                }
            }
            const Value n = address_words(x, fl);
            changed |= n != x;
            out.push_back(n);
        }
        return !changed ? d : out.size() == 1 && d.is(Op::DATA) ? out[0] : mk_like(d, out.span());
    }

    // the words of buffers the data lines of block read whole before
    // anything that may write them, on the path its lines are (no branch
    // entered)
    void first_data_words(Value block, const alg::Facts& fl, SmallVec<Value, 4>& out) const {
        if (!block.is_list()) return;
        EffectSummary seen;
        u32 budget = kHoistLines;
        for (Value x : block.args()) {
            if (budget-- == 0 || !x.is_expr()) return;
            SmallVec<Value, 4> ws;
            SmallVec<u32, 4> times;
            data_words(x, ws, times);
            for (Value w : ws)
                if (std::find(out.begin(), out.end(), w) == out.end() && !changes(seen, summary(w), &fl)) out.push_back(w);
            const EffectSummary& sx = summary(x);
            if (sx.control & C_ENDS) return;
            seen = combine(seen, sx, true);
        }
    }

    // the reads of words at constant addresses in e (not in a storage
    // slot: the storage's forms read their sums)
    static void word_reads(Value e, SmallVec<Value, 4>& out) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM) || e.is(Op::STORAGE)) return;
        check_stack();
        if (word_read(e)) {
            if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
            return;
        }
        for (Value a : e.args()) word_reads(a, out);
    }
    static bool is_log(Value l) {
        return l.is(Op::LOG0) || l.is(Op::LOG1) || l.is(Op::LOG2) || l.is(Op::LOG3) || l.is(Op::LOG4);
    }
    // a line whose reads of words get names: not the data of a call, a log,
    // a return or a revert (byte strings the printer decodes: a name made
    // by another line stands in them, none is made for them)
    static bool reads_words(Value l) {
        switch (l.op()) {
            case Op::CALL:
            case Op::CALLCODE:
            case Op::DELEGATECALL:
            case Op::STATICCALL:
            case Op::CREATE:
            case Op::CREATE2:
            case Op::LOG0:
            case Op::LOG1:
            case Op::LOG2:
            case Op::LOG3:
            case Op::LOG4:
            case Op::RETURN:
            case Op::REVERT: return false;
            default: return true;
        }
    }
    // e's reads of words named by variables set before the line (what the
    // line reads is read before its effects); each name with the floor of
    // its word (fl: the lines after it write at the name)
    void name_words(Value e, Env& env, alg::Facts& fl, SmallVec<Value, 4>& before) {
        SmallVec<Value, 4> cs;
        word_reads(e, cs);
        for (Value c : cs) name_word(c, env, fl, before);
    }
    // c, a read of a word, named by a variable set before the line. The
    // name is the line's (anchor_: the line as the trace has it): where
    // two branches go on with the same lines - the trace holds them in
    // each, the folder writes them once after the if - the same line
    // names the word the same in both, and the lines stay the same.
    void name_word(Value c, Env& env, alg::Facts& fl, SmallVec<Value, 4>& before) {
        if (!movable(Value(), c)) return;
        // (r12: named for a part of this line already, its place: one name, set once
        // - `mem[_28] = _446 - _28 - 32`)
        bool named = false;
        env.each_named([&](Value, Value v) { named = named || v == c; });
        if (named) return;
        Value k;
        const Key2 key{c.raw(), anchor_.raw()};
        if (const Value* p = anchor_.nil() ? nullptr : word_names_.find(key)) {
            k = *p;
        } else {
            k = fresh_word ? fresh_word() : fresh();
            made.push_back(k);
            if (!anchor_.nil()) word_names_.put(key, k);
        }
        const Value sv = mk(Op::SETVAR, k, c);
        before.push_back(sv);
        // (a name set again: what was known of its old value goes)
        env.kill(summary(sv));
        env.set(k, c, true);
        // (the name's floor: the word's as the facts have it, made of the
        // variables the positions next to it are made of - not those read
        // as their own floors, which says nothing against them)
        const Value wf = c[0][0].small_val() >= 0 ? fl.floor_of(u64(c[0][0].small_val())) : Value();
        fl = floor_transfer(fl, sv);
        if (!wf.nil() && alg::var_floor_key(k) && !fl.floor_of(k).nil()) fl = fl.without_floor(k).with_floor(k, wf);
    }

    // The name of a word is set before its first read: in each branch of an
    // if, a name of its own - and the lines the branches share, which the
    // folder writes once after the if, would differ by those names. A word
    // both branches read before anything that may write it is named once,
    // before the if: the read is the same there, nothing between changes
    // the word (the walks of the branches decide where the name stands,
    // with the floors of each line; a name they don't use is put back).
    static constexpr u32 kHoistLines = 400;  // (the lines looked at, per if)
    void hoist_words(Value l, Env& env, alg::Facts& fl, SmallVec<Value, 4>& before) {
        if (l.size() < 3 || !l[1].is_list() || !l[2].is_list() || !l[1].has_flags(F_MEM) || !l[2].has_flags(F_MEM)) return;
        if (only_fails(l[1]) || only_fails(l[2])) return;  // (one path goes on)
        SmallVec<Value, 4> ft, fe;
        u32 budget = kHoistLines;
        first_words(l[1], EffectSummary{}, fl, ft, budget);
        if (ft.empty()) return;
        first_words(l[2], EffectSummary{}, fl, fe, budget);
        for (Value w : ft) {
            if (std::find(fe.begin(), fe.end(), w) == fe.end()) continue;
            bool named = false;
            env.each_named([&](Value, Value v) { named = named || v == w; });
            if (!named) name_word(w, env, fl, before);
        }
    }
    // the words the lines of block read before anything that may write
    // them (seen: the effects of the lines before; fl: the floors at the
    // if), on every path that goes on: both branches of an if in it, the
    // one that goes on when the other ends
    static void first_words(Value block, EffectSummary seen, const alg::Facts& fl, SmallVec<Value, 4>& out, u32& budget) {
        if (!block.is_list()) return;
        check_stack();
        auto take = [&](Value w) {
            if (std::find(out.begin(), out.end(), w) == out.end() && !changes(seen, summary(w), &fl)) out.push_back(w);
        };
        auto add = [&](Value e) {
            SmallVec<Value, 4> ws;
            word_reads(e, ws);
            for (Value w : ws) take(w);
        };
        for (Value x : block.args()) {
            if (budget == 0) return;
            --budget;
            if (!x.is_expr()) continue;
            if ((x.is(Op::IF) || x.is(Op::MERGED_IF)) && x.size() >= 2) {
                add(x[0]);
                if (x.size() > 2 && x[1].is_list() && x[2].is_list()) {
                    // (a branch that only fails, or ends where the other
                    // goes on, shares no line with it)
                    const bool x1 = only_fails(x[1]), x2 = only_fails(x[2]);
                    const bool e1 = x1 != x2 ? x1 : ends(x[1]), e2 = x1 != x2 ? x2 : ends(x[2]);
                    SmallVec<Value, 4> f1, f2;
                    if (!(e1 && !e2)) first_words(x[1], seen, fl, f1, budget);
                    if (!(e2 && !e1)) first_words(x[2], seen, fl, f2, budget);
                    if (e1 && !e2) {
                        for (Value w : f2) take(w);
                    } else if (e2 && !e1) {
                        for (Value w : f1) take(w);
                    } else {
                        for (Value w : f1)
                            if (std::find(f2.begin(), f2.end(), w) != f2.end()) take(w);
                    }
                }
            } else if (x.is(Op::WHILE, 4)) {
                add(x[0]);
                add(x[3]);
            } else if (x.is(Op::STORE, 4)) {
                add(x[3]);
            } else if (x.is(Op::SETVAR, 2)) {
                if (!named_value(x[1])) add(x[1]);
            } else if (reads_words(x)) {
                (void)map_line_exprs(x, [&](Value e, Pos) {
                    add(e);
                    return e;
                });
            }
            const EffectSummary& s = summary(x);
            if (s.control & C_ENDS) return;
            seen = combine(seen, s, true);
        }
    }

    Value name_line(Value l, Env& env, alg::Facts& fl, SmallVec<Value, 4>& before) {
        if (!naming || !l.is_expr()) return l;
        if (long_only) return name_long(l, env, before);
        if (rounded_only) return name_rounded(l, env, before);
        if (hashes_only) return name_hashes(l, env, before);
        const usize n0 = before.size();
        if (l.is(Op::STORE, 4)) {
            name_in(l[3], env, fl, before);
            name_words(l[3], env, fl, before);
        } else if (l.is(Op::SETVAR, 2)) {
            // (a variable set to such a value is its name already)
            if (!named_value(l[1]) && !long_in(l[1], env)) {
                name_in(l[1], env, fl, before);
                name_words(l[1], env, fl, before);
            }
        } else {
            const bool words = reads_words(l);
            (void)map_line_exprs(l, [&](Value e, Pos) {
                name_in(e, env, fl, before);
                if (words) name_words(e, env, fl, before);
                return e;
            });
        }
        if (before.size() == n0) return l;
        Value r = subst_line(l, env);
        if (r != l) cx().pcs.inherit(r, l);
        for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
        return r;
    }

    // ---- naming: the base a line of rounded lengths repeats ----

    // the rounded terms (ceil32, floor32) an expression prints, each place
    // counted; the sums it reads, each place once (not a storage slot's)
    // (times: how many places print each sum; visits: a bound on the walk)
    static void rounded_parts(Value e, u32& rounded, SmallVec<Value, 16>& sums, SmallVec<u32, 16>& times, u32& visits) {
        if (!e.is_expr() || e.is(Op::STORAGE) || ++visits > 20000) return;
        check_stack();
        if (rounded_term(e)) ++rounded;
        if (e.is(Op::ADD)) {
            const auto it = std::find(sums.begin(), sums.end(), e);
            if (it == sums.end()) {
                sums.push_back(e);
                times.push_back(1);
            } else {
                ++times[usize(it - sums.begin())];
            }
        }
        for (Value a : e.args()) rounded_parts(a, rounded, sums, times, visits);
    }
    // whether the sum s has every term of the base b, each with its
    // coefficient
    // (r12, more: a rounded length counted more often than the base has it,
    // `p + 2 * ceil32(n) + 1344` of the base `p + ceil32(n)`)
    static bool holds_terms(const alg::Linear& s, const alg::Linear& b, bool more = false) {
        if (b.terms.size() > s.terms.size()) return false;
        for (const alg::LinTerm& t : b.terms)
            if (!same_part(s.coeff_of(t.term), t.coeff, more && rounded_term(t.term))) return false;
        return true;
    }
    static bool same_part(Value c, Value k, bool more) {
        return EvmInt(c) == EvmInt(k) || (more && c.is_small() && k.is_small() && k.small_val() > 0 && c.small_val() > k.small_val());
    }
    // e with the sums that hold the base b so, `more` than it has, as name
    // plus the rest
    static Value with_base(Value e, const alg::Linear& lb, Value name) {
        if (!e.is_expr() || e.is(Op::STORAGE)) return e;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            args.push_back(with_base(a, lb, name));
            changed |= args.back() != a;
        }
        const Value r = !changed ? e : e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        if (!r.is(Op::ADD)) return r;
        alg::Linear l = alg::with_multiples(alg::linear(r));
        if (!holds_terms(l, lb, true)) return r;
        for (alg::LinTerm& t : l.terms) t.coeff = (EvmInt(t.coeff) - EvmInt(lb.coeff_of(t.term))).value();
        return alg::add(name, alg::from_linear(l));
    }
    // A line that prints four rounded lengths or more (ceil32(len) ...) and
    // reads a base of positions twice or more - the terms two of its sums
    // share, two or more of them, one rounded (the buffer `p + ceil32(n)`
    // past a dynamic one) - gets the base named before it, read there and
    // wherever it still holds after: `_k + 64`, `_k + mem[_k + 32]` where
    // `p + ceil32(n) + 64` was written out each time (long_sum's names
    // need three terms; a base of two is named where a line repeats it) -
    // the base the most places read first, three at most
    // (wider: the bases some sum holds more than once - name, base, ...)
    bool name_rounded_exprs(SmallVec<Value, 4>& es, Env& env, SmallVec<Value, 4>& before, SmallVec<Value, 6>& wider) {
        bool made_one = false;
        // (the sums the run of checks right before the line reads: a base
        // of theirs named in the line alone would hide their arithmetic's
        // operands from lot 8's SafeMath - checked_parts)
        std::vector<alg::Linear> checked_sums;
        {
            MemoSet<Value> checked;
            checked_parts(checked);
            checked.each([&](Value x) {
                if (x.is(Op::ADD)) checked_sums.push_back(alg::linear(x));
            });
        }
        // (more: r12, once no base is left that the sums hold as it is -
        // holds_terms)
        bool more = false;
        for (u32 k = 0; k < 3; ++k) {
            u32 rounded = 0, visits = 0;
            SmallVec<Value, 16> sums;
            SmallVec<u32, 16> times;
            for (Value e : es) rounded_parts(e, rounded, sums, times, visits);
            if (rounded < 4 || sums.size() < 2) break;
            // (the sums' position terms, a loop's counter left out)
            std::vector<alg::Linear> lins;
            for (Value s : sums) {
                alg::Linear l = alg::linear(s);
                if (more) l = alg::with_multiples(l);
                alg::Linear p;
                for (const alg::LinTerm& t : l.terms)
                    if (position_term(t.term) && !counts(t.term)) p.terms.push_back(t);
                lins.push_back(std::move(p));
            }
            Value best;
            u64 most = 0;
            usize best_n = 0;
            // (r6 48: a sum the line reads twice is a base too, with itself -
            // an allocation's check, `if p + ceil32(n) + 160 > 2^64 - 1 or p +
            // ceil32(n) + 160 < p + 128`: named there, the next allocations'
            // checks read the name, as they did where a copy before them kept
            // the free pointer a name of the trace)
            for (usize i = 0; i < lins.size(); ++i)
                for (usize j = times[i] >= 2 ? i : i + 1; j < lins.size(); ++j) {
                    SmallVec<Value, 8> shared;
                    u32 r = 0;
                    for (const alg::LinTerm& t : lins[i].terms) {
                        const Value c = lins[j].coeff_of(t.term);
                        const bool up = more && rounded_term(t.term);
                        if (!same_part(c, t.coeff, up) && !same_part(t.coeff, c, up)) continue;
                        const bool ours = EvmInt(c) == EvmInt(t.coeff) || c.small_val() > t.coeff.small_val();
                        shared.push_back(alg::mul(ours ? t.coeff : c, t.term));
                        r += rounded_term(t.term);
                    }
                    if (shared.size() < 2 || !r) continue;
                    const Value b = alg::add(shared.span());
                    const alg::Linear lb = alg::linear(b);
                    usize n = 0;
                    for (usize m = 0; m < lins.size(); ++m)
                        if (holds_terms(lins[m], lb, more)) n += times[m];
                    // (the base the most places read: the buffer's, not a
                    // sum that one line repeats - then the most characters)
                    const u32 w = widths_.of(b);
                    const u64 saves = w > kNameWidth ? n * (w - kNameWidth) : 0;
                    if (n < 2 || n < best_n || (n == best_n && saves <= most) || !movable(Value(), b)) continue;
                    if (std::any_of(checked_sums.begin(), checked_sums.end(),
                                    [&](const alg::Linear& c) { return holds_terms(c, lb); }))
                        continue;
                    // (r12: nor one a padding is part of, `ceil32(_72) + ceil32(_83) -
                    // _83 + 32`: what is left would be the length's word taken from
                    // the sum's name)
                    if (std::any_of(lins.begin(), lins.end(), [&](const alg::Linear& c) { return holds_terms(c, lb) && pads(c, lb); })) continue;
                    best = b;
                    best_n = n;
                    most = saves;
                }
            if (best.nil()) {
                if (more) break;
                more = true;
                continue;
            }
            const Value name = sum_name(best);
            before.push_back(mk(Op::SETVAR, name, best));
            env.set(name, best, true);
            made_one = true;
            if (more) {
                wider.push_back(name);
                wider.push_back(best);
            }
            bool progress = false;
            for (Value& e : es) {
                Value n = put(e, env);
                if (more) n = with_base(n, alg::linear(best), name);
                progress |= n != e;
                e = n;
            }
            if (!progress) break;
        }
        return made_one;
    }
    // c takes from the sum b a length whose rounding is one of b's terms
    static bool pads(const alg::Linear& c, const alg::Linear& b) {
        for (const alg::LinTerm& t : b.terms) {
            if (!rounded_term(t.term) || t.term[2] != Value::small(0)) continue;
            const Value n = alg::sub(t.term[3], Value::small(31));
            for (const alg::LinTerm& x : c.terms)
                if (x.term == n && EvmInt(x.coeff).sign() < 0) return true;
        }
        return false;
    }
    // ---- naming: a length that is how far two pointers are apart (r12) ----
    //
    // The length of an encoding that ends where each of two paths left off,
    // `mem[_83] = _82 - _83 - 32`, once it is known stands wherever the code reads
    // that word again: `idx = _82 - _83 - 32`, `args mem[_82 + 96 len _82 - _83 -
    // 32]` - the difference of two places, for the reader to find out what it
    // is each time. The code has one variable for it: a name, set before the
    // first line that reads it, for a difference that is the length of some
    // bytes of memory and that two lines read.
    MemoSet<Value> lengths_, length_names_;  // (length_names_: the names of theirs)
    static bool reads_var(Value e, Value v) {
        if (e == v) return true;
        if (!e.is_expr() || !e.has_flags(F_VAR)) return false;
        check_stack();
        for (Value a : e.args())
            if (reads_var(a, v)) return true;
        return false;
    }
    // (a place written out counts as one too, `_93 - ceil32(_16) - ceil32(cd[...]) -
    // 192`: not what a length has past its own rounding, `_5 - floor32(_5)`)
    static bool places_apart(Value n) {
        if (!n.is(Op::ADD)) return false;
        const alg::Linear l = alg::linear(n);
        for (const alg::LinTerm& p : l.terms) {
            if (!p.term.is_name(NameKind::TMP) || EvmInt(p.coeff) != EvmInt(1)) continue;
            for (const alg::LinTerm& m : l.terms)
                if (EvmInt(m.coeff) == EvmInt(-1) &&
                    (m.term.is_name(NameKind::TMP) || (rounded_term(m.term) && !reads_var(m.term, p.term))))
                    return true;
        }
        return false;
    }
    // those the line l reads (es: its expressions) named before it; true when
    // it gets one
    bool name_lengths(Value l, SmallVec<Value, 4>& es, Env& env, SmallVec<Value, 4>& before) {
        if (lengths_.empty()) return false;
        SmallVec<Value, 4> found;
        MemoSet<Value> seen;
        const auto visit = [&](auto&& self, Value e) -> void {
            if (!e.is_expr() || !e.has_flags(F_VAR) || !seen.add(e)) return;
            check_stack();
            // (written with the base a line before got the name of)
            if (e.is(Op::RANGE, 2)) length_of(e);
            if (lengths_.contains(e)) {
                found.push_back(e);
                return;
            }
            for (Value a : e.args()) self(self, a);
        };
        for (Value e : es) visit(visit, e);
        if (found.empty()) return false;
        // (a variable set to it is its name; the operands of a check's
        // arithmetic stay as the checks have them: checked_parts)
        if (l.is(Op::SETVAR, 2) && l[1] == found[0]) return false;
        MemoSet<Value> checked;
        checked_parts(checked);
        bool made_one = false;
        for (Value v : found) {
            bool has = checked.contains(v) || !movable(Value(), v);
            env.each_named([&](Value, Value x) { has = has || x == v; });
            if (has) continue;
            // (in the data of a call, an event... a name read once stays too: `mem[_18
            // + 644 len _24]`, the padded bytes of a string, among the arguments)
            const Value name = fresh_made(v);
            if (!reads_words(l)) {
                made.pop_back();
                made_lengths.push_back(name);
            }
            length_names_.add(name);
            before.push_back(mk(Op::SETVAR, name, v));
            env.set(name, v, true);
            made_one = true;
        }
        if (made_one)
            for (Value& e : es) e = put(e, env);
        return made_one;
    }
    Value name_rounded(Value l, Env& env, SmallVec<Value, 4>& before) {
        SmallVec<Value, 4> es;
        if (l.is(Op::STORE, 4))
            es.push_back(l[3]);
        else
            (void)map_line_exprs(l, [&](Value e, Pos) {
                es.push_back(e);
                return e;
            });
        const usize n0 = before.size();
        SmallVec<Value, 6> wider;
        const bool apart = name_lengths(l, es, env, before);
        if (!name_rounded_exprs(es, env, before, wider) && !apart) return l;
        Value r = subst_line(l, env);
        for (usize k = 0; k + 1 < wider.size(); k += 2)
            r = map_line_exprs(r, [&](Value e, Pos) { return with_base(e, alg::linear(wider[k + 1]), wider[k]); });
        if (const Value q = simplify_line(r); !q.nil()) r = q;
        if (r != l) cx().pcs.inherit(r, l);
        for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
        return r;
    }

    // ---- naming: what a long line repeats (kLongLine) ----

    // a part a name may stand for: a word (not a name, a number, a byte
    // string; a read of 32 bytes or fewer is one)
    static bool word_part(Value e) {
        if (!e.is_expr()) return false;
        const Sort s = info(e.op()).sort;
        if (s == Sort::Word || s == Sort::Bool) return true;
        auto short_len = [](Value n) { return n.is_small() && n.small_val() > 0 && n.small_val() <= 32; };
        if (e.is(Op::MEM, 1)) return e[0].is(Op::RANGE, 2) && short_len(e[0][1]);
        if (e.is(Op::RETURNDATA_BYTES, 3)) return short_len(e[2]);
        if (e.is(Op::CALLDATA_BYTES, 2)) return short_len(e[1]);
        return false;
    }
    // the parts of e a name may stand in: not a storage slot's (the
    // storage's forms read it), not a hash's, not a byte string's (a word
    // written as bytes, SIZED, its word's)
    static bool goes_into(Value e) {
        if (!e.is_expr()) return false;
        switch (e.op()) {
            case Op::STORAGE:
            case Op::SHA3:
            case Op::MEM:
            case Op::RANGE:
            case Op::RETURNDATA_BYTES:
            case Op::CALLDATA_BYTES: return false;
            case Op::SIZED: {
                if (e.size() != 2 || !e[1].is_expr()) return false;
                const Sort w = info(e[1].op()).sort;
                return w == Sort::Word || w == Sort::Bool;
            }
            default: break;
        }
        const Sort s = info(e.op()).sort;
        return s == Sort::Word || s == Sort::Bool || s == Sort::Range;
    }
    static void post_order(Value e, MemoSet<Value>& seen, std::vector<Value>& post) {
        if (!e.is_expr() || !seen.add(e)) return;
        check_stack();
        if (goes_into(e))
            for (Value a : e.args()) post_order(a, seen, post);
        post.push_back(e);
    }
    static bool only_fails(Value t) {
        return t.is_list() && t.size() > 0 && (t[t.size() - 1].is(Op::REVERT) || t[t.size() - 1].is(Op::INVALID));
    }
    static void all_parts(Value e, MemoSet<Value>& parts) {
        if (!(e.is_expr() || e.is_list()) || !parts.add(e)) return;
        check_stack();
        for (Value a : e.args()) all_parts(a, parts);
    }
    // The parts the run of checks right before the line reads: lot 8's
    // SafeMath reads a run of checks, past lines that can't fail and change
    // nothing they read, then the line that uses the arithmetic they check -
    // a part of theirs named in that line alone would hide it there (named
    // before the checks, both read the name). A check: an IF one branch of
    // which only fails, before the line in its block or around it (the line
    // in the branch that goes on: the folder flattens it so), a REQUIRE.
    // arith (if given): the arithmetic those checks check - their
    // conditions' sums, products... where a word stands (not in a storage
    // slot, a hash, a memory place)
    void checked_parts(MemoSet<Value>& parts, MemoSet<Value>* arith = nullptr) const {
        auto check = [&](Value cond) {
            all_parts(cond, parts);
            if (arith) word_arith(cond, *arith);
        };
        for (usize f = frames_.size(); f-- > 0;) {
            const SmallVec<Value, 32>& out = *frames_[f].out;
            for (usize j = out.size(); j-- > 0;) {
                const Value x = out[j];
                if (!x.is_expr()) return;
                switch (x.op()) {
                    case Op::SETVAR:
                    case Op::SETMEM:
                    case Op::STORE:
                    case Op::SET:
                    case Op::LOG0:
                    case Op::LOG1:
                    case Op::LOG2:
                    case Op::LOG3:
                    case Op::LOG4: continue;
                    default: break;
                }
                if (x.is(Op::IF, 3) && ((only_fails(x[1]) && x[2].size() == 0) || (only_fails(x[2]) && x[1].size() == 0)))
                    check(x[0]);
                else if (x.is(Op::REQUIRE) && x.size() > 0)
                    check(x[0]);
                else
                    return;
            }
            // (the block's first lines: on in the IF around it, if a check)
            if (frames_[f].check.nil()) return;
            check(frames_[f].check);
        }
    }
    // an operation lot 8's SafeMath may read as checked arithmetic
    static bool arith_op(Value e) {
        if (!e.is_expr()) return false;
        switch (e.op()) {
            case Op::ADD:
            case Op::SUB:
            case Op::MUL:
            case Op::DIV:
            case Op::SDIV:
            case Op::MOD:
            case Op::SMOD:
            case Op::EXP: return true;
            default: return false;
        }
    }
    // the arithmetic of e where a word stands (goes_into)
    static void word_arith(Value e, MemoSet<Value>& out) {
        if (!e.is_expr()) return;
        check_stack();
        if (arith_op(e) && !out.add(e)) return;
        if (goes_into(e))
            for (Value a : e.args()) word_arith(a, out);
    }
    // a check: an IF one branch of which only fails, the other empty; a
    // REQUIRE
    static bool is_check(Value x) {
        if (x.is(Op::IF, 3)) return (only_fails(x[1]) && x[2].size() == 0) || (only_fails(x[2]) && x[1].size() == 0);
        return x.is(Op::REQUIRE) && x.size() > 0;
    }
    // (long_only) a check whose condition a check before it on every path
    // to it has - the lines before it in its block and in the blocks around
    // it, the IFs it is in: cleanup_conds drops it, decided by that one's
    // fact. Its condition is left as it is: a name in it would hide the
    // fact from them (c00005: `if not _82` printed again where `if not
    // stor[_721]` was dropped)
    bool dominated_check(Value cond) {
        for (const Frame& f : frames_) {
            if (!f.check.nil() && unname(f.check) == cond) return true;
            for (Value x : f.out->span())
                if (is_check(x) && unname(x[0]) == cond) return true;
        }
        return false;
    }
    // a read (of memory, calldata, storage, a call's return data...), its
    // mask: not arithmetic a check verifies
    static bool read_like(Value e) {
        if (!e.is_expr()) return true;
        switch (e.op()) {
            case Op::MEM:
            case Op::CALLDATALOAD:
            case Op::CALLDATA_BYTES:
            case Op::RETURNDATA_BYTES:
            case Op::STORAGE:
            case Op::BALANCE:
            case Op::EXTCODESIZE:
            case Op::EXTCODEHASH:
            case Op::BLOCKHASH: return true;
            case Op::MASK_SHL: return e.size() == 4 && read_like(e[3]);
            default: return false;
        }
    }
    static void checked_arith(Value e, MemoSet<Value>& out) {
        if (!e.is_expr() || !out.add(e)) return;
        check_stack();
        for (Value a : e.args()) checked_arith(a, out);
    }
    // The arithmetic the trace's checks read (an IF one branch of which
    // only fails, a REQUIRE: lot 8's SafeMath finds a check's arithmetic in
    // the line after it that uses the result): a part that is or holds such
    // arithmetic isn't named - the name would hide it from SafeMath where
    // the line reads it. (reads aren't: named before the check and the line
    // alike, both read the name)
    void collect_checked(Value v) {
        if (!(v.is_expr() || v.is_list())) return;
        check_stack();
        if (v.is_list()) {
            for (Value l : v.args()) collect_checked(l);
            return;
        }
        if (v.is(Op::IF, 3) && (only_fails(v[1]) || only_fails(v[2])))
            checked_arith(v[0], checked_ops_);
        else if (v.is(Op::REQUIRE) && v.size() > 0)
            checked_arith(v[0], checked_ops_);
        for (Value a : v.args())
            if (a.is_list()) collect_checked(a);
    }
    // (hashes_only) a check whose condition holds arithmetic the bytes the
    // printer decodes have too (collect_bytes_arith): as it is - lot 8's
    // SafeMath finds its operands, and their sum, as the line that uses it
    // has them, no name standing in those bytes
    bool kept_check(Value cond) {
        if (bytes_arith_.empty()) return false;
        MemoSet<Value> arith;
        word_arith(cond, arith);
        bool found = false;
        arith.each([&](Value r) { found = found || bytes_arith_.contains(r); });
        return found;
    }
    // the arithmetic the bytes the printer decodes have as their words - a
    // call's, a log's, a return's, a revert's data (hashes_only: no name
    // stands there) -, and that the checks check (word_arith: where a word
    // stands, not in a hash, a slot, a place)
    void collect_bytes_arith(Value v) {
        if (!(v.is_expr() || v.is_list())) return;
        check_stack();
        if (v.is_list()) {
            for (Value l : v.args()) collect_bytes_arith(l);
            return;
        }
        (void)map_line_exprs(v, [&](Value e, Pos pos) {
            if (pos == Pos::Bytes) bytes_arith(e, bytes_arith_);
            return e;
        });
        if ((v.is(Op::IF, 3) && (only_fails(v[1]) || only_fails(v[2]))) || (v.is(Op::REQUIRE) && v.size() > 0))
            word_arith(v[0], checked_words_);
        for (Value a : v.args())
            if (a.is_list()) collect_bytes_arith(a);
    }
    // (the words of a byte string, and of the hashes in them: a hash of
    // data the printer writes as its parts)
    static void bytes_arith(Value e, MemoSet<Value>& out) {
        if (!e.is_expr() || out.contains(e)) return;
        check_stack();
        if (arith_op(e)) out.add(e);
        if (e.is(Op::DATA) || e.is(Op::SIZED) || e.is(Op::SHA3) || goes_into(e))
            for (Value a : e.args()) bytes_arith(a, out);
    }
    // (r6 37) e with the names naming made for sums (made_values) written
    // as their values where those read no state a line may change - names,
    // call results, calldata: a name stands for its value wherever it is
    // put, and such a value holds there. What a line writes and reads, for
    // the decisions about what it changes: `mem[_6 + 352] = x`, _6 = _5 +
    // ceil32(n), leaves a hash of mem[_5 + 224 len n] as it is (the floors
    // know no name's value: the write read as anywhere, c00896's hash of a
    // permit's name printed twice)
    Value see_through(Value e) {
        if (!made_values || made_values->empty()) return e;
        if (e.is_name()) {
            auto it = made_values->find(e.raw());
            if (it == made_values->end()) return e;
            const Value v = see_through(it->second);
            constexpr u32 kState = S_MEM | S_MSIZE | S_STORAGE | S_TRANSIENT | S_ACCOUNT | S_GAS;
            return summary(v).reads & kState ? e : v;
        }
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
        if (const Value* r = see_memo_.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = see_through(a);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = !changed ? e : e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        see_memo_.put(e, r);
        return r;
    }
    // (r12) A line - its blocks' lines too - so: the line the rounds had,
    // before the names. What it writes is decided on it (line, line_words):
    // the floors know nothing of a name set to a sum of lengths - `_23 =
    // ceil32(_1) + 416` -, a write at `_23 + 64` lowered every word's floor,
    // the free pointer's with them, and past it no line's write was known to
    // leave a word alone: c00571's `_331`, the word at 352, named before a
    // loop that writes through _23 and lost at its head; the pointer's sums
    // written out from `mem[64]` in each line. (A loop's names, set in it:
    // its places are its own values again.)
    Value seen_line(Value v) {
        if (!made_values || made_values->empty() || !(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return v;
        if (v.is_expr() && !has(v.op(), LINE)) return see_through(v);
        if (const Value* r = seen_lines_.find(v)) return *r;
        check_stack();
        SmallVec<Value, 16> args;
        bool changed = false;
        for (u32 i = 0; i < v.size(); ++i) {
            const Value n = i == 0 && v.is(Op::SETVAR, 2) ? v[0] : seen_line(v[i]);
            changed |= n != v[i];
            args.push_back(n);
        }
        const Value r = !changed ? v : v.is_list() ? mk_like(v, args.span()) : mk_like_checked(v, args.span());
        seen_lines_.put(v, r);
        return r;
    }
    // (r12) What a line writes is decided with the floors alone, then, where
    // that would lose a floor or an entry, with the conditions of the tests
    // passed too (Path::tests): `mem[32 * n + 928] = x` leaves the free pointer's
    // word alone where n was checked to be at most 2^64 - 1. The memory pass
    // knows them (mems.cpp with_conds), so do the rounds; the names read a
    // trace whose later writes of the pointer are gone - each of them gave the
    // word its floor again (c00638: every name of a word read before the first
    // such write lost past it, the sums and the reads written out).
    static alg::Facts with_tests(const alg::Facts& fl, const alg::Facts& tests) {
        SmallVec<alg::Fact, 32> v;
        tests.to_vector(v);
        alg::Facts r = fl;
        for (const alg::Fact& f : v) r = r.with(f);
        return r;
    }
    // a floor of fl that isn't one of `after`'s, the word a write at `at` gives
    // another aside
    static bool lost_floor(const alg::Facts& fl, const alg::Facts& after, Value at = Value()) {
        if (fl.identity() == after.identity()) return false;
        bool lost = false;
        fl.each_newest_first([&](const alg::Fact& f) {
            lost = f.kind == alg::FactKind::Floor && f.a != at && after.floor_of(f.a) != f.b;
            return !lost;
        });
        return lost;
    }
    // (r12) What the walk knows of the path to a line beside its floors (fl,
    // those of the lines as they were before the names: seen_line).
    struct Path {
        // the conditions of the tests passed on every path to it that no line
        // since may have changed (as seen_line has the lines); at most kMaxTests,
        // the last ones
        alg::Facts tests;
        // the floors of the lines as they are named: fewer terms, which the
        // comparisons take apart where the sums they stand for are too many -
        // `504 + 32 * _23 + _25 - 32 * n`, _25 three lengths (c01095) -, and a
        // name placed below 2^64 as positions are, its sum's words anything
        alg::Facts named;
    };
    static constexpr u32 kMaxTests = 48;
    // past a test: it holds, or doesn't (as the lines have it before the names)
    void passed(Value test, bool holds) {
        if (!naming) return;
        const Value c = see_through(holds ? test : alg::iszero(test));
        if (!c.is_int() && !c.is_bool() && LiveMemory::says_something(c)) path_.tests = LiveMemory::with_condition(path_.tests, c, kMaxTests);
    }
    // the names set before the line (before)
    void names_set(std::span<const Value> before) {
        if (naming)
            for (Value b : before) path_.named = floor_transfer(path_.named, b);
    }
    // fl with the floors of `named` it has none of
    static alg::Facts with_missing(const alg::Facts& fl, const alg::Facts& named) {
        if (fl.identity() == named.identity()) return fl;
        SmallVec<alg::Fact, 32> v;
        named.to_vector(v);
        alg::Facts r = fl;
        for (const alg::Fact& f : v)
            if (f.kind == alg::FactKind::Floor && fl.floor_of(f.a).nil()) r = r.with_floor(f.a, f.b);
        return r;
    }
    // where an if's branches meet, from `at`: t and e, at the end of each; fl:
    // the floors before it, ft and fe those there
    alg::Facts meet_paths(const Path& at, const Path& t, const Path& e, const alg::Facts& fl, const alg::Facts& ft, const alg::Facts& fe) {
        alg::Facts r = floor_join(fl, fl, ft, fe);
        if (!naming) return r;
        path_.tests = common_conditions(t.tests, e.tests);
        if (!(t.tests.empty() && e.tests.empty())) {
            bool lost = false;
            ft.each_newest_first([&](const alg::Fact& f) {
                lost = f.kind == alg::FactKind::Floor && !fe.floor_of(f.a).nil() && r.floor_of(f.a).nil();
                return !lost;
            });
            if (lost) r = floors_from(alg::Facts{}, floor_join(fl, fl, with_tests(ft, t.tests), with_tests(fe, e.tests)));
        }
        const bool one = at.named.identity() == fl.identity() && t.named.identity() == ft.identity() && e.named.identity() == fe.identity();
        path_.named = one ? r : floor_join(at.named, at.named, t.named, e.named);
        return with_missing(r, path_.named);
    }
    // what a line that is no loop does to env and to the floors (before: the
    // names set before it)
    void go_past(Value r, Env& env, alg::Facts& fl, std::span<const Value> before) {
        names_set(before);
        const Value rs = seen_line(r);
        const bool one = !naming || (rs == r && path_.named.identity() == fl.identity());
        // (what it writes, decided with the floors before it - its own
        // writes evaluated there; floors_through for a compound line)
        const alg::Facts through = floors_through(fl, rs);
        std::optional<alg::Facts> both, as_named;
        const std::function<const alg::Facts*()> named = [&]() -> const alg::Facts* {
            if (one) return nullptr;
            if (!as_named) as_named = floors_through(path_.named, r);
            return &*as_named;
        };
        const std::function<const alg::Facts*()> tested = [&]() -> const alg::Facts* {
            if (path_.tests.empty()) return nullptr;
            if (!both) both = with_tests(through, path_.tests);
            return &*both;
        };
        if (rs != r) {
            const std::function<Value(Value)> see = [this](Value v) { return see_through(v); };
            env.kill(summary(r), &through, &summary(rs), &see, &tested, &named);
        } else {
            env.kill(summary(r), &through, nullptr, nullptr, &tested, &named);
        }
        alg::Facts after = floor_transfer(fl, rs);
        const Value at = rs.is(Op::SETMEM, 2) && rs[0].is(Op::RANGE, 2) ? rs[0][0] : Value();
        if (!path_.tests.empty() && (summary(rs).writes & S_MEM) && lost_floor(fl, after, at))
            after = floors_from(alg::Facts{}, floor_transfer(with_tests(fl, path_.tests), rs));
        after = words_only ? floor_rest(after, fl, rs) : after;
        if (!one) {
            const alg::Facts n = floor_transfer(path_.named, r);
            path_.named = words_only ? floor_rest(n, path_.named, r) : n;
            after = with_missing(after, path_.named);
        } else if (naming) {
            path_.named = after;
        }
        fl = after;
        path_.tests = kept_conditions(path_.tests, rs);
    }
    // what a loop's iterations that go on change, and the loop so (seen):
    // whether that may change v, with the floors in it (in; as_named: those of
    // the lines as named; tested: in, with the conditions before it that no
    // iteration changes, and its own test)
    struct LoopWrites {
        const EffectSummary& named;
        const EffectSummary& seen;
        Value line, loop;
        alg::Facts before, in;
        std::optional<alg::Facts> names = std::nullopt;  // (before it, of the lines as named: where they are others)
        mutable std::optional<alg::Facts> as_named = std::nullopt, tested = std::nullopt;
        const alg::Facts* named_in() const {
            if (names && !as_named) as_named = floor_loop_inside(*names, line);
            return as_named ? &*as_named : nullptr;
        }
    };
    LoopWrites loop_writes(Value l, const alg::Facts& fl, std::span<const Value> before) {
        names_set(before);
        const Value ls = seen_line(l);
        const EffectSummary& s = loops::summary(l).cont_effects;
        path_.tests = kept_conditions(path_.tests, ls);
        LoopWrites w{s, ls == l ? s : loops::summary(ls).cont_effects, l, ls, fl, floor_loop_inside(fl, ls)};
        if (naming && !(ls == l && path_.named.identity() == fl.identity())) w.names = path_.named;
        return w;
    }
    // the loop's test, where it holds at every line of an iteration: none of
    // them changes what it reads but its CONTINUEs (`idx < n`)
    static Value steady_test(Value loop) {
        const Value c = loop[0];
        if (c.is_int() || c.is_bool() || !LiveMemory::says_something(c)) return Value();
        const loops::LoopSummary& ls = loops::summary(loop);
        SmallVec<Value, 8> stepped;
        if (!ls.stepped.nil())
            for (Value x : ls.stepped.args()) stepped.push_back(x);
        bool ok = false;
        const EffectSummary lines = loops::detail::but_vars(ls.effects, stepped.span(), ok);
        return ok && !changes(lines, summary(c)) ? c : Value();
    }
    const alg::Facts* loop_tested(const LoopWrites& w) const {
        if (!naming || !(w.seen.writes & S_MEM)) return nullptr;
        if (!w.tested) {
            w.tested = floor_loop_inside(with_tests(w.before, path_.tests), w.loop);
            if (const Value c = steady_test(w.loop); !c.nil()) w.tested = w.tested->with(c, true);
        }
        return &*w.tested;
    }
    bool loop_changes(const LoopWrites& w, Value v) {
        const Value vs = &w.seen == &w.named ? v : see_through(v);
        const auto may = [&](const alg::Facts& f) {
            return changes(w.named, summary(v), &f) && (&w.seen == &w.named || changes(w.seen, summary(vs), &f));
        };
        if (!may(w.in) || (w.names && !changes(w.named, summary(v), w.named_in()))) return false;
        const alg::Facts* f = v.has_flags(F_MEM) ? loop_tested(w) : nullptr;
        return !f || may(*f);
    }
    void go_past_loop(const LoopWrites& w, Env& env, alg::Facts& fl, std::span<const Value> before) {
        names_set(before);
        const std::function<const alg::Facts*()> tested = [&] { return loop_tested(w); };
        const alg::Facts was = fl;
        fl = floor_loop(was, w.loop);
        if (!path_.tests.empty() && (w.seen.writes & S_MEM) && lost_floor(was, fl))
            fl = floors_from(alg::Facts{}, floor_loop(with_tests(was, path_.tests), w.loop));
        if (w.names) {
            path_.named = floor_loop(path_.named, w.line);
            fl = with_missing(fl, path_.named);
        } else if (naming) {
            path_.named = fl;
        }
        const std::function<const alg::Facts*()> named = [&] { return w.named_in(); };
        if (&w.seen == &w.named) {
            env.kill(w.named, &w.in, nullptr, nullptr, &tested, &named);
            return;
        }
        const std::function<Value(Value)> see = [this](Value v) { return see_through(v); };
        env.kill(w.named, &w.in, &w.seen, &see, &tested, &named);
    }
    // e with the long lines' names it reads as their values (the trace's
    // checks were read before the names were made) - to know it by, never to
    // write it so: a name may hold what its value no longer says
    Value unname(Value e) {
        if (e.is_name()) {
            auto it = long_values_.find(e.raw());
            return it == long_values_.end() ? e : unname(it->second);
        }
        if (!e.is_expr() || !e.has_flags(F_VAR) || long_values_.empty()) return e;
        if (const Value* r = unname_memo_.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = unname(a);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = changed ? mk_like_checked(e, args.span()) : e;
        unname_memo_.put(e, r);
        return r;
    }
    // (r12) e with the names of hashes that hold here as their values. A name
    // whose hash the lines since may have made another - `nonce++` past
    // `_3 = sha3(..., nonce)` - is still what a variable of the trace set to it
    // is (hash_named reads that variable as it): what a line hashes with it
    // is made of the name, not of the value read again. (Safe's execTransaction:
    // the digest of the transaction, computed from the nonce after it moved.)
    Value unname(Value e, const Env& env) const {
        if (long_values_.empty()) return e;
        Memo<Value, Value> memo;
        return unname_held(e, env, memo);
    }
    Value unname_held(Value e, const Env& env, Memo<Value, Value>& memo) const {
        if (e.is_name()) {
            const auto it = long_values_.find(e.raw());
            const Value* v = it == long_values_.end() ? nullptr : env.named_of(e);
            return v && *v == it->second ? *v : e;
        }
        if (!e.is_expr() || !e.has_flags(F_VAR)) return e;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = unname_held(a, env, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = changed ? mk_like_checked(e, args.span()) : e;
        memo.put(e, r);
        return r;
    }
    // (a read is its value: the arithmetic of its place isn't what the line
    // computes)
    bool holds_checked(Value e) {
        if (!e.is_expr() || read_like(e)) return false;
        if (const bool* r = holds_.find(e)) return *r;
        check_stack();
        bool h = checked_ops_.contains(e);
        for (Value a : e.args()) h = h || holds_checked(a);
        holds_.put(e, h);
        return h;
    }
    // ---- naming: a long line's storage keys ----

    // a part of a hash that is a word (SIZED(32, w), w no byte string): w
    static Value part_word(Value p) {
        if (!p.is(Op::SIZED, 2) || p[0] != Value::small(32)) return Value();
        const Value w = p[1];
        if (w.is_expr() ? info(w.op()).sort == Sort::Bytes : !(w.is_int() || w.is_name() || w.is_leaf())) return Value();
        return w;
    }
    // (r7) a part of a precompile's input that is a word - one of the
    // arguments the printer shows: SIZED(32, word); nil: other bytes (a bare
    // word is as wide as it's written - a mask of 8 bits one byte, ir.md 4.2
    // - and a name in its place would be 32)
    static Value input_word(Value p) { return part_word(p); }
    // a hash's parts (a lone DATA's)
    static std::span<const Value> hash_parts(Value h) {
        std::span<const Value> parts = h.args();
        if (parts.size() == 1 && parts[0].is(Op::DATA)) parts = parts[0].args();
        return parts;
    }
    // Whether the storage's forms may read the word w as a slot
    // (storage/paths.cpp Parser::compute: a number, a sum, a word of
    // calldata, a hash whose slot part is one - `last`: a mapping's slot the
    // last part of its hash, the layout `sha3(key, slot)`; else the first,
    // `sha3(slot, key)`). More than the forms read at worst: a word that
    // isn't one is no slot for them.
    static bool may_be_slot(Value w, bool last) {
        check_stack();
        if (w.is_int()) return true;
        if (w.is_name(NameKind::PARAM)) return true;
        if (!w.is_expr()) return false;
        if (w.is(Op::LOC) || w.is(Op::LENGTH) || w.is(Op::ADD)) return true;
        if (w.is(Op::SHA3)) {
            const auto parts = hash_parts(w);
            if (parts.empty()) return false;
            const Value sl = part_word(parts.size() == 1 || last ? parts.back() : parts.front());
            return !sl.nil() && may_be_slot(sl, last);
        }
        for (int depth = 0; depth < 64; ++depth) {
            if (w.is(Op::CALLDATALOAD) || w.is_name(NameKind::PARAM)) return true;
            if (!w.is(Op::MASK_SHL, 4)) return false;
            w = w[3];
        }
        return false;
    }
    // How much the order of a hash takes its part p for a slot
    // (storage/analyse.cpp OrderFinder::rank: 2 a constant's place - a
    // number, the place of one, a hash with such an end -, 1 a word of
    // calldata - a param, a pointer the function is given -, 0 a part
    // that is no word), at most - what this can't bound, a sum, a
    // variable whose values the analysis reads, 2 - or, surely, at least:
    // those 0
    static int slot_rank(Value p, bool surely) {
        check_stack();
        Value w = part_word(p);
        if (w.nil()) return 0;
        if (w.is_int() || (w.is(Op::LOC, 1) && w[0].is_int())) return 2;
        if (w.is(Op::SHA3)) {
            const auto parts = hash_parts(w);
            if (parts.empty()) return 0;
            return std::max(slot_rank(parts.back(), surely), slot_rank(parts.front(), surely));
        }
        for (int depth = 0; depth < 64; ++depth) {
            if (w.is(Op::CALLDATALOAD) || w.is_name(NameKind::PARAM)) return 1;
            if (!w.is(Op::MASK_SHL, 4)) break;
            w = w[3];
        }
        return surely ? 0 : 2;
    }
    // A storage slot with f applied to its keys: the parts of its hashes
    // that are hashes themselves, each a word, which the storage's forms
    // read as a key under either layout of a mapping's slot - not as the
    // slot of an inner mapping (may_be_slot: a name there would be a slot
    // of its own for the forms, `stor[_155 + 2]`, the review's c00168; a
    // key's name is a key, `stor2[_k]`, the slot's hash and its place as
    // they were). f(key) -> the word in its place (the key: left).
    template <class F>
    static Value slot_keys(Value slot, F&& f) {
        check_stack();
        if (slot.is(Op::ADD)) {
            SmallVec<Value, 8> terms;
            bool changed = false;
            for (Value t : slot.args()) {
                const Value n = t.is(Op::SHA3) ? slot_keys(t, f) : nested_keys(t, f);
                changed |= n != t;
                terms.push_back(n);
            }
            return changed ? mk_like_checked(slot, terms.span()) : slot;
        }
        if (!slot.is(Op::SHA3)) return slot;
        const bool data = slot.size() == 1 && slot[0].is(Op::DATA);
        const auto parts = hash_parts(slot);
        const usize n = parts.size();
        SmallVec<Value, 8> out;
        bool changed = false;
        for (usize i = 0; i < n; ++i) {
            Value p = parts[i];
            if (const Value w = part_word(p); !w.nil() && w.is(Op::SHA3)) {
                // (an end whose rank is below the 2 of the other end, which
                // the order of the hash reads as the slot then, whatever
                // the function: a key - `sha3(_param1, 64, len, data, ..)`,
                // a hash of a param and a string, beside the slot 10)
                const bool beaten = n >= 2 && (i == 0 || i + 1 == n) && slot_rank(p, false) < 2 &&
                                    slot_rank(i == 0 ? parts.back() : parts.front(), true) == 2;
                const bool key =
                    beaten || ((i + 1 != n || !may_be_slot(w, true)) && (i != 0 || !may_be_slot(w, false)));
                const Value r = key ? f(w) : slot_keys(w, f);
                if (r != w) p = mk(Op::SIZED, parts[i][0], r);
            } else if (!w.nil() && w.has_flags(F_STORAGE)) {
                // (a key read from storage, `stor9[stor10[k][i]]`, a slot
                // past a hash, `sha3(sha3(x, 9) + 2)`: the keys of the
                // storage reads in it)
                const Value r = nested_keys(w, f);
                if (r != w) p = mk(Op::SIZED, parts[i][0], r);
            }
            changed |= p != parts[i];
            out.push_back(p);
        }
        if (!changed) return slot;
        return data ? mk(Op::SHA3, mk_like(slot[0], out.span())) : mk_like_checked(slot, out.span());
    }
    // f applied to the keys of the storage reads in e, a word of a slot
    // that is no hash - a key read from storage, a slot past a hash -:
    // their slots' keys, and those of the hashes in e
    template <class F>
    static Value nested_keys(Value e, F&& f) {
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        check_stack();
        if (e.is(Op::STORAGE, 3)) {
            const Value s = slot_keys(e[2], f);
            return s == e[2] ? e : mk(Op::STORAGE, e[0], e[1], s);
        }
        if (e.is(Op::SHA3)) return slot_keys(e, f);
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = nested_keys(a, f);
            changed |= n != a;
            args.push_back(n);
        }
        return changed ? mk_like_checked(e, args.span()) : e;
    }
    // (long_only) e as a named variable (as_named) - not as a variable of
    // the trace's own that holds a hash (code_vars_): that one stands for
    // its value in a slot's keys only (slot_put)
    Value as_long_named(Value e, const Env& env) {
        Value x = as_named(e, env);
        if (x.is_name() && code_vars_.contains(x.raw())) {
            x = e;
            env.each_named([&](Value n, Value v) {
                if (v == e && !code_vars_.contains(n.raw())) x = n;
            });
        }
        return x;
    }
    // the variable of the trace's own that holds the key where the line is
    // (code_vars_; nil: none)
    Value held_var(Value key, const Env& env) const {
        Value held;
        env.each_named([&](Value n, Value v) {
            if (held.nil() && v == key && code_vars_.contains(n.raw())) held = n;
        });
        return held;
    }
    // a slot with its keys written as their names (key_names_: the
    // variables that hold them, hold_keys, and the names made for them,
    // name_long_exprs - where their values hold)
    Value slot_put(Value slot, const Env& env) {
        if (key_names_.empty() || !(slot.is(Op::SHA3) || slot.is(Op::ADD))) return slot;
        return slot_keys(slot, [&](Value k) {
            Value r = k;
            env.each_named([&](Value n, Value v) {
                if (v == k && key_names_.contains(n.raw())) r = n;
            });
            return r;
        });
    }

    // whether e is, or holds, arithmetic (no read) that is one of parts
    static bool holds_in(Value e, const MemoSet<Value>& parts) {
        if (!e.is_expr() || read_like(e)) return false;
        check_stack();
        if (parts.contains(e)) return true;
        for (Value a : e.args())
            if (holds_in(a, parts)) return true;
        return false;
    }
    // the part of roots to name: read twice or more, the most characters
    // its name saves, not one the checks before the line read (none: nil) -
    // or, where the line is long as its hashes and places print (faithful:
    // that width, past kLongLine), a key of the storage slots it reads or
    // writes (slots: the line's own; the roots' storage reads'), a hash:
    // one the line prints twice or more, or one kMinKey wide without which
    // the line is no longer long - a name read once costs a line, and a
    // line that stays long with it gains nothing (is_key)
    // - or (r12) else, where the line is long so too, the widest length rounded
    // to words without which it no longer is (once: a name kept though the line
    // reads it once): the end of what was written before it, `floor32(ceil32(_6) +
    // ... + floor32(...) + 7783)`, that the lines after it read as well, the
    // next buffer's place
    Value long_part(std::span<const Value> roots, std::span<const Value> slots, u64 faithful, bool& is_key, bool& once) {
        is_key = once = false;
        const bool wide = faithful > kLongLine;
        MemoSet<Value> seen, checked, checked_arith;
        checked_parts(checked, &checked_arith);
        std::vector<Value> post;
        for (Value r : roots) post_order(r, seen, post);
        // (whether the line uses arithmetic the run of checks before it
        // checks: lot 8's SafeMath may read it as the line they guard)
        bool user = false;
        for (Value e : post) user = user || (arith_op(e) && checked_arith.contains(e));
        // (the times each part prints: from the roots down, parents first)
        std::unordered_map<u64, u64> times;
        for (Value r : roots)
            if (r.is_expr()) ++times[r.raw()];
        for (auto it = post.rbegin(); it != post.rend(); ++it) {
            const u64 t = times[it->raw()];
            if (!t || !goes_into(*it)) continue;
            // (round 5, P9) a sum the printer factors (algebra/factor.hpp)
            // prints no term of it as such: none is named - a name would
            // split the factoring - and the factors of the terms count as
            // the terms read them, as before the sums were factored: the
            // names that make a long line fit
            if (it->is(Op::ADD) && alg::factor_sum(*it)) {
                for (Value term : it->args()) {
                    if (!term.is_expr()) continue;
                    if (term.is(Op::MUL)) {
                        for (Value x : term.args())
                            if (x.is_expr()) {
                                u64& c = times[x.raw()];
                                c = std::min<u64>(c + t, u64(1) << 30);
                            }
                    } else {
                        u64& c = times[term.raw()];
                        c = std::min<u64>(c + t, u64(1) << 30);
                    }
                }
                continue;
            }
            for (Value a : it->args())
                if (a.is_expr()) {
                    u64& x = times[a.raw()];
                    x = std::min<u64>(x + t, u64(1) << 30);
                }
        }
        // (not named: a hash outside a storage read - a slot, the storage's
        // forms read it where it is -, a storage read keyed by raw memory -
        // the memory pass's to read: named, its key would print in one more
        // line)
        MemoSet<Value> hashy;
        for (Value e : post) {
            bool h = e.is(Op::SHA3) || (e.is(Op::STORAGE) && e.size() == 3 && e[2].has_flags(F_MEM));
            if (!h && !e.is(Op::STORAGE) && goes_into(e))
                for (Value a : e.args()) h = h || (a.is_expr() && hashy.contains(a));
            if (h) hashy.add(e);
        }
        // (not named either: the sign x >>' 255 of an absolute value, x +
        // (x >>' 255) ^ x >>' 255 - the printer's abs(x), output/exp.cpp
        // abs_operand -, nor the sum that adds it: named, abs(x) would
        // print as the xor arithmetic it is; x may be)
        MemoSet<Value> abs_parts;
        for (Value e : post)
            if (e.is(Op::XOR, 2))
                for (u32 i = 0; i < 2; ++i) {
                    const Value sign = e[i], sum = e[1 - i];
                    if (!sign.is(Op::SAR, 2) || sign[0] != Value::small(255) || !sum.is(Op::ADD)) continue;
                    const auto terms = sum.args();
                    if (std::find(terms.begin(), terms.end(), sign) == terms.end()) continue;
                    abs_parts.add(sign);
                    abs_parts.add(sum);
                }
        // (not named either, r6 37: the product of a branchless select, b ^
        // (c * (a ^ b)) - the printer's min(a, b), `a if c else b`,
        // output/exp.cpp as_select -, nor its factors: named, the select
        // would print as the xor arithmetic it is (c00762's min of a
        // length and a bound); its arms and the whole select may be)
        MemoSet<Value> select_parts;
        for (Value e : post)
            if (e.is(Op::XOR, 2))
                for (u32 i = 0; i < 2; ++i) {
                    const Value b = e[i], m = e[1 - i];
                    if (!m.is(Op::MUL)) continue;
                    bool sel = false;
                    for (Value f : m.args()) sel = sel || f == b || (f.is(Op::XOR, 2) && (f[0] == b || f[1] == b));
                    if (!sel) continue;
                    select_parts.add(m);
                    for (Value f : m.args())
                        if (f.is_expr()) select_parts.add(f);
                }
        Value best;
        u64 most = 0;
        for (Value e : post) {
            const u64 t = times[e.raw()];
            // (a length rounded to words reads better as itself: ceil32(x))
            if (t < 2 || !word_part(e) || rounded_term(e) || checked.contains(e) || hashy.contains(e) ||
                abs_parts.contains(e) || select_parts.contains(e) || holds_checked(unname(e)))
                continue;
            const u32 w = widths_.of(e);
            // (its own line long: no shorter for the name - a part of it is)
            if (w < kMinPart || 2 + 4 * u64(depth_) + 8 + w > kLongLine) continue;
            const u64 saves = t * (w - kNameWidth);
            if (saves <= most || !movable(Value(), e)) continue;
            best = e;
            most = saves;
        }
        // the keys: the times each prints (its slots' reads', the line's own)
        SmallVec<Value, 4> keys;
        SmallVec<u64, 4> key_times;
        auto count_keys = [&](Value slot, u64 t) {
            (void)slot_keys(slot, [&](Value k) {
                const auto it = std::find(keys.begin(), keys.end(), k);
                if (it == keys.end()) {
                    keys.push_back(k);
                    key_times.push_back(t);
                } else {
                    key_times[usize(it - keys.begin())] += t;
                }
                return k;
            });
        };
        // (only where the line is long as its hashes and places print: wide)
        if (wide) {
            for (Value sl : slots) count_keys(sl, 1);
            for (Value e : post)
                if (e.is(Op::STORAGE, 3) && times[e.raw()]) count_keys(e[2], times[e.raw()]);
        }
        for (usize k = 0; k < keys.size(); ++k) {
            const Value e = keys[k];
            // (the times its name would stand in the line: as a key, and as
            // a word of its own - a log's topic, a call's argument)
            const u64 t = key_times[k] + times[e.raw()];
            // (not a hash of memory the trace doesn't know: the memory
            // pass's to read; not one the run of checks before the line
            // reads, or holding arithmetic it reads, where the line uses
            // what they check: lot 8's SafeMath finds the checks' operands
            // in that line - a later check reads the name as its line does)
            if (e.has_flags(F_MEM) || (user && holds_in(e, checked))) continue;
            const u32 w = exact_.of(e);
            if (w < kMinPart || 2 + 4 * u64(depth_) + 8 + w > kLongLine) continue;
            if (t < 2 && (w < kMinKey || faithful + kNameWidth - w > kLongLine)) continue;
            const u64 saves = t * (w - kNameWidth);
            if (saves <= most || !movable(Value(), e)) continue;
            best = e;
            most = saves;
            is_key = true;
        }
        if (!best.nil() || !wide) return best;
        for (Value e : post) {
            const u64 t = times[e.raw()];
            if (!t || !rounded_term(e) || !word_part(e) || e.has_flags(F_MEM) || checked.contains(e) || hashy.contains(e)) continue;
            const u32 w = widths_.of(e);
            if (w < kMinKey || w <= most || 2 + 4 * u64(depth_) + 8 + w > kLongLine || faithful + t * kNameWidth - t * w > kLongLine ||
                !movable(Value(), e))
                continue;
            best = e;
            most = w;
            once = true;
        }
        return best;
    }
    // A line that would print long has the parts it repeats named by
    // variables set before it (what the line reads is read before its
    // effects), the one that saves the most characters first, until it
    // fits or repeats none; each named where it still holds that value
    // after. A value named again later gets the same name: an if whose
    // branches read the same values names them the same (the folder merges
    // what they end with). The names: the words read where a name may stand
    // (goes_into: an IF's condition, a SETVAR's value, a STORE's, a call's
    // address...; not the byte strings the printer decodes).
    //
    // es: the expressions of the line names may stand in (put in place),
    // rest: the line's other characters; whether a name was made
    // slots: the storage slots the line itself writes (a STORE's): their
    // keys written as the variables that hold them (hold_keys), or named
    // (slot_put)
    bool name_long_exprs(SmallVec<Value, 4>& es, u64 rest, Env& env, SmallVec<Value, 4>& before,
                         SmallVec<Value, 2>* slots = nullptr) {
        SmallVec<Value, 2> none;
        SmallVec<Value, 2>& sl = slots ? *slots : none;
        auto width = [&] {
            u64 w = 2 + 4 * u64(depth_) + rest;
            for (Value e : es) w += widths_.of(e);
            for (Value e : sl) w += widths_.of(e);
            return w;
        };
        auto faithful_width = [&] {
            u64 w = 2 + 4 * u64(depth_) + rest;
            for (Value e : es) w += exact_.of(e);
            for (Value e : sl) w += exact_.place(e) + 9;
            return w;
        };
        if (width() <= kLongLine) return false;
        // (first what costs no line: the keys variables already hold)
        bool made_one = hold_keys(es, sl, env);
        // (kMaxNames; r12: more for a line still twice as long as a long one
        // with those - a square root's steps, each reading the one before
        // three times, written out in one line of 6,000 characters)
        for (u32 k = 0; k < kMaxNames ? width() > kShortLine : k < kMostNames && width() > 2 * kLongLine; ++k) {
            bool is_key = false, once = false;
            const Value part = long_part(es.span(), sl.span(), faithful_width(), is_key, once);
            if (part.nil()) break;
            // (r12: a variable of the trace's own was set to it: that one, no line
            // more - a fee computed again for the check of the product it is a
            // factor of)
            const Value own = env.held(part);
            Value name = own;
            if (own.nil()) {
                name = long_names_[part.raw()];
                if (name.nil()) {
                    name = long_names_[part.raw()] = fresh();
                    // (a key's name stays though read once: made_keys)
                    (is_key || once ? made_keys : made).push_back(name);
                    long_values_[name.raw()] = part;
                }
                before.push_back(mk(Op::SETVAR, name, part));
            }
            if (is_key) key_names_.insert(name.raw());
            env.set(name, part, true);
            made_one = true;
            bool progress = false;
            for (Value& e : es) {
                const Value n = put(e, env);
                progress |= n != e;
                e = n;
            }
            for (Value& e : sl) {
                const Value n = slot_put(e, env);
                progress |= n != e;
                e = n;
            }
            if (!progress) break;
        }
        return made_one;
    }
    // A long line's storage keys that variables of the trace's own hold
    // (code_vars_: `_275 = sha3(...)`, read where a name may stand, its
    // value written out in the slots - the storage's forms parse a slot):
    // each written as its variable, in this line and where the variable
    // still holds the hash after (key_names_), no line made. The keys of
    // the slots the line writes (slots) and of the storage reads a name may
    // stand beside (es', through goes_into). Not a key the run of checks
    // before the line reads, or holding arithmetic it reads, where the line
    // uses arithmetic those checks check: lot 8's SafeMath finds the checks'
    // operands in that line. Whether the line changed.
    bool hold_keys(SmallVec<Value, 4>& es, SmallVec<Value, 2>& slots, const Env& env) {
        if (code_vars_.empty()) return false;
        MemoSet<Value> seen, checked, checked_arith;
        checked_parts(checked, &checked_arith);
        std::vector<Value> post;
        for (Value r : es) post_order(r, seen, post);
        bool user = false;
        for (Value e : post) user = user || (arith_op(e) && checked_arith.contains(e));
        bool found = false;
        auto keys_of = [&](Value slot) {
            (void)slot_keys(slot, [&](Value k) {
                if (user && holds_in(k, checked)) return k;
                if (const Value held = held_var(k, env); !held.nil()) {
                    key_names_.insert(held.raw());
                    found = true;
                }
                return k;
            });
        };
        for (Value s : slots) keys_of(s);
        // (the storage reads a name's put reaches: named_long_rec)
        MemoSet<Value> reached;
        std::vector<Value> todo(es.begin(), es.end());
        while (!todo.empty()) {
            const Value e = todo.back();
            todo.pop_back();
            if (!e.is_expr() || !reached.add(e)) continue;
            if (e.is(Op::STORAGE, 3))
                keys_of(e[2]);
            else if (goes_into(e))
                for (Value a : e.args()) todo.push_back(a);
        }
        if (!found) return false;
        bool changed = false;
        for (Value& e : es) {
            const Value n = put(e, env);
            changed |= n != e;
            e = n;
        }
        for (Value& e : slots) {
            const Value n = slot_put(e, env);
            changed |= n != e;
            e = n;
        }
        return changed;
    }
    // (r7) A long line of a precompile: its input's widest words - the
    // arguments the printer shows, `ecrecover(h, v, r, s)` - named before it,
    // as a key is (kept though read once: made_keys), one after the other
    // until the line no longer prints long. The words a precompile reads
    // were written to its input's buffer and read there: once the memory
    // pass reads its output that buffer is dead, and what the buffer's
    // words held prints in full in the precompile's line - a signature's
    // digest (c00875: `_24 = sha3(Bytes(29, ...), _param1, ...)` read twice,
    // once by the buffer, then 253 characters in the line), its v, r and s
    // read from the calldata where the signature's bytes were copied
    // (c00771: each its offset in full, 274 characters). Not a word of
    // memory the trace doesn't know (the memory pass's to read) - a hash
    // that holds one is named as any (round 11: the digest of c00771, a
    // variable read twice while the buffer was written, hashes a word of a
    // struct in memory; 430 characters in the line once the buffer is
    // dead) -, of constants alone, a hash holding constant bytes (what it
    // hashes is what the line says: bytes_hashes'), nor one holding
    // arithmetic the run of checks before the line reads where the line
    // uses what they check (lot 8's SafeMath finds the checks' operands in
    // the line: long_part's).
    Value name_precompile_words(Value l, Env& env, SmallVec<Value, 4>& before) {
        if (!l.is(Op::PRECOMPILED, 4) || !l[3].is(Op::DATA)) return l;
        auto width_of = [&](Value line) {
            // (the result's name, the precompile's, the comment: 32)
            u64 w = 2 + 4 * u64(depth_) + 32;
            (void)map_line_exprs(line, [&](Value e, Pos) {
                w += widths_.of(e);
                return e;
            });
            return w;
        };
        if (width_of(l) <= kLongLine) return l;
        MemoSet<Value> checked, checked_arith, seen;
        checked_parts(checked, &checked_arith);
        std::vector<Value> post;
        for (Value p : l[3].args())
            if (const Value w = input_word(p); !w.nil()) post_order(w, seen, post);
        bool user = false;
        for (Value e : post) user = user || (arith_op(e) && checked_arith.contains(e));
        for (u32 k = 0; k < kMaxNames && width_of(l) > kLongLine; ++k) {
            const auto parts = l[3].args();
            usize best = parts.size();
            u32 most = 0;
            for (usize i = 0; i < parts.size(); ++i) {
                const Value h = input_word(parts[i]);
                if (!h.is_expr() || (h.has_flags(F_MEM) && !h.is(Op::SHA3)) || constant_value(h) ||
                    (h.is(Op::SHA3) && has_bytes(h)))
                    continue;
                const u32 w = widths_.of(h);
                if (w <= most || exact_.of(h) < kMinKey || (user && holds_in(h, checked))) continue;
                if (!movable(Value(), h)) continue;
                best = i;
                most = w;
            }
            if (best == parts.size()) break;
            const Value h = input_word(parts[best]);
            Value& name = long_names_[h.raw()];
            if (name.nil()) {
                name = fresh();
                made_keys.push_back(name);
                long_values_[name.raw()] = h;
            }
            before.push_back(mk(Op::SETVAR, name, h));
            env.set(name, h, true);
            SmallVec<Value, 8> ps;
            for (Value p : parts) ps.push_back(p);
            ps[best] = mk(Op::SIZED, parts[best][0], name);
            const Value r = mk(Op::PRECOMPILED, l[0], l[1], l[2], mk_like(l[3], ps.span()));
            cx().pcs.inherit(r, l);
            cx().pcs.inherit(before.back(), l);
            l = r;
        }
        return l;
    }

    // (r12) A long line's words of memory that variables of the trace's own
    // hold - `_1500 = mem[_30 + 32]`: the rounds put the word where the
    // variable was read, nothing writes it in between any more - as those
    // variables, in the storage slots too (a mapping's key: `stor5[
    // address(_1500)]`). The words' pass, the last, would write them so; a
    // storage read keyed by raw memory isn't named (hashy), and the line
    // would stay as long as it is. Not in the bytes the printer decodes.
    // (held_value: and some of such a word's bytes, `mem[mem[32 * s + 160] + 44
    // len 20]` in the key, as the words' pass has them - low_named.)
    Value held_value(Value e, Pos pos, const Env& env) {
        if (pos == Pos::Bytes || snapshot(e) || !e.has_flags(F_MEM)) return e;
        Memo<Value, Value> memo;
        const Value r = held_words(e, env, memo);
        if (!env.any_end()) return r;
        Memo<Value, Value> low[2];
        const bool was = std::exchange(data_held_, true);
        const Value n = low_named(r, pos, env, low);
        data_held_ = was;
        return n;
    }
    Value held_words(Value e, const Env& env, Memo<Value, Value>& memo) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return e;
        if (snapshot(e))
            if (const Value n = env.held(e); !n.nil()) return n;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = held_words(a, env, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = !changed ? e : e.is(Op::ADD) ? alg::add(args.span()) : mk_like_checked(e, args.span());
        memo.put(e, r);
        return r;
    }
    // The line so where it is long. One that isn't, where it reads then what a
    // name made for a long line holds - the sum, the product a check read,
    // `_1518 * shift(stor7[address(_1500)]...)` - as that name: read otherwise,
    // the check and what it is for wouldn't have the same words (SafeMath).
    Value held_line(Value l, const Env& env) {
        if (!l.has_flags(F_MEM)) return l;
        u64 w = 2 + 4 * u64(depth_) + 8;
        (void)map_line_exprs(l, [&](Value e, Pos) {
            w += widths_.of(e);
            return e;
        });
        const Value r = held_form(l, w > kLongLine, [&](Value v) {
            return map_line_exprs(v, [&](Value e, Pos pos) { return held_value(e, pos, env); });
        }, [&](Value v) { return subst_line(v, env); });
        if (r == l) return l;
        const Value q = simplify_line(r);
        cx().pcs.inherit(q.nil() ? r : q, l);
        return q.nil() ? r : q;
    }
    // a condition so
    Value held_cond(Value c, const Env& env) {
        if (!c.has_flags(F_MEM)) return c;
        const Value r = held_form(c, widths_.of(c) + 2 + 4 * u64(depth_) + 8 > kLongLine, [&](Value v) { return held_value(v, Pos::Word, env); },
                                  [&](Value v) { return put(v, env); });
        return r == c ? c : simplify_word(r);
    }
    template <class Held, class Named>
    Value held_form(Value v, bool wide, Held&& held, Named&& named) {
        if (!wide && !held_named_) return v;
        const Value h = held(v);
        if (h == v) return v;
        held_named_ = true;
        const Value n = named(h);
        return wide || n != h ? n : v;
    }

    Value name_long(Value l, Env& env, SmallVec<Value, 4>& before) {
        if (!naming || !l.is_expr()) return l;
        l = held_line(name_precompile_words(l, env, before), env);
        SmallVec<Value, 4> es;
        SmallVec<Value, 2> slots;
        u64 rest = 8;
        if (l.is(Op::STORE, 4)) {
            es.push_back(l[3]);
            slots.push_back(l[2]);
        } else if (l.is(Op::STORE_RANGE)) {
            // (a storage range's place: a slot, as a STORE's)
            for (u32 i = 0; i < l.size(); ++i)
                if (i == 2)
                    es.push_back(l[i]);
                else
                    rest += widths_.of(l[i]);
        } else if (l.is(Op::PRECOMPILED, 4) && l[3].is(Op::DATA)) {
            // (r7) a precompile's input: its words are the arguments the
            // printer shows, `ecrecover(h, v, r, s)` - names stand there as in
            // an expression (c00771: a signature read from the calldata where
            // its bytes were copied to memory, each of v, r, s its offset in
            // full); the other bytes as they are
            rest += 32;  // (the result's name, the precompile's, the comment)
            SmallVec<usize, 8> at;
            const auto parts = l[3].args();
            for (usize i = 0; i < parts.size(); ++i)
                if (const Value w = input_word(parts[i]); !w.nil()) {
                    at.push_back(i);
                    es.push_back(w);
                } else {
                    rest += widths_.of(parts[i]);
                }
            const usize n0 = before.size();
            if (!name_long_exprs(es, rest, env, before, &slots)) return l;
            SmallVec<Value, 8> ps;
            for (Value p : parts) ps.push_back(p);
            for (usize k = 0; k < at.size(); ++k)
                ps[at[k]] = mk(Op::SIZED, parts[at[k]][0], es[k]);
            const Value r = mk(Op::PRECOMPILED, l[0], l[1], l[2], mk_like(l[3], ps.span()));
            if (r != l) cx().pcs.inherit(r, l);
            for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
            return r;
        } else if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[1].is(Op::CALLDATA_BYTES, 2)) {
            // (r12) a copy of the calldata prints its places and its length,
            // twice, as expressions: `mem[512 len 32 * _8] = call.data[_param2 +
            // cd[_param2 + 132] + 36 len 32 * _8]`, _8 the array's length
            for (Value e : {l[0][0], l[0][1], l[1][0], l[1][1]}) es.push_back(e);
            rest += 20;
            const usize n0 = before.size();
            if (!name_long_exprs(es, rest, env, before, &slots)) return l;
            const Value r = mk(Op::SETMEM, mk(Op::RANGE, es[0], es[1]), mk(Op::CALLDATA_BYTES, es[2], es[3]));
            if (r != l) cx().pcs.inherit(r, l);
            for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
            return r;
        } else {
            SmallVec<Value, 4> bytes;
            (void)map_line_exprs(l, [&](Value e, Pos pos) {
                if (pos != Pos::Bytes)
                    es.push_back(e);
                else
                    bytes.push_back(e);
                return e;
            });
            // (the byte strings the printer decodes: the hashes inside their
            // hashes as the names that hold them, where the line is long -
            // bytes_hashes)
            if (!bytes.empty() && bytes_hashes(bytes, es, env)) {
                usize k = 0;
                const Value l2 = map_line_exprs(l, [&](Value e, Pos pos) { return pos == Pos::Bytes ? bytes[k++] : e; });
                if (l2 != l) {
                    cx().pcs.inherit(l2, l);
                    l = l2;
                }
            }
            for (Value b : bytes) rest += widths_.of(b);
        }
        const usize n0 = before.size();
        if (!name_long_exprs(es, rest, env, before, &slots)) return l;
        const Value r = subst_line(l, env);
        if (r != l) cx().pcs.inherit(r, l);
        for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
        return r;
    }
    // A long line's byte strings - a call's data, a log's, a return's, a
    // revert's: no name is made or put there (the printer decodes them) -
    // with the hashes inside a hash of theirs that a name holds where the
    // line is (the trace's variables set to a hash, the hashes' names)
    // written as that name, the widest first, until the line fits: `args
    // sha3(Bytes(2, 0x1901), _11, _32), 64, ...` where the hash of the
    // struct the outer hash reads would print in full. Only a hash inside
    // a hash (the data's own words as they are: what the printer decodes),
    // reached through the data's words alone - no arithmetic (lot 8's
    // SafeMath reads it alike in a check and in the line) - and none made
    // of constants alone or holding constant bytes (a string the line
    // shows, `sha3(sha3('ORDER'), _317)`). es: the line's other
    // expressions; whether bytes changed.
    bool bytes_hashes(SmallVec<Value, 4>& bytes, std::span<const Value> es, const Env& env) {
        auto width = [&] {
            u64 w = 2 + 4 * u64(depth_) + 8;
            for (Value e : es) w += widths_.of(e);
            for (Value b : bytes) w += widths_.of(b);
            return w;
        };
        if (width() <= kLongLine) return false;
        bool made = false;
        for (u32 k = 0; k < kMaxNames && width() > kShortLine; ++k) {
            SmallVec<Value, 8> hs;
            MemoSet<Value> seen, seen_in;
            for (Value b : bytes) inner_hashes(b, false, hs, seen, seen_in);
            Value best, name;
            u32 most = 0;
            for (Value h : hs) {
                const u32 w = widths_.of(h);
                if (w <= most || w < kMinPart || has_bytes(h) || constant_value(h)) continue;
                Value n = hash_name(h, env);
                if (n.nil()) n = hash_name(unname(h, env), env);
                if (n.nil()) continue;
                best = h;
                name = n;
                most = w;
            }
            if (best.nil()) break;
            for (Value& b : bytes) b = hash_put(b, false, best, name);
            made = true;
        }
        return made;
    }
    // the hashes inside a hash of the byte string e (in: e is in one),
    // reached through its words (DATA, SIZED, SHA3); seen: those visited
    // out of a hash, seen_in: in one
    static void inner_hashes(Value e, bool in, SmallVec<Value, 8>& out, MemoSet<Value>& seen, MemoSet<Value>& seen_in) {
        if (!e.is_expr() || !(in ? seen_in : seen).add(e)) return;
        check_stack();
        if (e.is(Op::SHA3)) {
            if (in && std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
            for (Value a : e.args()) inner_hashes(a, true, out, seen, seen_in);
        } else if (e.is(Op::DATA)) {
            for (Value a : e.args()) inner_hashes(a, in, out, seen, seen_in);
        } else if (e.is(Op::SIZED, 2)) {
            inner_hashes(e[1], in, out, seen, seen_in);
        }
    }
    // e is made of constants alone (a hash of a string, of a constant word:
    // what it hashes is what it says)
    static bool constant_value(Value e) {
        if (e.is_int() || e.is_bytes()) return true;
        if (!e.is_expr()) return false;
        // (no read: arithmetic, a hash, bytes made of constants)
        if (!(alg::is_pure(e.op()) || e.is(Op::SHA3) || e.is(Op::SIZED) || e.is(Op::DATA) || e.is(Op::ARR))) return false;
        check_stack();
        for (Value a : e.args())
            if (!constant_value(a)) return false;
        return true;
    }
    // e holds constant bytes (a BYTES node: a string)
    static bool has_bytes(Value e) {
        if (e.is_bytes()) return true;
        if (!e.is_expr()) return false;
        check_stack();
        for (Value a : e.args())
            if (has_bytes(a)) return true;
        return false;
    }
    // the byte string e (in: e is in a hash) with the hash h, where
    // inner_hashes reaches it inside a hash, as name
    static Value hash_put(Value e, bool in, Value h, Value name) {
        if (in && e == h) return name;
        if (!e.is_expr() || !(e.is(Op::SHA3) || e.is(Op::DATA) || e.is(Op::SIZED, 2))) return e;
        check_stack();
        const bool in_a = in || e.is(Op::SHA3);
        SmallVec<Value, 8> args;
        bool changed = false;
        for (u32 i = 0; i < e.size(); ++i) {
            const Value a = e[i];
            const Value n = e.is(Op::SIZED) && i == 0 ? a : hash_put(a, in_a, h, name);
            changed |= n != a;
            args.push_back(n);
        }
        return changed ? mk_like_checked(e, args.span()) : e;
    }

    // ---- naming: the hashes the lines read (hashes_only) ----
    //
    // A hash the rounds write out wherever it is read - its variable put
    // where it is read, the hash of what the memory pass reads as calldata
    // now, not as memory the trace doesn't know (raw_hash) - prints in full
    // in each line: one name, set before the first line that reads it, read
    // wherever it still holds that value after, whatever the hash reads; a
    // name read by one line put back (name_values). Not made by the data of
    // a call, a log, a return or a revert (reads_words), nor written there
    // (the bytes the printer decodes). In a storage slot, a hash is written as
    // its name only where the storage's forms read it as a key under either
    // layout of a mapping's slot (slot_keys) and no hash in it votes for
    // that layout (holds_vote): never as a slot of theirs - the place, the
    // storage section as they were.

    // a hash that votes for the order a mapping's slot is hashed in
    // (storage/analyse.cpp vote_language: two parts, a number and a word
    // that isn't one), or holds one
    static bool holds_vote(Value e) {
        if (!(e.is_expr() || e.is_list())) return false;
        check_stack();
        if (e.is(Op::SHA3)) {
            const auto parts = hash_parts(e);
            auto word_of = [](Value p) {
                if (p.is(Op::SIZED, 2) && p[0] == Value::small(32) &&
                    !(p[1].is_bytes() || (p[1].is_expr() && info(p[1].op()).sort == Sort::Bytes)))
                    return p[1];
                return p;
            };
            if (parts.size() == 2 && word_of(parts[0]).is_int() != word_of(parts[1]).is_int()) return true;
        }
        for (Value a : e.args())
            if (holds_vote(a)) return true;
        return false;
    }
    // the hashes e reads where a name may stand - in a storage slot, its
    // keys (hash_keys) -, the ones inside a hash before it
    void hash_cands(Value e, SmallVec<Value, 8>& out, MemoSet<Value>& seen) {
        if (!(e.is_expr() || e.is_list()) || !seen.add(e)) return;
        check_stack();
        if (e.is(Op::STORAGE, 3)) {
            hash_cands(e[0], out, seen);
            hash_cands(e[1], out, seen);
            hash_keys(e[2], out, seen);
            return;
        }
        if (e.is(Op::STORAGE_RANGE, 2)) {
            hash_keys(e[0], out, seen);
            hash_cands(e[1], out, seen);
            return;
        }
        for (Value a : e.args()) hash_cands(a, out, seen);
        if (e.is(Op::SHA3) && std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
    }
    void hash_keys(Value slot, SmallVec<Value, 8>& out, MemoSet<Value>& seen) {
        (void)slot_keys(slot, [&](Value k) {
            if (!holds_vote(k)) hash_cands(k, out, seen);
            return k;
        });
        wide_key_cands(slot, out, seen);
    }
    // (r12) the wide hashes that key a mapping in slot (wide_keys_put: where
    // they have a name they are written as it) - one that only slots read,
    // `stor8[sha3(targets, values, ...)]` in line after line, the batch's id
    // of a timelock: named where the first of them reads it
    void wide_key_cands(Value slot, SmallVec<Value, 8>& out, MemoSet<Value>& seen) {
        if (!slot.is_expr() || !(slot.is(Op::ADD) || slot.is(Op::SHA3))) return;
        check_stack();
        if (slot.is(Op::ADD)) {
            for (Value t : slot.args()) wide_key_cands(t, out, seen);
            return;
        }
        const auto parts = hash_parts(slot);
        for (usize i = 0; i < parts.size(); ++i) {
            const Value w = part_word(parts[i]);
            if (w.nil()) continue;
            const Value other = parts.size() == 2 ? part_word(parts[1 - i]) : Value();
            if (wide_key(w, other))
                hash_cands(w, out, seen);
            else
                wide_key_cands(w, out, seen);
        }
    }
    // w, a part of a hash whose other part is a number, is the wide hash of
    // more than two parts (kWideHash) that keys the mapping at that number
    bool wide_key(Value w, Value other) {
        return w.is(Op::SHA3) && !other.nil() && other.is_int() && hash_parts(w).size() > 2 && exact_.of(w) >= kWideHash;
    }
    // (r6 47) A mapping's key that is bytes of memory read at the top of a
    // word - `assetProxy[mem[608 len 4] << 224]`, a bytes4 the code read
    // from memory and hashed with the slot - prints in every line that reads
    // the mapping (the rounds put the slot's hash where it was a variable's,
    // the storage's forms read the mapping), and where the code wrote it for
    // the hash (`mem[0] = mem[608 len 4] << 224`): it is named as a hash is,
    // at the first line that reads it, its name in the slots' keys and
    // wherever else it holds (not in the bytes the printer decodes). No slot
    // of the storage's forms reads memory (may_be_slot): a name there is a
    // key, as it was.

    // (r12: and one that is the first bytes of a word of the calldata at an
    // offset that isn't a constant - `stor10[Mask(128, 128, cd[32 * idx +
    // _param2 + 36])]`, a bytes16 of an array the loop goes through, which
    // the memory pass reads where the code read its copy)
    static constexpr u8 kSliceFlags = F_MEM | F_CALLDATA | F_STORAGE;

    // fewer than 32 bytes of memory at the top of a word (mask_view: a
    // MASK_SHL's fields, x * 2^p as one), or of the calldata
    static bool top_slice(Value v) {
        if (!v.is_expr() || !v.has_flags(kSliceFlags)) return false;
        const alg::MaskShl m = alg::mask_view(v);
        if (!m.concrete() || m.hi() != 256) return false;
        if (m.x.is(Op::CALLDATALOAD, 1))
            return !m.x[0].is_small() && m.ioff() + m.isize() == 256 && m.isize() > 0 && m.isize() < 256 && m.isize() % 8 == 0;
        if (m.ioff() != 0 || !m.x.is(Op::MEM, 1) || !m.x[0].is(Op::RANGE, 2)) return false;
        const Value len = m.x[0][1];
        return len.is_small() && len.small_val() > 0 && len.small_val() < 32 && m.isize() == 8 * len.small_val();
    }
    // (r12) - and so is a word of a packed array of storage, at a place
    // computed: its slot's word shifted by it, `uint32(stor[(n + i) / 4 +
    // sha3(..)] / 256**(8 * ((n + i) % 4)))`, twice in each line that reads
    // the mapping
    static bool packed_word(Value v) {
        if (!v.is(Op::MASK_SHL, 4) || !v.has_flags(F_STORAGE)) return false;
        const Value x = v[3];
        if (x.is(Op::STORAGE, 3)) return !(v[1].is_int() && v[2].is_int());
        return x.is(Op::DIV, 2) && x[0].is(Op::STORAGE, 3) && !x[1].is_int();
    }
    // (r12) - and one put together of the bits of several words, an id with its type
    // in it: `stor4[Mask(32, 224, _5) | uint8(_param4) << 128 | uint128(_5)]` in each
    // line that fills its record, once the hash _5 is known to be the trace's variable
    bool key_of_parts(Value v) { return v.is(Op::OR) && exact_.of(v) >= kMinKey; }
    // the keys of slot that are such slices, such words (the parts of its
    // hashes, of the hashes in them, of a sum's)
    void slot_slice_keys(Value slot, MemoSet<Value>& seen) {
        if (!slot.is_expr() || !slot.has_flags(kSliceFlags) || !seen.add(slot)) return;
        check_stack();
        if (slot.is(Op::ADD)) {
            for (Value t : slot.args()) slot_slice_keys(t, seen);
            return;
        }
        if (!slot.is(Op::SHA3)) return;
        for (Value p : hash_parts(slot)) {
            const Value w = part_word(p);
            if (w.nil()) continue;
            if (top_slice(w) || packed_word(w) || key_of_parts(w))
                slice_keys_.add(w);
            else if (w.is(Op::SHA3))
                slot_slice_keys(w, seen);
        }
    }
    // those of every slot the trace reads or writes (before the walk)
    void collect_slice_keys(Value v, MemoSet<Value>& seen) {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(kSliceFlags) || !seen.add(v)) return;
        check_stack();
        if (v.is(Op::STORAGE, 3))
            slot_slice_keys(v[2], seen);
        else if (v.is(Op::STORE, 4))
            slot_slice_keys(v[2], seen);
        else if (v.is(Op::STORE_RANGE, 3) || v.is(Op::STORAGE_RANGE, 2))
            slot_slice_keys(v[0], seen);
        for (Value a : v.args()) collect_slice_keys(a, seen);
    }
    // the slice keys e reads (where a name may stand: not the bytes the
    // printer decodes, the caller's)
    void slice_cands(Value e, SmallVec<Value, 8>& out, MemoSet<Value>& seen) const {
        if (slice_keys_.empty() || !(e.is_expr() || e.is_list()) || !e.has_flags(kSliceFlags) || !seen.add(e)) return;
        check_stack();
        if (slice_keys_.contains(e)) {
            if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
            return;
        }
        for (Value a : e.args()) slice_cands(a, out, seen);
    }
    // a slot with the slice keys named here written as their names
    Value slot_slices_put(Value slot, const Env& env) {
        if (slice_keys_.empty() || !(slot.is_expr() || slot.is_list()) || !slot.has_flags(kSliceFlags)) return slot;
        check_stack();
        if (slice_keys_.contains(slot))
            if (const Value n = hash_name(slot, env); !n.nil()) return n;
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : slot.args()) {
            const Value n = slot_slices_put(a, env);
            changed |= n != a;
            args.push_back(n);
        }
        return changed ? mk_like_checked(slot, args.span()) : slot;
    }

    // (r12) Where a wide hash gets its name, planned before the walk: before
    // the first line that reads it in the innermost block that has all the
    // lines that do. The code computed it there or above, once, and wrote it
    // to memory - the scratch word of a mapping's slot, a digest's buffer:
    // `mem[_29 + 34] = _32`, _32 an order's hash - and that write was the
    // line that made its name. With the write gone, which nothing reads, each
    // branch had its own first line, a name read once there was put back,
    // and the hash - 230 characters - was written out in seven of
    // OneInchV5's; or it is read in storage slots alone, where no name is
    // made (`stor23[sha3(typehash, a, b, c)]`, an EIP-712 struct hash). Only
    // where the name stands for what is read: the walk names it as any hash
    // (name_hash_list) and puts the name where it still holds; one fewer than
    // two lines read is put back. Not one short once the hashes in it have
    // their names, nor one of constants, of a text (wide_named's).
public:
    void plan_hashes(Value trace) {
        struct At {
            u64 block;
            u32 line;
        };
        struct Reads {
            std::vector<At> first;  // (the first of them, as far as all of them share its place)
            u32 lines = 0;
        };
        std::unordered_map<u64, Reads> reads;
        std::vector<Value> order;  // (those inside a hash before it)
        std::vector<At> at;
        Memo<Value, bool> wide;
        u32 left = kPlanLines;
        auto has_wide = [&](auto&& self, Value e) -> bool {
            if (!(e.is_expr() || e.is_list())) return false;
            if (const bool* r = wide.find(e)) return *r;
            check_stack();
            bool r = e.is(Op::SHA3) && exact_.of(e) >= kWideHash && !constant_value(e) && !has_bytes(e);
            for (Value a : e.args()) r = self(self, a) || r;
            wide.put(e, r);
            return r;
        };
        auto hashes_of = [&](auto&& self, Value e, SmallVec<Value, 4>& out) -> void {
            if (!(e.is_expr() || e.is_list()) || !has_wide(has_wide, e)) return;
            for (Value a : e.args()) self(self, a, out);
            if (e.is(Op::SHA3) && exact_.of(e) >= kWideHash && !constant_value(e) && !has_bytes(e) &&
                std::find(out.begin(), out.end(), e) == out.end())
                out.push_back(e);
        };
        auto walk = [&](auto&& self, Value t) -> void {
            if (!t.is_list() || !has_wide(has_wide, t)) return;
            check_stack();
            for (u32 i = 0; i < t.size() && left; ++i) {
                poll();
                --left;
                const Value l = t[i];
                if (!l.is_expr() || !has_wide(has_wide, l)) continue;
                at.push_back(At{t.raw(), i});
                SmallVec<Value, 4> hs;
                for (u32 k = 0; k < l.size(); ++k)
                    if (arg_kind(l.op(), k) != Arg::Trace) hashes_of(hashes_of, l[k], hs);
                for (Value h : hs) {
                    Reads& r = reads[h.raw()];
                    if (r.lines++ == 0) {
                        order.push_back(h);
                        r.first = at;
                        continue;
                    }
                    usize k = 0;
                    while (k < r.first.size() && k < at.size() && r.first[k].block == at[k].block &&
                           r.first[k].line == at[k].line)
                        ++k;
                    // (two lines of one block: the first of them)
                    if (k < r.first.size() && k < at.size() && r.first[k].block == at[k].block) ++k;
                    r.first.resize(k);
                }
                for (u32 k = 0; k < l.size(); ++k)
                    if (arg_kind(l.op(), k) == Arg::Trace) self(self, l[k]);
                at.pop_back();
            }
        };
        walk(walk, trace);
        if (!left) return;
        std::unordered_map<u64, Value> named;  // (each planned hash, a name)
        for (Value h : order) {
            const Reads& r = reads[h.raw()];
            if (r.lines < 2 || r.first.empty()) continue;
            const Value name = Value::name(NameKind::TMP, 99999);
            Memo<Value, Value> memo;
            if (exact_.of(with_names(h, h, named, name, memo)) < kWideHash) continue;
            named.emplace(h.raw(), name);
            planned_[{r.first.back().block, r.first.back().line}].push_back(h);
        }
    }

private:
    static constexpr u32 kPlanLines = u32(1) << 20;
    std::map<std::pair<u64, u32>, SmallVec<Value, 2>> planned_;  // (block, line: the hashes named before it)
    // e with the hashes of named in it - not of, e itself - written as name
    static Value with_names(Value e, Value of, const std::unordered_map<u64, Value>& named, Value name, Memo<Value, Value>& memo) {
        if (!(e.is_expr() || e.is_list())) return e;
        if (e != of && named.contains(e.raw())) return name;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = with_names(a, of, named, name, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = changed ? mk_like_checked(e, args.span()) : e;
        memo.put(e, r);
        return r;
    }

    // the name of e's value (a hash) where the line is (nil: none)
    static Value hash_name(Value e, const Env& env) {
        Value name;
        env.each_named([&](Value n, Value v) {
            if (name.nil() && v == e) name = n;
        });
        return name;
    }
    // v may be named by a variable set right before the line that reads it
    // (name: one of the trace's own, set to it there): movable's terms but
    // its size - a name makes nothing larger
    static bool nameable(Value name, Value v) {
        const EffectSummary& vs = summary(v);
        if (vs.reads & S_GAS) return false;
        if (vs.reads & S_VARS) {
            if (vs.reads_any & S_VARS) return false;
            if (!name.nil() && !vs.var_reads.nil())
                for (Value x : vs.var_reads.args())
                    if (x == name) return false;
        }
        if (run_flags().msize && (vs.reads & (S_MEM | S_MSIZE))) return false;
        return !(vs.control & C_FAILS);
    }
    Value put_hashes(Value e, const Env& env) {
        if (env.empty() || !(e.is_expr() || e.is_list() || e.is_name(NameKind::TMP))) return e;
        names_.clear();
        return hash_named(e, env);
    }
    // e with the hashes named written as their names (and the variables
    // set to one, as it): in a storage slot, its keys alone (hash_slot_put);
    // not in arithmetic a check reads that decoded bytes have too
    Value hash_named(Value e, const Env& env) {
        if (e.is_name(NameKind::TMP)) {
            // (a variable set to a name made here: that name, hashes_only)
            const Value* x = env.find(e);
            return x && x->is_name(NameKind::TMP) ? *x : e;
        }
        if (!(e.is_expr() || e.is_list())) return e;
        if (const Value* r = names_.find(e)) return *r;
        check_stack();
        Value x = e;
        if (e.is(Op::SHA3) || slice_keys_.contains(e))
            if (const Value n = hash_name(unname(e, env), env); !n.nil()) x = n;
        // (arithmetic a check of the trace reads that the bytes the printer
        // decodes have too - a call's data, where no name stands: as it is,
        // the hashes in it too - lot 8's SafeMath finds it alike in the
        // check and in the line that uses it)
        if (x == e && arith_op(e)) {
            const Value r = unname(e);
            if (checked_words_.contains(r) && bytes_arith_.contains(r)) {
                names_.put(e, e);
                return e;
            }
        }
        if (x == e) {
            if (e.is(Op::STORAGE, 3)) {
                const Value a = hash_named(e[0], env), b = hash_named(e[1], env), sl = hash_slot_put(e[2], env);
                if (a != e[0] || b != e[1] || sl != e[2]) x = mk(Op::STORAGE, a, b, sl);
            } else if (e.is(Op::STORAGE_RANGE, 2)) {
                const Value sl = hash_slot_put(e[0], env), n = hash_named(e[1], env);
                if (sl != e[0] || n != e[1]) x = mk(Op::STORAGE_RANGE, sl, n);
            } else {
                SmallVec<Value, 8> args;
                bool changed = false;
                for (Value a : e.args()) {
                    const Value n = hash_named(a, env);
                    changed |= n != a;
                    args.push_back(n);
                }
                if (changed) x = mk_like_checked(e, args.span());
            }
        }
        names_.put(e, x);
        return x;
    }
    // a slot with its keys' hashes written as their names (a key that
    // holds a hash voting for the layout: as it is), and the variables set
    // to a name made here as it wherever they are in it (a variable is
    // nothing the storage's forms read: as unread as the name)
    Value hash_slot_put(Value slot, const Env& env) {
        slot = wide_keys_put(slot_slices_put(alias_put(slot, env), env), env);
        if (!(slot.is(Op::SHA3) || slot.is(Op::ADD))) return slot;
        return slot_keys(slot, [&](Value k) {
            if (holds_vote(k)) return wide_named(k, env, true);
            const Value n = hash_name(unname(k, env), env);
            return n.nil() ? hash_named(k, env) : n;
        });
    }
    // (r6 47) e with the hashes kWideHash wide or more that have a name here
    // written as the name - where no other hash is: in the bytes the printer
    // decodes (an EIP-712 digest's struct hash in the data of a call, a log,
    // the data's own word too: a name is a word as the hash is), in a key
    // that votes for a mapping's layout (votes: not the hash that votes
    // itself, holds_vote's two parts - the layout's own), in a kept check;
    // not one of constants alone or holding constant bytes (what it hashes
    // is what the line says: bytes_hashes'); the rest as it is
    Value wide_named(Value e, const Env& env, bool votes = false) {
        if (!(e.is_expr() || e.is_list())) return e;
        check_stack();
        if (e.is(Op::SHA3) && exact_.of(e) >= kWideHash && !(votes && votes_itself(e)) && !constant_value(e) &&
            !has_bytes(e))
            if (const Value n = hash_name(unname(e, env), env); !n.nil()) return n;
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = wide_named(a, env, votes);
            changed |= n != a;
            args.push_back(n);
        }
        return changed ? mk_like_checked(e, args.span()) : e;
    }
    // (r6 47) A slot with the wide hashes (kWideHash) of more than two parts
    // that key a mapping written as their names where they have one here:
    // one of the two parts of a hash whose other part is a number - the
    // mapping at that slot, `stor23[_43]` where _43 = sha3(typehash, a, b, c),
    // an EIP-712 struct hash - not a slot of the storage's forms (slot_keys
    // takes it for one under the order that reads the hash's first part as
    // the slot: no mapping's element is hashed from four words); the slots
    // in it - its own hashes - as they are
    Value wide_keys_put(Value slot, const Env& env) {
        if (!slot.is_expr() || !(slot.is(Op::ADD) || slot.is(Op::SHA3))) return slot;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        if (slot.is(Op::ADD)) {
            for (Value t : slot.args()) {
                const Value n = t.is(Op::SHA3) || t.is(Op::ADD) ? wide_keys_put(t, env) : wide_nested(t, env);
                changed |= n != t;
                args.push_back(n);
            }
            return changed ? mk_like_checked(slot, args.span()) : slot;
        }
        const bool data = slot.size() == 1 && slot[0].is(Op::DATA);
        const auto parts = hash_parts(slot);
        for (usize i = 0; i < parts.size(); ++i) {
            Value p = parts[i];
            if (const Value w = part_word(p); !w.nil() && (w.is(Op::SHA3) || w.is(Op::ADD) || w.has_flags(F_STORAGE))) {
                const Value other = parts.size() == 2 ? part_word(parts[1 - i]) : Value();
                Value r = w;
                if (wide_key(w, other)) {
                    if (const Value n = hash_name(unname(w, env), env); !n.nil()) r = n;
                } else {
                    r = w.is(Op::SHA3) || w.is(Op::ADD) ? wide_keys_put(w, env) : wide_nested(w, env);
                }
                if (r != w) p = mk(Op::SIZED, parts[i][0], r);
            }
            changed |= p != parts[i];
            args.push_back(p);
        }
        if (!changed) return slot;
        return data ? mk(Op::SHA3, mk_like(slot[0], args.span())) : mk_like_checked(slot, args.span());
    }
    // (the keys read from storage in a slot's word - `stor27[stor23[k]]`: the
    // slots of those reads, as wide_keys_put)
    Value wide_nested(Value e, const Env& env) {
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        check_stack();
        if (e.is(Op::STORAGE, 3)) {
            const Value s = wide_keys_put(e[2], env);
            return s == e[2] ? e : mk(Op::STORAGE, e[0], e[1], s);
        }
        if (e.is(Op::SHA3) || e.is(Op::ADD)) return wide_keys_put(e, env);
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = wide_nested(a, env);
            changed |= n != a;
            args.push_back(n);
        }
        return changed ? mk_like_checked(e, args.span()) : e;
    }
    // a hash of two parts, a number and a word that isn't one (holds_vote's
    // test of the hash itself)
    static bool votes_itself(Value e) {
        if (!e.is(Op::SHA3)) return false;
        const auto parts = hash_parts(e);
        auto word_of = [](Value p) {
            if (p.is(Op::SIZED, 2) && p[0] == Value::small(32) &&
                !(p[1].is_bytes() || (p[1].is_expr() && info(p[1].op()).sort == Sort::Bytes)))
                return p[1];
            return p;
        };
        return parts.size() == 2 && word_of(parts[0]).is_int() != word_of(parts[1]).is_int();
    }
    // e with the variables set to a name made here written as it (hashes_only)
    Value alias_put(Value e, const Env& env) {
        if (e.is_name(NameKind::TMP)) {
            const Value* x = env.find(e);
            return x && x->is_name(NameKind::TMP) ? *x : e;
        }
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = alias_put(a, env);
            changed |= n != a;
            args.push_back(n);
        }
        return changed ? mk_like_checked(e, args.span()) : e;
    }
    // the hashes cs (of the line's expressions roots) named by variables
    // set before the line: not one named there already, not one holding
    // what the run of checks right before the line reads where the line
    // uses arithmetic they check - lot 8's SafeMath finds the checks'
    // operands in the line that uses them (as the long lines' keys). A
    // value named again gets the same name (an if whose branches read the
    // same hash names it the same: the folder merges what they end with).
    // (into: where the names made go - made, or made_conds)
    void name_hash_list(std::span<const Value> cs, std::span<const Value> roots, Env& env, SmallVec<Value, 4>& before,
                        SmallVec<Value, 16>* into = nullptr) {
        if (cs.empty()) return;
        MemoSet<Value> seen, checked, checked_arith;
        checked_parts(checked, &checked_arith);
        std::vector<Value> post;
        for (Value r : roots) post_order(r, seen, post);
        bool user = false;
        for (Value e : post) user = user || (arith_op(e) && checked_arith.contains(e));
        for (Value c : cs) {
            // (c as the line has it, the hashes in it named already; its
            // value - the names its own: raw - is what a name stands for)
            const Value raw = unname(c, env);
            // (one narrower than kMinHash - sha3(38), an array's place, or
            // sha3(_292) -: as it is, its name's line saves nothing)
            if (!hash_name(raw, env).nil() || !nameable(Value(), raw) || exact_.of(c) < kMinHash) continue;
            // (a wide one named all the same: a name in a check and its use
            // alike - wide_named)
            if (user && holds_in(c, checked) && exact_.of(c) < kWideHash) continue;
            Value& name = long_names_[raw.raw()];
            if (name.nil()) {
                name = fresh_hash ? fresh_hash() : fresh();
                (into ? *into : made).push_back(name);
                long_values_[name.raw()] = raw;
            }
            const Value sv = mk(Op::SETVAR, name, put(raw, env));
            before.push_back(sv);
            // (a name set again: what was known of its old value goes)
            env.kill(summary(sv));
            env.set(name, raw, true);
        }
    }
    // A name both branches of an if set, each before anything in it that
    // may change what its hash reads, set once before the if: one line, at
    // the if's indent, where each branch had its own (the hash read there as
    // at the branches' start). In the order the then branch sets them.
    void hoist_hash_names(Value& t, Value& e, const alg::Facts& fl, SmallVec<Value, 4>& before) {
        if (!t.is_list() || !e.is_list()) return;
        std::vector<Value> tl(t.args().begin(), t.args().end()), el(e.args().begin(), e.args().end());
        auto clear = [&](const std::vector<Value>& ls, usize at, const EffectSummary& vs) {
            EffectSummary seen;
            for (usize k = 0; k < at; ++k) seen = combine(seen, summary(ls[k]), true);
            return !changes(seen, vs, &fl);
        };
        bool moved = false;
        for (usize i = 0; i < tl.size(); ++i) {
            const Value x = tl[i];
            if (!x.is(Op::SETVAR, 2) || std::find(made.begin(), made.end(), x[0]) == made.end()) continue;
            usize j = 0;
            while (j < el.size() && el[j] != x) ++j;
            if (j == el.size()) continue;
            const EffectSummary& vs = summary(x[1]);
            if (!clear(tl, i, vs) || !clear(el, j, vs)) continue;
            before.push_back(x);
            tl.erase(tl.begin() + i);
            el.erase(el.begin() + j);
            --i;
            moved = true;
        }
        if (!moved) return;
        t = mk_trace(std::span<const Value>(tl.data(), tl.size()));
        e = mk_trace(std::span<const Value>(el.data(), el.size()));
    }
    // (r8) A sum of positions both branches of an if name (sum_name: each a
    // name of its own), each before anything in it that may change what the
    // sum reads - the base of a buffer the lines of both write through, `_17
    // = ceil32(_1) + ceil32(_2) + ... ` in one, `_19 = ` the same in the
    // other, and again in the loop after them -, is named once before the
    // if: the then branch's line there, the else branch's name read as it.
    // The names set so and their sums (out: the lines), for the paths past
    // the if - where both branches still hold them, the sum is the name's
    // there too (the lines after read it, none names it again).
    void hoist_sum_names(Value& t, Value& e, const alg::Facts& fl, SmallVec<Value, 4>& before, SmallVec<Value, 4>& out,
                         SmallVec<Value, 4>& else_names) {
        if (!t.is_list() || !e.is_list() || made_sums.empty()) return;
        std::vector<Value> tl(t.args().begin(), t.args().end()), el(e.args().begin(), e.args().end());
        auto clear = [&](const std::vector<Value>& ls, usize at, const EffectSummary& vs) {
            EffectSummary seen;
            for (usize k = 0; k < at; ++k) seen = combine(seen, summary(ls[k]), true);
            return !changes(seen, vs, &fl);
        };
        auto sum = [&](Value x) {
            return x.is(Op::SETVAR, 2) && std::find(made_sums.begin(), made_sums.end(), x[0]) != made_sums.end();
        };
        std::unordered_map<u64, Value> back;  // (the else branch's name -> the then branch's)
        for (usize i = 0; i < tl.size(); ++i) {
            const Value x = tl[i];
            if (!sum(x)) continue;
            usize j = 0;
            while (j < el.size() && !(sum(el[j]) && el[j][1] == x[1] && el[j][0] != x[0])) ++j;
            if (j == el.size()) continue;
            const EffectSummary& vs = summary(x[1]);
            if (!clear(tl, i, vs) || !clear(el, j, vs)) continue;
            before.push_back(x);
            out.push_back(x);
            else_names.push_back(el[j][0]);
            back.emplace(el[j][0].raw(), x[0]);
            tl.erase(tl.begin() + i);
            el.erase(el.begin() + j);
            --i;
        }
        if (back.empty()) return;
        t = mk_trace(std::span<const Value>(tl.data(), tl.size()));
        Memo<Value, Value> memo;
        e = put_back(mk_trace(std::span<const Value>(el.data(), el.size())), back, memo);
    }
    // (r12, long_only) A read of memory that a line of an if's then branch
    // named (a long line's part), and that its else branch, l's, reads too:
    // named once before the if, where nothing before the name in the one and
    // nothing in the other may change it. The else branch's lines, and those
    // past the if, read the name - as where each branch had a line long enough
    // to name it: uniswap v4's pool.liquidity, `mem[_849 + 80 len 16]`, read by
    // 200 lines past an if one branch of which keeps its sums in variables of
    // its own (arms.cpp: two arms alike once the writes between are gone).
    void share_reads(Value& t, Value e, Env& ee, const alg::Facts& fl, SmallVec<Value, 4>& before) {
        if (!t.is_list() || !e.is_list() || e.size() == 0) return;
        const std::function<bool(Value, Value)> reads = [&](Value v, Value w) {
            if (v == w) return true;
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM)) return false;
            check_stack();
            return std::any_of(v.begin(), v.end(), [&](Value a) { return reads(a, w); });
        };
        SmallVec<Value, 4> shared;
        SmallVec<Value, 32> rest;
        EffectSummary seen;
        for (Value x : t.args()) {
            if (x.is(Op::SETVAR, 2) && x[1].is(Op::MEM, 1) && std::find(made.begin(), made.end(), x[0]) != made.end() &&
                !changes(seen, summary(x[1]), &fl)) {
                if (std::find(shared.begin(), shared.end(), x) != shared.end()) continue;  // (set again: the same)
                if (!changes(summary(e), summary(x[1]), &fl) && reads(e, x[1])) {
                    shared.push_back(x);
                    continue;
                }
            }
            seen = combine(seen, summary(x), true);
            rest.push_back(x);
        }
        if (shared.empty()) return;
        t = mk_trace(rest.span());
        for (Value x : shared) {
            before.push_back(x);
            ee.kill(summary(x));
            ee.set(x[0], x[1], true);
        }
    }
    Value name_hashes(Value l, Env& env, SmallVec<Value, 4>& before) {
        if (!naming || !l.is_expr() || !reads_words(l)) return l;
        SmallVec<Value, 8> cs;
        SmallVec<Value, 4> roots;
        MemoSet<Value> seen;
        if (l.is(Op::STORE, 4)) {
            hash_keys(l[2], cs, seen);
            hash_cands(l[3], cs, seen);
            roots.push_back(l[3]);
        } else if (l.is(Op::STORE_RANGE, 3)) {
            hash_keys(l[0], cs, seen);
            hash_cands(l[1], cs, seen);
            hash_cands(l[2], cs, seen);
            roots.push_back(l[2]);
        } else if (l.is(Op::SETVAR, 2) && l[1].is(Op::SHA3)) {
            // (a variable set to a hash is its name: the hashes in it)
            for (Value a : l[1].args()) hash_cands(a, cs, seen);
            roots.push_back(l[1]);
        } else {
            (void)map_line_exprs(l, [&](Value e, Pos pos) {
                if (pos != Pos::Bytes) {
                    hash_cands(e, cs, seen);
                    roots.push_back(e);
                }
                return e;
            });
        }
        // (the slice keys it reads: named as the hashes - r6 47)
        if (!slice_keys_.empty()) {
            MemoSet<Value> seen_slices;
            if (l.is(Op::STORE, 4)) slice_cands(l[2], cs, seen_slices);
            if (l.is(Op::STORE_RANGE, 3)) slice_cands(l[0], cs, seen_slices);
            for (Value r : roots) slice_cands(r, cs, seen_slices);
        }
        const usize n0 = before.size();
        name_hash_list(cs.span(), roots.span(), env, before);
        if (before.size() == n0) return l;
        const Value r = subst_line(l, env);
        if (r != l) cx().pcs.inherit(r, l);
        for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
        return r;
    }

    // (r12, words_only) A variable set to a word that another variable holds
    // here - `_58 = mem[_18 + 160]` where `_88` was set to it and nothing
    // wrote there since: the read a line further down names again, as the trace
    // has it, or as the pass of the long lines made it - is that variable:
    // `_58 = _88`, NIL where l is no such line. The lines after it read `_88`
    // where both still hold (a plain entry, copies_read), and `_58` goes with
    // its last reader (drop_unread).
    Value word_copy(Value l, Env& env) {
        if (!l.is(Op::SETVAR, 2) || !l[0].is_name(NameKind::TMP) || !held_read(l[1])) return Value();
        Value n = env.word_of(l[1]);
        if (n.nil())
            if (n = env.held(l[1]); !n.nil() && n != l[0] && named_word(l[1])) env.activate(n);
        return n.nil() || n == l[0] ? Value() : mk(Op::SETVAR, l[0], n);
    }
    // a word a variable set to it holds (a whole entry): one that gets a name,
    // or of the calldata or of what a call returned at an offset the code
    // computed, however short it prints - `_36 = _9[_7]` read again at each step
    // of an iteration
    bool held_read(Value v) { return named_word(v) || returned_word(v) || (v.is(Op::CALLDATALOAD, 1) && !v[0].is_small()); }
    // l with the variables that copy another's word (word_copy) read as that
    // one: its expressions - an if's condition, a loop's start values (its
    // condition, read again at every test: line_words)
    Value copies_read(Value l, const Env& env) {
        if (copied.empty() || env.empty() || !l.has_flags(F_VAR) || l.is(Op::LABEL) || l.is(Op::LOOP_PATH)) return l;
        Value r;
        if (l.is(Op::WHILE, 4)) {
            if (!l[3].is_list()) return l;
            SmallVec<Value, 8> items;
            bool changed = false;
            for (Value x : l[3].args()) {
                const Value e = x.is(Op::SETVAR, 2) ? alias_put(x[1], env) : Value();
                const Value y = e.nil() || e == x[1] ? x : mk(Op::SETVAR, x[0], e);
                changed |= y != x;
                items.push_back(y);
            }
            if (!changed) return l;
            r = mk(Op::WHILE, l[0], l[1], l[2], mk_like(l[3], items.span()));
        } else {
            r = map_line_exprs(l, [&](Value e, Pos) { return alias_put(e, env); });
            if (r == l) return l;
        }
        // (a line the trace has twice stays one: expr_words_of)
        if (repeated_lines_.contains(l)) (void)repeated_lines_.add(r);
        cx().pcs.inherit(r, l);
        return r;
    }
    // (r6 43) a line of the words of buffers' pass (words_only): the words
    // it reads in a place or hashes named before it, the words named where
    // they hold written as the names; the trace's variables set to such a
    // word (whole entries) and the names killed as in line(), the floors
    // carried as there
    Value line_words(Value l, Env& env, alg::Facts& fl, Value trace, u32 i, SmallVec<Value, 4>& before) {
        if (!l.is_expr()) return l;
        const Value as_was = l;  // (the names' anchor: the line as the trace has it)
        data_line_ = l;
        data_held_ = !repeated_lines_.contains(l);
        l = copies_read(l, env);
        const Value whole = l;  // (as the trace has it, a word's copies read as the first)
        if (!l.is(Op::WHILE) && !l.is(Op::LABEL) && !l.is(Op::LOOP_PATH)) l = low_line(l, env);
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                anchor_ = as_was;
                Value cond = name_buffer_words(l, env, fl, before) ? put(l[0], env) : l[0];
                if (cond != l[0]) cond = simplify_word(cond);
                if (l.size() > 2 && cond.has_flags(F_MEM | F_CALLDATA) && (only_fails(l[1]) || only_fails(l[2])))
                    checked_arith(cond, raw_checks_);
                // (r8: a word both branches read first in the bytes the
                // printer decodes: named before the if)
                if (l.size() > 2 && l[1].has_flags(F_MEM) && l[2].has_flags(F_MEM) && !only_fails(l[1]) && !only_fails(l[2])) {
                    SmallVec<Value, 4> wt, we;
                    first_data_words(l[1], fl, wt);
                    if (!wt.empty()) first_data_words(l[2], fl, we);
                    const usize n0 = before.size();
                    for (Value w : wt)
                        if (std::find(we.begin(), we.end(), w) != we.end()) name_buffer_word(w, env, fl, before, true);
                    for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                }
                Env et(env), ee(env);
                alg::Facts ft = fl, fe = fl;
                names_set(before.span());
                const Path at = path_;
                passed(l[0], true);
                // (the indent of a branch's lines: as line())
                const bool check = only_fails(l[1]) || (l.size() > 2 && only_fails(l[2]));
                depth_ += !check;
                const Value t = walk(l[1], et, ft);
                const Path then_path = std::exchange(path_, at);
                passed(l[0], false);
                const Value e = l.size() > 2 ? walk(l[2], ee, fe) : Value();
                depth_ -= !check;
                const Path else_path = path_;
                const bool t_ends = ends(t), e_ends = e.nil() ? false : ends(e);
                if (t_ends && !e_ends) {
                    env = ee;
                    fl = fe;
                } else if (e_ends && !t_ends) {
                    env = et;
                    fl = ft;
                    path_ = then_path;
                } else if (!t_ends && !e_ends) {
                    et.meet(ee);
                    env = et;
                    fl = meet_paths(at, then_path, else_path, fl, ft, fe);
                }
                if (cond == l[0] && t == l[1] && (l.size() < 3 || e == l[2])) return l;
                SmallVec<Value, 3> a{cond, t};
                if (l.size() > 2) a.push_back(e);
                const Value r = mk_like(l, a.span());
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::WHILE: {
                // (its setvars and its condition: the names made before it
                // where those read words of buffers so - none made here)
                Value sv = l[3];
                if (sv.is_list() && (env.any_word() || env.any_end())) {
                    SmallVec<Value, 8> items;
                    bool changed = false;
                    for (Value x : sv.args()) {
                        Value y = x;
                        if (x.is(Op::SETVAR, 2))
                            if (const Value e = low_value(x[1], env); e != x[1]) y = mk(Op::SETVAR, x[0], e);
                        SmallVec<Value, 4> cs;
                        if (env.any_word() && y.is(Op::SETVAR, 2) && (line_place_words(y, cs), !cs.empty())) {
                            const Value e = simplify_word(put(y[1], env, 1));
                            if (e != y[1]) y = mk(Op::SETVAR, y[0], e);
                        }
                        changed |= y != x;
                        items.push_back(y);
                    }
                    if (changed) sv = mk_like(sv, items.span());
                }
                const LoopWrites writes = loop_writes(l, fl, before.span());
                // (r8) the words of buffers its condition reads that no
                // iteration changes - a bound read from a struct, `while x <
                // mem[_8 + 672]`: named before the loop (the name holds at
                // every test; one the body alone would read is the body's)
                {
                    SmallVec<Value, 4> cs;
                    MemoSet<Value> si, so;
                    expr_words_of(l);
                    const bool ok = place_words(l[0], false, cs, si, so);
                    expr_words_ = false;
                    if (ok) {
                        anchor_ = as_was;
                        const usize n0 = before.size();
                        for (Value c : cs)
                            if ((buffer_word(c) || wide_cd(c)) && !loop_changes(writes, c)) name_buffer_word(c, env, fl, before);
                        for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                    }
                }
                go_past_loop(writes, env, fl, before.span());
                Env inside(env);
                alg::Facts fin = fl;
                // (the copies that hold at every test)
                Value cond = low_value(copied.empty() ? l[0] : alias_put(l[0], inside), inside);
                if (inside.any_word()) {
                    SmallVec<Value, 4> cs;
                    MemoSet<Value> si, so;
                    expr_words_of(l);
                    const bool reads = place_words(cond, false, cs, si, so) && !cs.empty();
                    expr_words_ = false;
                    if (reads) cond = simplify_word(put(cond, inside));
                }
                const Path at = path_;
                passed(l[0], true);
                ++depth_;
                const Value body = walk(l[1], inside, fin);
                --depth_;
                path_ = at;
                fl = floor_exit(fl, l);
                if (cond == l[0] && body == l[1] && sv == l[3]) return l;
                const Value r = mk(Op::WHILE, cond, body, l[2], sv);
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::LABEL: {
                fl = alg::Facts{};
                path_ = Path{};
                env.kill(summary(l));
                EffectSummary rest;
                for (u32 j = i + 1; j < trace.size(); ++j) rest = combine(rest, summary(trace[j]), true);
                rest.control &= ~C_ENDS;
                env.kill(rest);
                return l;
            }
            case Op::LOOP_PATH: {
                fl = alg::Facts{};
                path_ = Path{};
                Env inside(env);
                inside.kill(summary(l));
                alg::Facts fin;
                const Value t = walk(l[0], inside, fin);
                path_ = Path{};
                env.kill(summary(l));
                return t == l[0] ? l : mk(Op::LOOP_PATH, t, l[1]);
            }
            default: break;
        }
        anchor_ = as_was;
        if (const Value r = word_copy(l, env); !r.nil()) {
            env.kill(summary(r));
            fl = floor_transfer(fl, r);
            env.set(r[0], r[1]);
            copied.push_back(r[0]);
            cx().pcs.inherit(r, as_was);
            return r;
        }
        Value r = name_buffer_words(l, env, fl, before) ? subst_line(l, env) : l;
        // (r12) - and a variable set to a word that another one holds here is that
        // one: the length of an array the code reads again once it has copied its
        // elements, `_117 = mem[_28 + 448]` where `_12` has it - two names for one
        // value, a product checked by the one and read by the other (c00984)
        if (l.is(Op::SETVAR, 2) && r.is(Op::SETVAR, 2) && buffer_word(l[1]) && !repeated_lines_.contains(l)) {
            Value n = env.word_of(l[1]);
            if (n.nil()) n = env.held(l[1]);
            if (!n.nil() && n != l[0]) r = mk(Op::SETVAR, l[0], n);
        }
        if (r.is(Op::REQUIRE) && r.size() > 0 && r[0].has_flags(F_MEM | F_CALLDATA)) checked_arith(r[0], raw_checks_);
        // (r8) the bytes the printer decodes: a word of a buffer they read
        // twice or more named before the line; the words a data name holds
        // here written as it (data_words)
        if (!reads_words(l) && reads_named(l)) {
            SmallVec<Value, 4> ws;
            SmallVec<u32, 4> times;
            data_words(l, ws, times);
            data_cd_words(l, ws, times);
            const usize n0 = before.size();
            for (usize k = 0; k < ws.size(); ++k)
                if (times[k] >= 2) name_buffer_word(ws[k], env, fl, before, true);
            for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
            // (r12: what the function returns reads as the variable that holds
            // it, whichever: a line each path ends with - said of no memory it
            // is one the folder may write at each end, not one the paths are
            // nested for)
            data_any_ = l.is(Op::RETURN);
            {
                Memo<Value, Value> memo;
                // (a length now a word: the array the printer reads from
                // it - abi_arrays, as postprocess_exps before the naming)
                const Value q = map_line_exprs(r, [&](Value e, Pos pos) {
                    if (pos != Pos::Bytes) return e;
                    const Value n = data_named(e, env, memo);
                    return n != e && n.is(Op::DATA) ? abi_arrays(n) : n;
                });
                if (q != r) r = q;
            }
            // (r12: the operands of the words computed there, and the line's
            // own words - a topic, a call's address)
            if (data_held_) {
                const Value q = map_line_exprs(r, [&](Value e, Pos pos) { return operands_named(e, pos != Pos::Bytes, env); });
                if (q != r) r = q;
            }
            data_held_ = false;
            data_any_ = false;
            r = map_line_exprs(r, [&](Value e, Pos pos) { return pos == Pos::Bytes ? address_words(e, fl) : e; });
        }
        if (!reads_words(l) && env.any_word()) {
            Memo<Value, Value> memo;
            if (const Value q = map_line_exprs(r, [&](Value e, Pos) { return bytes_named(e, env, memo); }); q != r) r = q;
        }
        // (r6 46) a call's, a log's, a return's or a revert's data - the
        // bytes the printer decodes, in which no name is made - or a write's
        // value reads the low bytes of a word a name holds here (an address
        // field of a struct, which a line before hashed into a key or wrote
        // whole: c00794's `address(mem[_155 + 864])`): those bytes are the
        // name's, as in the line that named it - a name made by another line
        // stands in them
        // (r12: the topics of an event are values: such a word is the name
        // there as where a line before read it - `indexed _1`, not `indexed
        // mem[32 * idx + 160]` past `if not hasRole[_1][caller]` -, and its
        // last bytes the name's, `indexed to=address(_29)`, not `mem[_1 + 172
        // len 20]` where the memory pass knows that nothing wrote it since)
        if ((!reads_words(l) || l.is(Op::SETMEM, 2)) && env.any_word()) {
            Memo<Value, Value> memo, topics;
            const bool log = is_log(l);
            const Value q = map_line_exprs(r, [&](Value e, Pos pos) {
                if (pos == Pos::Bytes) return buffer_named(e, env, true, memo, true);
                if (!log) return e;
                if (const Value w = sliced_word(e); !w.nil())
                    if (const Value n = env.word_of(w); !n.nil())
                        return mk(Op::MASK_SHL, Value::small(8 * e[0][1].small_val()), Value::small(0), Value::small(0), n);
                return buffer_named(e, env, true, topics);
            });
            if (q != r) r = q;
        }
        // (r12) a word of the calldata: calldata_named
        if (env.any_word() && r.has_flags(F_CALLDATA) &&
            (!reads_words(l) || l.is(Op::SETMEM, 2) || (l.is(Op::SETVAR, 2) && !any_cd(l[1])))) {
            Memo<Value, Value> memo;
            const Value q = map_line_exprs(r, [&](Value e, Pos) { return calldata_named(e, env, memo); });
            if (q != r) r = q;
        }
        if (r != l) {
            // (a name in a sum's place: the normal form again)
            const Value q = simplify_line(r);
            if (!q.nil()) r = q;
            // (which has an address's word as 12 zero bytes and 20 of memory)
            if (!reads_words(l) && r.has_flags(F_MEM))
                r = map_line_exprs(r, [&](Value e, Pos pos) { return pos == Pos::Bytes ? address_words(e, fl) : e; });
            cx().pcs.inherit(r, l);
        }
        go_past(r, env, fl, before.span());
        if (whole.is(Op::SETVAR, 2)) renew_made(r, whole[1]);
        // (a variable of the trace set to a word of a buffer holds it where
        // nothing since changed it - its name where a line reads it so; r12:
        // set to a value whose low bytes are memory's, those bytes)
        if (l.is(Op::SETVAR, 2) && r.is(Op::SETVAR, 2) && r[0] == l[0] && l[0].is_name(NameKind::TMP)) {
            const Value low = low_slice(whole[1]);
            if ((held_read(l[1]) || any_cd(l[1])) && movable(l[0], l[1])) {
                env.set(l[0], l[1], true, Value(), true);
                if (low == l[1]) env.ends_at(l[0]);
            } else if (!low.nil() && movable(l[0], low)) {
                env.set(l[0], low, true, Value(), true);
                // (the free pointer's word aside: no field of it is read)
                if (low[0][0] != Value::small(64)) env.ends_at(l[0]);
            }
        }
        return r;
    }

    // a line, env going forward through it
    Value line(Value l, Env& env, alg::Facts& fl, Value trace, u32 i, SmallVec<Value, 4>& before) {
        if (!l.is_expr()) return l;
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                const bool dominated = long_only && (only_fails(l[1]) || (l.size() > 2 && only_fails(l[2]))) && dominated_check(l[0]);
                const bool kept = hashes_only && (only_fails(l[1]) || (l.size() > 2 && only_fails(l[2]))) && kept_check(l[0]);
                Value cond = dominated || kept ? l[0] : put(l[0], env);
                // (hashes_only: a hash's name stands where the hash was - the
                // line as it is around it, nothing to simplify)
                if (naming && !hashes_only && cond != l[0]) cond = simplify_word(cond);
                if (kept) {
                    // (a kept check's wide hashes named all the same - the
                    // check of an EIP-712 digest as the line that uses it:
                    // wide_named)
                    SmallVec<Value, 8> cs0, cs;
                    SmallVec<Value, 4> roots{cond};
                    MemoSet<Value> seen;
                    hash_cands(cond, cs0, seen);
                    for (Value c : cs0)
                        if (exact_.of(c) >= kWideHash) cs.push_back(c);
                    const usize n0 = before.size();
                    name_hash_list(cs.span(), roots.span(), env, before);
                    cond = wide_named(cond, env);
                    for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                } else if (dominated) {
                } else if (hashes_only) {
                    // (a condition's hashes named before the if; an if whose
                    // branches each only set the same variable - one line,
                    // cleanup_conds' `v = not c or x` -, its values' too:
                    // hashes, read there as at the branches' start)
                    SmallVec<Value, 8> cs;
                    SmallVec<Value, 4> roots{cond};
                    MemoSet<Value> seen;
                    hash_cands(cond, cs, seen);
                    if (l.size() > 2 && l[1].is_list() && l[2].is_list() && l[1].size() == 1 && l[2].size() == 1 &&
                        l[1][0].is(Op::SETVAR, 2) && l[2][0].is(Op::SETVAR, 2) && l[1][0][0] == l[2][0][0])
                        for (u32 b = 1; b <= 2; ++b) {
                            hash_cands(l[b][0][1], cs, seen);
                            roots.push_back(l[b][0][1]);
                        }
                    // (the slice keys it reads: named as the hashes - r6 47)
                    MemoSet<Value> seen_slices;
                    for (Value r : roots) slice_cands(r, cs, seen_slices);
                    const usize n0 = before.size();
                    name_hash_list(cs.span(), roots.span(), env, before);
                    if (before.size() != n0) {
                        cond = put(cond, env);
                        for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                    }
                } else if (rounded_only) {
                    // (a condition of rounded lengths: its base named)
                    SmallVec<Value, 4> es{cond};
                    const usize n1 = before.size();
                    SmallVec<Value, 6> wider;  // (es: read with them)
                    if (name_rounded_exprs(es, env, before, wider)) {
                        cond = simplify_word(es[0]);
                        for (usize j = n1; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                    }
                } else if (naming && !long_only) {
                    const usize n0 = before.size();
                    anchor_ = l;
                    name_in(cond, env, fl, before);
                    name_words(cond, env, fl, before);
                    hoist_words(l, env, fl, before);
                    if (before.size() != n0) cond = simplify_word(put(cond, env));
                } else if (long_only) {
                    // (a long condition: the parts it repeats named; an if
                    // whose branches each only set the same variable, its
                    // condition and both values as the one line
                    // cleanup_conds makes of them - `v = not c or x`,
                    // sc_trace -, their names set before the if: values that
                    // can't fail, read there as at the branches' start)
                    cond = held_cond(cond, env);
                    SmallVec<Value, 4> es{cond};
                    if (l.size() > 2 && l[1].is_list() && l[2].is_list() && l[1].size() == 1 && l[2].size() == 1 &&
                        l[1][0].is(Op::SETVAR, 2) && l[2][0].is(Op::SETVAR, 2) && l[1][0][0] == l[2][0][0]) {
                        es.push_back(l[1][0][1]);
                        es.push_back(l[2][0][1]);
                    }
                    const usize n0 = before.size();
                    if (name_long_exprs(es, 8, env, before)) {
                        cond = simplify_word(es[0]);
                        for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                    }
                }
                Env et(env), ee(env);
                alg::Facts ft = fl, fe = fl;
                // (a check's branch that goes on: the folder flattens it -
                // its lines print at the if's indent)
                const bool check = only_fails(l[1]) || (l.size() > 2 && only_fails(l[2]));
                depth_ += !check;
                names_set(before.span());
                const Path at = path_;
                passed(l[0], true);
                branch_check_ = l.size() > 2 && only_fails(l[2]) ? cond : Value();
                Value t = walk(l[1], et, ft);
                branch_check_ = only_fails(l[1]) ? cond : Value();
                if (long_only && l.size() > 2) {
                    const usize n0 = before.size();
                    share_reads(t, l[2], ee, fl, before);
                    for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                }
                const Path then_path = std::exchange(path_, at);
                passed(l[0], false);
                Value e = l.size() > 2 ? walk(l[2], ee, fe) : Value();
                const Path else_path = path_;
                branch_check_ = Value();
                depth_ -= !check;
                SmallVec<Value, 4> sums, else_names;  // (hoist_sum_names')
                if (naming && !e.nil()) {
                    const usize n0 = before.size();
                    if (hashes_only)
                        hoist_hash_names(t, e, fl, before);
                    else
                        hoist_sum_names(t, e, fl, before, sums, else_names);
                    for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                }
                // (a sum named before the if: the name's where the branches
                // that go on still hold it)
                SmallVec<Value, 4> held;
                for (usize k = 0; k < sums.size(); ++k) {
                    const Value* a = et.named_of(sums[k][0]);
                    const Value* b = ee.named_of(else_names[k]);
                    const bool ta = a && *a == sums[k][1], eb = b && *b == sums[k][1];
                    if ((ta || ends(t)) && (eb || ends(e)) && !(ends(t) && ends(e))) held.push_back(sums[k]);
                    // (the else branch's name is no more: what read it there
                    // reads the other)
                    ee.kill(summary(mk(Op::SETVAR, else_names[k], Value::small(0))));
                }
                const bool t_ends = ends(t), e_ends = e.nil() ? false : ends(e);
                if (t_ends && !e_ends) {
                    env = ee;
                    fl = fe;
                } else if (e_ends && !t_ends) {
                    env = et;
                    fl = ft;
                    path_ = then_path;
                } else if (!t_ends && !e_ends) {
                    et.meet(ee);
                    env = et;
                    fl = meet_paths(at, then_path, else_path, fl, ft, fe);
                }
                for (Value sv : held) {
                    env.set(sv[0], sv[1], true);
                    fl = floor_transfer(fl, sv);
                }
                names_set(held.span());
                // (both end: nothing after it runs)
                SmallVec<Value, 3> a{cond, t};
                if (l.size() > 2) a.push_back(e);
                Value r = mk_like(l, a.span());
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::WHILE: {
                // the setvars: at the entry, from env
                Value sv = subst_setvars(l[3], env);
                if (hashes_only && sv.is_list()) {
                    // (the setvars' hashes: named before the loop)
                    SmallVec<Value, 8> cs;
                    SmallVec<Value, 4> roots;
                    MemoSet<Value> seen;
                    for (Value x : sv.args())
                        if (x.is(Op::SETVAR, 2)) {
                            hash_cands(x[1], cs, seen);
                            roots.push_back(x[1]);
                        }
                    const usize n0 = before.size();
                    name_hash_list(cs.span(), roots.span(), env, before);
                    if (before.size() != n0) sv = subst_setvars(sv, env);
                } else if (naming && !long_only && !rounded_only && sv.is_list()) {
                    const usize n0 = before.size();
                    anchor_ = l;
                    for (Value x : sv.args())
                        if (x.is(Op::SETVAR, 2)) {
                            name_in(x[1], env, fl, before);
                            name_words(x[1], env, fl, before);
                        }
                    if (before.size() != n0) sv = subst_setvars(sv, env);
                }
                // (at its head, for every iteration, and after it: what the
                // paths that go on change - an iteration that reverts never
                // gets back -, decided with the floors none of them changes;
                // the paths that end walked in the body, line by line)
                const LoopWrites writes = loop_writes(l, fl, before.span());
                // (r10) The words its condition reads that no iteration
                // changes - a bound the code read once before the loop,
                // which the rounds put in the test where the floors show the
                // word unchanged: named before the loop as the setvars' are,
                // so that the test and the lines past the loop read one
                // name. (The setvars' read was the anchor of that name; once
                // the memory pass knows what the word held there - zeroes of
                // memory nothing wrote: c00966's loop over an array never
                // set -, the test is the first to read it.)
                if (naming && !hashes_only && !long_only && !rounded_only) {
                    SmallVec<Value, 4> ws;
                    word_reads(put(l[0], env), ws);
                    const usize n0 = before.size();
                    anchor_ = l;
                    for (Value w : ws)
                        if (!loop_changes(writes, w)) name_word(w, env, fl, before);
                    for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                }
                go_past_loop(writes, env, fl, before.span());
                if (hashes_only) {
                    // (the condition's hashes no iteration changes: named
                    // before the loop too, read there as at every iteration -
                    // the tail of a storage array cleared, `while _52 +
                    // sha3(_47) > s + sha3(_47)`, its slot a mapping's: a
                    // name the condition reads twice stays, made_conds)
                    SmallVec<Value, 8> all, cs;
                    MemoSet<Value> seen;
                    const Value c0 = put(l[0], env);
                    hash_cands(c0, all, seen);
                    for (Value c : all)
                        if (!loop_changes(writes, unname(c, env))) cs.push_back(c);
                    SmallVec<Value, 4> roots{c0};
                    const usize n0 = before.size();
                    name_hash_list(cs.span(), roots.span(), env, before, &made_conds);
                    for (usize j = n0; j < before.size(); ++j) cx().pcs.inherit(before[j], l);
                }
                Env inside(env);
                alg::Facts fin = fl;
                Value cond = put(l[0], inside);
                if (naming && !hashes_only && cond != l[0]) cond = simplify_word(cond);
                ++depth_;
                loop_body_ = true;
                const usize counters0 = counters_.size();
                if (const Value w = loops::summary(l).written; !w.nil())
                    for (Value n : w.args()) counters_.push_back(n);
                const Path at = path_;
                passed(l[0], true);
                Value body = walk(l[1], inside, fin);
                path_ = at;
                while (counters_.size() > counters0) counters_.pop_back();
                --depth_;
                fl = floor_exit(fl, l);
                Value r = mk(Op::WHILE, cond, body, l[2], sv);
                cx().pcs.inherit(r, l);
                // after it, the loop's variables' last values when lot 6
                // proves them (made of what the loop doesn't change) - (r12)
                // where its bound, or what a start reads, is in memory too, at
                // a place the floors say none of its writes is at: the length
                // word of the array it copies. (r12: not of one that names a word
                // of memory - mems.cpp loop_words, no variable of the loop as the
                // code has them -: the pointer past what the iterations allocated,
                // the place of what follows, is itself, at least its floor - `253 *
                // path.length + 3` for `_5`, from 64 * path.length + 192 up by 189,
                // says neither)
                if (!long_only && !rounded_only && !hashes_only && !only) {
                    std::optional<loops::Induction> ind = loops::induction(l);
                    if ((!ind || ind->trips.nil()) && l[0].has_flags(F_MEM)) {
                        Value bound;
                        ind = loops::induction_reading(l, &writes.in, bound);
                        if (ind && !bound.nil() && loop_changes(writes, bound)) ind.reset();
                    }
                    if (ind)
                        for (Value list : {ind->endvars, ind->endvars_mem}) {
                            if (!list.is_list()) continue;
                            for (Value e : list.args())
                                if (e.is(Op::SETVAR, 2) && is_var(e[0]) && !e[0].is_name(NameKind::TMP) && !loop_changes(writes, e[1]) && movable(e[0], e[1]))
                                    env.set(e[0], e[1]);
                        }
                }
                return r;
            }
            case Op::LABEL: {
                Value sv = subst_setvars(l[1], env);
                raw_loop_ = true;
                fl = fl.without_floors();
                path_ = Path{};
                env.kill(summary(l));
                // what the lines after it (run again from it) change
                EffectSummary rest;
                for (u32 j = i + 1; j < trace.size(); ++j) rest = combine(rest, summary(trace[j]), true);
                rest.control &= ~C_ENDS;
                env.kill(rest);
                Value r = sv == l[1] ? l : mk(Op::LABEL, l[0], sv);
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::LOOP_PATH: {
                fl = alg::Facts{};
                path_ = Path{};
                Env inside(env);
                inside.kill(summary(l));
                alg::Facts fin;
                raw_loop_ = true;
                loop_body_ = true;
                Value t = walk(l[0], inside, fin);
                path_ = Path{};
                env.kill(summary(l));
                return t == l[0] ? l : mk(Op::LOOP_PATH, t, l[1]);
            }
            default: break;
        }
        if (long_only && is_check(l) && dominated_check(l[0])) return l;
        if (hashes_only && is_check(l) && kept_check(l[0])) return l;
        // (r6 40, naming: a write whose whole value is the word a variable
        // of the trace holds - the rounds put the variable's value where the
        // floors showed the word unchanged - writes that variable: held_word)
        if (naming && !long_only && !rounded_only && !hashes_only && l.is(Op::SETMEM, 2)) l = held_word(l, env);
        Value r = subst_line(l, env);
        // (r12: in the rounds the write stays of the variable - written_word)
        if (!naming && r != l && l.is(Op::SETMEM, 2) && r.is(Op::SETMEM, 2) && written_word(l[1], r[1]))
            r = r[0] == l[0] ? l : mk(Op::SETMEM, r[0], l[1]);
        // (r12: a hash of what the storage holds, set to a second variable -
        // the code's own, and the word of memory it was written to, named
        // before a store of the slot (mems.cpp snapshot) - is the first one: past
        // the store its value can't stand for it, and the two compared -
        // SafeL2's `require(keccak256(data) == dataHash)`, both made of the
        // hash with the nonce before `nonce++` - would be two unknown words)
        if (!naming && r.is(Op::SETVAR, 2) && r[0].is_name(NameKind::TMP) && r[1].is(Op::SHA3) && r[1].has_flags(F_STORAGE))
            if (const Value n = env.holder(r[1], r[0]); n.is_name(NameKind::TMP)) r = mk(Op::SETVAR, r[0], n);
        if (naming && !hashes_only && r != l) {
            // (a name in a sum's place: the normal form again)
            const Value q = simplify_line(r);
            if (!q.nil()) r = q;
        }
        if (r != l) cx().pcs.inherit(r, l);
        anchor_ = l;
        if (naming && !long_only && !rounded_only && !hashes_only && l.is(Op::SETVAR, 2) && word_read(l[1]) && r.is(Op::SETVAR, 2) &&
            r[0].is_name(NameKind::TMP) && r[1].is_name(NameKind::TMP))
            word_alias.try_emplace(r[1].raw(), r[0]);
        r = name_line(r, env, fl, before);
        go_past(r, env, fl, before.span());
        if (only) {
            if (r.is(Op::SETVAR, 2) && r[0] == l[0] && only->contains(r[0]) && movable(r[0], r[1])) env.set(r[0], r[1]);
            return r;
        }
        // (naming: a variable the rounds left set to a read of one word of
        // memory stays as it is - its value isn't put where it is read, by
        // floors the names of the words have here and the rounds had not)
        const bool step = r.is(Op::SETVAR, 2) && wide_step(r[0], r[1]);
        if (!long_only && !rounded_only && !hashes_only && r.is(Op::SETVAR, 2) && is_var(r[0]) && movable(r[0], r[1]) &&
            !(naming ? !named_value(r[1]) && snapshot(r[1]) : step)) {
            env.set(r[0], r[1],
                    named_hash(r[0], r[1]) || named_power(r[0], r[1]) ||
                        (naming && (named_value(r[1]) || step || long_in(r[1], env))) || kept_tmp(r[0]),
                    value_deps(l[1], r[1], env));
            if (data_word(r[0], r[1])) env.mark_data(r[0]);
            if (!naming && read_again(r[0], r[1])) env.keep(r[0]);
            if (!naming && r[1].has_flags(F_MEM) && place_from(l[1]) && movable(l[0], l[1])) env.from(r[0], l[1]);
        }
        // (r6 40) - but it holds that word where nothing since changed it: a
        // write of the word read again is the variable's value written
        // (held_word; the word as the trace reads it, l's)
        if (naming && !long_only && !rounded_only && !hashes_only && l.is(Op::SETVAR, 2) && r.is(Op::SETVAR, 2) &&
            r[0] == l[0] && l[0].is_name(NameKind::TMP) && snapshot(l[1]) && !word_read(l[1]) && movable(l[0], l[1])) {
            env.set(l[0], l[1], true, Value(), true);
            if (snapshot(r[1]) && !word_read(r[1]) && movable(l[0], r[1])) env.from(l[0], r[1]);
        }
        // (hashes_only: a variable of the trace's own set to a hash no name
        // holds is its name, where it holds - no line made)
        if (hashes_only && l.is(Op::SETVAR, 2) && r.is(Op::SETVAR, 2) && is_var(r[0]) && l[1].is(Op::SHA3) &&
            hash_name(l[1], env).nil() && nameable(l[0], l[1]))
            env.set(l[0], l[1], true);
        // (hashes_only: one set to a hash a name made here holds - `_22 =
        // _24` - reads as that name where both hold, its line gone with its
        // readers: put_back_single)
        if (hashes_only && l.is(Op::SETVAR, 2) && r.is(Op::SETVAR, 2) && is_var(r[0]) && l[1].is(Op::SHA3) &&
            r[1].is_name(NameKind::TMP) && std::find(made.begin(), made.end(), r[1]) != made.end()) {
            env.set(r[0], r[1]);
            if (r[0].is_name(NameKind::TMP)) hash_alias.try_emplace(r[1].raw(), r[0]);
        }
        // (r12, long_only: one set to a word of memory holds it - held_words)
        if (long_only && l.is(Op::SETVAR, 2) && r.is(Op::SETVAR, 2) && r[0] == l[0] && l[0].is_name(NameKind::TMP) &&
            snapshot(l[1]) && movable(l[0], l[1])) {
            env.set(l[0], l[1], true, Value(), true);
            env.ends_at(l[0]);
        } else if (long_only && l.is(Op::SETVAR, 2) && r.is(Op::SETVAR, 2) && r[0] == l[0] && l[0].is_name(NameKind::TMP) && arith_op(l[1]) &&
                   !l[1].is(Op::ADD) && movable(l[0], l[1])) {
            // (r12: one set to a product, a quotient: name_long_exprs)
            env.set(l[0], l[1], true, Value(), true);
        }
        // (long_only: a variable of the trace's own set to a hash the trace
        // knows - the name of a storage key a long line reads, where it
        // holds: hold_keys)
        if (long_only && r.is(Op::SETVAR, 2) && is_var(r[0]) && r[1].is(Op::SHA3) && !r[1].has_flags(F_MEM) &&
            movable(r[0], r[1])) {
            env.set(r[0], r[1], true);
            code_vars_.insert(r[0].raw());
        }
        return r;
    }

    // (r12) v is a place from a variable: the variable, or a sum of places
    // it is one of (position_term), none read from memory - what says how two
    // buffers' places are apart (Entry::from). A variable set to it while the
    // first still reads as the word of memory it was taken from gets the sum
    // with that word for a value; past a write of the word - the free pointer
    // moved, `_130 = _125 + 100; mem[64] = _125 + 164` - this form is still
    // its value, and the places through the one and the other variable are
    // told apart. One variable, no more: what the variable set is at least
    // (its floor) is then what the other is at least plus the rest - a sum of
    // two variables, a pointer and a length read from memory, may wrap where
    // nothing bounds them, and the variable set to it says more than the sum
    // (c00022's createElection: the free pointer's floor gone with it).
    static bool place_from(Value v) {
        if (v.has_flags(F_MEM | F_MSIZE) || !v.has_flags(F_VAR)) return false;
        if (is_var(v)) return true;
        if (!v.is(Op::ADD)) return false;
        const alg::Linear l = alg::linear(v);
        u32 vars = 0;
        for (const alg::LinTerm& t : l.terms) {
            if (!position_term(t.term)) return false;
            if (!t.term.has_flags(F_VAR)) continue;
            if (!is_var(t.term) || EvmInt(t.coeff) != EvmInt(i64(1))) return false;
            ++vars;
        }
        return vars == 1;
    }

    // The values the lines made before a value v wrote over the words at
    // constant places v reads - the scratch words a mapping's slot is hashed
    // from, `mem[0] = address(_x); mem[32] = 5; _h = sha3(mem[0 len 64])` -,
    // as a list; NIL none. The lines walked back from v: SETMEMs at constant
    // places, lines that write no memory, IFs whose branches that go on write
    // none, the lines before the IF a block is in - up to a line that writes
    // memory elsewhere, a loop, a loop's body's start. The memory pass reads
    // those words as what was written there only while nothing changes what
    // that reads (the memory a value read, the storage, a variable): v's
    // variable is put where it is read no further (Env::kill), and not past
    // an IF whose paths wrote them differently (Env::meet).
    Value written_deps(Value v) const {
        if (!v.has_flags(F_MEM) || frames_.empty()) return Value();
        struct Span { i64 lo, hi; };
        SmallVec<Span, 4> want;  // [lo, hi)
        auto collect = [&](auto& self, Value e) -> void {
            if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM) || want.size() >= 4) return;
            if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2) && e[0][0].is_small() && e[0][1].is_small()) {
                const i64 a = e[0][0].small_val(), n = e[0][1].small_val();
                if (a >= 0 && n > 0 && n <= 1024) want.push_back({a, a + n});
                return;
            }
            for (Value x : e.args()) self(self, x);
        };
        collect(collect, v);
        if (want.empty()) return Value();
        SmallVec<Value, 4> vals;
        // (a branch that ends is no path past the IF)
        auto writes_on = [](Value b) { return !ends(b) && (summary(b).writes & S_MEM); };
        // a line walked back: false where the walk stops
        auto visit = [&](Value l) {
            if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][0].is_small() && l[0][1].is_small()) {
                const i64 a = l[0][0].small_val(), n = l[0][1].small_val();
                bool hit = false;
                for (const Span& w : want) hit |= a < w.hi && w.lo < a + n;
                if (!hit) return true;
                if (vals.size() >= 4) return false;
                vals.push_back(l[1]);
                return true;
            }
            if ((l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) && !writes_on(l[1]) && !writes_on(l[2])) return true;
            return l.is_expr() && !(summary(l).writes & S_MEM) && !l.is(Op::IF) && !l.is(Op::MERGED_IF) &&
                   !l.is(Op::WHILE) && !l.is(Op::LABEL) && !l.is(Op::LOOP_PATH);
        };
        u32 k = 0;
        bool go = true;
        for (usize f = frames_.size(); go && f-- > 0;) {
            const SmallVec<Value, 32>& out = *frames_[f].out;
            for (usize j = out.size(); go && j-- > 0;) go = ++k <= 24 && visit(out[j]);
            // (a loop's body: its first line follows the iteration before too)
            if (frames_[f].loop) break;
        }
        if (vals.empty()) return Value();
        return mk_list(vals.span());
    }

    // The deps of a variable set to v (r: v with the variables known put in
    // their places): written_deps, else those of the variables v read whose
    // values r holds (`_4 = _2` where _2 is sha3(mem[0 len 64]): _2's)
    Value value_deps(Value v, Value r, const Env& env) const {
        if (!r.has_flags(F_MEM)) return Value();
        if (const Value d = written_deps(r); !d.nil()) return d;
        const EffectSummary& s = summary(v);
        if (!(s.reads & S_VARS) || s.var_reads.nil()) return Value();
        SmallVec<Value, 4> vals;
        for (Value n : s.var_reads.args()) {
            const Value d = env.deps_of(n);
            if (d.nil()) continue;
            for (Value x : d.args())
                if (vals.size() < 8 && std::find(vals.begin(), vals.end(), x) == vals.end()) vals.push_back(x);
        }
        if (vals.empty()) return Value();
        return mk_list(vals.span());
    }

    // a variable set to a hash of memory the trace doesn't know, read twice
    // or more: its name, not the hash written out wherever it is read
    bool named_hash(Value name, Value v) const {
        if (!raw_hash(v, true)) return false;
        auto it = reads.find(name.raw());
        return it != reads.end() && it->second >= 2;
    }
    // (r12) A variable set to a word of a buffer - at a place that is no constant -, or
    // to a hash of memory, that is read twice or more. It keeps its name from the
    // first line on that only the floors tell from that word (Env::kill), its value
    // not put where it is read after: the length of an array the code copies, `_103 =
    // mem[_2]`, `mem[_4 + 64] = _103`, `while s < _103`. The places made of the
    // length would read memory, each a place the next write may move for a pass that
    // knows less (the loop no copy: it may write its own bound), the free pointer's
    // sum with it, and the names' pass find the word changed where the rounds had
    // not. (Not a word at a constant place - the free pointer's, a local -: what is
    // written there is known, and the reads of its variables are one another's.)
    bool read_again(Value name, Value v) const {
        if (!v.has_flags(F_MEM) || !(v.is(Op::SHA3) || (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && !v[0][0].is_small()))) return false;
        const auto it = reads.find(name.raw());
        return it != reads.end() && it->second >= 2;
    }
    // (r12) a variable set to a power whose exponent isn't a number, read three
    // times or more, or by a line that would print wide with the power in its
    // place (wide_powers): its name, as the code read it - the paths that
    // computed the power apart met in that variable (arms.cpp), a word of its own
    // in the lines that read it (`_9 / (_9 & -_9)`, a division's denominator)
    // Or, in such a wide line alone, to any value two paths met with: a division
    // no longer guarded, `_214 = (_175 - _1) * uint16(stor1) / 10000` (c00605)
    bool named_power(Value name, Value v) const {
        const bool power = v.is(Op::EXP, 2) && !v[1].is_int();
        if (!power && !met_tmp(name)) return false;
        auto it = reads.find(name.raw());
        return it != reads.end() && ((power && it->second >= 3) || wide_reads.contains(name.raw()));
    }
    // (r6 47) a variable set to a read of a word at a constant place - the
    // free pointer the code read - that the bytes the printer decodes read
    // twice or more, once at least as a position past it (`x + c`, a value:
    // not the place or the length of reads of memory, a raw buffer's, nor
    // a count or a multiple of one): its name in those bytes, not the word
    // written out there - a pointer the code passes in a call's arguments,
    // `_87 + 388`, `uint32(_87 + 160)`, and in its raw part's place; its
    // value elsewhere, as before (Env::data). (Those bytes make no names -
    // Forward::reads_words: the variable is the name the code gave the
    // word.)
    // (r12) - and one set to a word wherever it is, that those bytes hold in
    // front of as many bytes or words (DataReads::lengths): the length of an array
    // the code encodes, a name. With the word read there in its place, the
    // length and the content after it are one read, `ext_call.return_data[_1
    // len 32 * ext_call.return_data[_1] + 32]`, and the array is read no more.
    // (r12) Or to a word of a buffer that those bytes read by its first bytes, a
    // bytes4 decoded from what a call returned: the value there would be those
    // bytes of memory moved, `mem[_3 + 160 len 4] << 224`, which the printer
    // decodes no value from (0x013_DevUtils, its copy no loop any more).
    bool data_word(Value name, Value v) const {
        if (data_reads.lengths.contains(name.raw()) && (snapshot(v) || (v.is(Op::RETURNDATA_BYTES, 3) && v[2] == Value::small(32))))
            return true;
        if (buffer_word(v)) return data_reads.tops.contains(name.raw());
        if (!word_read(v)) return false;
        const auto a = data_reads.all.find(name.raw()), b = data_reads.positions.find(name.raw());
        return a != data_reads.all.end() && a->second >= 2 && b != data_reads.positions.end() && b->second >= 1;
    }

    // (r12) A variable of wide arithmetic that many places read stays: with its
    // value in each, the line that reads it grows by as many times that, and
    // the next one, made of this one, by as much again - the steps of a square
    // root, `r = (r + x / r) / 2` seven times over, 6,000 characters in one
    // line where the code has a variable a step. (MAX_EXP_SIZE stops such a
    // value once it is that wide: which step it stops at depends on what x is
    // made of.) Not a place, nor a part of one - what memory holds is found by
    // what the places are made of -, nor what reads the storage, the memory,
    // a hash (a slot's forms are read from the hash).
    static constexpr u32 kWideStep = 40, kStepCopies = 2 * limits::MAX_EXP_SIZE, kWordReads = 8;
    bool wide_step(Value name, Value v) const {
        if (!name.is_name(NameKind::TMP) || !v.is_expr() || v.has_flags(F_MEM | F_STORAGE | F_STATE) || !scope_no_place(name)) return false;
        const auto it = reads.find(name.raw());
        if (it == reads.end()) return false;
        // (or a word the code put together from the fields of others, `id = h &
        // ~mask | kind << 128 | uint128(h)`, that as many places read: with its
        // value in each, a store of it is a store of every field)
        if (v.is(Op::OR) && it->second >= kWordReads &&
            std::ranges::all_of(v.args(), [](Value a) { return a.is_int() || a.is(Op::MASK_SHL, 4) || (a.is(Op::MUL, 2) && a[0].is_int()); }))
            return !hashes(v);
        const u32 n = exp_size(v, limits::MAX_EXP_SIZE);
        return n >= kWideStep && u64(n) * it->second > kStepCopies && !hashes(v);
    }
    static bool hashes(Value v) {
        if (!v.is_expr()) return false;
        if (v.is(Op::SHA3)) return true;
        check_stack();
        for (Value a : v.args())
            if (hashes(a)) return true;
        return false;
    }

    // v's value may stand for it where it's read: not reading v itself, not
    // past MAX_EXP_SIZE, nothing that may fail, no memory moved where msize
    // is read, no read of the gas left (the read is where the code reads it,
    // its variable read wherever its value is used: lot 10 puts it in the
    // one line that uses it right after it)
    static bool movable(Value name, Value v) {
        const EffectSummary& vs = summary(v);
        if (vs.reads & S_GAS) return false;
        if (vs.reads & S_VARS) {
            if (vs.reads_any & S_VARS) return false;
            if (!vs.var_reads.nil())
                for (Value x : vs.var_reads.args())
                    if (x == name) return false;
        }
        if (run_flags().msize && (vs.reads & (S_MEM | S_MSIZE))) return false;
        if (vs.control & C_FAILS) return false;
        return exp_size(v, limits::MAX_EXP_SIZE) <= limits::MAX_EXP_SIZE;
    }

    Value subst_setvars(Value sv, const Env& env) {
        if (!sv.is_list() || env.empty()) return sv;
        SmallVec<Value, 8> items;
        bool changed = false;
        for (Value x : sv.args()) {
            Value y = x;
            if (x.is(Op::SETVAR, 2)) {
                Value e = put(x[1], env, 1);
                if (naming && e != x[1]) e = simplify_word(e);
                if (e != x[1]) y = mk(Op::SETVAR, x[0], e);
            }
            if (y != x) changed = true;
            items.push_back(y);
        }
        return changed ? mk_like(sv, items.span()) : sv;
    }

    std::pmr::memory_resource* res_;
    Memo<Value, Value> memo_, names_;
    // (naming long lines: the characters of the values, the name of each
    // value named - the same wherever it is -, the ifs and loops the walk
    // is in)
    Widths widths_;
    Widths exact_{true};  // (faithful: the lines whose storage keys are named)
    std::unordered_map<u64, Value> long_names_, long_values_;
    Memo<Value, Value> see_memo_, seen_lines_;  // (see_through, seen_line)
    Path path_;  // (r12, naming)
    std::unordered_set<u64> key_names_;  // (the names of storage keys: put in slots, slot_put)
    std::unordered_set<u64> code_vars_;  // (the trace's own variables set to a hash: as_long_named)
    Memo<Value, Value> unname_memo_;
    u32 depth_ = 0;
public:
    // (naming: a word's name -> the variable of the trace set to that read
    // where the name stood for it: the name it takes when that variable
    // goes - number_words)
    std::unordered_map<u64, Value> word_alias;

private:
    Value anchor_;                    // (naming: the line being named, as the trace has it)
    Memo<Key2, Value> word_names_;    // (naming: the name a line gave a word - name_word)
    // (the blocks the walk is in, innermost last: the lines made before the
    // line or the IF it is in; the condition of that IF when its other
    // branch only fails - a check; branch_check_: the next block's)
    struct Frame {
        const SmallVec<Value, 32>* out;
        Value check;
        bool loop = false;  // (a loop's body: its first line also follows the iteration before)
    };
    std::vector<Frame> frames_;
    bool loop_body_ = false;  // (the next block a loop's body)
    bool held_named_ = false;  // (long_only: a long line was read with the words variables hold: held_form)
    Value branch_check_;
    // (the arithmetic the checks read: collect_checked; the parts holding it)
    MemoSet<Value> checked_ops_;
    MemoSet<Value> bytes_arith_, checked_words_;  // (hashes_only: collect_bytes_arith)
    MemoSet<Value> slice_keys_;                   // (hashes_only: collect_slice_keys)
    Memo<Value, bool> holds_;
};

// ---- backward: liveness -----------------------------------------------------------------

// a set of variables: a bit per variable met (dense ids), or all of them;
// and whether a read of the gas left may run after the point
class Live {
public:
    bool all = false;
    bool gas = false;
    std::vector<u64> bits;

    bool has(u32 i) const { return all || (i / 64 < bits.size() && (bits[i / 64] >> (i % 64) & 1)); }
    void add(u32 i) {
        if (i / 64 >= bits.size()) bits.resize(i / 64 + 1, 0);
        bits[i / 64] |= u64(1) << (i % 64);
    }
    void remove(u32 i) {
        if (all) return;  // (all: can't say which others)
        if (i / 64 < bits.size()) bits[i / 64] &= ~(u64(1) << (i % 64));
    }
    void unite(const Live& o) {
        all = all || o.all;
        gas = gas || o.gas;
        if (o.bits.size() > bits.size()) bits.resize(o.bits.size(), 0);
        for (usize k = 0; k < o.bits.size(); ++k) bits[k] |= o.bits[k];
    }
    // the same variables (and gas)
    bool same(const Live& o) const {
        if (all != o.all || gas != o.gas) return false;
        if (all) return true;
        const usize n = std::max(bits.size(), o.bits.size());
        for (usize k = 0; k < n; ++k)
            if ((k < bits.size() ? bits[k] : 0) != (k < o.bits.size() ? o.bits[k] : 0)) return false;
        return true;
    }
};

class Backward {
public:
    // the trace with the dead SETVARs dropped; live: what's live after it
    // in, what's live before it out
    Value walk(Value trace, Live& live) {
        if (!trace.is_list()) return trace;
        check_stack();
        const u32 n = trace.size();
        // the LABELs of this trace: what the lines after each read, live at its GOTOs
        usize labels_mark = loops_.size();
        for (u32 i = 0; i < n; ++i) {
            Value l = trace[i];
            if (l.is(Op::LABEL, 2)) {
                Live head = live;
                for (u32 j = i + 1; j < n; ++j) add_reads_all(trace[j], head);
                loops_.push_back({l[0], std::move(head), Live{}});
            }
        }
        SmallVec<Value, 32> out;
        for (u32 i = 0; i < n; ++i) out.push_back(Value());
        u32 kept = n;
        bool changed = false;
        for (u32 i = n; i-- > 0;) {
            poll();
            Value l = trace[i];
            Value r = line(l, live);
            if (r != l) changed = true;
            if (r.nil()) {
                --kept;
                out[i] = Value();
            } else {
                out[i] = r;
            }
        }
        loops_.resize(labels_mark);
        if (!changed) return trace;
        SmallVec<Value, 32> lines;
        for (u32 i = 0; i < n; ++i)
            if (!out[i].nil()) lines.push_back(out[i]);
        (void)kept;
        return mk_trace(lines.span());
    }

private:
    struct Loop {
        Value id;
        Live head;   // live at the loop's head (a CONTINUE / GOTO goes there)
        Live after;  // (r12) - and past it: where a BREAK goes
    };

    u32 index(Value name) {
        bool ins = false;
        u32& slot = ids_.slot(name, &ins);
        if (ins) slot = next_++;
        return slot;
    }
    void add_reads(const EffectSummary& s, Live& live) {
        if (!(s.reads & S_VARS)) return;
        if (s.reads_any & S_VARS) {
            live.all = true;
            return;
        }
        if (!s.var_reads.nil())
            for (Value v : s.var_reads.args()) live.add(index(v));
    }
    // every variable v reads anywhere in it (lines, nested traces) - the
    // summary's list, or where that list was capped (past kMaxPlaces a
    // summary reads variables "anywhere": a loop of 53 variables, a big
    // branch) its parts', down to those whose list is whole: exact, as only
    // the cap makes a summary read variables anywhere (a SETVAR's target, a
    // precompile's or an internal call's results are no reads)
    void add_reads_all(Value v, Live& live) {
        const EffectSummary& s = summary(v);
        if (counts_gas(v, s)) live.gas = true;
        if (!(s.reads & S_VARS)) return;
        if (!(s.reads_any & S_VARS)) {
            add_reads(s, live);
            return;
        }
        MemoSet<Value> seen;
        add_reads_parts(v, live, seen);
    }
    void add_reads_parts(Value v, Live& live, MemoSet<Value>& seen) {
        const EffectSummary& s = summary(v);
        if (!(s.reads & S_VARS)) return;
        if (!(s.reads_any & S_VARS) || !(v.is_expr() || v.is_list())) {
            add_reads(s, live);
            return;
        }
        if (!seen.add(v)) return;
        check_stack();
        for (u32 i = 0; i < v.size(); ++i) {
            if (v.is_expr() && is_target(v, i)) continue;
            add_reads_parts(v[i], live, seen);
        }
    }
    // v reads the gas left where it runs: a read the validation counts (its
    // gas left goes down read by read) - not a call's gas operand, the GAS
    // right before the call, which neither interpreter evaluates
    static bool counts_gas(Value v, const EffectSummary& s) {
        if (!(s.reads & S_GAS)) return false;
        if (v.is_expr())
            switch (v.op()) {
                case Op::CALL:
                case Op::CALLCODE:
                case Op::DELEGATECALL:
                case Op::STATICCALL:
                    for (u32 i = 0; i < v.size(); ++i)
                        if (i != 1 && (summary(v[i]).reads & S_GAS)) return true;
                    return false;
                default: break;
            }
        return true;
    }
    static bool is_target(Value line, u32 i) {
        switch (line.op()) {
            case Op::SETVAR: return i == 0;
            case Op::PRECOMPILED: return i == 1;
            case Op::INTERNAL: return i == 2;
            default: return false;
        }
    }
    void kill_writes(const EffectSummary& s, Live& live) {
        if (!(s.writes & S_VARS) || (s.writes_any & S_VARS)) return;
        if (!s.var_writes.nil())
            for (Value v : s.var_writes.args()) live.remove(index(v));
    }
    const Live* loop_head(Value id) const {
        for (usize k = loops_.size(); k-- > 0;)
            if (loops_[k].id == id) return &loops_[k].head;
        return nullptr;
    }
    // the reads of the values of a LIST of SETVARs, the variables it sets killed
    // (r12: head, what is live at the loop's head they lead to: a variable
    // of the loop that isn't - read by its own steps alone - is none of
    // them; the LIST without those)
    Value setvars(Value sv, Live& live, const Live* head = nullptr) {
        if (!sv.is_list()) return sv;
        SmallVec<Value, 8> kept;
        for (Value x : sv.args()) {
            if (head && x.is(Op::SETVAR, 2) && is_var(x[0]) && !head->has(index(x[0]))) {
                const EffectSummary& vs = summary(x[1]);
                if (!(vs.control & C_FAILS) && !(vs.reads & S_GAS) && !(run_flags().msize && (vs.reads & S_MEM))) continue;
            }
            kept.push_back(x);
        }
        for (Value x : kept)
            if (x.is(Op::SETVAR, 2)) live.remove(index(x[0]));
        for (Value x : kept)
            if (x.is(Op::SETVAR, 2)) add_reads_all(x[1], live);
        return kept.size() == sv.size() ? sv : mk_list(kept.span(), ListKind(sv.node()->op));
    }

    Value line(Value l, Live& live) {
        if (!l.is_expr()) return l;
        switch (l.op()) {
            case Op::SETVAR: {
                if (is_var(l[0]) && !live.has(index(l[0]))) {
                    const EffectSummary& vs = summary(l[1]);
                    // (where msize is read, a read of memory moves it; a
                    // read of msize itself changes nothing; a read of the
                    // gas left nothing uses stays where the code reads it
                    // when another read may run after it - every GAS
                    // instruction is a read of its own, the gas left lower
                    // at each: without it, those after it would read more -,
                    // else it is a value nobody sees: c00226's reads for a
                    // precompile's gas, which the precompile's line drops)
                    const bool droppable = !(vs.control & C_FAILS) && !(run_flags().msize && (vs.reads & S_MEM)) &&
                                           !((vs.reads & S_GAS) && live.gas);
                    if (droppable) return Value();
                }
                live.remove(index(l[0]));
                add_reads_all(l[1], live);
                return l;
            }
            case Op::IF:
            case Op::MERGED_IF: {
                Live lt = live, le = live;
                Value t = walk(l[1], lt);
                Value e = l.size() > 2 ? walk(l[2], le) : Value();
                live = lt;
                if (l.size() > 2) live.unite(le);
                add_reads_all(l[0], live);
                SmallVec<Value, 3> a{l[0], t};
                if (l.size() > 2) a.push_back(e);
                Value r = mk_like(l, a.span());
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::WHILE: {
                // at its head: what the loop reads anywhere, and what follows it
                Live head = live;
                add_reads_all(l, head);
                // - or (but within such a walk) the least set that holds what
                // follows it, what its condition reads and what the body reads
                // before it sets it with that set at its CONTINUEs: from the
                // first two up, the body walked with each set until the next
                // is the same (kMaxHeadRounds walks at most, else the reads
                // anywhere; the nested loops' heads, in those walks, their
                // reads anywhere: larger, still sound). A variable no path of
                // an iteration reads before it sets it - an inner loop's
                // counter, set by its setvars where it's read - isn't read by
                // the next one: its value set after the inner loop is dead
                // (c00753: a copy counter's exit value, rebased).
                if (!dry_) {
                    // (the gas left too: read at the head where a read of it
                    // the walk keeps may follow - not because the body holds
                    // one: a read nothing uses, its line dropped, reads nothing
                    // the next iteration's read would see otherwise; round 7,
                    // gnosis's MockContract burning gas in a loop of bn256Add
                    // calls, `_42 = gas_remaining` printed every iteration)
                    Live h0 = live;
                    add_reads_all(l[0], h0);
                    Live h = h0;
                    for (u32 k = 0; k < kMaxHeadRounds; ++k) {
                        loops_.push_back({l[2], h, live});
                        Live in_body = live;
                        ++dry_;
                        (void)walk(l[1], in_body);
                        --dry_;
                        loops_.pop_back();
                        Live next = h0;
                        next.unite(in_body);
                        if (next.same(h)) {
                            head = std::move(h);
                            break;
                        }
                        h = std::move(next);
                    }
                }
                loops_.push_back({l[2], head, live});
                Live in_body = live;  // a body that ends without a continue leaves the loop
                Value body = walk(l[1], in_body);
                loops_.pop_back();
                live = head;
                live.unite(in_body);
                const Value sets = setvars(l[3], live, &head);
                Value r = body == l[1] && sets == l[3] ? l : mk(Op::WHILE, l[0], body, l[2], sets);
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::CONTINUE:
            case Op::GOTO: {
                const Live* head = loop_head(l[0]);
                if (head) {
                    live = *head;
                } else {
                    live = Live{};
                    live.all = true;
                    live.gas = true;
                }
                const Value sets = setvars(l[1], live, l.is(Op::CONTINUE, 2) ? head : nullptr);
                if (sets == l[1]) return l;
                const Value r = mk(Op::CONTINUE, l[0], sets);
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::BREAK: {
                // (r12: what is read past the loop it leaves: a variable set
                // right before it for the lines there)
                const auto at = std::find_if(loops_.rbegin(), loops_.rend(), [&](const Loop& x) { return x.id == l[0]; });
                if (at != loops_.rend()) {
                    live = at->after;
                } else {
                    live = Live{};
                    live.all = live.gas = true;
                }
                return l;
            }
            case Op::LABEL: {
                if (const Live* head = loop_head(l[0])) live.unite(*head);
                setvars(l[1], live);
                return l;
            }
            case Op::LOOP_PATH: {
                Live head = live;
                add_reads_all(l, head);
                live = head;
                return l;
            }
            default: break;
        }
        const EffectSummary& s = summary(l);
        if (s.control & C_ENDS) live = Live{};
        // (back in the caller, which may read the gas left)
        if (s.control & (C_LEAVES | C_CALLS_OUT)) live.gas = true;
        kill_writes(s, live);
        add_reads_all(l, live);
        return l;
    }

    Memo<Value, u32> ids_;
    u32 next_ = 0;
    std::vector<Loop> loops_;
    u32 dry_ = 0;  // (in a walk of a loop's body made for its head's set only: nested loops' heads as they are)
    static constexpr u32 kMaxHeadRounds = 4;
};

}  // namespace

u64 shown_width(std::span<const Value> es) {
    Widths w(true);
    u64 n = 0;
    for (Value e : es) n += w.of(e);
    return n;
}

bool prints_long(std::span<const Value> es, u32 depth, u32 rest, u32 margin) {
    return 2 + 4 * u64(depth) + rest + shown_width(es) > u64(kLongLine) + margin;
}

// (r12) The trace with each _N every assignment of which sets one number read
// as the number, its SETVARs dropped: a word a loop's head and the end of its
// body hold, named while what they hold wasn't known (cleanup_mems
// join_names), a value both arms of an if give. Each read of it follows one
// of them. (Compound's error text: `while s < _221`, `_221 = 22` before the
// loop and in it.)
static Value put_numbers(Value t) {
    std::unordered_map<u64, Value> number;  // (NIL: it holds something else too)
    MemoSet<Value> seen;
    const auto set = [&](Value name, Value v) {
        if (!name.is_name(NameKind::TMP)) return;
        const auto [it, first] = number.try_emplace(name.raw(), v.is_int() ? v : Value());
        if (!first && it->second != v) it->second = Value();
    };
    const auto walk = [&](auto&& self, Value trace) -> void {
        if (!trace.is_list() || !seen.add(trace)) return;
        check_stack();
        for (const Value l : trace.args()) {
            poll();
            if (!l.is_expr()) continue;
            if (l.is(Op::SETVAR, 2)) {
                set(l[0], l[1]);
                continue;
            }
            SmallVec<Value, 8> names, values;
            if (l.is(Op::WHILE, 4))
                setvars_of(l[3], names, values);
            else
                assignments(l, names, values);
            for (usize i = 0; i < names.size(); ++i) set(names[i], i < values.size() ? values[i] : Value());
            // (what isn't an assignment's: a precompile's, a call's results)
            if (l.is(Op::PRECOMPILED, 4)) set(l[1], Value());
            if (const Value results = l.is(Op::INTERNAL, 3) ? l[2] : Value(); results.is_list())
                for (const Value n : results.args()) set(n, Value());
            for (u32 i = 0; i < l.size(); ++i)
                if (arg_kind(l.op(), i) == Arg::Trace) self(self, l[i]);
        }
    };
    walk(walk, t);
    std::erase_if(number, [](const auto& x) { return x.second.nil(); });
    if (number.empty()) return t;
    Memo<Value, Value> memo;
    return put_back(t, number, memo);
}

Value cleanup_vars(Value trace) {
    if (!trace.is_list()) return trace;
    trace = put_numbers(trace);
    // (r12: a variable set to a read of memory is put back where it is read
    // when the path's floors prove the word unchanged - the joins and the
    // folder read one expression then -, not when only the least values of
    // the function do: the memory pass knows then what the word is, or
    // nothing does, and the variable is its best name)
    const FloorScope scope(trace, {}, false);
    Env env(cx().budget.resource());
    Forward fw(cx().budget.resource());
    alg::Facts fl = entry_floors();
    count_all_reads(trace, fw.reads);
    wide_powers(trace, fw.wide_reads);
    count_data_reads(trace, fw.data_reads);
    Value t = fw.walk(trace, env, fl);
    Backward bw;
    Live live;
    return bw.walk(t, live);
}

namespace {

// the ids of the _N names v has
void tmp_ids(Value v, std::unordered_set<u32>& used, MemoSet<Value>& seen) {
    if (v.is_name(NameKind::TMP)) {
        used.insert(v.name_id());
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
    for (Value a : v.args()) tmp_ids(a, used, seen);
}


// v with the names of `back` read as their values (in turn), their SETVARs dropped
Value put_back(Value v, const std::unordered_map<u64, Value>& back, Memo<Value, Value>& memo) {
    if (v.is_name(NameKind::TMP)) {
        if (auto it = back.find(v.raw()); it != back.end()) return put_back(it->second, back, memo);
        return v;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return v;
    if (const Value* r = memo.find(v)) return *r;
    check_stack();
    SmallVec<Value, 16> args;
    bool changed = false, number = false;
    for (Value a : v.args()) {
        if (v.is_list() && a.is(Op::SETVAR, 2) && back.contains(a[0].raw())) {
            changed = true;
            continue;
        }
        Value n = put_back(a, back, memo);
        changed |= n != a;
        number |= n.is_int() && !a.is_int();
        args.push_back(n);
    }
    // (r12: a number in it, the algebra's: `_43 + n` is n for a 0)
    Value r = !changed                                            ? v
              : v.is_list()                                       ? mk_list(args.span(), ListKind(v.node()->op))
              : number && v.is_expr() && alg::is_pure(v.op()) ? alg::apply(v.op(), args.span())
                                                                  : mk_like_checked(v, args.span());
    memo.put(v, r);
    return r;
}

}  // namespace

// (r12) A variable that every assignment of the trace sets to one number is
// that number wherever it is read - a count the path into a loop set to 1 and
// the loop's body sets to 1 again: no iteration has another. Exact: a trace
// reads no variable a path didn't set. (Not one set otherwise too: an internal
// call's results, a precompile's.)
Value constant_names(Value trace) {
    if (!trace.is_list() || !trace.has_flags(F_VAR)) return trace;
    std::unordered_map<u64, Value> back;  // (NIL: no constant)
    MemoSet<Value> seen;
    std::vector<Value> todo{trace};
    while (!todo.empty()) {
        poll();
        const Value v = todo.back();
        todo.pop_back();
        if (!(v.is_list() || (v.is_expr() && has(v.op(), LINE))) || !seen.add(v)) continue;
        if (v.is(Op::SETVAR, 2)) {
            const auto [it, first] = back.emplace(v[0].raw(), v[1]);
            if (!v[0].is_name(NameKind::TMP) || !v[1].is_int() || (!first && it->second != v[1])) it->second = Value();
            continue;
        }
        if (v.is(Op::PRECOMPILED, 4)) back[v[1].raw()] = Value();
        if (v.is(Op::INTERNAL, 3) && v[2].is_list())
            for (Value n : v[2].args()) back[n.raw()] = Value();
        for (Value x : v.args()) todo.push_back(x);
    }
    std::erase_if(back, [](const auto& p) { return p.second.nil(); });
    if (back.empty()) return trace;
    Memo<Value, Value> memo;
    return put_back(trace, back, memo);
}

namespace {

// the lines of v that read each of names: a line counted once, however
// many times it reads one (a SETVAR: its value's reads), its blocks - an
// if's branches, a loop's body - lines of their own
void count_line_reads(Value v, const std::unordered_set<u64>& names, std::unordered_map<u64, u32>& n) {
    if (!v.is_list()) return;
    check_stack();
    for (Value x : v.args()) {
        std::unordered_set<u64> here;
        auto rec = [&](auto&& self, Value e) -> void {
            if (e.is_name(NameKind::TMP)) {
                if (names.contains(e.raw())) here.insert(e.raw());
                return;
            }
            if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return;
            if (e.is_list()) {
                count_line_reads(e, names, n);
                return;
            }
            if (e.is(Op::SETVAR, 2)) {
                self(self, e[1]);
                return;
            }
            for (Value a : e.args()) self(self, a);
        };
        rec(rec, x);
        for (u64 k : here) ++n[k];
    }
}

// (r12) l sets a variable to one of two values by a test of the two, or of one of
// them: `v = a or b`, `v = min(a, b)` - each once in the text
bool one_choice(Value l) {
    const Value t = l[1], e = l[2];
    if (t.size() != 1 || e.size() != 1 || !t[0].is(Op::SETVAR, 2) || !e[0].is(Op::SETVAR, 2) || t[0][0] != e[0][0]) return false;
    const Value a = t[0][1], b = e[0][1];
    Value c = l[0];
    while (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1)) c = c[0];
    return c == a || c == b || (c.is_expr() && c.size() == 2 && ((c[0] == a && c[1] == b) || (c[0] == b && c[1] == a)));
}

// (r12) the reads of each variable as the text will have them: a line both
// branches of an if begin with, or end with, is one line of it (the folder
// writes it once, before the if or after it) - `mem[64] = _1 + 96` on both
// paths, where nothing else reads the pointer any more: `_1` read once
// (sets: how many of its lines set each, the same)
void count_text_reads(Value t, std::unordered_map<u64, u32>& n, std::unordered_map<u64, u32>& sets) {
    if (!t.is_list()) {
        count_all_reads(t, n);
        return;
    }
    if (!t.has_flags(F_VAR)) return;
    check_stack();
    for (Value l : t.args()) {
        if (!(l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) || !l[1].is_list() || !l[2].is_list()) {
            if (l.is(Op::IF) || l.is(Op::MERGED_IF) || l.is(Op::WHILE) || l.is(Op::LOOP_PATH))
                for (Value a : l.args()) count_text_reads(a, n, sets);
            else
                count_all_reads(l, n);
            if (l.is(Op::SETVAR, 2)) ++sets[l[0].raw()];
            continue;
        }
        if (one_choice(l)) {
            for (u32 k = 1; k < 3; ++k) {
                count_all_reads(l[k][0][1], n);
                ++sets[l[k][0][0].raw()];
            }
            continue;
        }
        count_all_reads(l[0], n);
        const std::span<const Value> a = l[1].args(), b = l[2].args();
        const usize most = std::min(a.size(), b.size());
        usize first = 0, last = 0;
        while (first < most && a[first] == b[first]) ++first;
        while (last < most - first && a[a.size() - 1 - last] == b[b.size() - 1 - last]) ++last;
        count_text_reads(l[1], n, sets);
        if (first == 0 && last == 0) {
            count_text_reads(l[2], n, sets);
        } else if (first + last < b.size()) {
            count_text_reads(mk_trace(b.subspan(first, b.size() - first - last)), n, sets);
        }
    }
}

// the trace with the names made that are read once or never (fewer times
// than `least`; by_lines: by fewer lines, count_line_reads) put back (their
// values where they are read, their SETVARs dropped)
Value put_back_single(Value t, std::span<const Value> made, u32 least = 2, bool by_lines = false) {
    if (made.empty()) return t;
    std::unordered_map<u64, u32> reads, sets;
    count_text_reads(t, reads, sets);
    std::unordered_map<u64, u32> lines;
    if (by_lines) {
        std::unordered_set<u64> names(made.size());
        for (Value k : made) names.insert(k.raw());
        count_line_reads(t, names, lines);
    }
    std::unordered_map<u64, Value> back;
    std::unordered_map<u64, Value> values;
    {
        // (the values of the names made: their SETVARs)
        SmallVec<Value, 64> st{t};
        MemoSet<Value> seen;
        while (!st.empty()) {
            Value x = st.back();
            st.pop_back();
            if (!(x.is_expr() || x.is_list()) || !seen.add(x)) continue;
            if (x.is(Op::SETVAR, 2)) values[x[0].raw()] = x[1];
            for (Value a : x.args()) st.push_back(a);
        }
    }
    // (a name set in several places - a word's, the same line of two
    // branches naming it the same, name_word: read once or never after each;
    // by_lines: the lines of both branches counted, so are the places)
    if (by_lines) {
        sets.clear();
        auto rec = [&](auto&& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return;
            if (v.is(Op::SETVAR, 2)) {
                ++sets[v[0].raw()];
                return;
            }
            for (Value a : v.args())
                if (a.is_list() || a.is(Op::SETVAR) || a.is(Op::IF) || a.is(Op::MERGED_IF) || a.is(Op::WHILE) || a.is(Op::LOOP_PATH))
                    self(self, a);
        };
        rec(rec, t);
    }
    for (Value k : made)
        // (least: the reads a name needs to stay - a key's that made a long
        // line short, one - in each place it is set)
        if ((by_lines ? lines[k.raw()] : reads[k.raw()]) < least * std::max<u32>(1, sets[k.raw()])) back[k.raw()] = values[k.raw()];
    // (a variable of the trace set to a name made here and read nowhere any
    // more - `_30 = mem[64]` where `_8` names that read already: its readers
    // read `_8` - is dropped with its SETVARs)
    {
        std::unordered_set<u64> names(made.size());
        for (Value k : made) names.insert(k.raw());
        std::unordered_map<u64, bool> alias;  // (every SETVAR of it sets it to a name made)
        SmallVec<Value, 64> st{t};
        MemoSet<Value> seen;
        while (!st.empty()) {
            Value x = st.back();
            st.pop_back();
            if (!(x.is_expr() || x.is_list()) || !seen.add(x)) continue;
            if (x.is(Op::SETVAR, 2) && x[0].is_name(NameKind::TMP) && !names.contains(x[0].raw())) {
                const bool a = x[1].is_name(NameKind::TMP) && names.contains(x[1].raw());
                auto it = alias.find(x[0].raw());
                if (it == alias.end())
                    alias.emplace(x[0].raw(), a);
                else
                    it->second = it->second && a;
            }
            for (Value a : x.args()) st.push_back(a);
        }
        for (const auto& [raw, a] : alias)
            if (a && reads[raw] == 0) back[raw] = values[raw];
    }
    if (back.empty()) return t;
    Memo<Value, Value> memo;
    return put_back(t, back, memo);
}

// a line of the list from its line i on sets n
bool within_sets(Value list, u32 i, Value n) {
    for (; i < list.size(); ++i) {
        const EffectSummary& s = summary(list[i]);
        if (!(s.writes & S_VARS)) continue;
        if ((s.writes_any & S_VARS) || s.var_writes.nil()) return true;
        if (std::find(s.var_writes.begin(), s.var_writes.end(), n) != s.var_writes.end()) return true;
    }
    return false;
}

// (r12) t without the lines that set those of names nothing reads
Value drop_unread(Value t, std::span<const Value> names) {
    if (names.empty()) return t;
    std::unordered_map<u64, u32> reads;
    count_all_reads(t, reads);
    std::unordered_map<u64, Value> unread;
    for (Value k : names)
        if (!reads.contains(k.raw())) unread.emplace(k.raw(), k);
    if (unread.empty()) return t;
    Memo<Value, Value> memo;
    return put_back(t, unread, memo);
}

// (r9) The trace with each variable whose assignments all copy one name w -
// `_57 = _54` at the end of both arms of an if: a join's name (cleanup_mems
// join_names) set to the word both arms leave the same once the naming made
// one of them the name of the other; (r12) or one, `_10 = _51`: the sum _10
// was set to, named for the line before it - read as w, its SETVARs
// dropped. Where w is set once, by a SETVAR no loop holds (WHILE,
// LOOP_PATH): from that line on w keeps its value, each copy reads it after
// it, each read of the variable follows a copy - the same value at every
// read. (0x032's fillOrder: the order's hash, `_57` in both arms of the
// fill's check, `_54` its name.)
Value merge_copies_in(Value t) {
    struct Info {
        u32 sets = 0;        // SETVAR lines
        u32 loop_sets = 0;   // ... in a loop
        u32 other = 0;       // assignments of a WHILE, a CONTINUE, a GOTO, a LABEL, a call
        Value copy;          // the name each SETVAR copies
        bool same = true;
    };
    std::unordered_map<u64, Info> info;
    bool unknown = false;    // (a line sets variables it doesn't list)
    auto walk = [&](auto&& self, Value trace, u32 depth) -> void {
        if (!trace.is_list()) return;
        check_stack();
        for (Value l : trace.args()) {
            if (!l.is_expr()) continue;
            if (l.is(Op::SETVAR, 2)) {
                if (!l[0].is_name(NameKind::TMP)) continue;
                Info& in = info[l[0].raw()];
                ++in.sets;
                in.loop_sets += depth > 0;
                if (!l[1].is_name(NameKind::TMP) || (!in.copy.nil() && in.copy != l[1]))
                    in.same = false;
                else
                    in.copy = l[1];
                continue;
            }
            SmallVec<Value, 8> names, values;
            if (l.is(Op::WHILE, 4)) {
                setvars_of(l[3], names, values);
            } else if (!assignments(l, names, values) && !l.is(Op::IF) && !l.is(Op::MERGED_IF) && !l.is(Op::LOOP_PATH)) {
                // (an internal call's results, a precompile's)
                const EffectSummary& s = summary(l);
                unknown |= (s.writes_any & S_VARS) != 0;
                if (!s.var_writes.nil())
                    for (Value n : s.var_writes.args()) names.push_back(n);
            }
            for (Value n : names) ++info[n.raw()].other;
            const bool loop = l.is(Op::WHILE) || l.is(Op::LOOP_PATH);
            for (u32 i = 0; i < l.size(); ++i)
                if (arg_kind(l.op(), i) == Arg::Trace) self(self, l[i], depth + loop);
        }
    };
    walk(walk, t, 0);
    if (unknown) return t;
    std::unordered_map<u64, Value> back;
    for (const auto& [raw, in] : info) {
        if (!in.sets || !in.same || in.other || in.copy.nil() || in.copy.raw() == raw) continue;
        const auto w = info.find(in.copy.raw());
        if (w == info.end() || w->second.sets != 1 || w->second.loop_sets || w->second.other) continue;
        back[raw] = in.copy;
    }
    if (back.empty()) return t;
    Memo<Value, Value> memo;
    return put_back(t, back, memo);
}

// (r12) The names made for words of memory that are read once in the end, by
// the line after them - or after lines that set variables only, none that the
// word's place reads -, put back in it: `_52 = mem[64]`, read by `_51 = _52 +
// x` and by `_10 = _52 + x` until that is `_10 = _51`, is `_51 = mem[64] + x`
// again. Nothing between the two writes memory: the same word.
// (Read once by the text: a line both branches of an if end with is one.)
Value put_back_next(Value t, std::span<const Value> made) {
    if (made.empty() || !t.is_list()) return t;
    std::unordered_map<u64, u32> reads, sets;
    count_text_reads(t, reads, sets);
    std::unordered_set<u64> once, apart;  // (apart: another line follows it in a place)
    for (Value k : made)
        if (reads[k.raw()] == 1 && sets[k.raw()] == 1) once.insert(k.raw());
    if (once.empty()) return t;
    auto reads_it = [](auto&& self, Value v, Value k) -> bool {
        if (v == k) return true;
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return false;
        for (Value a : v.args())
            if (self(self, a, k)) return true;
        return false;
    };
    // (the line's own operands: not its lists of lines, nor a loop's
    // condition, read again at every iteration)
    auto line_reads = [&](Value l, Value k) {
        if (!l.is_expr() || l.is(Op::WHILE) || l.is(Op::LOOP_PATH) || l.is(Op::LABEL)) return false;
        for (u32 i = 0; i < l.size(); ++i)
            if (arg_kind(l.op(), i) != Arg::Trace && reads_it(reads_it, l[i], k)) return true;
        return false;
    };
    std::unordered_map<u64, Value> back;
    auto walk = [&](auto&& self, Value trace) -> void {
        if (!trace.is_list()) return;
        check_stack();
        for (u32 i = 0; i < trace.size(); ++i) {
            const Value l = trace[i];
            if (!l.is_expr()) continue;
            if (l.is(Op::SETVAR, 2) && once.contains(l[0].raw())) {
                u32 j = i + 1;
                while (j < trace.size() && trace[j].is(Op::SETVAR, 2) && !reads_it(reads_it, trace[j][1], l[0]) &&
                       !changes(summary(trace[j]), summary(l[1])))
                    ++j;
                if (j < trace.size() && line_reads(trace[j], l[0]))
                    back.emplace(l[0].raw(), l[1]);
                else
                    apart.insert(l[0].raw());
            }
            for (u32 k = 0; k < l.size(); ++k)
                if (arg_kind(l.op(), k) == Arg::Trace) self(self, l[k]);
        }
    };
    walk(walk, t);
    std::erase_if(back, [&](const auto& x) { return apart.contains(x.first); });
    if (back.empty()) return t;
    Memo<Value, Value> memo;
    return put_back(t, back, memo);
}

}  // namespace

// the ids the words' names have while the passes run (within the ids a
// variable's floor is kept for: alg::var_floor_key)
constexpr u32 kWordTmps = 0x80000, kWordTmpsEnd = 0xfffff;
// those of the hashes' names (name_hashes: no floor kept for them)
constexpr u32 kHashTmps = 0x100000, kHashTmpsEnd = 0x1fffff;
// those of the words of buffers' names (name_buffer_words; floors kept)
constexpr u32 kBufTmps = 0x200000, kBufTmpsEnd = 0x2fffff;

// t with the words' names (name_values) numbered: the lowest ids free, in
// the order the text reads them
template <class Fresh>
Value number_words(Value t, std::span<const Value> words, const std::unordered_map<u64, Value>& alias, Fresh&& fresh) {
    if (words.empty()) return t;
    std::unordered_set<u64> is_word(words.size());
    for (Value w : words) is_word.insert(w.raw());
    // (a variable of the trace set to the read a name stood for, gone with
    // its readers reading the name: the name takes its number - the
    // snapshot is called as the code called it)
    std::unordered_set<u32> present;
    {
        MemoSet<Value> seen;
        tmp_ids(t, present, seen);
    }
    std::unordered_set<u64> taken;
    auto number = [&](Value w) {
        const auto it = alias.find(w.raw());
        if (it != alias.end() && !present.contains(it->second.name_id()) && taken.insert(it->second.raw()).second)
            return it->second;
        return fresh();
    };
    std::unordered_map<u64, Value> to;
    {
        // (the order: the lines top to bottom, a line's parts left to right)
        SmallVec<Value, 64> st{t};
        MemoSet<Value> seen;
        while (!st.empty()) {
            const Value x = st.back();
            st.pop_back();
            if (x.is_name(NameKind::TMP)) {
                if (is_word.contains(x.raw()) && !to.contains(x.raw())) to.emplace(x.raw(), number(x));
                continue;
            }
            if (!(x.is_expr() || x.is_list()) || !x.has_flags(F_VAR) || !seen.add(x)) continue;
            for (usize i = x.size(); i-- > 0;) st.push_back(x[u32(i)]);
        }
    }
    if (to.empty()) return t;
    Memo<Value, Value> memo;
    auto rec = [&](auto&& self, Value v) -> Value {
        if (v.is_name(NameKind::TMP)) {
            const auto it = to.find(v.raw());
            return it != to.end() ? it->second : v;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return v;
        if (const Value* r = memo.find(v)) return *r;
        check_stack();
        SmallVec<Value, 16> args;
        bool changed = false;
        for (Value a : v.args()) {
            const Value n = self(self, a);
            if (n != a) {
                changed = true;
                if (v.is_list()) cx().pcs.inherit(n, a);
            }
            args.push_back(n);
        }
        // (a sum, a product: its terms in their order again)
        const Value r = !changed       ? v
                        : v.is_list()  ? mk_list(args.span(), ListKind(v.node()->op))
                        : v.is(Op::ADD) ? alg::add(args.span())
                        : v.is(Op::MUL) ? alg::mul(args.span())
                                        : mk_like_checked(v, args.span());
        memo.put(v, r);
        return r;
    };
    return rec(rec, t);
}

Value merge_copies(Value trace) { return trace.is_list() ? merge_copies_in(trace) : trace; }

void repeated_lines(Value trace, MemoSet<Value>& out, bool nested, const std::function<void(Value)>& each) {
    MemoSet<Value> once, lists;
    std::vector<Value> todo{trace}, within;
    const auto twice = [&](Value x) {
        if (out.add(x) && nested) within.push_back(x);
    };
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (!(v.is_list() || v.is_expr()) || (v.is_expr() && !has(v.op(), LINE))) continue;
        if (v.is_expr() && each) each(v);
        if (v.is_list()) {
            if (!lists.add(v)) {
                // (a list seen again: every line of it is)
                for (Value x : v.args()) twice(x);
                continue;
            }
            for (Value x : v.args()) {
                if ((x.is_expr() || x.is_list()) && !once.add(x)) twice(x);
                todo.push_back(x);
            }
            continue;
        }
        for (Value x : v.args()) todo.push_back(x);
    }
    // (a line of two places, its branches' lines and its loop's with it)
    while (!within.empty()) {
        const Value l = within.back();
        within.pop_back();
        if (!l.is_expr() || !has(l.op(), LINE)) continue;
        for (Value a : l.args())
            if (a.is_list())
                for (Value x : a.args())
                    if (x.is_expr() && out.add(x)) within.push_back(x);
    }
}

namespace {

// how often e reads name as a value, not in a place nor in bytes (kMany: there)
u32 value_reads(Value e, Value name) {
    constexpr u32 kMany = 1000;
    if (e == name) return 1;
    if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return 0;
    const bool held = e.is(Op::MEM) || e.is(Op::STORAGE) || e.is(Op::SHA3) || e.is(Op::DATA) || e.is(Op::ARR) || e.is(Op::RANGE);
    u32 n = 0;
    for (Value a : e.args()) n += value_reads(a, name);
    return held && n ? kMany : n;
}

// (r12) `_1 = mem[64]` then `mem[64] = _1 + 96`, or `_4 = _1 + ceil32(_2)`,
// the variable read nowhere else: the pointer of an object nothing is left of
// - what was written there is read as what it is, the writes dead -, `mem[64] =
// mem[64] + 96`. The same: no line is between the two, and a line reads before
// it writes. (reads: count_all_reads of the whole trace)
Value plain_bumps(Value t, const std::unordered_map<u64, u32>& reads) {
    if (!t.is_list() || !t.has_flags(F_VAR)) return t;
    check_stack();
    SmallVec<Value, 32> out;
    bool changed = false;
    for (u32 i = 0; i < t.size(); ++i) {
        const Value l = t[i];
        const Value next = i + 1 < t.size() ? t[i + 1] : Value();
        if (l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) && word_read(l[1]) && !next.nil() &&
            (next.is(Op::SETVAR, 2) || (next.is(Op::SETMEM, 2) && next[0] == l[1][0]))) {
            const auto n = reads.find(l[0].raw());
            if (n != reads.end() && n->second == 1 && next[1] != l[0] && value_reads(next[1], l[0]) == 1) {
                const Value from[1] = {l[0]}, to[1] = {l[1]};
                const Value r = mk_like_checked(next, std::span<const Value>({next[0], substitute(next[1], from, to)}));
                cx().pcs.inherit(r, next);
                out.push_back(r);
                changed = true;
                ++i;
                continue;
            }
        }
        Value r = l;
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            const Value a = plain_bumps(l[1], reads), b = plain_bumps(l[2], reads);
            if (a != l[1] || b != l[2]) r = mk_like(l, std::span<const Value>({l[0], a, b}));
        } else if (l.is(Op::WHILE, 4)) {
            const Value b = plain_bumps(l[1], reads);
            if (b != l[1]) r = mk(Op::WHILE, l[0], b, l[2], l[3]);
        }
        if (r != l) {
            cx().pcs.inherit(r, l);
            changed = true;
        }
        out.push_back(r);
    }
    return changed ? mk_trace(out.span()) : t;
}

}  // namespace

Value name_values(Value trace, bool conds) {
    if (!trace.is_list()) return trace;
    {
        std::unordered_map<u64, u32> reads;
        count_all_reads(trace, reads);
        trace = plain_bumps(trace, reads);
    }
    const FloorScope scope(trace);
    // (the names made: none the trace or the entry lines have, nor one the
    // algebra has values of - the trace's as the run got it)
    std::unordered_set<u32> used(run_flags().installed_tmps.begin(), run_flags().installed_tmps.end());
    {
        MemoSet<Value> seen;
        tmp_ids(trace, used, seen);
        if (run_flags().entry_lines.is_list()) tmp_ids(run_flags().entry_lines, used, seen);
    }
    const std::unordered_set<u32> given(used);
    u32 next = 1;
    auto fresh = [&] {
        while (used.contains(next)) ++next;
        used.insert(next);
        return Value::name(NameKind::TMP, next);
    };
    // (the words' names: ids of their own while the passes run, so that the
    // names the passes after make are numbered as without them - the lines
    // those are in print as long - and numbered at the end, in the order
    // the text reads them)
    u32 next_word = kWordTmps;
    SmallVec<Value, 16> words;
    std::unordered_map<u64, Value> word_alias;
    auto fresh_word = [&] {
        while (used.contains(next_word)) ++next_word;
        used.insert(next_word);
        words.push_back(Value::name(NameKind::TMP, next_word));
        return words.back();
    };
    // (the hashes' names likewise: numbered after the words', the names
    // the other passes make numbered as without them)
    u32 next_hash = kHashTmps;
    SmallVec<Value, 16> hashes;
    std::unordered_map<u64, Value> hash_alias;
    auto fresh_hash = [&] {
        while (used.contains(next_hash)) ++next_hash;
        used.insert(next_hash);
        hashes.push_back(Value::name(NameKind::TMP, next_hash));
        return hashes.back();
    };
    const alg::Facts entry = entry_floors();
    Value t = trace;
    std::unordered_map<u64, Value> made_values;
    {
        // the long sums of positions, the hashes of memory, the words of
        // memory read again and again
        Env env(cx().budget.resource());
        Forward fw(cx().budget.resource());
        fw.naming = true;
        fw.fresh = fresh;
        fw.made_values = &made_values;
        if (next_word + 0x10000 <= kWordTmpsEnd) fw.fresh_word = fresh_word;
        const std::function<Value(Value)> see = [&](Value v) { return fw.sums_seen(v); };
        env.compare_as(&see);
        alg::Facts fl = entry;
        count_all_reads(t, fw.reads);
        wide_powers(t, fw.wide_reads);
        const Value w = fw.start(t, env, fl);
        t = put_back_single(w, fw.made.span());
        word_alias = std::move(fw.word_alias);
    }

    {
        // then the hashes the lines read (name_hashes)
        Env env(cx().budget.resource());
        Forward fw(cx().budget.resource());
        fw.naming = true;
        fw.hashes_only = true;
        fw.fresh = fresh;
        fw.made_values = &made_values;
        if (next_hash + 0x10000 <= kHashTmpsEnd) fw.fresh_hash = fresh_hash;
        fw.checks_of(t);
        fw.plan_hashes(t);
        alg::Facts fl = entry;
        const Value w = fw.start(t, env, fl);
        // (a name two lines or more read stays; one a loop's condition
        // made, read twice)
        t = put_back_single(w, fw.made.span(), 2, true);
        t = put_back_single(t, fw.made_conds.span(), 2);
        hash_alias = std::move(fw.hash_alias);
    }
    u32 next_buf = kBufTmps;
    SmallVec<Value, 16> bufs;
    auto fresh_buf = [&] {
        while (used.contains(next_buf)) ++next_buf;
        used.insert(next_buf);
        bufs.push_back(Value::name(NameKind::TMP, next_buf));
        return bufs.back();
    };
    // the words read in a memory place or hashed, or where a value stands
    // (name_buffer_words: a name read once is put back)
    // (r12: again where a line the trace has twice would get two names for one
    // word: Forward::apart)
    auto name_words = [&](bool calldata_only) {
        MemoSet<Key2> apart;
        for (u32 round = 0; round < 2; ++round) {
            Env env(cx().budget.resource());
            Forward fw(cx().budget.resource());
            fw.naming = true;
            fw.words_only = true;
            fw.calldata_only = calldata_only;
            fw.fresh = fresh;
            fw.made_values = &made_values;
            fw.apart.swap(apart);
            if (next_buf + 0x10000 <= kBufTmpsEnd) fw.fresh_buf = fresh_buf;
            const std::function<Value(Value)> see = [&](Value v) { return fw.sums_seen(v); };
            env.compare_as(&see);
            alg::Facts fl = entry;
            fw.count_lines(t);
            const Value walked = fw.start(t, env, fl);  // (before what it copied is looked at)
            if (fw.walk_again && round == 0) {
                apart.swap(fw.apart);
                continue;
            }
            const Value w = drop_unread(walked, fw.copied.span());
            t = put_back_single(w, fw.made.span());
            break;
        }
    };
    // (r8) The checks a check before them decides are dropped now, by the
    // facts of the reads as the trace has them (cleanup_conds - the driver's
    // last pass, which knows a read of memory's fact and none of a name's):
    // the words' pass names the reads of what is left. (c00978: `if not
    // mem[_8 + 544]: revert` dropped after the checked product of that word
    // - not once the product's check read `_489`.)
    if (conds) t = cleanup_conds(t);
    // (r12) then the words of calldata at an offset the calldata says: a line
    // that reads one prints long for it, and what the two passes below would name is
    // around it - `31 + cd[...]`, set anew before each stretch of lines - and
    // written in names the word's other readers don't have
    name_words(true);
    {
        // then the bases a line of rounded lengths repeats (name_rounded)
        Env env(cx().budget.resource());
        Forward fw(cx().budget.resource());
        fw.naming = true;
        fw.rounded_only = true;
        fw.lengths_of(t);
        fw.fresh = fresh;
        fw.made_values = &made_values;
        alg::Facts fl = entry;
        const Value w = fw.start(t, env, fl);
        t = put_back_single(w, fw.made.span());
        t = put_back_single(t, fw.made_lengths.span(), 1);
    }
    {
        // then what the lines that would print long repeat (kLongLine)
        Env env(cx().budget.resource());
        Forward fw(cx().budget.resource());
        fw.naming = true;
        fw.long_only = true;
        fw.fresh = fresh;
        fw.made_values = &made_values;
        fw.checks_of(t);
        alg::Facts fl = entry;
        const Value w = fw.start(t, env, fl);
        t = put_back_single(w, fw.made.span());
        // (a key's name stays though read once; one no line reads - its
        // value written as another name where it was - goes)
        t = put_back_single(t, fw.made_keys.span(), 1);
    }
    // (r6 43) then the words of buffers, numbered last too
    name_words(false);
    // (r9) the copies of one name in each place a variable is set
    t = merge_copies_in(t);
    {
        // (the words read once now that a sum of them has a name)
        std::unordered_map<u64, u32> reads;
        count_all_reads(t, reads);
        t = plain_bumps(t, reads);
    }
    t = put_back_next(t, words.span());
    t = put_back_next(t, bufs.span());
    t = number_words(t, words.span(), word_alias, fresh);
    t = number_words(t, hashes.span(), hash_alias, fresh);
    t = number_words(t, bufs.span(), {}, fresh);
    {
        // (those made for words of memory: put_back_words')
        std::vector<u32>& made = run_flags().word_tmps;
        made.clear();
        SmallVec<Value, 64> st{t};
        MemoSet<Value> seen;
        while (!st.empty()) {
            const Value x = st.back();
            st.pop_back();
            if (!(x.is_expr() || x.is_list()) || !x.has_flags(F_VAR) || !seen.add(x)) continue;
            if (x.is(Op::SETVAR, 2) && x[0].is_name(NameKind::TMP) && !given.contains(x[0].name_id()) && x[1].is(Op::MEM, 1) &&
                x[1][0].is(Op::RANGE, 2) && x[1][0][1] == Value::small(32))
                made.push_back(x[0].name_id());
            for (Value a : x.args()) st.push_back(a);
        }
        std::sort(made.begin(), made.end());
        made.erase(std::unique(made.begin(), made.end()), made.end());
    }
    return t;
}

// (r12) A hash of memory nothing is known of that the code holds in a variable, read
// by one line of the text by now - the name of a string's hash, which the code put in
// the digest of each message it checks, and the digest has a name -: read there,
// while the memory is what it was, no line of its own.
static Value hashes_once(Value trace) {
    if (!trace.has_flags(F_MEM)) return trace;
    std::unordered_map<u64, u32> reads, sets;
    count_text_reads(trace, reads, sets);
    MemoSet<Value> once, seen;
    SmallVec<Value, 16> names;
    std::vector<Value> todo{trace};
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM) || (v.is_expr() && !has(v.op(), LINE)) || !seen.add(v)) continue;
        if (v.is(Op::SETVAR, 2)) {
            if (v[0].is_name(NameKind::TMP) && v[1].is(Op::SHA3) && raw_hash(v[1], true) && reads[v[0].raw()] == 1 && sets[v[0].raw()] == 1 &&
                once.add(v[0]))
                names.push_back(v[0]);
            continue;
        }
        for (Value x : v.args()) todo.push_back(x);
    }
    if (names.empty()) return trace;
    const FloorScope scope(trace);
    Env env(cx().budget.resource());
    Forward fw(cx().budget.resource());
    fw.only = &once;
    alg::Facts fl = run_flags().entry_lines.is_list() ? floor_walk(alg::Facts{}, run_flags().entry_lines) : alg::Facts{};
    return drop_unread(fw.walk(trace, env, fl), names.span());
}

Value put_back_words(Value trace) {
    if (!trace.is_list()) return trace;
    SmallVec<Value, 32> names;
    for (const u32 k : run_flags().word_tmps) names.push_back(Value::name(NameKind::TMP, k));
    return hashes_once(put_back_next(trace, names.span()));
}

Value copies_out(Value trace) {
    if (!trace.is_list()) return trace;
    std::unordered_map<u64, u32> reads, sets;
    count_all_reads(trace, reads);
    const auto count_sets = [&](auto&& self, Value list) -> void {
        if (!list.is_list() || !list.has_flags(F_VAR)) return;
        check_stack();
        for (Value l : list.args()) {
            if (l.is(Op::SETVAR, 2)) {
                ++sets[l[0].raw()];
                continue;
            }
            if (l.is_expr())
                for (Value a : l.args()) self(self, a);
        }
    };
    count_sets(count_sets, trace);
    std::unordered_map<u64, Value> back;
    const auto walk = [&](auto&& self, Value list) -> void {
        if (!list.is_list() || !list.has_flags(F_VAR)) return;
        check_stack();
        for (u32 i = 0; i < list.size(); ++i) {
            const Value l = list[i];
            if (!l.is_expr()) continue;
            if (l.is(Op::SETVAR, 2)) {
                const Value k = l[0], n = l[1];
                if (!k.is_name(NameKind::TMP) || !n.is_name(NameKind::TMP) || k == n || sets[k.raw()] != 1) continue;
                // (all its readers after it, in its list: no other iteration's)
                std::unordered_map<u64, u32> here;
                for (u32 j = i + 1; j < list.size(); ++j) count_all_reads(list[j], here);
                if (here[k.raw()] == reads[k.raw()] && !within_sets(list, i + 1, n)) back[k.raw()] = n;
                continue;
            }
            for (Value a : l.args()) self(self, a);
        }
    };
    walk(walk, trace);
    if (back.empty()) return trace;
    Memo<Value, Value> memo;
    return put_back(trace, back, memo);
}

}  // namespace pan::simplify
