// (r12) The words the contract is given that every position reading them is
// checked for (internal.hpp checked_words).
//
// A sum of a position with a word of the calldata may wrap around 2^256: the
// memory model says nothing of it (alg::unchecked) unless the word is a small
// one (alg::set_variables' small) - below 2^64 at every position it is in.
// SmallWords (simplify.cpp) finds those a check bounds on the lines every
// execution runs, before any position reads them. A decoder in one branch of
// a function - the arguments of one kind of request, an offer's terms
// decoded only where its type says so - checks its lengths there, on no line
// of the others: the copy it makes might, for all that was known, be written
// anywhere, and the struct it filled just before was forgotten. So does the
// loop that decodes an array of structs, each with bytes of its own: a length
// is another word at each turn, checked at that turn.
//
// Here a word - an expression of the calldata, the call's context, what
// calls returned, and variables - is small where every value it had that a
// position depends on was checked: below 2^64, or the run ended before the
// position. A position depends on
//  - the words in its own text: each is past a check of it on every path,
//    none of the variables it reads set again since (nor the call made again
//    whose result it is);
//  - what the variables it reads were given, at the assignment: there each
//    word of the value is past its check. A word that is the same wherever it
//    is evaluated (fixed: no variable it reads is ever given another value,
//    the call runs once) may be checked later, before the position: the value
//    was that one already;
//  - what memory holds, where it reads memory: the words that were stored.
//    One stored before its check counts as unchecked for every position that
//    reads memory until the check - and for good once it is another word (its
//    variables set again): what is in memory is then the old one. A variable
//    given what memory holds has the words stored by then: the pointer read
//    before `mem[64] = p + ceil32(n)` has nothing of n.
// The walk goes through the trace once, a loop's body again until what holds
// at its head is what the state before it and every CONTINUE of it have - and
// all of it again where a variable was given a word stored unchecked: a
// position seen before may read it.
//
// A check is a test that bounds the word below 2^64 - `if n > 2^64 - 1:
// revert`, `require x == uint64(x)` -: an IF whose branch a line is in, or
// whose other branch ended. A write of n bytes is a check of n too: memory as
// far as 2^64 costs more gas than there is (its cost grows as the square of
// its size), so a run that goes on past the write had n below 2^64 - whatever
// its place, the write's own positions included: a longer one ends the run
// there, its effects undone. The decoders that check no length (`bytes` in
// the contracts before Solidity 0.8) copy it: `mem[64] = ceil32(n) + 160`,
// `mem[128] = n`, `mem[160 len n] = call.data[s len n]`. Of n itself: 32 * n
// bytes is a small number for an n near 2^251 too.
//
// One word is written in several ways: `cd[32 * 0 + a]` where a loop's first
// turn was unrolled, by a variable set once to it. They are one word here
// (canon: such variables replaced by their values, simplified) - a check of
// one bounds them all, a position before a check that reads one counts for
// all -, and all of them are said small, the form the passes give it too.
#include <algorithm>
#include <deque>
#include <functional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

namespace {

// a set of the words asked about, by their places
class Bits {
public:
    Bits() = default;
    explicit Bits(usize n) : w_((n + 63) / 64, 0) {}
    bool operator[](u32 k) const { return w_[k / 64] >> (k % 64) & 1; }
    void set(u32 k) { w_[k / 64] |= u64(1) << (k % 64); }
    void clear(u32 k) { w_[k / 64] &= ~(u64(1) << (k % 64)); }
    void fill() { std::fill(w_.begin(), w_.end(), ~u64(0)); }
    void keep(const Bits& o) {
        for (usize i = 0; i < w_.size(); ++i) w_[i] &= o.w_[i];
    }
    void add(const Bits& o) {
        for (usize i = 0; i < w_.size(); ++i) w_[i] |= o.w_[i];
    }
    // f(k) for each of them that isn't in o
    template <class F>
    void but(const Bits& o, F&& f) const {
        for (usize i = 0; i < w_.size(); ++i)
            for (u64 x = w_[i] & ~o.w_[i]; x; x &= x - 1) f(u32(i * 64 + usize(__builtin_ctzll(x))));
    }
    bool operator==(const Bits&) const = default;

private:
    std::vector<u64> w_;
};

class CheckedWords {
public:
    CheckedWords(const std::vector<std::pair<Value, Value>>& values, const std::function<bool(Value)>& once) : once_(once) {
        for (const auto& [name, value] : values) {
            bool ins = false;
            Of& of = values_.slot(name, &ins);
            if (ins) {
                of = Of{u32(all_.size()), 0};
                names_.push_back(name);
            }
            // (grouped by name: variable_values sorts them so)
            all_.push_back(value);
            ++of.n;
        }
    }

    std::vector<Value> run(Value trace) {
        // the words some check bounds below 2^64
        checks(trace);
        if (words_.empty()) return {};
        // (and the variables whose one value is such a word)
        for (usize n = 0; n != words_.size();) {
            n = words_.size();
            for (Value x : names_)
                if (const auto vs = values_of(x); vs.size() == 1 && !index_.contains(x) && known(vs[0])) word(x);
        }
        link();
        if (!walked(trace)) {
            // (too many lines, loops in loops: the fixed words alone, whose
            // state a loop's turn seldom changes)
            for (Word& w : words_) w.bad = !w.fixed;
            if (!walked(trace)) return {};
        }
        settle();
        std::vector<Value> out;
        for (const Word& w : words_)
            if (!w.bad)
                for (Value x : w.forms)
                    if (!is_sum(x)) out.push_back(x);
        return out;
    }

private:
    struct Of {
        u32 at = 0, n = 0;
    };
    struct Word {
        Value x;                     // (canon's)
        std::vector<Value> forms{};  // the ways it is written, x among them
        bool fixed = false;  // the same wherever it is evaluated
        bool bad = false;    // a position depends on a value of it no check bounds
        bool old = false;    // memory may hold a value it had, no check bounding it
        i32 value = -1;      // (a variable with one value in the trace: that word's place here)
    };
    // what holds on a path
    struct Path {
        Bits below;   // the words whose value is below 2^64
        Bits stored;  // those memory may hold, stored where nothing bounded them
        Bits same;    // (variables) those that hold what their one value is here
        bool operator==(const Path&) const = default;
    };
    struct Loop {
        Value id;
        Path cont, brk;
        bool any_cont = false, any_brk = false;
    };
    // a word asked about, as a value reads it
    struct Read {
        u32 k;       // (its place in words_)
        Value name;  // (the variable it is read by; NIL: written out)
    };
    // what alg::unchecked looks at in a value
    struct Parts {
        std::vector<Read> words;
        std::vector<Value> names;  // (variables that aren't among them)
        bool memory = false;       // it reads memory
    };
    // what a variable's values come to, through the variables they read: the
    // fixed words, those variables (itself among them)
    struct Closure {
        std::vector<Read> fixed;
        std::vector<Value> names;
    };
    // the fixed words memory held unchecked where these variables were given
    // what it holds, as far as the walks have seen (version_ then)
    struct Held {
        Bits words;
        u64 version = 0;
    };
    static constexpr usize kMaxWords = 1024;
    static constexpr u32 kMaxForm = 256;            // (of a variable's value written out)
    static constexpr u32 kMaxTurns = 8;             // (of a loop's body)
    static constexpr u32 kMaxWalks = 8;             // (of the trace)
    static constexpr u64 kMaxSteps = u64(1) << 20;  // (lines walked)

    std::span<const Value> values_of(Value name) const {
        const Of* of = values_.find(name);
        return of ? std::span<const Value>(all_.data() + of->at, of->n) : std::span<const Value>{};
    }

    // ---- the words ----

    // x reads the calldata, the call's context, calls' results and variables
    // only, those of the last two known
    static bool given(Value x) {
        if (x.is_name()) return true;
        const EffectSummary& s = summary(x);
        return !s.writes && !s.control && !(s.reads & ~(S_CALLDATA | S_CTX | S_VARS | S_CALLRES)) &&
               !(s.reads_any & (S_VARS | S_CALLRES));
    }
    // x is the same word wherever it is evaluated: the variables it reads
    // have one value in the trace, such a word too, the calls run once
    bool fixed(Value x, u32 depth) {
        if (depth > 16) return false;
        if (x.is_name(NameKind::PARAM)) return true;
        if (const bool* r = fixed_.find(x)) return *r;
        bool r = true;
        if (x.is_name()) {
            const auto vs = values_of(x);
            r = vs.size() == 1 && fixed(vs[0], depth + 1);
        } else if (given(x)) {
            const EffectSummary& s = summary(x);
            if (!s.call_reads.nil())
                for (Value id : s.call_reads.args()) r = r && once_(id);
            if (!s.var_reads.nil())
                for (Value n : s.var_reads.args()) r = r && fixed(n, depth + 1);
        } else {
            r = false;
        }
        fixed_.put(x, r);
        return r;
    }
    // (a sum may be small modulo 2^256 only)
    static bool is_sum(Value x) { return x.is_int() || x.is(Op::ADD) || x.is(Op::MUL); }
    // x (given) with the variables that are the same word wherever they are
    // read replaced by their values, simplified
    Value canon(Value x) {
        if (!(x.is_name() || x.is_expr() || x.is_list())) return x;
        if (const Value* c = canon_.find(x)) return *c;
        check_stack();
        Value r = x;
        if (x.is_name()) {
            if (!x.is_name(NameKind::PARAM) && fixed(x, 0))
                if (const auto vs = values_of(x); vs.size() == 1 && exp_size(vs[0], kMaxForm) < kMaxForm) r = canon(vs[0]);
        } else {
            SmallVec<Value, 8> args;
            for (Value a : x.args()) args.push_back(canon(a));
            if (!std::equal(args.begin(), args.end(), x.args().begin()))
                r = x.is_list()               ? mk_list(args.span())
                    : alg::is_pure(x.op()) ? alg::apply(x.op(), args.span())
                                              : mk_like_checked(x, args.span());
            if (r.is_expr()) r = simplify_exp(r);
        }
        canon_.put(x, r);
        return r;
    }
    // x is asked about: a word given unchecked
    void word(Value x) {
        if (is_sum(x) || index_.contains(x) || !alg::unchecked(x) || !given(x)) return;
        const Value c = canon(x);
        if (const u32* k = canon_index_.find(c)) {
            index_.put(x, *k);
            words_[*k].forms.push_back(x);
            return;
        }
        if (words_.size() >= kMaxWords) return;
        const u32 k = u32(words_.size());
        index_.put(x, k);
        canon_index_.put(c, k);
        Word& w = words_.emplace_back();
        w.x = c;
        w.forms.push_back(x);
        if (c != x) {
            w.forms.push_back(c);
            index_.put(c, k);
        }
        w.fixed = fixed(c, 0);
    }
    // v is a word asked about, however it is written
    bool known(Value v) { return index_.contains(v) || (!is_sum(v) && given(v) && canon_index_.contains(canon(v))); }
    // the word asked about that v is (nullptr: none), once they all are known
    const u32* asked(Value v) {
        if (const u32* k = index_.find(v)) return k;
        if (is_sum(v) || !(v.is_name() || v.is_expr()) || !none_.add(v)) return nullptr;
        if (!given(v) || !alg::unchecked(v)) return nullptr;
        const u32* c = canon_index_.find(canon(v));
        if (!c) return nullptr;
        const u32 k = *c;
        index_.put(v, k);
        words_[k].forms.push_back(v);
        return index_.find(v);
    }
    // x where cond (or its negation) says that x is its own low bits, 64 at
    // most: `x == uint32(x)`, `not Mask(224, 32, x)`; NIL
    static Value own_low_bits(Value cond, bool holds) {
        while (cond.is(Op::ISZERO, 1) || cond.is(Op::BOOL, 1)) {
            if (cond.is(Op::ISZERO)) holds = !holds;
            cond = cond[0];
        }
        const auto field = [](Value m, i64& size, i64& off, i64& shl) {
            if (!m.is(Op::MASK_SHL, 4) || !m[0].is_small() || !m[1].is_small() || !m[2].is_small()) return false;
            size = m[0].small_val(), off = m[1].small_val(), shl = m[2].small_val();
            return true;
        };
        i64 size = 0, off = 0, shl = 0;
        if (holds && cond.is(Op::EQ, 2))
            for (u32 i = 0; i < 2; ++i)
                if (field(cond[i], size, off, shl) && size <= 64 && off == 0 && shl == 0 && cond[i][3] == cond[1 - i]) return cond[1 - i];
        // (the bits from off on, moved down at most to the bit 0: all 0)
        if (!holds && field(cond, size, off, shl) && off >= 0 && off <= 64 && size + off >= 256 && shl <= 0 && -shl <= off) return cond[3];
        return Value();
    }
    // the words cond bounds below 2^64 where it holds (or not): f(word)
    template <class F>
    static void bounded(Value cond, bool holds, F&& f) {
        static const EvmInt top = EvmInt::pow2(64);
        if (cond.is_int() || cond.is_bool()) return;
        for (const alg::CondBound& b : alg::cond_bounds(holds ? cond : alg::iszero(cond)))
            if (b.range().hi < top) f(b.x);
        if (const Value x = own_low_bits(cond, holds); !x.nil()) f(x);
    }
    // the word a write is as many bytes long as (NIL: none)
    static Value copied(Value l) {
        return l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && !l[0][1].is_int() ? l[0][1] : Value();
    }
    void checks(Value t) {
        if (!t.is_list()) return;
        check_stack();
        // (a variable with one value: that value too - it is bounded where the
        // variable is, and cleanup_vars puts it in its place)
        const auto asked = [&](Value x) {
            word(x);
            if (x.is_name())
                if (const auto vs = values_of(x); vs.size() == 1) word(vs[0]);
        };
        for (Value l : t.args()) {
            poll();
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                for (const bool holds : {true, false}) bounded(l[0], holds, asked);
                checks(l[1]);
                checks(l[2]);
            } else if (const Value n = copied(l); !n.nil()) {
                asked(n);
            } else if (l.is(Op::WHILE, 4)) {
                checks(l[1]);
            } else if (l.is(Op::LOOP_PATH) && l.size() > 0) {
                raw_ = true;
                checks(l[0]);
            } else if (l.is(Op::LABEL)) {
                raw_ = true;
            }
        }
    }
    void link() {
        readers_.resize(words_.size());
        for (u32 k = 0; k < words_.size(); ++k) {
            Word& w = words_[k];
            // (a raw loop, by its jumps: the walk doesn't come back to its
            // head - no word of its own)
            if (!w.fixed && raw_) w.bad = true;
            if (w.x.is_name())
                if (const auto vs = values_of(w.x); vs.size() == 1)
                    if (const u32* j = asked(vs[0])) {
                        w.value = i32(*j);
                        readers_[*j].push_back(k);
                    }
            if (w.fixed) continue;
            const EffectSummary& s = summary(w.x);
            if (w.x.is_name()) by_name_[w.x.raw()].push_back(k);
            if (!s.var_reads.nil())
                for (Value n : s.var_reads.args())
                    if (n != w.x) by_name_[n.raw()].push_back(k);
            if (!s.call_reads.nil())
                for (Value id : s.call_reads.args()) by_call_[id.raw()].push_back(k);
        }
    }

    // ---- what a value depends on ----

    const Parts& parts(Value v) {
        bool ins = false;
        u32& at = parts_of_.slot(v, &ins);
        if (!ins) return parts_[at];
        at = u32(parts_.size());
        Parts& r = parts_.emplace_back();
        MemoSet<Value> seen;
        SmallVec<Value, 32> todo{v};
        while (!todo.empty()) {
            const Value x = todo.back();
            todo.pop_back();
            if (x.is_int() || !seen.add(x)) continue;
            if (const u32* k = asked(x)) {
                r.words.push_back({*k, x.is_name() ? x : Value()});
                continue;
            }
            if (x.is_name()) {
                r.names.push_back(x);
                continue;
            }
            if (!x.is_expr() && !x.is_list()) continue;
            switch (x.is_expr() ? x.op() : Op::INVALID) {
                case Op::MEM: r.memory = true; continue;
                // (a word given that no check bounds, a word of the storage, a
                // hash: what its place is made of isn't in it)
                case Op::CALLDATALOAD:
                case Op::CALLDATA_BYTES:
                case Op::RETURNDATA_BYTES:
                case Op::CODE_BYTES:
                case Op::EXTCODE_BYTES:
                case Op::STORAGE:
                case Op::TLOAD:
                case Op::SHA3: continue;
                default: break;
            }
            for (Value a : x.args()) todo.push_back(a);
        }
        return r;
    }
    const Closure& closure(Value name) {
        bool ins = false;
        u32& at = closure_of_.slot(name, &ins);
        if (!ins) return closures_[at];
        at = u32(closures_.size());
        Closure& r = closures_.emplace_back();
        Bits has(words_.size());
        MemoSet<Value> seen, had;
        SmallVec<Value, 32> todo{name};
        while (!todo.empty()) {
            poll();
            const Value n = todo.back();
            todo.pop_back();
            if (!seen.add(n)) continue;
            r.names.push_back(n);
            for (Value y : values_of(n)) {
                const Parts& q = parts(y);
                for (const Read& w : q.words)
                    if (words_[w.k].fixed && (w.name.nil() ? !has[w.k] : had.add(w.name))) {
                        has.set(w.k);
                        r.fixed.push_back(w);
                    }
                for (Value m : q.names) todo.push_back(m);
            }
        }
        return r;
    }

    // the fixed words memory held unchecked where a variable name comes from
    // was given what it holds
    const Bits& from_memory(Value name) {
        bool ins = false;
        u32& at = held_of_.slot(name, &ins);
        if (ins) {
            at = u32(held_.size());
            held_.push_back(Held{Bits(words_.size()), 0});
        }
        Held& h = held_[at];
        if (h.version != version_) {
            h.version = version_;
            for (Value n : closure(name).names)
                if (const u32* k = loaded_of_.find(n)) h.words.add(loaded_[*k]);
        }
        return h.words;
    }
    // the variable name is given a value with what memory holds here
    void loaded(Value name, const Path& p) {
        bool ins = false;
        u32& at = loaded_of_.slot(name, &ins);
        if (ins) {
            at = u32(loaded_.size());
            loaded_.emplace_back(words_.size());
        }
        Bits& had = loaded_[at];
        p.stored.but(p.below, [&](u32 k) {
            if (!words_[k].fixed) return given_unchecked(name, k);
            if (had[k]) return;
            had.set(k);
            ++version_;
        });
    }

    // (r12) The fixed words that were not checked yet where a variable name comes
    // from was given a value that reads them. The others are below 2^64 in every
    // value it may hold: `_8 = _9 + ceil32(n) + 256` in the arm that decoded the
    // string of n bytes and checked n, `_8 = _9 + 256` in the other - past the two
    // no check of n holds, and none is needed.
    const Bits& unchecked_in(Value name) {
        bool ins = false;
        u32& at = late_held_of_.slot(name, &ins);
        if (ins) {
            at = u32(late_held_.size());
            late_held_.push_back(Held{Bits(words_.size()), 0});
        }
        Held& h = late_held_[at];
        if (h.version != late_version_) {
            h.version = late_version_;
            for (Value n : closure(name).names) {
                consulted_.add(n);
                if (const u32* k = late_of_.find(n)) h.words.add(late_[*k]);
            }
        }
        return h.words;
    }
    void given_late(Value name, u32 k) {
        bool ins = false;
        u32& at = late_of_.slot(name, &ins);
        if (ins) {
            at = u32(late_.size());
            late_.emplace_back(words_.size());
        }
        if (late_[at][k]) return;
        late_[at].set(k);
        ++late_version_;
        // (a position before this line asked already: the trace again)
        if (consulted_.contains(name)) ++version_;
    }

    // ---- the positions ----

    // a position depends on v, evaluated on the path p
    void depends(Value v, const Path& p) {
        if (v.is_int()) return;
        const Parts& q = parts(v);
        SmallVec<Value, 16> names;
        const auto need = [&](const Read& w) {
            if (p.below[w.k]) return;
            words_[w.k].bad = true;
            // (a variable that is no small word: what it was given, then)
            if (!w.name.nil()) names.push_back(w.name);
        };
        for (const Read& w : q.words) need(w);
        for (Value n : q.names) names.push_back(n);
        MemoSet<Value> seen;
        while (!names.empty()) {
            const Value n = names.back();
            names.pop_back();
            if (!seen.add(n)) continue;
            if (read_.add(n)) reads_.push_back(n);
            {
                const Bits& late = unchecked_in(n);
                for (const Read& w : closure(n).fixed)
                    if (late[w.k]) need(w);
            }
            from_memory(n).but(p.below, [&](u32 k) { need({k, Value()}); });
        }
        if (q.memory) {
            memory_read_ = true;
            p.stored.but(p.below, [&](u32 k) { words_[k].bad = true; });
        }
    }
    // the positions of e, at any depth: its ranges, and the places of the
    // bytes it copies (which the algebra's sums read as it reads those)
    void positions(Value e, const Path& p) {
        if (!(e.is_expr() || e.is_list())) return;
        bool ins = false;
        u32& at = places_of_.slot(e, &ins);
        if (ins) {
            at = u32(places_.size());
            std::vector<Value>& r = places_.emplace_back();
            MemoSet<Value> seen, had;
            SmallVec<Value, 32> todo{e};
            while (!todo.empty()) {
                const Value v = todo.back();
                todo.pop_back();
                if (!(v.is_expr() || v.is_list()) || !seen.add(v)) continue;
                if (v.is(Op::RANGE, 2) || v.is(Op::CALLDATA_BYTES, 2) || v.is(Op::RETURNDATA_BYTES, 3) || v.is(Op::CODE_BYTES, 2))
                    for (Value a : v.args())
                        if (!a.is_int() && had.add(a)) r.push_back(a);
                for (Value a : v.args()) todo.push_back(a);
            }
        }
        for (Value a : places_[at]) depends(a, p);
    }

    // ---- the walk ----

    // the value of the word k is below 2^64 here: so is the variable's that
    // holds it, or the one it holds
    void below(u32 k, Path& p) const {
        SmallVec<u32, 8> todo{k};
        while (!todo.empty()) {
            const u32 i = todo.back();
            todo.pop_back();
            if (p.below[i]) continue;
            p.below.set(i);
            p.stored.clear(i);
            const Word& w = words_[i];
            if (w.value >= 0 && (w.fixed || p.same[i])) todo.push_back(u32(w.value));
            for (u32 n : readers_[i])
                if (words_[n].fixed || p.same[n]) todo.push_back(n);
        }
    }
    void hold(Value cond, bool holds, Path& p) {
        bounded(cond, holds, [&](Value x) {
            if (const u32* k = asked(x)) below(*k, p);
        });
    }
    // the word k is another from here on
    void again(u32 k, Path& p) {
        if (p.stored[k] && !p.below[k]) words_[k].old = true;
        p.below.clear(k);
        p.stored.clear(k);
        p.same.clear(k);
        for (u32 n : readers_[k]) p.same.clear(n);
    }
    void set_again(Value name, Path& p) {
        if (const auto it = by_name_.find(name.raw()); it != by_name_.end())
            for (u32 k : it->second) again(k, p);
    }
    // a value that is below 2^64 where the path is p
    bool is_below(Value v, const Path& p) {
        if (v.is_int()) return v.is_small() && v.small_val() >= 0;
        if (const u32* k = asked(v)) return p.below[*k];
        return alg::range_bits(v) <= 64;
    }
    // assignments, each value read before any variable is set
    void assigns(std::span<const Value> sets, Path& p) {
        struct Given {
            u32 k;
            bool small;
        };
        SmallVec<Given, 8> given;  // (the variables asked about)
        for (Value s : sets) {
            if (!s.is(Op::SETVAR, 2)) continue;
            positions(s[1], p);
            const Parts& q = parts(s[1]);
            for (const Read& w : q.words)
                if (!p.below[w.k]) words_[w.k].fixed ? given_late(s[0], w.k) : given_unchecked(s[0], w.k);
            if (q.memory) loaded(s[0], p);
            if (const u32* k = asked(s[0]); k && !words_[*k].fixed) given.push_back({*k, is_below(s[1], p)});
        }
        for (Value s : sets)
            if (s.is(Op::SETVAR, 2)) set_again(s[0], p);
        for (const auto& [k, small] : given) {
            // (its one value, which it doesn't read: the same from here on)
            const Word& w = words_[k];
            if (sets.size() == 1 && w.value >= 0 && !reads(words_[u32(w.value)].x, w.x)) p.same.set(k);
            if (small || (p.same[k] && p.below[u32(w.value)])) below(k, p);
        }
    }
    static bool reads(Value v, Value name) {
        if (v.is_name()) return v == name;
        const EffectSummary& s = summary(v);
        if ((s.reads_any & S_VARS) || !(s.reads & S_VARS)) return (s.reads_any & S_VARS) != 0;
        if (!s.var_reads.nil())
            for (Value n : s.var_reads.args())
                if (n == name) return true;
        return false;
    }
    void given_unchecked(Value name, u32 k) {
        bool ins = false;
        u32& at = given_of_.slot(name, &ins);
        if (ins) {
            at = u32(given_.size());
            given_.emplace_back();
        }
        if (std::vector<u32>& g = given_[at]; std::find(g.begin(), g.end(), k) == g.end()) g.push_back(k);
    }
    void stored(Value v, Path& p) {
        const Parts& q = parts(v);
        for (const Read& w : q.words)
            if (!p.below[w.k]) p.stored.set(w.k);
        for (Value n : q.names) {
            if (in_memory_.add(n)) stores_.push_back(n);
            const Bits& late = unchecked_in(n);
            for (const Read& w : closure(n).fixed)
                if (late[w.k] && !p.below[w.k]) p.stored.set(w.k);
            from_memory(n).but(p.below, [&](u32 k) { p.stored.set(k); });
        }
    }
    static void meet(Path& a, const Path& b) {
        a.below.keep(b.below);
        a.stored.add(b.stored);
        a.same.keep(b.same);
    }
    bool walked(Value trace) {
        steps_ = 0;
        given_up_ = false;
        for (u32 n = 0; n < kMaxWalks; ++n) {
            const u64 had = version_;
            loops_.clear();
            Path p{Bits(words_.size()), Bits(words_.size()), Bits(words_.size())};
            (void)walk(trace, p);
            if (given_up_) return false;
            if (version_ == had) return true;
        }
        given_up_ = true;
        return false;
    }
    void leave(Value id, const Path& p, bool cont) {
        for (Loop& l : loops_)
            if (l.id == id) {
                Path& to = cont ? l.cont : l.brk;
                bool& any = cont ? l.any_cont : l.any_brk;
                if (any)
                    meet(to, p);
                else
                    to = p;
                any = true;
            }
    }
    // the lines of t from the path p on; false: no path goes on past them
    bool walk(Value t, Path& p) {
        if (!t.is_list()) return true;
        check_stack();
        for (Value l : t.args()) {
            poll();
            if (++steps_ > kMaxSteps) given_up_ = true;
            if (given_up_) return false;
            if (l.is_expr() && !line(l, p)) return false;
        }
        return true;
    }
    bool line(Value l, Path& p) {
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                if (l.size() != 3) break;
                positions(l[0], p);
                Path a = p, b = p;
                hold(l[0], true, a);
                hold(l[0], false, b);
                const bool ga = walk(l[1], a), gb = walk(l[2], b);
                if (!ga && !gb) return false;
                if (ga && gb) meet(a, b);
                p = ga ? std::move(a) : std::move(b);
                return true;
            }
            case Op::WHILE:
                if (l.size() != 4) break;
                return loop(l, p);
            case Op::CONTINUE:
                if (l.size() > 1 && l[1].is_list()) assigns(l[1].args(), p);
                leave(l[0], p, true);
                return false;
            case Op::BREAK:
                leave(l[0], p, false);
                return false;
            case Op::LABEL:
            case Op::LOOP_PATH:
                // (a raw loop: what it stores, its lines before may read)
                p.stored.fill();
                if (l.is(Op::LOOP_PATH) && l.size() > 0) {
                    Path b = p;
                    (void)walk(l[0], b);
                } else {
                    positions(l, p);
                }
                return true;
            case Op::SETVAR: {
                const Value one[] = {l};
                assigns(one, p);
                return true;
            }
            default: break;
        }
        if (const Value n = copied(l); !n.nil())
            if (const u32* k = asked(n)) below(*k, p);
        positions(l, p);
        if (l.is(Op::SETMEM, 2)) stored(l[1], p);
        const EffectSummary& s = summary(l);
        if ((s.writes & S_CALLRES) && !by_call_.empty()) {
            if (s.writes_any & S_CALLRES) {
                for (const auto& [id, ks] : by_call_)
                    for (u32 k : ks) again(k, p);
            } else if (!s.call_writes.nil()) {
                for (Value id : s.call_writes.args())
                    if (const auto it = by_call_.find(id.raw()); it != by_call_.end())
                        for (u32 k : it->second) again(k, p);
            }
        }
        if ((s.writes & S_VARS) && !s.var_writes.nil())
            for (Value n : s.var_writes.args()) set_again(n, p);
        return !ends(l);
    }
    // WHILE(cond, body, id, setvars): its body from what holds at its head -
    // what holds before it, and at each CONTINUE of it -, walked again while
    // a CONTINUE has less than what was supposed there
    bool loop(Value l, Path& p) {
        if (l[3].is_list()) assigns(l[3].args(), p);
        Path head = p;
        for (u32 turn = 0;; ++turn) {
            positions(l[0], head);
            Path b = head;
            hold(l[0], true, b);
            loops_.push_back(Loop{l[2], {}, {}, false, false});
            const bool on = walk(l[1], b);  // (the body's end without a CONTINUE leaves the loop)
            const Loop at = std::move(loops_.back());
            loops_.pop_back();
            if (given_up_) return false;
            Path next = head;
            if (at.any_cont) meet(next, at.cont);
            if (next == head) {
                p = std::move(head);
                hold(l[0], false, p);
                if (on) meet(p, b);
                if (at.any_brk) meet(p, at.brk);
                return true;
            }
            if (turn >= kMaxTurns) {
                given_up_ = true;
                return false;
            }
            head = std::move(next);
        }
    }

    // ---- the end ----

    // the words evaluated unchecked in what a variable was given, where a
    // position reads it: through other variables, through memory - and
    // through a variable that is no small word itself
    void settle() {
        std::vector<Value> todo = reads_;
        MemoSet<Value> seen;
        std::vector<usize> named(words_.size(), 0);  // (of each word's forms, those looked at)
        bool memory = false;
        for (;;) {
            while (!todo.empty()) {
                poll();
                const Value n = todo.back();
                todo.pop_back();
                if (!seen.add(n)) continue;
                if (const u32* at = given_of_.find(n))
                    for (u32 k : given_[*at]) words_[k].bad = true;
                for (Value y : values_of(n)) {
                    const Parts& q = parts(y);
                    memory_read_ = memory_read_ || q.memory;
                    for (Value m : q.names) todo.push_back(m);
                }
            }
            if (memory_read_ && !memory) {
                memory = true;
                for (Value n : stores_) todo.push_back(n);
                for (Word& w : words_) w.bad = w.bad || w.old;
            }
            for (usize k = 0; k < words_.size(); ++k)
                for (; words_[k].bad && named[k] < words_[k].forms.size(); ++named[k])
                    if (const Value x = words_[k].forms[named[k]]; x.is_name()) todo.push_back(x);
            if (todo.empty()) return;
        }
    }

    const std::function<bool(Value)>& once_;
    Memo<Value, Of> values_;
    std::vector<Value> names_, all_;
    std::vector<Word> words_;
    Memo<Value, bool> fixed_;
    Memo<Value, u32> index_;                 // a word, as it is written -> its place in words_
    Memo<Value, u32> canon_index_;           // (canon's)
    Memo<Value, Value> canon_;
    MemoSet<Value> none_;                    // (asked, none of them)
    std::vector<std::vector<u32>> readers_;  // the variables whose one value the word is
    std::unordered_map<u64, std::vector<u32>> by_name_, by_call_;  // the words (not fixed) that read it
    // (what is asked again and again of a value: its place in the list after)
    Memo<Value, u32> parts_of_, closure_of_, places_of_, given_of_, held_of_, loaded_of_, late_of_, late_held_of_;
    std::deque<Parts> parts_;
    std::deque<Closure> closures_;
    std::deque<std::vector<Value>> places_;
    std::vector<std::vector<u32>> given_;  // (by variable, given_of_: the words not bounded where it was given them)
    std::deque<Held> held_;
    std::vector<Bits> loaded_;  // (by variable, loaded_of_: the fixed words memory held unchecked where it was given what it holds)
    u64 version_ = 1;           // (goes up with each word loaded_ gets)
    std::vector<Bits> late_;    // (by variable, late_of_: given_late)
    std::deque<Held> late_held_;
    u64 late_version_ = 1;
    MemoSet<Value> consulted_;  // (the variables unchecked_in was asked about)
    std::vector<Value> reads_, stores_;    // the variables positions read; those stored in memory
    MemoSet<Value> read_, in_memory_;      // (each once)
    bool memory_read_ = false;             // a position reads memory
    bool raw_ = false;                     // the trace has raw loops
    std::vector<Loop> loops_;
    u64 steps_ = 0;
    bool given_up_ = false;
};

}  // namespace

std::vector<Value> checked_words(Value trace, const std::vector<std::pair<Value, Value>>& values,
                                 const std::function<bool(Value id)>& once) {
    return CheckedWords(values, once).run(trace);
}

}  // namespace pan::simplify
