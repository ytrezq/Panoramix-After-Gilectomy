// cleanup_mems (python simplify.cleanup_mems / replace_mem / trace_uses_mem,
// asm cleanup.s), as two walks of the structured trace:
//
//  1. forward, with lot 4's MemState (what's known of the memory here):
//     every memory read (MEM(RANGE)) replaced by what the writes before it
//     wrote (python replace_mem / fill_mem), a line's reads resolved before
//     its own write; an IF: each branch from the state before it, after it
//     what the branches that go on agree on; a WHILE, a LABEL: what the loop
//     changes forgotten first; the other state a piece's value reads
//     (storage, calls, variables set again) forgotten where a line changes
//     it (effects.hpp).
//     (A position made of a word the contract is given may wrap around
//     2^256, unless it's small: simplify_trace's small words, the ones a
//     check bounds before any position reads them - `require len <= 2^32`
//     keeps ceil32(len) + k from meeting a write at 64.)
//  2. backward (deadwrites.cpp), the memory live (read later on some path):
//     a SETMEM no read may see dropped (python: kept while the rest of the
//     trace uses it). An INTERNAL, a LEAVE, an UNDEFINED read all of it.
//     Here, quick: at a CONTINUE / GOTO whatever the loop reads anywhere is
//     live, and all of it once a line changes what a live range is placed
//     from. Once the rounds are done, exact (drop_unread_writes, live.hpp):
//     each range said before the line that changes it, or a bound of it,
//     loops walked to a fixpoint - then the rounds again, exact in them too
//     (ExactWrites; simplify.cpp: why not from the start).
//
// In a trace that reads msize (run_flags().msize) the msize it reads must
// stay what it was. Forward, without fresh memory's zeroes: a read replaced
// by what writes before it on its path wrote touches no byte they didn't
// (a read partly known keeps reading the rest, a value that is a copy of
// memory was read when it was written); a piece whose range or value reads
// msize isn't kept (msize moves). Backward, a write no read sees is dropped
// only where no msize is read after it on any path, or where it ends within
// the memory the entry lines made (it moves nothing).
#include "simplify/effects.hpp"
#include "simplify/filled.hpp"
#include "simplify/floor.hpp"
#include "simplify/in_copy.hpp"
#include "simplify/internal.hpp"
#include "simplify/joined.hpp"
#include "simplify/rows.hpp"
#include "simplify/simplify.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "algebra/linear.hpp"
#include "algebra/ranges.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"

namespace pan::simplify {

namespace {

// ---- forward: reads replaced --------------------------------------------------------------

// the pieces reading storage that the stores of s may change forgotten: the
// slots and fields s writes against those a piece reads (effects.hpp's
// storage_may_alias, cleanup_vars' kills alike: a STORE_RANGE from a hash's
// slot writes no small one) - all of them where s may write anywhere. (A
// store of slot 3 keeps mem[p] = address(stor5): the word written stays what
// a read of it gets.)
void forget_storage(mem::MemState& st, const EffectSummary& s) {
    if (s.writes_any & S_STORAGE) {
        st.forget_flags(F_STORAGE);
        return;
    }
    st.forget_if([&](Value x) { return !x.nil() && x.has_flags(F_STORAGE) && changes(s, summary(x)); });
}

// a STORE of what its place holds, STORE(size, off, slot, STORAGE(size, off,
// slot)): its value read before it writes, it writes every bit as it was
bool same_store(Value l) {
    return l.is(Op::STORE, 4) && l[3].is(Op::STORAGE, 3) && l[3][0] == l[0] && l[3][1] == l[1] && l[3][2] == l[2];
}

// the range of a word st knows to hold the word v (a piece of 32 bytes,
// v's, at a place that reads neither memory nor msize); NIL when none
Value range_holding(const mem::MemState& st, Value v) {
    if (mem::is_bytes(v)) return Value();
    const Value b = mem::sized(32, v);
    for (const auto& p : st.pieces())
        if (p.value == b && p.range[1] == Value::small(32) && !p.range.has_flags(F_MEM | F_MSIZE)) return p.range;
    return Value();
}

// ---- snapshots: a word of memory holding the state a line changes ----------------------------
//
// A word of memory known to hold a slot's value - the old value kept in a
// struct of memory, mem[352] = averageStableRate - that a line stores anew
// (a store of that very slot, a loop that does) still holds that value
// after the line: read there, it is the slot's value as it was before the
// line. A variable set to it right before the line names it (`_81 =
// averageStableRate`, then the store): MemState::alias of the word to that
// name, the line's forgetting turns the piece into it (forget_if), and the
// reads past the line get the name - not `mem[352]`, the raw word that a
// variable the first cleanup_vars put in its place used to name. Made for a
// word at a constant address that some line of the trace reads, whose piece
// no name holds already, and a line that surely writes the slot (a store
// that may write it - another mapping's element - leaves the word unknown
// as before: naming it there resolves the scratch words of the hashes, and
// with them what the checked arithmetic of the slots' keys prints).

// the addresses of the words at constant places the trace reads (a read of
// a part of one included)
void constant_reads(Value v, std::vector<u64>& out, MemoSet<Value>& seen) {
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM) || !seen.add(v)) return;
    check_stack();
    if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][0].is_small() && v[0][0].small_val() >= 0)
        out.push_back(u64(v[0][0].small_val()));
    for (Value a : v.args()) constant_reads(a, out, seen);
}

// (r8) The words at constant addresses the trace uses as pointers: read in
// the start of a range (`mem[mem[64] + 4]`), or read into a variable (its
// SETVAR's value reads the word) that the start of a range reads (`_1 =
// mem[64]` ... `mem[_1 + 32]`) - the free memory pointer, a buffer's cursor
// kept in memory. Sorted. (What the code keeps in the other words - a
// result, a flag, a hash's input - is a value: where two paths leave such a
// word different it is a name past their join, Forward::join_names; a
// pointer stays the word it is, at least its floor.)
std::vector<u64> pointer_words(Value trace) {
    std::vector<u64> out;
    std::vector<Value> names;  // (the names the starts of ranges read)
    {
        MemoSet<Value> seen, in_start;
        auto start = [&](auto& self, Value v) -> void {
            if (v.is_name()) {
                names.push_back(v);
                return;
            }
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM | F_VAR) || !in_start.add(v)) return;
            check_stack();
            if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][0].is_small() && v[0][0].small_val() >= 0 &&
                v[0][1] == Value::small(32))
                out.push_back(u64(v[0][0].small_val()));
            for (Value a : v.args()) self(self, a);
        };
        auto walk = [&](auto& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return;
            check_stack();
            if (v.is(Op::RANGE, 2)) start(start, v[0]);
            for (Value a : v.args()) self(self, a);
        };
        walk(walk, trace);
    }
    if (!names.empty()) {
        std::sort(names.begin(), names.end(), [](Value a, Value b) { return a.raw() < b.raw(); });
        names.erase(std::unique(names.begin(), names.end()), names.end());
        MemoSet<Value> seen, reads;
        auto walk = [&](auto& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return;
            check_stack();
            if (v.is(Op::SETVAR, 2) && v[1].has_flags(F_MEM) &&
                std::binary_search(names.begin(), names.end(), v[0], [](Value a, Value b) { return a.raw() < b.raw(); }))
                constant_reads(v[1], out, reads);
            for (Value a : v.args())
                if (a.is_list() || (a.is_expr() && has(a.op(), LINE))) self(self, a);
        };
        walk(walk, trace);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// the ids of the _N names v has
void tmp_ids(Value v, std::vector<u32>& out, MemoSet<Value>& seen) {
    if (v.is_name(NameKind::TMP)) {
        out.push_back(v.name_id());
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
    check_stack();
    for (Value a : v.args()) tmp_ids(a, out, seen);
}

// a hash of bytes of memory the trace doesn't know: one of its parts a read
// of a range (not of a word: a key, hashed with its mapping's slot - the
// storage's forms read that hash)
bool memory_hash(Value v) {
    if (!v.is(Op::SHA3) || !v.has_flags(F_MEM) || v.has_flags(F_MSIZE)) return false;
    for (Value a : v.args()) {
        if (a.is(Op::SIZED, 2)) a = a[1];
        if (a.is(Op::MEM, 1) && a[0].is(Op::RANGE, 2) && !(a[0][1].is_small() && a[0][1].small_val() <= 32)) return true;
    }
    return false;
}

// The names a pass makes: ids no _N of the trace, of the entry lines or of
// the values the algebra was given (run_flags().installed_tmps) has
class FreshNames {
public:
    explicit FreshNames(Value trace) {
        MemoSet<Value> seen;
        tmp_ids(trace, used_, seen);
        if (run_flags().entry_lines.is_list()) tmp_ids(run_flags().entry_lines, used_, seen);
        used_.insert(used_.end(), run_flags().installed_tmps.begin(), run_flags().installed_tmps.end());
        std::sort(used_.begin(), used_.end());
        used_.erase(std::unique(used_.begin(), used_.end()), used_.end());
    }
    Value make() {
        while (std::binary_search(used_.begin(), used_.end(), next_)) ++next_;
        return Value::name(NameKind::TMP, next_++);
    }
    // (a walk made to check a hypothesis - verified_head's - and thrown
    // away: the names it made are made again by the walk that counts)
    u32 mark() const noexcept { return next_; }
    void reset(u32 mark) noexcept { next_ = mark; }

private:
    std::vector<u32> used_;
    u32 next_ = 1;
};

// what a line (its summary) changes, forgotten from what's known of the memory
void forget(mem::MemState& st, const EffectSummary& s) {
    if (!s.writes) return;
    if (s.writes & S_STORAGE) forget_storage(st, s);
    // (a call's results are numbered by its id: a call changes its own
    // only - the pieces reading another's, the free memory pointer moved by
    // ceil32(return_data.size) of an earlier call, stay)
    if (s.writes & (S_TRANSIENT | S_ACCOUNT | S_CALLRES))
        st.forget_if([&](Value x) { return !x.nil() && x.has_flags(F_STATE) && changes(s, summary(x)); });
    if (s.writes & S_VARS) {
        if (s.writes_any & S_VARS)
            st.forget_flags(F_VAR);
        else if (!s.var_writes.nil())
            for (Value v : s.var_writes.args()) st.forget_name(v);
    }
    if (s.writes & S_MEM) {
        if (s.writes_any & S_MEM) {
            st.clear();
        } else if (!s.mem_writes.nil()) {
            // a range a loop writes may read what the loop changes: it is
            // then anywhere
            for (Value r : s.mem_writes.args()) {
                if (changes(s, summary(r))) {
                    st.clear();
                    return;
                }
            }
            for (Value r : s.mem_writes.args()) st.write(r, Value());
        }
    }
}

// (r7) A call's output copied over zeroes: mem[x len min(c, rds(id))] =
// return_data(id, 0, min(c, rds(id))) where the c bytes at x are zeroes is
// mem[x len c] = return_data(id, 0, c) - the return data reads zero padded
// past its size (RETURNDATA_BYTES), and the bytes the copy leaves when it
// is shorter are those zeroes. (A precompile's output word in a word the
// code zeroed first: its result variable then, precompiled_results.) NIL
// when the line isn't such a copy or the bytes aren't known zeroes.
Value over_zeroes(Value r, const mem::MemState& st) {
    if (!r.is(Op::SETMEM, 2) || !r[0].is(Op::RANGE, 2)) return Value();
    const Value len = r[0][1], v = r[1];
    if (!v.is(Op::RETURNDATA_BYTES, 3) || !(v[1].is_small() && v[1].small_val() == 0) || v[2] != len) return Value();
    if (!len.is(Op::MIN, 2)) return Value();
    i64 c = -1;
    Value other;
    for (u32 i = 0; i < 2; ++i)
        if (len[i].is_small()) {
            c = len[i].small_val();
            other = len[1 - i];
        }
    // (return_data.size: a leaf numbered by its call)
    if (c <= 0 || c > 1024 || !other.is_leaf() || other.op() != Op::RETURNDATASIZE || !v[0].is_small() ||
        i64(other.leaf_n()) != v[0].small_val())
        return Value();
    const Value whole = mem::make_range(r[0][0], Value::small(c));
    const std::optional<Value> before = st.read(whole);
    if (!before || !before->is(Op::SIZED, 2) || (*before)[0] != Value::small(c) || (*before)[1] != Value::small(0))
        return Value();
    return mk(Op::SETMEM, whole, mk(Op::RETURNDATA_BYTES, v[0], Value::small(0), Value::small(c)));
}

// st where cond holds: the MINs / MAXs of its pieces that cond decides
// (python replace_mem's apply_constraint: min(32, return_data.size) is 32
// once return_data.size >= 32 is checked) - the pieces' expressions are
// evaluated here, where cond holds
mem::MemState constrained(const mem::MemState& st, Value cond) {
    if (st.pieces().empty()) return st;
    SmallVec<mem::MemState::Piece, 16> ps;
    for (const auto& p : st.pieces()) {
        Value r = alg::apply_constraint(p.range, cond);
        Value v = alg::apply_constraint(p.value, cond);
        if (r != p.range || v != p.value) ps.push_back({r, v});
    }
    if (ps.empty()) return st;
    // the pieces it changes written again over them: the same bytes where
    // cond holds (what's fresh stays as it was) - decided with cond too:
    // `return_data.size == 0` makes mem[0 len min(32, return_data.size)]
    // the copy of return_data.size bytes there, no bytes, not a write that
    // may reach any word (a call's optional return value checked, the words
    // of memory lost past the join)
    mem::MemState s2(st);
    const alg::Facts fc = (st.facts() ? *st.facts() : alg::Facts{}).with(cond, true);
    s2.set_facts(&fc);
    for (const auto& p : ps) s2.write(p.range, p.value);
    s2.set_facts(st.facts());
    return s2;
}

// (r12) A write of bytes one after the other whose first or last ones are those
// that are there, `mem[p + 516 len 32] = 0 (4 bytes), mem[p + 520 len 28]`, as the
// write of the others: once the reads of a word stored in part are known - the
// last 4 bytes of a call's data copied word by word, 0 -, it is such a run and
// no longer the word of two fields narrowed splits, and what is known of a
// write whose value reads the place it goes to is nothing: the call read raw
// memory, and every write of the function before it stayed (V3Migrator's
// approve(token, 0)). The line itself when no end is.
Value without_own_ends(Value l) {
    const std::span<const Value> parts = l[1].args();
    const Value at = l[0][0];
    SmallVec<i64, 8> off;
    i64 n = 0;
    for (Value p : parts) {
        const Value len = p.is(Op::SIZED, 2) ? p[0] : p.is(Op::MEM, 1) && p[0].is(Op::RANGE, 2) ? p[0][1] : Value();
        if (!len.is_small() || len.small_val() <= 0 || len.small_val() > 4096) return l;
        off.push_back(n);
        n += len.small_val();
    }
    if (l[0][1] != Value::small(n)) return l;
    const auto own = [&](usize i) {
        return parts[i].is(Op::MEM, 1) && parts[i][0][0] == (off[i] ? alg::add(at, Value::small(off[i])) : at);
    };
    usize a = 0, b = parts.size();
    while (a < b && own(a)) ++a;
    while (b > a && own(b - 1)) --b;
    if (a == b || (a == 0 && b == parts.size())) return l;
    const i64 end = b == parts.size() ? n : off[b];
    const Value r = mk(Op::SETMEM, mem::make_range(alg::add(at, Value::small(off[a])), Value::small(end - off[a])),
                       mem::concat(parts.subspan(a, b - a)));
    cx().pcs.inherit(r, l);
    return r;
}

// A write that keeps some of the bytes it overwrites - a field of its value
// is those very bytes, read before it: the selector stored over the word
// whose low bytes are the first argument's top ones, mem[p] = uint224(mem[p])
// | sel - as the write of the bytes it changes: those bytes written again are
// the same bytes (the split's line that simplify_line drops: a copy of memory
// onto itself). Before the forward pass resolves its reads: what they read
// is then no longer seen as the bytes overwritten (the argument's word stays
// one piece, not its top bytes written again by a line of their own). The
// writes left that are one run of bytes of one value are one write (r6 40:
// a selector whose first byte is 0 is two parts, its zero byte and the
// three others - accoun070_EntryPointSimulations' 0x0042dc53 stored over
// the word whose low 28 bytes, the argument's top ones, the memory pass
// knew as zeroes: the kept bytes resolved into those zeroes, then split off
// as a store of the 28 bytes after the selector, `mem[_345 + 36 len 28] =
// 0`). The line itself when nothing is kept or the writes left aren't one
// run of one value; in a trace that reads msize, always (the wider write
// moves it further).
Value narrowed(Value l) {
    if (run_flags().msize || !l[0].is(Op::RANGE, 2) || !l[1].has_flags(F_MEM)) return l;
    if (l[1].is(Op::DATA)) return without_own_ends(l);
    // (r12: a word of one field too, `mem[p] = mem[p len 4] << 224`: the bytes after
    // a call's data made of words, cleared - c00569)
    const SmallVec<Value, 4> parts = mem::split_setmem(l, true);
    if (parts.size() < 2) return l;
    SmallVec<Value, 4> left;
    bool kept = false;
    for (Value part : parts) {
        const Value q = simplify_line(part);
        if (q.nil()) {
            kept = true;
            continue;
        }
        if (!q.is(Op::SETMEM, 2) || !q[0].is(Op::RANGE, 2)) return l;
        left.push_back(q);
    }
    if (!kept || left.empty()) return l;
    Value keep = left[0];
    if (left.size() > 1) {
        // (one run: the parts' places past l's start, each ending where
        // the next begins - the bytes of each, as many as its range)
        struct At {
            i64 off, n;
            Value bytes;
        };
        SmallVec<At, 4> at;
        for (Value q : left) {
            const Value d = alg::sub(q[0][0], l[0][0]);
            if (!d.is_small() || !q[0][1].is_small() || d.small_val() < 0 || q[0][1].small_val() <= 0) return l;
            at.push_back(At{d.small_val(), q[0][1].small_val(), mem::sized(q[0][1], q[1])});
        }
        std::sort(at.begin(), at.end(), [](const At& a, const At& b) { return a.off < b.off; });
        SmallVec<Value, 4> bytes;
        for (usize k = 0; k < at.size(); ++k) {
            if (k > 0 && at[k].off != at[k - 1].off + at[k - 1].n) return l;
            bytes.push_back(at[k].bytes);
        }
        // (one value: a constant's bytes, a word's - not bytes of parts
        // the line wrote as fields of its own, which the split prints)
        const Value v = mem::concat(bytes.span());
        if (v.is(Op::DATA)) return l;
        const i64 n = at.back().off + at.back().n - at[0].off;
        keep = mk(Op::SETMEM, mem::make_range(alg::add(l[0][0], Value::small(at[0].off)), Value::small(n)), v);
    }
    cx().pcs.inherit(keep, l);
    return keep;
}

// the ids of the atoms forget_loop makes (LOOP names no trace has)
constexpr u32 kFreshAtoms = 0xfff00000u;

bool reads_name(Value v, Value n) {
    const EffectSummary& s = summary(v);
    if (!(s.reads & S_VARS)) return false;
    return (s.reads_any & S_VARS) || s.var_reads.nil() || std::ranges::find(s.var_reads.args(), n) != s.var_reads.args().end();
}

// (r12) What a word is at least at every turn of a loop, by its floor at the
// loop's head or by its least value in the function (NIL: none): the one said to
// be at least the other - another pointer's place, `_41 + 128 * n + 128`, rather
// than a number below them all -, the floor where nothing says it.
Value higher(Value floor, Value least, const alg::Facts& floors) {
    if (floor.nil() || least.nil() || floor == least) return floor.nil() ? least : floor;
    return alg::le(floor, least, alg::Top::Memory, &floors) == Tri::True ? least : floor;
}

// r (a range a loop's body writes) with its reads of the words at constant
// addresses that `floors` floor read as the floor plus an atom of its own
// (a LOOP name no trace has: some d >= 0) - r12: a word none does, as what it
// is at least wherever the trace reads it -; r itself when it reads none
Value words_at_floors(Value r, const alg::Facts& floors, u32& fresh) {
    if (!r.has_flags(F_MEM) || !(r.is_expr() || r.is_list())) return r;
    check_stack();
    if (r.is(Op::MEM, 1) && r[0].is(Op::RANGE, 2) && r[0][1] == Value::small(32)) {
        const bool constant = r[0][0].is_small() && r[0][0].small_val() >= 0;
        const Value f = higher(constant ? floors.floor_of(u64(r[0][0].small_val())) : Value(), alg::near_value(r), floors);
        if (!f.nil()) return alg::add(f, Value::name(NameKind::LOOP, kFreshAtoms + (fresh++ & 0xffff)));
        if (constant) return r;
    }
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : r.args()) {
        const Value n = words_at_floors(a, floors, fresh);
        changed |= n != a;
        args.push_back(n);
    }
    if (!changed) return r;
    if (r.is_list()) return mk_list(args.span());
    switch (r.op()) {
        case Op::ADD:
        case Op::MUL:
        case Op::MASK_SHL:
        case Op::MIN:
        case Op::MAX: return alg::apply(r.op(), args.span());
        default: return mk_like_checked(r, args.span());
    }
}

// (r12) the variables the lines of t (a loop's body, the branches and loops in
// it with it) set to what they read from memory, or made of such a variable:
// the pointers its fields hold, `p = mem[s + 64]`
void loaded_names(Value t, SmallVec<Value, 8>& out) {
    if (!t.is_list()) return;
    check_stack();
    for (Value l : t.args()) {
        if (l.is(Op::SETVAR, 2)) {
            bool loaded = l[1].has_flags(F_MEM);
            if (const EffectSummary& s = summary(l[1]); !loaded && !s.var_reads.nil())
                for (Value n : s.var_reads.args()) loaded = loaded || std::find(out.begin(), out.end(), n) != out.end();
            if (loaded && std::find(out.begin(), out.end(), l[0]) == out.end()) out.push_back(l[0]);
        } else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            loaded_names(l[1], out);
            loaded_names(l[2], out);
        } else if (l.is(Op::WHILE, 4)) {
            loaded_names(l[1], out);
        }
    }
}

// (r12) r (a range a loop's body writes) with each small word of what the
// contract is given that the loop changes (changed: by its summary) as an atom
// of its own, and each word of memory with a least value (alg::near_value) as
// that and an atom: at another iteration it is another word - the length of the
// element decoded there, what the call made there returned -, below 2^64 in a
// range there too (checked_words.cpp: every position it is in is past its
// check). By the variables it reads read as atoms it would be a word no check
// bounds.
template <class F>
Value small_words_apart(Value r, F&& changed, u32& fresh, Memo<Value, Value>& memo) {
    if (!(r.is_expr() || r.is_list()) || !r.has_flags(F_CALLDATA | F_STATE | F_VAR)) return r;
    if (const Value* m = memo.find(r)) return *m;
    check_stack();
    Value x = r;
    // (a word of memory at a place the loop moves, `mem[_14 + 32 * s + 32]`,
    // an array's element: at least what it is wherever the trace reads it)
    const Value near = r.is(Op::MEM, 1) ? alg::near_value(r) : Value();
    if ((r.is_expr() && alg::small_word(r)) || !near.nil()) {
        if (changed(summary(r))) {
            x = Value::name(NameKind::LOOP, kFreshAtoms + (fresh++ & 0xffff));
            if (!near.nil()) x = alg::add(near, x);
        }
    } else {
        SmallVec<Value, 8> args;
        for (Value a : r.args()) args.push_back(small_words_apart(a, changed, fresh, memo));
        if (!std::equal(args.begin(), args.end(), r.args().begin()))
            x = r.is_list()               ? mk_list(args.span())
                : alg::is_pure(r.op()) ? alg::apply(r.op(), args.span())
                                          : mk_like_checked(r, args.span());
    }
    memo.put(r, x);
    return x;
}

// (forget_loop: the most bytes a range of a bounded length is taken as)
constexpr u64 kMaxBoundedLen = 1u << 16;

// v is a copy of a call's return data (its bytes as they are)
bool returned_bytes(Value v) {
    if (v.is(Op::RETURNDATA_BYTES)) return true;
    if (v.is(Op::SIZED, 2)) return v[1].is(Op::RETURNDATA_BYTES);
    if (v.is(Op::DATA)) {
        for (Value a : v.args())
            if (!(a.is_int() || a.is_bytes() || returned_bytes(a))) return false;
        return true;
    }
    return false;
}

// what a loop changes (lot 6's summary: the names it sets, the memory any
// iteration may write), forgotten from what's known at its head (floors:
// those no iteration changes - floor_loop - with which what its writes
// touch is decided)
// (hypothesis, r8: the ranges that can't be placed - anywhere - left out,
// nothing cleared for them: what the loop surely leaves if its writes through
// places the summary can't read miss it - a hypothesis the forward walk of
// its body verifies, verified_head)
// (pointers: the words at constant places the trace uses as pointers)
void forget_loop(mem::MemState& st, Value while_line, u32& fresh, const alg::Facts& floors, bool rest_of_memory = false,
                 bool hypothesis = false, std::span<const u64> pointers = {}) {
    // (why.hpp: what goes now is lost to the loop)
    struct InLoop {
        bool was = std::exchange(mem::why_flags().loop, true);
        ~InLoop() { mem::why_flags().loop = was; }
    } in_loop;
    const loops::LoopSummary& ls = loops::summary(while_line);
    // (the paths that go on: an iteration that ends in the loop - a revert
    // - never gets back to its head nor past it; the names first, all of
    // them: a piece mentioning one isn't what it was)
    if (!ls.written.nil())
        for (Value n : ls.written.args()) st.forget_name(n);
    const EffectSummary& e = ls.cont_effects;
    const Value cw = ls.cont_writes;
    const bool cany = ls.cont_writes_any;
    if ((e.writes & S_VARS) && (e.writes_any & S_VARS)) st.forget_flags(F_VAR);
    if (e.writes & S_STORAGE) forget_storage(st, e);
    // (a call's results are numbered by its id: the loop's calls change
    // their own - a copy of an earlier call's return data stays, as forget
    // keeps it past a call: QuoterV2's swap's revert data past its loop of
    // tickBitmap calls; and (r12) what was written at a place an earlier
    // call's results say, past the ceil32(return_data.size) bytes it
    // returned - an array of the calldata's, copied there before the loop
    // that reads it -, and a word computed from them. But the word of a
    // pointer (pointers: the free pointer moved by a return data's size), at
    // least its floor past the loop: a name, not the sum of the lengths it is
    // made of - forgotten as it was)
    if (e.writes & (S_TRANSIENT | S_ACCOUNT | S_CALLRES)) {
        for (u64 a : pointers)
            st.forget_word(a, [](Value v) { return v.has_flags(F_STATE) && !returned_bytes(v); });
        st.forget_if([&](Value x) { return !x.nil() && x.has_flags(F_STATE) && changes(e, summary(x)); });
    }
    if (cany || ((e.writes & S_MEM) && cw.nil())) {
        if (!hypothesis) {
            st.clear();
            return;
        }
    }
    if (cw.nil()) return;
    // (a range that reads what the loop changes but its variables - memory,
    // storage - isn't where the writes are: anywhere)
    EffectSummary others = e;
    others.writes &= ~S_VARS;
    others.writes_any &= ~S_VARS;
    others.var_writes = Value();
    // (lot 6's ranges, when none is made of the loop's variables, hold for
    // every iteration - a hull over them made of the values before the
    // loop: what a range reads is changed only where they meet it)
    bool over_all = !cany;
    for (Value r : cw.args()) {
        const EffectSummary& rs = summary(r);
        if (!(rs.reads & S_VARS)) continue;
        if (rs.reads_any & S_VARS) over_all = false;
        if (!rs.var_reads.nil() && !ls.written.nil())
            for (Value n : rs.var_reads.args())
                for (Value w : ls.written.args())
                    if (n == w) over_all = false;
    }
    if (over_all) {
        others.mem_writes = cw;
        others.writes_any &= ~S_MEM;
    }
    // (a range that reads a word the loop moves - the free memory pointer,
    // where the loop allocates - but which has a floor at every point of the
    // body, floor_loop_inside's: the word read as its floor plus some d >= 0,
    // an atom of its own, as the loop's variables are below - where SOME
    // iteration writes, not anywhere)
    // (r12: a small word the loop's calls change - what they return - is an
    // atom too)
    SmallVec<Value, 8> ranges(cw.args());
    Memo<Value, Value> returned, given;
    for (Value& r : ranges)
        if (changes(others, summary(r), &floors)) {
            const auto remade = [&](const EffectSummary& s) { return (s.reads & S_CALLRES) && changes(others, s, &floors); };
            r = small_words_apart(r, remade, fresh, returned);
            if (!changes(others, summary(r), &floors)) continue;
            Value r2 = words_at_floors(r, floors, fresh);
            // (a length that reads what the loop changes but has a bound -
            // a call's return data copied in it, min(96, return_data.size)
            // bytes - where the start doesn't: at most that many bytes from
            // the start, whatever the iteration)
            if (r2.is(Op::RANGE, 2) && changes(others, summary(r2), &floors) &&
                !changes(others, summary(r2[0]), &floors)) {
                const alg::Range lr = alg::memory_range(r2[1], &floors);
                if (lr.lo.sign() >= 0 && lr.hi <= EvmInt(i64(kMaxBoundedLen)))
                    r2 = mem::make_range(r2[0], Value::small(i64(lr.hi.to_u64().value_or(kMaxBoundedLen))));
            }
            if (r2 == r || changes(others, summary(r2), &floors)) {
                // (rest_of_memory, r6 49: a range whose length the loop may
                // change - a string's length word, the bound of a copy loop
                // that writes memory - where its start reads nothing it
                // changes: the loop writes from that start on, the rest of
                // memory - what lies before it stays as it was)
                if (!rest_of_memory || !r2.is(Op::RANGE, 2) || changes(others, summary(r2[0]), &floors)) {
                    if (hypothesis) {
                        r = Value();
                        continue;
                    }
                    st.clear();
                    return;
                }
                r2 = mem::make_range(r2[0], alg::mul(Value::small(i64(1) << 62), Value::small(4)));
            }
            r = r2;
        }
    // (r12, hypothesis: nor is a place the body reads from memory, a variable's
    // that no floor bounds, one the summary knows: the walk of the body reads
    // it where the field is - verified_head, known_)
    if (hypothesis && !ls.written.nil()) {
        SmallVec<Value, 8> loaded;
        loaded_names(while_line[1], loaded);
        for (Value& r : ranges) {
            if (r.nil() || loaded.empty()) continue;
            const EffectSummary& s = summary(r);
            if (s.var_reads.nil()) continue;
            for (Value n : s.var_reads.args())
                if (std::find(loaded.begin(), loaded.end(), n) != loaded.end() && floors.floor_of(n).nil()) {
                    r = Value();
                    break;
                }
        }
    }
    for (Value r : ranges)
        if (!r.nil()) st.write(r, Value());
    // A range made of the loop's variables is where SOME iteration writes:
    // written again with them as atoms of their own (never in a trace), so
    // that what the body asks of the current values - a read below where the
    // previous iteration wrote - isn't taken as never written (fresh zeroes).
    // (A variable with a floor at the head - one that never goes down - is
    // at least that in every iteration: its floor plus the atom.)
    if (ls.written.nil()) return;
    SmallVec<Value, 8> from, to;
    for (Value n : ls.written.args()) {
        from.push_back(n);
        const Value atom = Value::name(NameKind::LOOP, kFreshAtoms + (fresh++ & 0xffff));
        // (by a variable of the loop's own turns: at another it is another)
        Value least = alg::near_value(n);
        if (!least.nil() && std::ranges::any_of(ls.written.args(), [&](Value w) { return reads_name(least, w); }))
            least = alg::least_value(n);
        const Value f = higher(floors.floor_of(n), least, floors);
        to.push_back(f.nil() ? atom : alg::add(f, atom));
    }
    const auto reads_written = [&](const EffectSummary& s) {
        if (s.var_reads.nil()) return false;
        for (Value n : s.var_reads.args())
            for (Value w : ls.written.args())
                if (n == w) return true;
        return false;
    };
    for (Value r : ranges)
        if (!r.nil())
            if (const Value r2 = substitute(small_words_apart(r, reads_written, fresh, given), from, to); r2 != r) st.write(r2, Value());
}

// ---- a loop's last write: the word its last iteration wrote, after it -----------------------
//
// A loop left by its condition alone (no break), its counter's trip count
// proven, that writes a word at a place made of the counter in each of its
// iterations - a line of the path that goes on to the CONTINUE (the body,
// and the branch that continues of each IF that ends a list of it whose
// other branch only ends: a check), no CONTINUE of the loop before it, no
// write of memory after it on that path - leaves in the word at the place
// of its last iteration (the counter's last value less its step) what that
// iteration wrote there. Where the path's conditions say the body runs
// (trips > 0: getAmountsIn's `amounts[i - 1] = ...` for i from n - 1 down
// to 1, n >= 2 checked before it), that word is a piece after the loop: the
// value written where it reads nothing the loop changes, else a name set
// right before the write - placed there once the trace is walked, only
// where a read past the loop took it (Forward::place_lasts). The router's
// amounts[0] read past the loop, the transfer's amount, is that name, not
// raw memory.

// v (a line, a list) has a CONTINUE of the loop id
bool continues_loop(Value v, Value id) {
    if (v.is_list()) {
        for (Value x : v.args())
            if (continues_loop(x, id)) return true;
        return false;
    }
    if (!v.is_expr()) return false;
    if (v.is(Op::CONTINUE) && v.size() > 0 && v[0] == id) return true;
    check_stack();
    for (Value a : v.args())
        if (a.is_list() && continues_loop(a, id)) return true;
    return false;
}

// s sets the name n (or any variable)
bool sets_name(const EffectSummary& s, Value n) {
    if (!(s.writes & S_VARS)) return false;
    if ((s.writes_any & S_VARS) || s.var_writes.nil()) return true;
    for (Value w : s.var_writes.args())
        if (w == n) return true;
    return false;
}

// x (a line of the loop id's body) is an IF one branch of which only ends
// (no CONTINUE of the loop in it, every path of it ends): the other one,
// the branch that goes on; NIL otherwise
Value going_on(Value x, Value id) {
    if (!(x.is(Op::IF, 3) || x.is(Op::MERGED_IF, 3))) return Value();
    const bool dt = ends(x[1]) && !continues_loop(x[1], id), de = ends(x[2]) && !continues_loop(x[2], id);
    if (dt == de) return Value();
    return dt ? x[2] : x[1];
}

// v (a SETMEM's value) is a copy: a read of memory, calldata, code, return
// data as it is, or a whole word of the storage, at a place made of the
// counter var or of another variable the loop steps (stepped: a LIST, or
// NIL - a slot moving by one as the counter by 32: `mem[idx] = stor[s]`) -
// a loop of such writes is lot 6's (loop_to_setmem: one write of what it
// copies, the storage's words a STORAGE_RANGE), not named
bool copied(Value v, Value var, Value stepped) {
    if (v.is(Op::SIZED, 2)) v = v[1];
    switch (v.is_expr() ? v.op() : Op::INVALID) {
        case Op::MEM:
        case Op::CALLDATALOAD:
        case Op::CALLDATA_BYTES:
        case Op::CODE_BYTES:
        case Op::RETURNDATA_BYTES:
        case Op::EXTCODE_BYTES:
        case Op::DATA: break;
        case Op::STORAGE:
            if (v.size() == 3 && v[0] == Value::small(256) && v[1] == Value::small(0)) break;
            return false;
        default: return false;
    }
    const EffectSummary& s = summary(v);
    if (!(s.reads & S_VARS)) return false;
    if ((s.reads_any & S_VARS) || s.var_reads.nil()) return true;
    for (Value n : s.var_reads.args()) {
        if (n == var) return true;
        if (stepped.is_list())
            for (Value m : stepped.args())
                if (n == m) return true;
    }
    return false;
}

// some line of list from `from` on writes memory on a path that goes on
// (the branch that goes on of a check alone)
bool writes_mem_on(Value list, u32 from, Value id) {
    for (u32 k = from; k < list.size(); ++k) {
        const Value x = list[k];
        if (const Value g = going_on(x, id); !g.nil()) {
            if (writes_mem_on(g, 0, id)) return true;
            continue;
        }
        if (summary(x).writes & S_MEM) return true;
    }
    return false;
}

// The line (a SETMEM of a word at a place made of the counter) of the
// loop's path that goes on whose write its last iteration leaves (above):
// the list it is in and its index; nullopt when none
struct LastLine {
    Value list;
    u32 at = 0;
};
std::optional<LastLine> last_write_line(Value loop) {
    if (run_flags().msize || !loop.is(Op::WHILE, 4) || !loop[1].is_list()) return std::nullopt;
    const loops::LoopSummary& ls = loops::summary(loop);
    if (ls.breaks || ls.continues_outer || !ls.ind || ls.ind->trips.nil() || ls.ind->last.nil()) return std::nullopt;
    // (the counter set by the setvars and the CONTINUEs alone)
    const Value var = ls.ind->var;
    bool stepped = false;
    if (ls.stepped.is_list())
        for (Value n : ls.stepped.args()) stepped = stepped || n == var;
    if (!stepped) return std::nullopt;
    Value list = loop[1];
    for (u32 depth = 0; depth < 256 && list.is_list(); ++depth) {
        const u32 n = list.size();
        Value next;
        for (u32 j = 0; j < n; ++j) {
            const Value x = list[j];
            if (j + 1 == n) {
                // (a check ending the list: on in the branch that goes on)
                next = going_on(x, ls.id);
                if (!next.nil()) break;
            }
            if (continues_loop(x, ls.id)) return std::nullopt;
            if (!x.is(Op::SETMEM, 2) || !x[0].is(Op::RANGE, 2) || x[0][1] != Value::small(32)) continue;
            // (a copy: one line of lot 6's - a write past the loop - none
            // of the loop's writes named; nothing past it either)
            if (copied(x[1], var, ls.stepped)) return std::nullopt;
            // (a place made of the counter)
            const EffectSummary& rs = summary(x[0]);
            if (!(rs.reads & S_VARS) || (rs.reads_any & S_VARS) || rs.var_reads.nil()) continue;
            bool counter = false;
            for (Value v : rs.var_reads.args()) counter = counter || v == var;
            if (!counter) continue;
            // (no write of memory past it on the path that goes on)
            if (writes_mem_on(list, j + 1, ls.id)) return std::nullopt;
            return LastLine{list, j};
        }
        if (next.nil()) return std::nullopt;
        list = next;
    }
    return std::nullopt;
}

// list (a loop's path that goes on, as last_write_line follows it) with
// f(index) applied to the list holding the line w at index: f's list in
// its place; list itself when w isn't on the path
template <class F>
Value on_path(Value list, Value w, Value id, F&& f) {
    if (!list.is_list()) return list;
    check_stack();
    for (u32 k = 0; k < list.size(); ++k)
        if (list[k] == w) return f(list, k);
    if (list.size() == 0) return list;
    const Value x = list[list.size() - 1];
    const Value g = going_on(x, id);
    if (g.nil()) return list;
    const Value g2 = on_path(g, w, id, f);
    if (g2 == g) return list;
    SmallVec<Value, 4> args(x.args());
    args[x[1] == g ? 1 : 2] = g2;
    const Value x2 = mk_like(x, args.span());
    cx().pcs.inherit(x2, x);
    SmallVec<Value, 32> lines(list.args());
    lines[lines.size() - 1] = x2;
    return mk_trace(lines.span());
}

// ---- what the arms of a join agree on: a merge variable and a word of memory ----------------
//
// The VM ends each branch of an IF with the SETVARs of the variables it
// merges (the end of the arguments a call reads: `_272 = p + 4` in one
// branch, `_272 = q + 4` in the other). Where the branches also hold a word
// of memory at a constant address (the pointer, `mem[64] = p` / `mem[64] = q`),
// a variable they set to that word's value plus the same constant k is
// `mem[word] + k` after the join, whichever branch ran: the call's data
// `mem[mem[64] len _272 + 32 * n - mem[64] + 32]` is `mem[mem[64] len 32 * n +
// 68]`. Kept as a relation of the forward walk only (the variable stays what
// it is: nothing the text shows reads memory it didn't) and used where it
// takes memory reads out of an expression.

// The reads of memory in e (a count, capped).
u32 mem_reads(Value e, u32 cap = 64) {
    if (!e.has_flags(F_MEM) || !(e.is_expr() || e.is_list())) return 0;
    u32 n = e.is(Op::MEM) ? 1 : 0;
    for (Value a : e.args()) {
        if (n >= cap) break;
        n += mem_reads(a, cap);
    }
    return n;
}

// The reads in e of a few bytes at an address that is not a constant (a
// count): `mem[mem[64] len 4]`, a slice the pieces could not resolve.
u32 short_slices(Value e) {
    if (!e.has_flags(F_MEM) || !(e.is_expr() || e.is_list())) return 0;
    u32 n = 0;
    if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2) && e[0][1].is_small() && e[0][1].small_val() < 36 && !e[0][0].is_small()) ++n;
    for (Value a : e.args()) n += short_slices(a);
    return n;
}

// the first of the SETVARs that end a list (its size: none)
u32 setvar_tail(Value list) {
    u32 i = list.size();
    while (i > 0 && list[i - 1].is(Op::SETVAR, 2)) --i;
    return i;
}

// v mentions a name one of the SETVARs sets sets
bool reads_set(Value v, std::span<const Value> sets) {
    const EffectSummary& s = summary(v);
    if (!(s.reads & S_VARS)) return false;
    if ((s.reads_any & S_VARS) || s.var_reads.nil()) return true;
    for (Value x : sets)
        for (Value n : s.var_reads.args())
            if (n == x[0]) return true;
    return false;
}

// The SETVARs that end the path through `list` that goes on, as they run:
// those list ends with and, where the line before them is an IF one of
// whose branches ends (a check), those that end its other branch, before
// them - nothing runs between the two (the names of a join are set at the
// end of its arm, past the checks the code's own variables are set behind)
// (writes, r12: and before the writes of memory at the end - `_12 = x`, then
// `mem[256] = x` -, those whose value reads none; wrote: one comes after list)
void end_sets(Value list, SmallVec<Value, 16>& out, bool writes = false, bool wrote = false) {
    if (!list.is_list()) return;
    check_stack();
    u32 k = setvar_tail(list), last = 0;  // (last: past the last write)
    if (writes) {
        while (k > 0 && (list[k - 1].is(Op::SETVAR, 2) || list[k - 1].is(Op::SETMEM, 2))) --k;
        for (u32 i = k; i < list.size(); ++i)
            if (list[i].is(Op::SETMEM, 2)) last = i + 1;
    }
    if (k > 0) {
        const Value l = list[k - 1];
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3))
            if (const bool te = ends(l[1]); te != ends(l[2])) end_sets(te ? l[2] : l[1], out, writes, wrote || last);
    }
    for (u32 i = k; i < list.size(); ++i)
        if (list[i].is(Op::SETVAR, 2) && !((wrote || i < last) && list[i][1].has_flags(F_MEM | F_MSIZE))) out.push_back(list[i]);
}

// (the forward walk carries the floors of the words at constant addresses -
// simplify/floor.hpp - in `fl`, a Facts of floors only, and gives them to
// the MemState of each point: its decisions about positions read them)
class Forward {
public:
    // (snapshots: the names they may make, the words the trace reads)
    Forward(FreshNames& fresh, std::vector<u64> read_words) : fresh_names_(fresh), read_words_(std::move(read_words)) {
        std::sort(read_words_.begin(), read_words_.end());
        read_words_.erase(std::unique(read_words_.begin(), read_words_.end()), read_words_.end());
    }
    // (off: the walk of the entry lines, whose lines aren't the trace's)
    bool snapshots = true;
    // (r6 40, copies_from_sources: the lines kept as they are - no read
    // resolved, no write narrowed -, what each writes known as before; a
    // write of the bytes a range of memory holds there written as the copy
    // of that range: from_source)
    bool sources = false;
    // (r12, held_reads: the reads of memory that a variable of the trace
    // still holds written as that variable, as well as sources; in a line
    // the trace has more than once - repeated_lines - only where each of its
    // places makes the same line of it: shared, what a first walk, gather,
    // found at them - NIL where two differ)
    bool held = false;
    const MemoSet<Value>* repeated = nullptr;
    std::unordered_map<u64, Value>* shared = nullptr;
    bool gather = false;
    // (r12, held: the words of buffers that two lines or more read, each to get
    // a name before the first that does where no variable holds it - named_raw;
    // the names made)
    const MemoSet<Value>* raw_words = nullptr;
    std::vector<Value> raw_names;
    // (likewise the parts of such words, a byte a decoder tests, that lines in both
    // arms of an if read: a name before its test)
    const MemoSet<Value>* raw_parts = nullptr;
    // (r12, given_offsets: the lines kept so too, but for the variables set to
    // a word of memory that is the calldata's)
    bool offsets = false;
    // (r12, held: the words at constant places a line sets a variable to - what
    // another variable is where two paths met is asked of them too: join_rels)
    std::span<const u64> set_words;

    Value walk(Value trace, mem::MemState& st, alg::Facts& fl) {
        if (!trace.is_list()) return trace;
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        const std::vector<std::pair<Value, Value>> sums = sums_;  // (given_offsets: past the list, those before it)
        if (probe_depth_) probes_->steps += trace.size();
        for (u32 i = 0; i < trace.size(); ++i) {
            poll();
            // (the arm a check decided takes over here: arm_decision)
            if (pending_ && pending_->list == trace && pending_->at == i) take_arm(st, fl);
            Value l = trace[i];
            if (raw_words) name_raw(l, st, fl);
            Value r = offsets ? told_line(l, st, fl, trace, i) : line(held ? held_here(l, st) : l, st, fl, trace, i);
            if (mem::why_on() && !shadow_ && !probe_depth_) report_reads(r, st, fl);
            if (watch_ && !r.nil()) watch_head(l, st, fl);
            // (r8, the walk after the rounds: hash_fold)
            if ((fold_count_ || !fold_hashes_.empty()) && !shadow_ && !probe_depth_) r = hash_fold(r, st);
            if (r != l) changed = true;
            // (the snapshots the line made: right before it)
            if (!snaps_.empty()) {
                for (Value x : snaps_) out.push_back(x);
                snaps_.clear();
                changed = true;
            }
            // (the line of a loop's body whose last write it keeps: where
            // it is walked - last_write_line)
            if (trace == mark_list_ && i == mark_index_) mark_line_ = r;
            out.push_back(r);
        }
        // (the arm's values hold to the end of the list of its check; a
        // decision the walk didn't reach goes with the list of its join)
        if (!subst_end_.nil() && subst_end_ == trace) {
            subst_from_.clear();
            subst_to_.clear();
            subst_end_ = Value();
        }
        if (pending_ && pending_->join_list == trace) pending_.reset();
        sums_ = sums;
        return changed ? mk_trace(out.span()) : trace;
    }

    // (r12, held) the line l as this walk writes it here (held_line); one the
    // trace has more than once: as all its places have it
    Value held_here(Value l, const mem::MemState& st) {
        if (!repeated->contains(l)) return held_line(l, st);
        if (!shared || l.is(Op::WHILE)) return l;
        if (!gather) {
            const auto it = shared->find(l.raw());
            return it == shared->end() || it->second.nil() ? l : it->second;
        }
        if (!shadow_ && !probe_depth_) {
            const Value r = held_line(l, st);
            const auto [it, first] = shared->emplace(l.raw(), r);
            if (!first && it->second != r) it->second = Value();
        }
        return l;
    }
    // (r12) the words of buffers e reads - 32 bytes of memory at a place that
    // isn't a constant - where a value, a place or a length stands (pos: where e
    // does), not whole among the bytes the printer decodes (parts: the parts of
    // such words instead, fewer than 32 bytes)
    static void raw_words_of(Value e, Pos pos, SmallVec<Value, 8>& out, bool parts = false) {
        if (!e.is_expr() || !e.has_flags(F_MEM)) return;
        check_stack();
        for (u32 i = 0; i < e.size(); ++i)
            raw_words_of(e[i], e.is(Op::MEM) || e.is(Op::RANGE) ? Pos::Word : pos == Pos::Bytes && e.is(Op::SIZED) ? pos : operand_pos(e.op(), i, e.size()), out, parts);
        if (pos != Pos::Bytes && e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2) && !e[0][0].is_small() && e[0][1].is_small() &&
            (parts ? e[0][1].small_val() > 0 && e[0][1].small_val() < 32 : e[0][1].small_val() == 32) &&
            std::find(out.begin(), out.end(), e) == out.end())
            out.push_back(e);
    }
    // those of the line l itself: an IF's test, a loop's test and start values, not
    // the lines in them; not the word a variable is set to
    static void raw_words_of(Value l, SmallVec<Value, 8>& out, bool parts = false) {
        if (!l.is_expr() || !l.has_flags(F_MEM) || l.is(Op::LABEL) || l.is(Op::LOOP_PATH)) return;
        if (l.is(Op::IF) || l.is(Op::MERGED_IF)) {
            raw_words_of(l[0], Pos::Word, out, parts);
        } else if (l.is(Op::WHILE, 4)) {
            raw_words_of(l[0], Pos::Word, out, parts);
            (void)map_line_exprs(mk(Op::CONTINUE, l[2], l[3]), [&](Value e, Pos pos) {
                raw_words_of(e, pos, out, parts);
                return e;
            });
        } else if (l.is(Op::SETVAR, 2) && l[1].is(Op::MEM, 1)) {
            raw_words_of(l[1][0], Pos::Word, out, parts);
        } else {
            (void)map_line_exprs(l, [&](Value e, Pos pos) {
                raw_words_of(e, pos == Pos::Any ? Pos::Word : pos, out, parts);
                return e;
            });
        }
    }
    // the parts of words (raw_parts) the lines of a list read, at any depth
    const std::vector<Value>& parts_read(Value list) {
        if (const auto it = parts_read_.find(list.raw()); it != parts_read_.end()) return it->second;
        check_stack();
        std::vector<Value> out;
        const auto add = [&](Value w) {
            if (raw_parts->contains(w) && std::find(out.begin(), out.end(), w) == out.end()) out.push_back(w);
        };
        for (Value l : list.args()) {
            SmallVec<Value, 8> ws;
            raw_words_of(l, ws, true);
            for (Value w : ws) add(w);
            for (u32 i = 0; l.is_expr() && i < l.size(); ++i)
                if (arg_kind(l.op(), i) == Arg::Trace)
                    for (Value w : parts_read(l[i])) add(w);
        }
        return parts_read_[list.raw()] = std::move(out);
    }
    // (raw_words) a variable set right before the line l (snaps_) to each such
    // word it reads that no variable holds here. A line of more than one place
    // makes none: a name of one of them would make it two.
    void name_raw(Value l, mem::MemState& st, alg::Facts& fl) {
        if (shadow_ || probe_depth_ || repeated->contains(l)) return;
        SmallVec<Value, 8> ws, named;
        raw_words_of(l, ws);
        for (Value w : ws)
            if (raw_words->contains(w)) named.push_back(w);
        // (the byte both arms of an if test: before its own test, where no line in
        // it sets what the byte's place is made of)
        if (raw_parts && l.is(Op::IF, 3) && l[1].is_trace() && l[2].is_trace())
            for (Value w : std::vector<Value>(parts_read(l[1]))) {
                const std::vector<Value>& other = parts_read(l[2]);
                if (std::find(other.begin(), other.end(), w) == other.end()) continue;
                const EffectSummary &s = summary(l), &ws2 = summary(w);
                bool set = (ws2.reads_any & S_VARS) != 0;
                if (!ws2.var_reads.nil())
                    for (Value x : ws2.var_reads.args()) set = set || sets_name(s, x);
                if (!set) named.push_back(w);
            }
        for (Value w : named) {
            // (a loop's own variables: nothing before it sets them)
            if (l.is(Op::WHILE, 4) && l[3].is_list()) {
                bool own = false;
                for (Value x : l[3].args()) own = own || (x.is(Op::SETVAR, 2) && reads_name(w, x[0]));
                if (own) continue;
            }
            // (its place with the names set for this line, as the line reads it)
            const Value at = mk(Op::MEM, st.held_reads(w[0], false));
            if (!st.name_of(at).nil() || !st.name_of(w).nil()) continue;
            const Value n = fresh_names_.make();
            raw_names.push_back(n);
            const Value sv = mk(Op::SETVAR, n, at);
            snaps_.push_back(sv);
            cx().pcs.inherit(sv, l);
            fl = floor_transfer(fl, sv);
            st.alias(n, at);
        }
    }
    // (r12, held) the line l with the words of memory it reads that a
    // variable holds here, and the parts of one, as the variable; an IF's
    // branches, a loop's lines where they are walked
    static Value held_line(Value l, const mem::MemState& st) {
        if (!l.is_expr() || !l.has_flags(F_MEM) || l.is(Op::LABEL) || l.is(Op::LOOP_PATH)) return with_arrays(l);
        Value r = l;
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            const Value c = st.held_reads(l[0], true);
            if (c != l[0]) r = mk_like(l, std::span<const Value>({c, l[1], l[2]}));
        } else if (l.is(Op::WHILE, 4)) {
            const Value sv = map_line_exprs(mk(Op::CONTINUE, l[2], l[3]), [&](Value e, Pos pos) { return st.held_reads(e, pos == Pos::Word); });
            if (sv[1] != l[3]) r = mk(Op::WHILE, l[0], l[1], l[2], sv[1]);
        } else if (l.is(Op::SETVAR, 2) && l[1].is(Op::MEM, 1)) {
            // (the name of what it reads is itself - or another variable's that holds
            // the word already, a copy of it: copies_out)
            const Value at = st.held_reads(l[1][0], false), w = at == l[1][0] ? l[1] : mk(Op::MEM, at);
            Value n = st.name_of(w);
            if (n.nil()) n = st.name_of(l[1]);
            if (!n.nil() && n != l[0])
                r = mk(Op::SETVAR, l[0], n);
            else if (w != l[1])
                r = mk(Op::SETVAR, l[0], w);
        } else {
            r = map_line_exprs(l, [&](Value e, Pos pos) { return st.held_reads(e, pos == Pos::Word); });
        }
        if (r != l) {
            // (the normal form again: `Bytes(28, 0), Bytes(4, uint32(_25))` is
            // uint32(_25))
            if (const Value q = simplify_line(r); !q.nil()) r = q;
            cx().pcs.inherit(r, l);
        }
        return with_arrays(r);
    }
    // (r12) l with the arrays its bytes are - a call's, a log's, what is stored in
    // a range of slots - where their length is a variable now (this walk's name, the
    // naming's before it), as postprocess_exps reads one whose length was a
    // variable then
    static Value with_arrays(Value l) {
        if (!l.is_expr() || l.is(Op::IF) || l.is(Op::MERGED_IF) || l.is(Op::WHILE) || l.is(Op::LABEL) || l.is(Op::LOOP_PATH)) return l;
        const bool range = l.is(Op::STORE_RANGE, 3);
        const Value r = map_line_exprs(
            l, [&](Value e, Pos pos) { return (pos == Pos::Bytes || (range && pos == Pos::Any)) && e.is(Op::DATA) ? abi_arrays(e) : e; });
        if (r != l) cx().pcs.inherit(r, l);
        return r;
    }

    // (why.hpp) what a hypothesis' walk of a loop's body is to find again at
    // each way back: a range's bytes, or a word's or a variable's floor (value),
    // with the first line past which it isn't there, what is known then
    struct Watched {
        Value what, value;
        bool floor = false;
        Value line = Value(), now = Value();
    };
    std::vector<Watched>* watch_ = nullptr;
    void watch_head(Value l, const mem::MemState& st, const alg::Facts& fl) {
        for (Watched& w : *watch_) {
            if (!w.line.nil()) continue;
            Value now;
            if (w.floor) {
                now = fl.floor_of(w.what);
                if (!now.nil() && (now == w.value || alg::le(w.value, now, alg::Top::Memory, &fl) == Tri::True)) continue;
            } else {
                const std::optional<Value> got = st.read(w.what, nullptr, &fl);
                now = got ? *got : Value();
                if (now == w.value) continue;
            }
            w.line = l;
            w.now = now;
        }
    }
    // (why.hpp) the reads of memory the line (walked) still has, each with
    // what took from the state what it knew of those bytes; an IF's, a
    // loop's lines are reported where they are walked
    static void report_reads(Value l, const mem::MemState& st, const alg::Facts& fl) {
        if (!l.is_expr()) return;
        const char* kind = "E";
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: l = l[0]; break;
            case Op::WHILE:
            case Op::LABEL:
            case Op::LOOP_PATH: return;
            case Op::SETMEM: kind = "W"; break;
            case Op::SETVAR: kind = "N"; break;
            default: break;
        }
        const EffectSummary& s = summary(l);
        if (!(s.reads & S_MEM) || s.mem_reads.nil()) return;
        for (Value r : s.mem_reads.args()) {
            bool whole = false;
            const mem::Lost* lost = st.lost().last(r, &fl, whole);
            mem::why_read(kind, lost, whole, r);
        }
    }

    // The trace t (walked) with the names of the loops' last writes that a
    // read past a loop took (last_piece) set right before the write, in
    // the loop's body: `_v = x` then `mem[p] = _v` where `mem[p] = x` was
    Value place_lasts(Value t) {
        if (lasts_.empty()) return t;
        std::vector<u32> ids;
        {
            MemoSet<Value> seen;
            tmp_ids(t, ids, seen);
            std::sort(ids.begin(), ids.end());
        }
        std::unordered_map<u64, const LastWrite*> used;
        std::vector<u32>& kept = run_flags().kept_tmps;
        for (const LastWrite& x : lasts_)
            if (std::binary_search(ids.begin(), ids.end(), x.name.name_id())) {
                used.emplace(x.loop.raw(), &x);
                kept.insert(std::lower_bound(kept.begin(), kept.end(), x.name.name_id()), x.name.name_id());
            }
        if (used.empty()) return t;
        Memo<Value, Value> memo;
        return with_lasts(t, used, memo);
    }

private:
    std::unordered_map<u64, std::vector<Value>> parts_read_;  // (a list: parts_read's)
    FreshNames& fresh_names_;
    std::vector<u64> read_words_;  // (sorted)
    std::vector<Value> snaps_;     // the SETVARs to put before the line walked
    // (last_write_line: the list of the loop's body being walked, the line
    // of it to note, where it went in the walked list)
    Value mark_list_;
    u32 mark_index_ = 0;
    Value mark_line_;
    // the loops (walked) whose last write a name made here holds: the line
    // (walked) of their path that goes on, the name, the value the line
    // writes (place_lasts)
    struct LastWrite {
        Value loop, line, name, value;
    };
    std::vector<LastWrite> lasts_;
    // The word the last iteration of the loop l (walked: r) writes, a piece
    // of st after it - w, the line of r's path that goes on that writes it
    // (last_write_line) - where the path's conditions say the body runs
    // (fl: the floors)
    void last_piece(Value r, Value w, mem::MemState& st, const alg::Facts& fl) {
        if (!w.is(Op::SETMEM, 2) || !w[0].is(Op::RANGE, 2) || w[0][1] != Value::small(32)) return;
        const loops::LoopSummary& ls = loops::summary(r);
        if (ls.breaks || ls.continues_outer || !ls.ind || ls.ind->trips.nil() || ls.ind->last.nil()) return;
        // (w where the walked loop's path that goes on has it)
        bool found = false;
        (void)on_path(r[1], w, ls.id, [&](Value list, u32) {
            found = true;
            return list;
        });
        if (!found) return;
        const loops::Induction& ind = *ls.ind;
        const alg::Facts runs = with_conds(&fl);
        if (alg::lt(Value::small(0), ind.trips, alg::Top::Word, &runs) != Tri::True) return;
        // (the place of the last iteration: made of what the loop leaves)
        const Value from[1] = {ind.var}, to[1] = {alg::sub(ind.last, ind.step)};
        const Value range = simplify_exp(substitute(w[0], from, to));
        if (!range.is(Op::RANGE, 2) || range.has_flags(F_MEM | F_MSIZE) || changes(ls.cont_effects, summary(range)))
            return;
        Value value = w[1];
        if (value.has_flags(F_MSIZE)) return;
        if (changes(ls.cont_effects, summary(value))) {
            // (a name set right before the write: the one the line before
            // sets, which nothing past it on the path sets again - a walk
            // before placed it -, else one made here)
            bool own = false;
            if (value.is_name(NameKind::TMP))
                (void)on_path(r[1], w, ls.id, [&](Value list, u32 k) {
                    own = k > 0 && list[k - 1].is(Op::SETVAR, 2) && list[k - 1][0] == value;
                    for (u32 j = k + 1; own && j < list.size(); ++j) own = !sets_name(summary(list[j]), value);
                    return list;
                });
            if (!own) {
                Value name;
                for (const LastWrite& x : lasts_)
                    if (x.loop == r && x.line == w) name = x.name;
                if (name.nil()) {
                    name = fresh_names_.make();
                    lasts_.push_back(LastWrite{r, w, name, value});
                }
                value = name;
            }
        }
        // (r12: one of the writes the loop made - what is known past them all
        // holds beside it, also where the floors don't tell its place from
        // theirs: the array of an index of the loop, the last struct it filled
        // at its end but for a loop of no iteration)
        const std::vector<mem::MemState::Piece> pieces(st.pieces().begin(), st.pieces().end()),
            facts(st.placed().begin(), st.placed().end());
        // (r12: placed with what the path says too - the body runs: at `p + 32 *
        // (n - 1)`, n not 0, it is no word before p, an array's length - c00035)
        const alg::Facts* const floors = st.facts();
        st.set_facts(&runs);
        st.write(range, value);
        st.set_facts(floors);
        for (const auto& q : facts) st.place(q.range, q.value, q.below, q.stride);
        for (const auto& p : pieces)
            if (st.placed().size() < kMaxBeside && !st.holds(p.range, p.value)) st.place(p.range, p.value);
    }
    static constexpr usize kMaxBeside = 40;  // (so many facts beside the pieces: no more pieces among them)
    // t with the loops of used (their nodes, walked) given the SETVAR of
    // their last write's name (place_lasts)
    Value with_lasts(Value t, const std::unordered_map<u64, const LastWrite*>& used, Memo<Value, Value>& memo) {
        const bool list = t.is_trace();
        if (!list && !(t.is(Op::IF) || t.is(Op::MERGED_IF) || t.is(Op::WHILE) || t.is(Op::LOOP_PATH))) return t;
        if (const Value* r = memo.find(t)) return *r;
        check_stack();
        SmallVec<Value, 32> args;
        bool changed = false;
        for (Value a : t.args()) {
            const Value n = a.is_trace() || (!list && a.is_list()) || a.is_expr() ? with_lasts(a, used, memo) : a;
            changed |= n != a;
            args.push_back(n);
        }
        Value r = t;
        if (changed) {
            r = list ? mk_trace(args.span()) : mk_like(t, args.span());
            cx().pcs.inherit(r, t);
        }
        if (t.is(Op::WHILE, 4)) {
            const auto it = used.find(t.raw());
            if (it != used.end()) {
                const LastWrite& x = *it->second;
                const Value nb = on_path(r[1], x.line, r[2], [&](Value lst, u32 k) {
                    SmallVec<Value, 32> lines;
                    for (u32 j = 0; j < lst.size(); ++j) {
                        if (j == k) {
                            const Value sv = mk(Op::SETVAR, x.name, x.value);
                            const Value sm = mk(Op::SETMEM, x.line[0], x.name);
                            cx().pcs.inherit(sv, x.line);
                            cx().pcs.inherit(sm, x.line);
                            lines.push_back(sv);
                            lines.push_back(sm);
                        } else {
                            lines.push_back(lst[j]);
                        }
                    }
                    return mk_trace(lines.span());
                });
                if (nb != r[1]) {
                    const Value nr = mk(Op::WHILE, r[0], nb, r[2], r[3]);
                    cx().pcs.inherit(nr, t);
                    r = nr;
                }
            }
        }
        memo.put(t, r);
        return r;
    }

    // e with x written as k wherever it is
    static Value replaced(Value e, Value x, Value k, Memo<Value, Value>& memo) {
        if (e == x) return k;
        if (!(e.is_expr() || e.is_list())) return e;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = replaced(a, x, k, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = changed ? simplify_exp(mk_like_checked(e, args.span())) : e;
        memo.put(e, r);
        return r;
    }
    // st where cond holds that pins a word to a constant - `96 == return_data.size`,
    // past QuoterV2's check of the revert data's length - with the pieces
    // made of that word written again with the constant: the data copied,
    // `return_data.size` bytes at 832, is 96 bytes there
    static mem::MemState pinned(const mem::MemState& st, Value cond) {
        if (!cond.is(Op::EQ, 2) || cond[0].is_int() == cond[1].is_int()) return st;
        const Value k = cond[0].is_int() ? cond[0] : cond[1], x = cond[0].is_int() ? cond[1] : cond[0];
        if (x.has_flags(F_MEM | F_MSIZE)) return st;
        Memo<Value, Value> memo;
        SmallVec<mem::MemState::Piece, 16> ps;
        for (const auto& p : st.pieces()) {
            const Value r = replaced(p.range, x, k, memo), v = replaced(p.value, x, k, memo);
            if (r != p.range || v != p.value) ps.push_back({r, v});
        }
        if (ps.empty()) return st;
        mem::MemState s2(st);
        for (const auto& p : ps) s2.write(p.range, p.value);
        return s2;
    }

    // ---- a join's arm decided by a check past it ----
    //
    // Where both arms of an IF go on, their merge variables set to
    // constants that differ (`if not return_data.size: _14 = 96 else: ...
    // _14 = 800`, the swap's revert data copied at 800 or the empty bytes at
    // 96), what the walk knows past the join is what the arms agree on - the
    // words the data was copied to are lost. A check further on the path
    // that goes on (an IF one of whose branches ends, a REQUIRE) that reads
    // a merge variable may send every path of one arm where they all end:
    // QuoterV2's `if 96 == mem[_14]` (its other branch reverts), 0 at 96 in
    // the first arm, the data's length at 800 in the other. The lines from
    // the join to such a check are walked once more for each arm
    // (`shadows`: the merge variables as the arm's values, nothing made,
    // nothing kept but the arm's state); where the check surely sends one
    // arm where it ends and not the other, past it only the other gets: from
    // there on to the end of the check's list, the walk goes on with what it
    // knew there, the other arm's data it doesn't know - the bytes the arm
    // copied, constants (take_arm) - and the arm's values for the merge
    // variables - the quote read from the data copied (`return
    // ext_call.return_data[0], ...`). The lines from the join to the check
    // stay as both arms run them.
    struct Pending {
        Value join_list;  // the list of the join: a decision its walk didn't reach goes with it
        Value list;       // the arm takes over before line `at` of list
        u32 at = 0;
        Value end_list;  // its values hold to the end of the walk of this list
        mem::MemState st;
        alg::Facts fl;
        Value go;  // the condition that lets the arm past the check (holding or not)
        bool holds = true;
        SmallVec<Value, 4> from, to;
        bool data_only = false;  // (r6 46: the copied data only, not the arm's values nor its floors)
        bool pointers_only = false;  // (r12: the words of pointers that are constants only)
    };
    std::optional<Pending> pending_;
    SmallVec<Value, 4> subst_from_, subst_to_;  // (an arm's values for the merge variables, past its check)
    Value subst_end_;
    bool shadow_ = false;  // (a shadow walk: no decision made in it)
    // (r11) the state the innermost arm being walked began with (none: no
    // arm, or a loop's body since) - the SETMEM's copy
    const mem::MemState* arm_entry_ = nullptr;
    // (r11) the pieces at constant places that two paths each wrote before
    // they met (a range and its bytes, as one key)
    std::unordered_set<u64> joined_;
    static u64 join_key(Value range, Value bytes) noexcept {
        return (range.raw() * 0x9e3779b97f4a7c15ull) ^ (bytes.raw() + 0x7f4a7c159e3779b9ull + (range.raw() << 6));
    }
    static constexpr u32 kMaxArmLines = 48;

    // the arm's state (pending_) taken where the walk is (st, fl)
    // - what the walk knows here kept as it is (the arms' join, walked to
    // here: its reads, the free pointer's words, as they were), with the
    // arm's data it doesn't know (arm_data: the bytes the arm copied from a
    // call's return data, constants) written in, the arm's floors - its
    // places decided as the arm has them -, the condition that lets the
    // arm past the check; nothing (no values either) where the arm knows
    // no data the walk doesn't
    void take_arm(mem::MemState& st, alg::Facts& fl) {
        Pending p = std::move(*pending_);
        pending_.reset();
        SmallVec<mem::MemState::Piece, 16> add;
        for (const auto& q : p.st.pieces()) {
            if (!arm_data(q.value)) continue;
            // (r6 46: an arm that brings its data only - a length's
            // min-select decided - brings the bytes it copied from a
            // call's return data at a constant place: what its condition
            // made of the copy)
            if (p.data_only && !p.pointers_only && (!copied_data(q.value) || !q.range[0].is_int())) continue;
            // (r12: the walk has the bytes at the variable's place; the word
            // of the free pointer, a constant in the arm - the one that made
            // no buffer -, was lost where the two met)
            if (p.pointers_only) {
                const auto w = mem::as_word(q.value);
                if (!w || !w->is_int() || !q.range[0].is_small() || q.range[1] != Value::small(32) || !pointer_place(q.range))
                    continue;
            }
            const std::optional<Value> known = st.read(q.range);
            if (known && !known->has_flags(F_MEM)) continue;
            add.push_back(q);
        }
        if (add.empty()) return;
        // (its floors: its places decided as the arm has them - not an arm
        // that brings data only, whose places are the walk's)
        const bool whole = !p.data_only && !p.pointers_only;
        if (whole) {
            fl = p.fl;
            st.set_facts(&fl);
        }
        for (const auto& q : add) st.write(q.range, q.value);
        conds_ = with_cond(conds_, p.go, p.holds);
        if (whole) {
            subst_from_ = p.from;
            subst_to_ = p.to;
            subst_end_ = p.end_list;
        }
    }
    // a piece's value an arm brings past its check (take_arm): data - bytes
    // of a call's return data or of calldata, a constant, a word of
    // calldata at a constant place - not a word computed from the arm's
    // places (a pointer's sum: the walk's reads of it stay as they were)
    static bool arm_data(Value v) {
        if (v.is_int() || v.is_bytes() || v.is(Op::RETURNDATA_BYTES) || v.is(Op::CALLDATA_BYTES)) return true;
        if (v.is(Op::SIZED, 2))
            return v[1].is_int() || v[1].is(Op::RETURNDATA_BYTES) || v[1].is(Op::CALLDATA_BYTES) ||
                   (v[1].is(Op::CALLDATALOAD, 1) && v[1][0].is_int());
        if (v.is(Op::DATA)) {
            for (Value a : v.args())
                if (!arm_data(a)) return false;
            return true;
        }
        return false;
    }
    // v is bytes copied from a call's return data (or calldata), all of it
    static bool copied_data(Value v) {
        if (v.is(Op::RETURNDATA_BYTES) || v.is(Op::CALLDATA_BYTES)) return true;
        if (v.is(Op::SIZED, 2)) return v[1].is(Op::RETURNDATA_BYTES) || v[1].is(Op::CALLDATA_BYTES);
        return false;
    }
    // v may stand for a merge variable past the join: a constant - where
    // the bytes an arm copied lie (QuoterV2's 96 or 800); a value read from
    // the state is the minimum, the select the later passes fold (min_ifs)
    static bool stable(Value v) { return v.is_int(); }
    // (r6 46) v may stand for a merge variable in the shadow walk of an arm
    // beside the other arm's constant: a constant, or a value of the call's
    // state no line writes - the last call's return data's size, calldata,
    // the context - which the walk stops at a line changing (the min-select
    // of an ABI decoder's check of a call's return data, two variables
    // min_ifs doesn't fold: `if 32 > return_data.size: _3 =
    // return_data.size; _4 = return_data.size else: _3 = 32; _4 = 32`, then
    // `require _3 >=′ 32`). Only an arm whose values are constants goes on
    // past a check alone (arm_decision): the other arm's are read in its
    // shadow walk only.
    static bool shadow_value(Value v) {
        if (stable(v)) return true;
        const EffectSummary& s = summary(v);
        return !s.writes && !s.control && !(s.reads & ~(S_CALLRES | S_CALLDATA | S_CTX)) &&
               !v.has_flags(F_MEM | F_MSIZE);
    }
    // the merge variables of a join whose arms (t, e: walked) set them to
    // stable values that differ (one of them may be a shadow_value): names,
    // the then arm's values, the else's
    static void merge_values(Value t, Value e, SmallVec<Value, 4>& names, SmallVec<Value, 4>& vt, SmallVec<Value, 4>& ve) {
        SmallVec<Value, 16> tt, et;
        end_sets(t, tt);
        end_sets(e, et);
        for (u32 a = 0; a < tt.size() && names.size() < 8; ++a) {
            const Value x = tt[a][0], v1 = tt[a][1];
            if (!x.is_name()) continue;
            bool last = true;
            for (u32 b = a + 1; b < tt.size(); ++b) last = last && tt[b][0] != x;
            if (!last || reads_set(v1, tt.span().subspan(a + 1))) continue;
            u32 k = et.size();
            for (u32 b = 0; b < et.size(); ++b)
                if (et[b][0] == x) k = b;
            if (k == et.size()) continue;
            const Value v2 = et[k][1];
            if (v1 == v2 || reads_set(v2, et.span().subspan(k + 1)) || !(stable(v1) || stable(v2)) || !shadow_value(v1) ||
                !shadow_value(v2))
                continue;
            names.push_back(x);
            vt.push_back(v1);
            ve.push_back(v2);
        }
    }
    // every path of b ends in a failure (a revert: a check's branch)
    static bool only_fails(Value b) {
        const u32 c = summary(b).control;
        return (c & C_ENDS) && !(c & (C_HALTS | C_JUMPS | C_LEAVES | C_UNDEFINED | C_CALLS_OUT));
    }
    // x decides where an arm goes: an IF one of whose branches ends, a REQUIRE
    static bool decider(Value x) {
        if (x.is(Op::IF, 3) || x.is(Op::MERGED_IF, 3)) return ends(x[1]) || ends(x[2]);
        return x.is(Op::REQUIRE) && x.size() > 0;
    }
    // x is an IF one of whose branches only fails and the other (on: its
    // index, 1 or 2) holds every path that goes on - the rest of the
    // function in it: 0 otherwise
    static u32 path_branch(Value x) {
        if (!(x.is(Op::IF, 3) || x.is(Op::MERGED_IF, 3))) return 0;
        const bool ft = only_fails(x[1]), fe = only_fails(x[2]);
        if (ft == fe) return 0;
        const u32 on = ft ? 2 : 1;
        return ends(x[on]) ? on : 0;
    }
    // v reads one of names
    static bool reads_names(Value v, std::span<const Value> names) {
        const EffectSummary& s = summary(v);
        if (!(s.reads & S_VARS)) return false;
        if ((s.reads_any & S_VARS) || s.var_reads.nil()) return true;
        for (Value n : s.var_reads.args())
            for (Value m : names)
                if (n == m) return true;
        return false;
    }
    // a line deciding where an arm goes that reads one of names, on the
    // path from line `from` of list on (kMaxArmLines lines at most; an IF
    // whose other branch only fails: on in its branch that goes on)
    static bool check_ahead(Value list, u32 from, std::span<const Value> names) {
        Value l = list;
        u32 j = from;
        for (u32 steps = 0; steps < kMaxArmLines && l.is_list() && j < l.size(); ++steps) {
            const Value x = l[j];
            if (decider(x) && reads_names(x[0], names)) return true;
            if (x.is(Op::LABEL) || x.is(Op::LOOP_PATH)) return false;
            if (const u32 on = path_branch(x)) {
                l = x[on];
                j = 0;
                continue;
            }
            ++j;
        }
        return false;
    }
    // where the decider x sends the arm (its merge variables names as vals,
    // its state s, floors f, conditions c): 1 its then branch (a REQUIRE:
    // past it), 2 its else branch (a REQUIRE: its failure), 0 not decided;
    // go: its condition there (resolved)
    u32 arm_goes(Value x, std::span<const Value> names, std::span<const Value> vals, const mem::MemState& s,
                 const alg::Facts& f, const alg::Facts& c, Value& go) {
        go = simplify_exp(reads(substitute(x[0], names, vals), Pos::Word, s));
        alg::Facts facts = f;
        {
            SmallVec<alg::Fact, 32> v;
            c.to_vector(v);
            for (const alg::Fact& fact : v) facts = facts.with(fact);
        }
        const Tri k = facts.is_known(go);
        return k == Tri::True ? 1 : k == Tri::False ? 2 : 0;
    }
    // A join's arms (line i of list; t, e: its branches walked; st_t, st_e,
    // ft, fe, ct, ce: their states, floors and conditions at their ends)
    // decided by a check past it (above): pending_ set where one arm only
    // gets past it
    template <class Rels>
    void arm_decision(Value list, u32 i, Value t, Value e, const mem::MemState& st_t, const mem::MemState& st_e,
                      const alg::Facts& ft, const alg::Facts& fe, const alg::Facts& ct, const alg::Facts& ce,
                      const Rels& rel_t, const Rels& rel_e, const Joined& joined) {
        if (shadow_ || pending_ || !snapshots || run_flags().msize || !list.is_list()) return;
        SmallVec<Value, 4> names, vt, ve;
        merge_values(t, e, names, vt, ve);
        // (r12: the word at a variable's place the same on both paths - the
        // length of the bytes there: the checks read it, and the bytes past
        // it, through the variable, as both arms have them; of the arm a
        // check decides, only where it left the free pointer)
        bool known = false;
        for (Value n : names)
            for (const Joined::Fact& f : joined.facts)
                known = known || (f.alike && f.range[0] == n && f.range[1] == Value::small(32));
        if (names.empty() || !check_ahead(list, i + 1, names.span())) return;
        const alg::Facts conds0 = conds_;
        const auto rels0 = rels_;
        const auto ren0 = renames_;
        const auto cop0 = copies_;
        const SmallVec<Value, 4> sf0 = subst_from_, stt0 = subst_to_;
        const Value se0 = subst_end_;
        shadow_ = true;
        snapshots = false;
        mem::MemState sa(st_t), sb(st_e);
        alg::Facts fa = ft, fb = fe, ca = ct, cb = ce;
        sa.set_facts(&fa);
        sb.set_facts(&fb);
        // (each arm's relations: those of its branch, and the renames of
        // before the IF - each walk goes on with its own)
        std::vector<Rel> ra = rel_t, rb = rel_e;
        std::vector<std::pair<Value, Value>> na = ren0, nb = ren0;
        std::vector<std::pair<Value, Value>> pa = cop0, pb = cop0;
        EffectSummary path;  // (the lines walked: none may set what the values read)
        Value l = list;
        u32 j = i + 1;
        std::optional<Pending> got;
        // (the line x walked in an arm - a shadow: the merge variables as
        // vals; s, f, c, rels, ren its state, floors, conditions, relations)
        auto shadow_line = [&](Value x, std::span<const Value> vals, mem::MemState& s, alg::Facts& f, alg::Facts& c,
                               std::vector<Rel>& rels, std::vector<std::pair<Value, Value>>& ren,
                               std::vector<std::pair<Value, Value>>& cop) {
            conds_ = c;
            rels_ = std::move(rels);
            renames_ = std::move(ren);
            copies_ = std::move(cop);
            const Value one[1] = {substitute(x, names.span(), vals)};
            (void)walk(mk_trace(std::span<const Value>(one)), s, f);
            c = conds_;
            rels = std::move(rels_);
            ren = std::move(renames_);
            cop = std::move(copies_);
        };
        auto both = [&](Value x) {
            shadow_line(x, vt.span(), sa, fa, ca, ra, na, pa);
            shadow_line(x, ve.span(), sb, fb, cb, rb, nb, pb);
            path = combine(path, summary(x), true);
        };
        for (u32 steps = 0; steps < kMaxArmLines && l.is_list() && j < l.size(); ++steps) {
            const Value x = l[j];
            bool moved = false;
            for (Value v : vt) moved = moved || changes(path, summary(v));
            for (Value v : ve) moved = moved || changes(path, summary(v));
            if (moved) break;
            if (decider(x) && reads_names(x[0], names.span())) {
                Value ga, gb;
                const u32 wa = arm_goes(x, names.span(), vt.span(), sa, fa, ca, ga);
                const u32 wb = arm_goes(x, names.span(), ve.span(), sb, fb, cb, gb);
                // (the branch an arm surely takes where every path ends, the
                // other branch one that doesn't only fail: the other arm, where
                // it doesn't surely take the first too, alone in it - a
                // REQUIRE's failure, past it)
                const bool req = x.is(Op::REQUIRE);
                auto out_of = [&](u32 w, u32 other) {
                    if (req) return w == 2 && other != 2;
                    return w != 0 && other != w && ends(x[w]) && !only_fails(x[3 - w]);
                };
                const bool a_out = out_of(wa, wb), b_out = out_of(wb, wa);
                if (a_out != b_out) {
                    const bool b = a_out;  // (the else arm goes on)
                    // (r6 46: an arm whose values are constants only - a
                    // shadow_value is read in the shadow walk alone; and
                    // where the other arm's are not all constants, past the
                    // check the arm brings its data only, not its values:
                    // a length's min-select is no place the data lies at,
                    // and its value in the free pointer's sums would make
                    // their forms differ from those the walk knows there)
                    bool consts = true, others = true;
                    for (Value v : b ? ve : vt) consts = consts && stable(v);
                    for (Value v : b ? vt : ve) others = others && stable(v);
                    // (... and of a select of two variables or more: one
                    // alone min_ifs folds into the minimum, which the checks
                    // then read)
                    if (!consts || (!others && names.size() < 2)) break;
                    const u32 out = b ? wa : wb;
                    got = arm_past(x, l, j, list, out, b ? sb : sa, b ? fb : fa, b ? cb : ca, b ? gb : ga, names.span(),
                                   b ? ve.span() : vt.span());
                    if (got && !others) got->data_only = true;
                    if (got && known) got->pointers_only = true;
                    break;
                }
            }
            if (x.is(Op::LABEL) || x.is(Op::LOOP_PATH)) break;
            // (an IF whose other branch only fails: that branch, then on in
            // the branch that goes on)
            if (const u32 on = path_branch(x)) {
                const Value none = mk_trace(std::span<const Value>());
                const Value x2 = mk_like(x, std::span<const Value>({x[0], on == 1 ? none : x[1], on == 2 ? none : x[2]}));
                both(x2);
                l = x[on];
                j = 0;
                continue;
            }
            both(x);
            ++j;
        }
        conds_ = conds0;
        rels_ = rels0;
        renames_ = ren0;
        copies_ = cop0;
        subst_from_ = sf0;
        subst_to_ = stt0;
        subst_end_ = se0;
        shadow_ = false;
        snapshots = true;
        if (got) pending_ = std::move(got);
    }
    // The arm that gets past the decider x (line j of l; join_list: the
    // list of the join) - x sends the other arm to its branch `out` (a
    // REQUIRE: 2, its failure) - where it takes over: x's other branch, or
    // the line after x; its state there (s, f, c, the condition go as that
    // branch has it), its values; nullopt when nothing follows or what
    // follows may change what the values read
    std::optional<Pending> arm_past(Value x, Value l, u32 j, Value join_list, u32 out, const mem::MemState& s,
                                    const alg::Facts& f, const alg::Facts& c, Value go, std::span<const Value> names,
                                    std::span<const Value> vals) {
        Pending p;
        p.join_list = join_list;
        p.end_list = l;
        const bool req = x.is(Op::REQUIRE);
        const u32 in = req ? 1 : 3 - out;  // (the branch the arm takes: then, else; a REQUIRE: past it)
        if (!req && x[in].is_list() && x[in].size() > 0) {
            p.list = x[in];
            p.at = 0;
        } else if (j + 1 < l.size() && (req || !ends(x[in]))) {
            p.list = l;
            p.at = j + 1;
        } else {
            return std::nullopt;
        }
        // (the lines past it leave what the values read)
        EffectSummary rest;
        if (p.list != l) rest = summary(p.list);
        for (u32 k = j + 1; k < l.size(); ++k) rest = combine(rest, summary(l[k]), true);
        for (Value v : vals)
            if (changes(rest, summary(v))) return std::nullopt;
        const bool holds = in == 1;
        p.st = holds ? pinned(constrained(s, go), go) : constrained(s, alg::iszero(go));
        p.fl = f;
        p.go = go;
        p.holds = holds;
        (void)c;
        for (Value n : names) p.from.push_back(n);
        for (Value v : vals) p.to.push_back(v);
        return p;
    }

    // some line reads a byte of the word at a
    bool word_read(u64 a) const {
        auto it = std::lower_bound(read_words_.begin(), read_words_.end(), a);
        return it != read_words_.end() && *it < a + 32;
    }
    // the read of a slot w is (a field of it, cast), NIL when none
    static Value slot_read(Value w) {
        if (w.is(Op::SIGNEXTEND, 2) && w[0].is_int()) w = w[1];
        if (w.is(Op::MASK_SHL, 4) && w[1] == Value::small(0) && w[2] == Value::small(0)) w = w[3];
        return w.is(Op::STORAGE, 3) ? w : Value();
    }
    static constexpr i64 kScratchEnd = 128;  // (the places below: hashes' inputs, the free pointer)
    // the snapshots of the words st holds that the stores of s surely
    // overwrite (a line's, a loop's that go on): each a SETVAR of a fresh
    // name to the word's value (snaps_) and an alias of the word to that
    // name - forgetting what s changes turns the piece into it
    // (held: the words written as the names too - before an IF, so that the
    // arm that doesn't store holds the name the other one turns them into)
    // (line: the line itself, where it is one)
    void snapshot(mem::MemState& st, const EffectSummary& s, bool held = false, Value line = Value()) {
        // (a line that may write any slot - a call - stores anew every slot
        // a word holds for all the memory pass knows: the old value named)
        const bool anywhere = (s.writes_any & S_STORAGE) != 0;
        if (!snapshots || !(s.writes & S_STORAGE) || (s.stor_writes.nil() && !anywhere)) return;
        std::vector<std::pair<Value, Value>> made, made_of;  // (range, word)
        for (const auto& p : st.pieces()) {
            if (p.range[1] != Value::small(32)) continue;
            // (a word at a place that isn't a constant - a struct copied
            // from storage at the free pointer, c00786's mem[ceil32(_1) +
            // 448] = address(stor5A12[creatorAddress].field_1024), the
            // struct deleted, the word read past it -: whatever reads it,
            // a name no line reads goes with cleanup_vars; one whose place
            // reads memory isn't that place past the line)
            if (p.range[0].is_small()) {
                if (p.range[0].small_val() < 0 || !word_read(u64(p.range[0].small_val()))) continue;
            } else if (p.range.has_flags(F_MEM | F_MSIZE) || reads_mem(s, p.range, st.facts())) {
                continue;
            }
            const auto w = mem::as_word(p.value);
            if (!w || w->has_flags(F_MEM | F_MSIZE) || !st.name_of(mk(Op::MEM, p.range)).nil()) continue;
            // (r12) a word made of slots that variables of the trace hold here
            // stays theirs past the line (MemState::hold_slot): no name more
            if (const Value v = st.slots_held(*w); v != *w && !may_store_reads(s, v)) {
                if (held) made_of.push_back({p.range, v});
                continue;
            }
            const Value place = slot_read(*w);
            if (place.nil()) {
                // (r7) a word at a place that isn't a constant - a struct's
                // field at the free pointer - holding a value computed from
                // slots the line may store anew, surely or not: the word still
                // holds the value as it was (no store writes memory), named
                // before the line (c00989: a fee computed from totalSupply[id]
                // kept in a struct, read by an event past the loop that adds to
                // totalSupply - `mem[ceil32(cd[_param7 + 4]) + 584]` in its
                // data, the raw word). Not in the scratch words of the hashes,
                // the first ones (sure stores only, as above), nor a pointer's
                // word; (r12) a word past them - the same field, its pointer a
                // number once the sizes of what the calls returned are known, a
                // local the code keeps there, a message's hash made of a nonce,
                // read past the line that moves the nonce on - like the others,
                // but one made of parts, `stor37 >> 32 | selector`: the call that
                // reads it shows the parts, by the names their slots have.
                if ((!p.range[0].is_small() ||
                     (p.range[0].small_val() >= kScratchEnd && !pointer_place(p.range) && !w->is(Op::OR))) &&
                    may_store_reads(s, *w))
                    made.push_back({p.range, *w});
                continue;
            }
            bool sure = anywhere, may = false;
            if (!s.stor_writes.nil())
                for (Value x : s.stor_writes.args()) {
                    const Tri a = storage_may_alias(x, place);
                    sure = sure || a == Tri::True;
                    may = may || a != Tri::False;
                }
            // (a word at a place that isn't a constant, which the line
            // itself reads, or whose slot the line reads - the struct written
            // back to its slots, c00808's `stor20_160 = stor20_160` -: none;
            // r12: a call may read any slot, and store it: the word stays what it
            // was - a period and an amount copied from a slot into a struct, read
            // by the event past the transfer, whose variables the rounds wrote as
            // the struct's words, c00646 -
            // - and one whose slot the line may store and doesn't read as that
            // slot, an element of an array looked for in a loop where another
            // array grows: no line would know the word past it)
            // (r12: nor a store alone, which changes the slot - the walk asks for no
            // name where it writes what the slot holds: a deposit read into a struct,
            // `deposits[id] += amount`, the struct's amount read past it)
            if (sure && !p.range[0].is_small() && !(anywhere && (s.reads_any & S_STORAGE)) && !line.is(Op::STORE) &&
                reads_slot(s, place))
                sure = false;
            else if (!sure && may && !p.range[0].is_small() && !(s.reads_any & S_STORAGE) && !reads_slot(s, place, Tri::True))
                sure = true;
            if (sure) made.push_back({p.range, *w});
        }
        for (const auto& [range, w] : made_of) st.write(range, mem::sized(32, w));
        for (const auto& [range, w] : made) {
            // (the same word holding the same value named again - each arm
            // of an IF storing the slot, c00786's struct deleted in both -
            // gets the same name: the arms' words agree where they join;
            // not a name a piece holds here, which the line setting it again
            // would leave stale)
            Value n;
            for (const auto& [r2, w2, n2] : snap_names_)
                if (r2 == range && w2 == w) n = n2;
            if (!n.nil())
                for (const auto& p : st.pieces())
                    if (reads_name(p.value, n) || reads_name(p.range, n)) n = Value();
            if (n.nil()) {
                n = fresh_names_.make();
                snap_names_.push_back({range, w, n});
            }
            snaps_.push_back(mk(Op::SETVAR, n, w));
            st.alias(n, mk(Op::MEM, range));
            if (held) st.write(range, mem::sized(32, n));
        }
    }
    std::vector<std::tuple<Value, Value, Value>> snap_names_;  // (range, word, name): snapshot's names
    // (r7) s (a line's, a loop's summary) may store a slot the value w reads
    // - an arithmetic of slots, not a slot alone (slot_read's)
    static bool may_store_reads(const EffectSummary& s, Value w) {
        const EffectSummary& ws = summary(w);
        if (!(ws.reads & S_STORAGE) || (ws.reads & (S_MEM | S_MSIZE | S_GAS))) return false;
        if ((s.writes_any & S_STORAGE) || (ws.reads_any & S_STORAGE) || ws.stor_reads.nil()) return true;
        if (s.stor_writes.nil()) return false;
        for (Value x : s.stor_writes.args())
            for (Value y : ws.stor_reads.args())
                if (storage_may_alias(x, y) != Tri::False) return true;
        return false;
    }
    // s (a line's, a loop's summary) may read the slot place (known: reads that
    // very slot, True)
    static bool reads_slot(const EffectSummary& s, Value place, Tri known = Tri::None) {
        if (!(s.reads & S_STORAGE)) return false;
        if ((s.reads_any & S_STORAGE) || s.stor_reads.nil()) return true;
        for (Value x : s.stor_reads.args())
            if (const Tri a = storage_may_alias(x, place); known == Tri::True ? a == Tri::True : a != Tri::False) return true;
        return false;
    }
    // s (a line's, a loop's summary) may read a byte of range
    static bool reads_mem(const EffectSummary& s, Value range, const alg::Facts* facts) {
        if (!(s.reads & S_MEM)) return false;
        if ((s.reads_any & S_MEM) || s.mem_reads.nil()) return true;
        for (Value r : s.mem_reads.args())
            if (!r.is(Op::RANGE, 2) || mem::overlaps(r, range, facts) != Tri::False) return true;
        return false;
    }
    // v reads the name n
    static bool reads_name(Value v, Value n) {
        const EffectSummary& s = summary(v);
        if (!(s.reads & S_VARS)) return false;
        if ((s.reads_any & S_VARS) || s.var_reads.nil()) return true;
        for (Value x : s.var_reads.args())
            if (x == n) return true;
        return false;
    }

    // (r6 40) r, a write of bytes in two parts or more that would print long
    // - a copy of memory the reads resolved into the bytes it copies -, as
    // the copy of the range of memory that holds those very bytes here:
    // c00876's call data, made at _90 + 672 (a line per part) and copied
    // into the buffer of the call that sends it, printed a second time whole
    // by that write (a line of 700 characters, its parts' rounded lengths)
    // and a third by the call that reads it, decoded - `mem[_121 + 1160 len
    // n] = mem[_90 + 672 len n]`. The range at the most recent piece st
    // knows whose bytes begin with the write's first part, read there whole
    // as the write's bytes (the same bytes: the write is that copy); r
    // itself when none (a write of values no range holds). (Not a short
    // one: `mem[p len 68] = Bytes(4, sel), to, amount` reads as well as the
    // copy, and a copy in a loop's body reads as a copy loop.)
    static constexpr u32 kSourceTries = 8;  // (the ranges read, per write)
    static Value from_source(Value r, const mem::MemState& st) {
        if (run_flags().msize || !r.is(Op::SETMEM, 2) || !r[0].is(Op::RANGE, 2) || !r[1].is(Op::DATA) || r[1].size() < 2)
            return r;
        // (`mem[` p ` len ` n `] = ` bytes, at the least indent)
        if (!prints_long(std::array<Value, 3>{r[0][0], r[0][1], r[1]}, 0, 13)) return r;
        const Value first = r[1][0];
        const auto fw = mem::width_u64(first);
        if (!fw || *fw == 0) return r;
        const auto ps = st.pieces();
        u32 tries = 0;
        for (usize k = ps.size(); k-- > 0 && tries < kSourceTries;) {
            const auto& p = ps[k];
            if (!p.range.is(Op::RANGE, 2) || p.range[0] == r[0][0] || p.range.has_flags(F_MSIZE)) continue;
            // (its bytes begin with the write's first part)
            bool head = p.value == first;
            if (!head && p.range[1].is_small() && p.range[1].small_val() > i64(*fw)) {
                const auto s = mem::slice(p.value, Value::small(0), Value::small(i64(*fw)));
                head = s && *s == first;
            }
            if (!head) continue;
            ++tries;
            const Value src = mem::make_range(p.range[0], r[0][1]);
            const auto got = st.read(src);
            if (got && (*got == r[1] || encoded_alike(*got, r[1]))) return mk(Op::SETMEM, r[0], mk(Op::MEM, src));
        }
        return r;
    }
    // (r6 47) got, the bytes a range holds, are want's where got ends with an
    // ABI encoding the final passes read into its arrays (postprocess_exps:
    // a write of it, `mem[p + 1 len n] = s, Array(...), ...`) and want has the
    // same bytes flat - the copy of a buffer of a prefix and that encoding
    // (c00951's `0x01 ++ abi.encode(...)`): the same parts before, the rest of
    // want read as those passes read it is got's encoding (abi_arrays: a
    // reading of the same bytes)
    static bool encoded_alike(Value got, Value want) {
        if (!got.is(Op::DATA) || !want.is(Op::DATA)) return false;
        const auto gs = got.args(), ws = want.args();
        usize i = 0;
        while (i < gs.size() && i < ws.size() && gs[i] == ws[i]) ++i;
        if (i + 1 != gs.size() || i + 2 > ws.size()) return false;
        Value g = gs[i];
        if (g.is(Op::SIZED, 2) && g[1].is(Op::DATA)) g = g[1];
        if (!g.is(Op::DATA)) return false;
        bool arr = false;
        for (Value e : g.args()) arr = arr || e.is(Op::ARR);
        return arr && abi_arrays(mk(Op::DATA, ws.subspan(i))) == g;
    }

    // a write (a SETMEM's, or what a line's summary writes) where msize is
    // read: a piece reading msize isn't the same bytes later (msize moves)
    static bool keeps(Value range, Value value) {
        return !run_flags().msize || !(range.has_flags(F_MSIZE) || (!value.nil() && value.has_flags(F_MSIZE)));
    }

    // e (at pos) with its memory reads replaced by what's known
    Value reads(Value e, Pos pos, const mem::MemState& st) {
        if (offsets) return told(e, pos, st);
        if (sources || !e.has_flags(F_MEM)) return e;
        if (!(e.is_expr() || e.is_list())) return e;
        check_stack();
        // (its bytes moved to the top of a word: before they are read as a
        // number, their word cut and moved again)
        // (- or its first bytes kept, in their place)
        const bool up = e.is(Op::MUL, 2) && e[0].is_int();
        const bool first = e.is(Op::MASK_SHL, 4) && e[0].is_small() && e[1].is_small() && e[1].small_val() > 0 &&
                           e[0].small_val() + e[1].small_val() == 256 && e[2] == Value::small(0);
        if (up || first) {
            const Value m = e[up ? 1 : 3];
            if (m.is(Op::MEM, 1) && m[0].is(Op::RANGE, 2)) {
                const Value p = reads(m[0][0], Pos::Word, st);
                const Value w = p == m[0][0] ? m : mk(Op::MEM, mem::make_range(p, m[0][1]));
                const Value at = w == m ? e : up ? mk(Op::MUL, e[0], w) : mk(Op::MASK_SHL, e[0], e[1], e[2], w);
                if (const Value b = copied_top_bytes(at, st, path_facts(st)); !b.nil()) return b;
            }
        }
        SmallVec<Value, 8> args;
        bool changed = false;
        const Op op = e.op();
        for (u32 i = 0; i < e.size(); ++i) {
            Value a = e[i];
            Value n = e.is_list() ? reads(a, Pos::Word, st) : reads(a, operand_pos(op, i, e.size()), st);
            if (n != a) changed = true;
            args.push_back(n);
        }
        Value r = changed ? mk_like_checked(e, args.span()) : e;
        if (op == Op::AND && r.has_flags(F_MEM))
            if (const Value w = copied_top_bytes(r, st, path_facts(st)); !w.nil()) return w;
        // (the bytes of a word read where a SIZED holds them: SIZED(32,
        // SIZED(32, x)) is SIZED(32, x) - the free word written by itself,
        // mem[64] = mem[64], is a write of the word x, its floor x)
        if (changed && r.is(Op::SIZED, 2) && mem::is_bytes(r[1])) r = mem::sized(r[0], r[1]);
        if (r.is(Op::DATA) && !shadow_ && !run_flags().msize) r = one_buffer(r, st);
        if (r.is(Op::MEM, 1) && r[0].is(Op::RANGE, 2)) {
            std::optional<Value> got = read_at(r[0], pos, st, e);
            if (got) got = zero_read(*got);
            // (a call's input still open where its pointer is a variable
            // set to what another held - p = mload(0x40) ... q =
            // mload(0x40), the call reading at q what was written at p: read
            // again at p, taken where all of it is known)
            if (call_ && !renames_.empty() && (!got || got->has_flags(F_MEM))) {
                if (Value at = renamed(r[0]); at != r[0]) {
                    std::optional<Value> again = read_at(at, pos, st, e);
                    if (again && !again->has_flags(F_MEM)) got = again;
                }
            }
            if (!rels_.empty() && (!got || got->has_flags(F_MEM))) got = read_from_related(r[0], pos, st, got);
            // (r12: a word a copy of calldata ends in, zeroes after it)
            if (pos == Pos::Word && (!got || got->has_flags(F_MEM)))
                if (const Value w = copied_word_end(r[0], st, path_facts(st)); !w.nil()) return w;
            if (got) return held_names(*got, pos, st);
        }
        return r;
    }

    // (r12) e, a test with its reads resolved, the reads of memory left in an
    // operand of an AND or an OR read once more where that operand decides
    // anything: x of `x or y` is asked only where y doesn't hold, x of `x
    // and y` only where y holds - so with what the others say there. `mem[0]
    // != 1 or 31 >= return_data.size`, mem[0] holding the first min(32,
    // return_data.size) bytes a call returned (its optional bool), is
    // `ext_call.return_data[0] != 1 or 31 >= return_data.size`. The test is the
    // same: x' being x wherever y isn't 0, `x' and y` is `x and y` for every
    // y, bit by bit; x' being x wherever y is 0, `x' or y` is 0 where `x or
    // y` is (and the same 0 or 1 where each operand is one). One operand
    // after the other, each with the others as they are by then: each step
    // an equivalence. truth: only whether e is 0 is asked of it.
    Value read_under(Value e, const mem::MemState& st, bool truth) {
        if (sources || !e.is_expr() || !e.has_flags(F_MEM)) return e;
        check_stack();
        if (e.is(Op::ISZERO, 1) || e.is(Op::BOOL, 1)) {
            const Value x = read_under(e[0], st, true);
            return x == e[0] ? e : alg::apply(e.op(), {x});
        }
        const bool conj = e.is(Op::AND), disj = e.is(Op::OR);
        if ((!conj && !disj) || e.size() < 2 || e.size() > 8) return e;
        bool bools = true;
        for (Value a : e.args()) bools = bools && alg::is_bool(a);
        if (disj && !truth && !bools) return e;
        SmallVec<Value, 8> args(e.args());
        bool changed = false;
        for (u32 i = 0; i < args.size(); ++i) {
            if (!args[i].has_flags(F_MEM)) continue;
            const alg::Facts c0 = conds_;
            mem::MemState s(st);
            for (u32 j = 0; j < args.size(); ++j) {
                if (j == i || args[j].has_flags(F_MEM | F_MSIZE)) continue;
                s = constrained(s, conj ? args[j] : alg::iszero(args[j]));
                conds_ = with_cond(conds_, args[j], conj);
            }
            const Value x = read_under(reads(args[i], Pos::Word, s), s, disj ? truth || bools : bools);
            conds_ = c0;
            if (x == args[i] || x.has_flags(F_MEM)) continue;
            args[i] = x;
            changed = true;
        }
        return changed ? alg::apply(e.op(), args.span()) : e;
    }

    // (r10) The pieces a line left in the trace may read, noted read
    // (MemState::note_read): s, the line's summary once its reads are
    // resolved - what is left of them reads memory as it is.
    static void note_reads(mem::MemState& st, const EffectSummary& s) {
        if (!(s.reads & S_MEM)) return;
        if ((s.reads_any & S_MEM) || s.mem_reads.nil()) {
            st.note_read(Value());
            return;
        }
        for (Value r : s.mem_reads.args()) st.note_read(r);
    }

    // (r10) got - what a read of memory found: bytes, or a word at
    // Pos::Word - with the reads of memory it is still made of that a name
    // holds here (MemState::name_of: the variable set to that read, nothing
    // changed it since) read as that name. A word copied into a buffer from
    // elsewhere - an array's length, `mem[p + 164] = mem[q]` where `_102 =
    // mem[q]` - is that variable in the call that reads the buffer, not a
    // read of the place it was copied from: the backward walk would have to
    // tell that place from every write between the copy and the call (the
    // call's fifth word, a zero written at `p + 132` after three loops, with
    // the free pointer's floor a constant there: kept as a write the call
    // might read through `mem[q]` - c00683), and the text reads the name the
    // code gave the word.
    static Value held_names(Value got, Pos pos, const mem::MemState& st) {
        if (!got.has_flags(F_MEM)) return got;
        if (pos == Pos::Word) return named_reads(got, st);
        // (bytes: a part that is such a read, the name's bytes)
        auto part = [&](Value e) -> Value {
            if (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2)) {
                const Value n = st.name_of(e);
                return n.nil() ? e : mem::sized(e[0][1], n);
            }
            if (e.is(Op::SIZED, 2) && e[1].has_flags(F_MEM)) {
                // (a word: the read itself where a name holds it, or the
                // reads in what it computes)
                const Value x = e[1].is(Op::MEM, 1) || !mem::is_bytes(e[1]) ? named_reads(e[1], st) : e[1];
                return x == e[1] ? e : mem::sized(e[0], x);
            }
            return e;
        };
        if (!got.is(Op::DATA)) return part(got);
        SmallVec<Value, 8> parts;
        bool changed = false;
        for (Value e : got.args()) {
            const Value x = part(e);
            changed |= x != e;
            parts.push_back(x);
        }
        return changed ? mk(Op::DATA, parts.span()) : got;
    }

    // ---- a hash of memory read back from the word it was written in (r8) ----
    //
    // A read of a word the walk knows is what was written there: for a hash
    // of memory the trace doesn't know, `mem[p + 192] = sha3(mem[p + 32 len
    // n])`, that is the hash written out wherever the word is read - the
    // struct hashed with it, the digest hashed with that, the call that
    // recovers the signer: three lines printing it, and the read of raw
    // memory in it, where the word read back, `mem[p + 192]`, says as much
    // (c00612: a line of 900 characters; the hashes around it, reading raw
    // memory at a place the other passes can't tell from the scratch words,
    // lose their names too).
    //
    // So, in one more walk after the rounds (RunFlags::fold_hashes: the
    // rounds read the word as its hash - while it may yet stop reading
    // memory, a key is hashed from it): where the write of such a hash is
    // still there and two lines or more hold the hash while the word still
    // does (hash_uses_, counted over a first walk), a second walk writes
    // the word's read in those lines (fold_hashes_). One line: as it is.
    // Not in a storage slot, nor a hash kept in a scratch word (a key hashed
    // with its mapping's slot: the storage's forms read the hash).
    struct HashWord {
        Value range, hash;
    };
    std::vector<HashWord> hash_words_;        // (the words written with a hash of memory, the newest kMaxHashWords)
    static constexpr usize kMaxHashWords = 16;
    bool fold_count_ = false;
    std::vector<u64> fold_hashes_;            // (sorted)
    std::unordered_map<u64, u32> hash_uses_;  // (a hash of memory -> the lines that hold it)
    static bool holds(Value e, Value h) {
        if (e == h) return true;
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM) || e.is(Op::STORAGE)) return false;
        check_stack();
        for (Value a : e.args())
            if (holds(a, h)) return true;
        return false;
    }
    static Value with_read(Value e, Value h, Value read, Memo<Value, Value>& memo) {
        if (e == h) return read;
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM) || e.is(Op::STORAGE)) return e;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = with_read(a, h, read, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = changed ? mk_like_checked(e, args.span()) : e;
        memo.put(e, r);
        return r;
    }
    // the line r (walked; st: the memory after it) with the hashes folded
    // back into the reads of their words; the word it writes with one noted
    Value hash_fold(Value r, const mem::MemState& st) {
        if (!r.is_expr()) return r;
        if (!hash_words_.empty() && r.has_flags(F_MEM))
            for (const HashWord& hw : hash_words_) {
                bool has = false;
                (void)map_line_exprs(r, [&](Value e, Pos) {
                    has = has || holds(e, hw.hash);
                    return e;
                });
                if (!has) continue;
                // (the word still holds it)
                const auto w = st.read_word(hw.range);
                if (!w || *w != hw.hash) continue;
                if (fold_count_) ++hash_uses_[hw.hash.raw()];
                if (std::binary_search(fold_hashes_.begin(), fold_hashes_.end(), hw.hash.raw())) {
                    Memo<Value, Value> memo;
                    const Value read = mk(Op::MEM, hw.range);
                    const Value r2 = map_line_exprs(r, [&](Value e, Pos) { return with_read(e, hw.hash, read, memo); });
                    if (r2 != r) {
                        cx().pcs.inherit(r2, r);
                        r = r2;
                    }
                }
            }
        // (not a scratch word - a place that is a constant: a key is hashed
        // there with its mapping's slot, the storage's forms read the hash)
        if (r.is(Op::SETMEM, 2) && r[0].is(Op::RANGE, 2) && r[0][1] == Value::small(32) && !r[0][0].is_int() &&
            !r[0].has_flags(F_MEM | F_MSIZE))
            if (const auto w = mem::as_word(r[1]); w && memory_hash(*w)) {
                std::erase_if(hash_words_, [&](const HashWord& x) { return x.range == r[0]; });
                if (hash_words_.size() >= kMaxHashWords) hash_words_.erase(hash_words_.begin());
                hash_words_.push_back({r[0], *w});
            }
        return r;
    }

public:
    // (fold: this walk folds - counts what it would; hashes: those it folds)
    void set_fold(bool count, std::vector<u64> hashes) {
        fold_count_ = count;
        std::sort(hashes.begin(), hashes.end());
        fold_hashes_ = std::move(hashes);
    }
    // the hashes of memory two lines or more held with their word
    std::vector<u64> hashes_read_again() const {
        std::vector<u64> out;
        for (const auto& [h, n] : hash_uses_)
            if (n >= 2) out.push_back(h);
        std::sort(out.begin(), out.end());
        return out;
    }

private:
    // what memory holds at range (at pos), if known
    std::optional<Value> read_at(Value range, Pos pos, const mem::MemState& st, Value asked = Value()) const {
        bool undecided = false;
        std::optional<Value> got = pos == Pos::Word ? st.read_word(range, &undecided) : st.read(range, &undecided);
        // (r11, r12) bytes within those known at a merge variable's place
        // (joined.hpp) by the tests of the path - `mem[_194 + 32 len 4]` past
        // `if return_data.size < 4: revert`, of the returned bytes at `_194 +
        // 32`, as many as return_data.size
        if ((!got || got->has_flags(F_MEM)) && !conds_.empty() && !st.placed().empty()) {
            const alg::Facts all = with_signed(with_conds(st.facts()));
            if (const std::optional<Value> v = st.read_placed(range, &all); v && !v->has_flags(F_MEM)) {
                const std::optional<Value> w = pos == Pos::Word ? mem::as_word(*v) : v;
                // (a word at an offset of the data's own: kept_place)
                if (w && !(w->is(Op::RETURNDATA_BYTES, 3) && !(*w)[1].is_small() && kept_place(asked, range, *w))) return w;
            }
        }
        // (a call's input the floors leave open: read again with what
        // holds here too - the conditions of the path, and where the
        // accesses that ran were: within what memory can be, a write's
        // length below 2^64, its start too when it wrote bytes for sure,
        // the call's own read likewise or the call doesn't run)
        if (call_ && undecided && (!got || got->has_flags(F_MEM))) {
            const alg::Facts both = with_accesses(st, range);
            bool u2 = false;
            std::optional<Value> again =
                pos == Pos::Word ? st.read_word(range, &u2, &both) : st.read(range, &u2, &both);
            if (again) got = again;
        } else if (undecided && !conds_.empty() && (!got || got->has_flags(F_MEM))) {
            // (r7) any read the floors leave open: read again with the
            // tests of the path that fix a word to a number - a length a
            // test fixed places the read inside the copy of that length
            // (the branch where `len == 65`: the word at 32 of the 65 bytes
            // copied is the calldata's word there). Not with the other
            // tests: bounds of lengths and sizes resolve pointers into the
            // long sums of rounded lengths they are, which read worse than
            // the words of memory that hold them.
            const alg::Facts eq = with_equalities(st.facts());
            if (eq.size() != (st.facts() ? st.facts()->size() : 0)) {
                bool u2 = false;
                std::optional<Value> again =
                    pos == Pos::Word ? st.read_word(range, &u2, &eq) : st.read(range, &u2, &eq);
                // (one source's bytes, a word: what the read is made of - not
                // a concatenation of parts, the zeroes of a padding and the
                // bytes of a slice, which prints worse than the word it is)
                if (again && !again->is(Op::DATA) && !again->has_flags(F_MEM)) got = again;
            }
            // (r11) A word, or fewer bytes, at a constant place: read again
            // as a call's input is, with every test of the path, and kept
            // where it is the calldata's alone - a field of a struct the
            // code decodes from its copy of a `bytes` argument, `mem[160 len
            // n] = call.data[p + 36 len n]`, `require n >= 160`, `_5 =
            // mem[192]`: the calldata's word `cd[p + 68]`, within the copy
            // by the decoder's own test. The variable the code set to it is
            // that word wherever it is read - an event's data past the
            // writes that leave the copy unknown, where the rounds wrote the
            // read itself once nothing changed the word (`log ...:
            // address(mem[204 len 20]), mem[256]`). No pointer's sum (r7's
            // reason above): the calldata at a constant offset of the copy,
            // and not a word the trace reads as a pointer (pointer_words: an
            // offset of the struct, `_6 = mem[288]` ... `mem[_6 + 160]` -
            // the place of what it points to reads better through its name
            // than through `cd[p + 164]`, and is decided as before). A word
            // of the copy, or its low bytes (an address's 20, a uint8's 1):
            // the read ends a whole number of words from the copy's start -
            // not bytes the code reads one by one (c00825's `mem[164 len
            // 4]`, four reads the rounds made one).
            if ((!got || got->has_flags(F_MEM)) && range[0].is_small() && range[0].small_val() >= 0 &&
                range[1].is_small() && range[1].small_val() > 0 && range[1].small_val() <= 32 &&
                copied_word(st, range) && !left_pointer(range)) {
                const alg::Facts both = with_signed(with_accesses(st, range));
                bool u2 = false;
                std::optional<Value> again =
                    pos == Pos::Word ? st.read_word(range, &u2, &both) : st.read(range, &u2, &both);
                if (again && calldata_alone(*again)) got = again;
            }
        }
        // (r12) The bytes of a copy of a length that is no number - what the
        // calldata has at a place that is no constant, at the end what a call
        // returned - where the tests put the read inside it (copies.cpp).
        bool left = false;
        if (undecided && (call_ || !conds_.empty()) && (!got || got->has_flags(F_MEM)))
            if (const std::optional<Value> v = copied_bytes(range, st, path_facts(st), offsets)) {
                const std::optional<Value> w = pos == Pos::Word ? mem::as_word(*v) : v;
                left = w && kept_place(asked, range, *v);
                if (w && !left) got = w;
            }
        // - and at a place the copied words themselves say, or an index: of a
        // call's answer, of a row of words (in_copy.hpp)
        if (!left && !conds_.empty() && (!got || got->has_flags(F_MEM)))
            if (const Value v = copied_at(range, st, asked); !v.nil()) {
                const std::optional<Value> w = pos == Pos::Word ? mem::as_word(v) : v;
                if (w) got = w;
            }
        // - and bytes read whole in which a word says how many follow it, an array
        // returned with its length before it: by every test of the path. `mem[p len
        // 32 * n]` of an array of n - 1 elements (c00027's getScalingFactors) has
        // the word at p where n isn't 0, `require n - 1 <= 2^64 - 1`. (No pointer's
        // sum, r7's reason: what it is made of is the array.)
        if (pos == Pos::Bytes && undecided && !conds_.empty() && !range[1].is_int() && (!got || got->has_flags(F_MEM))) {
            const alg::Facts all = path_facts(range, st, false);
            if (const std::optional<Value> v = st.read(range, nullptr, &all); v && counts_bytes(*v) && !(got && counts_bytes(*got))) got = v;
        }
        if (got && got->is(Op::CALLDATALOAD, 1) && range.is(Op::RANGE, 2) && !range[0].is_int()) run_flags().copied_words = true;
        return got;
    }
    // bytes in which a word says how many follow it: 32 times as many (an array's
    // elements), or as many (a string's, the zeroes after them or not)
    static bool counts_bytes(Value v) {
        if (!v.is(Op::DATA)) return false;
        for (u32 i = 0; i + 1 < v.size(); ++i) {
            if (!v[i].is(Op::SIZED, 2) || v[i][0] != Value::small(32) || v[i][1].is_int()) continue;
            const Value n = v[i][1], words = alg::mul(Value::small(32), n), padded = alg::mask(251, 5, 0, alg::add(Value::small(31), n));
            SmallVec<Value, 8> width;
            for (u32 k = i + 1; k < v.size(); ++k) {
                const std::optional<Value> w = mem::width_of(v[k]);
                if (!w) break;
                width.push_back(*w);
                if (const Value sum = alg::add(width.span()); sum == words || sum == n || sum == padded) return true;
            }
        }
        return false;
    }
    // e with the variables that move in step with their loop's index as that
    // (filled.hpp in_step; the inner loops' first)
    std::vector<InStep> in_step_;
    Value by_index(Value e) const {
        for (u32 k = 0; k < 4 && !in_step_.empty() && e.has_flags(F_VAR); ++k) {
            SmallVec<Value, 8> from, to;
            for (const InStep& x : in_step_) {
                from.push_back(x.name);
                to.push_back(x.value);
            }
            const Value r = substitute(e, from.span(), to.span());
            if (r == e) break;
            e = r;
        }
        return e;
    }
    // (r12) the bytes of range inside a copy, at a place its words or an index
    // say (in_copy.hpp). A pointer a loop moves through the copy is the copy's
    // place and the loop's index (by_index: its place there would be the
    // pointer less p)
    Value copied_at(Value range, const mem::MemState& st, Value asked) const {
        const auto open = [&](Value w) { return kept_place(asked, range, w); };
        const Value v = in_copy(range, st, [&] { return path_facts(range, st, false); }, open);
        if (!v.nil() || in_step_.empty()) return v;
        const Value r = by_index(range);
        return r == range ? Value() : in_copy(r, st, [&] { return path_facts(r, st, true); }, open);
    }
    // what the tests of the path say, and the accesses that ran (indexed: the
    // tests by the loops' indexes too)
    alg::Facts path_facts(Value range, const mem::MemState& st, bool indexed) const {
        alg::Facts all = with_signed(with_accesses(st, range));
        if (!indexed) return all;
        SmallVec<alg::Fact, 32> v;
        conds_.to_vector(v);
        for (const alg::Fact& f : v)
            if (f.kind == alg::FactKind::Cond)
                if (const Value c = by_index(f.a); c != f.a && c.is_expr()) all = all.with_cond(c);
        for (const InStep& x : in_step_)
            if (!x.below.nil()) all = all.with_cond(x.below);
        return all;
    }
    // (r12) bytes, the calldata's or a call's, are what a word of memory is
    // that the trace makes places of (asked: the read as the trace has it) - an
    // offset, a length in a structure the code copied -, and no check says the
    // size of: the word is left memory's. Below 2^64 in those places as any word
    // of memory is (Top::Memory), it would be a word given unchecked there, each
    // place made of it anywhere, and what the walk knows lost past the first
    // write (c00686: an array's length, written where the array was allocated,
    // read back for its copy). Its variable says it at the end, once the
    // places read the variable: given_offsets.
    // But in a test that bounds it, and in the line that sets a variable a test
    // bounds, it is read so first: the test is one of the word given then, which
    // is a small word where every position made of it is reached past one
    // (checked_words, looked for again after this pass) - and its other reads
    // follow, the next round.
    bool kept_place(Value asked, Value range, Value bytes) const {
        if (offsets || alg::exact_memory() || range[1] != Value::small(32)) return false;
        const std::optional<Value> word = mem::as_word(bytes);
        if (!word || !alg::unchecked(*word)) return false;
        if (!places_) places_ = place_words(trace_);
        const auto has = [&](Value v) { return !v.nil() && std::binary_search(places_->begin(), places_->end(), v.raw()); };
        if (!has(asked) && !has(mk(Op::MEM, range))) return false;
        if (!asked.nil() && std::find(tested_.begin(), tested_.end(), asked) != tested_.end()) return false;
        if (!asked.nil() && !set_.nil() && set_[1] == asked) {
            if (!bounded_) bounded_ = bounded_names(trace_);
            if (std::binary_search(bounded_->begin(), bounded_->end(), set_[0].raw())) return false;
        }
        run_flags().kept_places = true;
        return true;
    }
    Value set_;                  // (the line read where it sets a variable: kept_place)
    SmallVec<Value, 4> tested_;  // (the words of memory the test read bounds below 2^64)
    // the test cond with what it reads, those words read as what they are
    Value test(Value cond, const mem::MemState& st) {
        tested_.clear();
        if (cond.has_flags(F_MEM))
            small_by(cond, [&](Value x) {
                if (x.is(Op::MEM, 1)) tested_.push_back(x);
            });
        const Value r = reads(cond, Pos::Word, st);
        tested_.clear();
        return r;
    }
    // (r12) what holds at a read of range (copies.cpp): the floors, every test
    // of the path, where the accesses that ran were
    ReadFacts path_facts(const mem::MemState& st) const {
        return [this, &st](Value range) { return with_signed(with_accesses(st, range)); };
    }
    // (r12) Bytes r two parts of which are what one buffer holds - its whole
    // words, then the rest of it, read where they were copied from: a call's input
    // read while the loop that copies its words was a loop still, `mem[p len F],
    // mem[q + F len n - F]` -, as the bytes known of that buffer. What memory holds
    // from p on and from q on, n bytes, is the same: the second part is the rest
    // of the first range too.
    static Value one_buffer(Value r, const mem::MemState& st) {
        SmallVec<Value, 8> parts;
        bool changed = false;
        for (const Value b : r.args()) {
            const Value a = parts.empty() ? Value() : parts.back();
            if (!a.nil() && a.is(Op::MEM, 1) && b.is(Op::MEM, 1) && a[0].is(Op::RANGE, 2) && b[0].is(Op::RANGE, 2) && !a[0][1].is_int()) {
                const Value n = alg::add(a[0][1], b[0][1]), q = alg::sub(b[0][0], a[0][1]);
                const std::optional<Value> x = q == a[0][0] ? std::nullopt : st.read(mem::make_range(a[0][0], n));
                if (x && st.read(mem::make_range(q, n)) == x && mem::width_of(*x) == n) {
                    parts.pop_back();
                    parts.push_back(*x);
                    changed = true;
                    continue;
                }
            }
            parts.push_back(b);
        }
        return changed ? mem::concat(parts.span()) : r;
    }
    // (r12) A copy of memory as long as something says, r, read with every
    // test of the path - as the loop that copied it word by word is
    // (word_copied): `mem[p len n] = mem[q len n]` past the decoder's test that
    // the n bytes are within the data a call returned is a copy of those. Where
    // they are the bytes of one source, no memory's; NIL: they aren't, or the
    // read is that already. Their place and their length keep the names the code
    // gave them, as in the bytes reread: the copy goes once nothing reads it, and a
    // string they are the bytes of, in a call's data, is measured by a word -
    // `Array(len=_267, data=ext_call.return_data[_266 + 32 len _267])`.
    Value copied_from(Value r, const mem::MemState& st) const {
        if (conds_.empty() || run_flags().msize || !r.is(Op::SETMEM, 2) || !r[1].is(Op::MEM, 1)) return Value();
        const Value range = r[1][0];
        if (!range.is(Op::RANGE, 2) || range[1].is_int() || range.has_flags(F_MEM | F_MSIZE)) return Value();
        const alg::Facts all = with_conds(st.facts());
        const std::optional<Value> v = st.read(range, nullptr, &all);
        if (!v || v->has_flags(F_MEM | F_MSIZE) || v->is(Op::DATA) || mem::width_of(*v) != range[1]) return Value();
        std::vector<u32> ids;
        MemoSet<Value> seen;
        tmp_ids(*v, ids, seen);
        keep(ids);
        const Value z = mk(Op::SETMEM, r[0], *v);
        cx().pcs.inherit(z, r);
        return z;
    }
    // (r12) A copy that goes on past its first word, `mem[d] = mem[s]`, then
    // `mem[d + 32 len n - 32] = mem[s + 32 len n - 32]`, n at least 32 - a library's
    // own copy, the other arm the n < 32 bytes at once -: the copy of the n bytes at s
    // whole, where they are one piece here. The word at d is s's first one already, so
    // writing it again changes nothing. The calldata an old compiler copied to s, from
    // a place no test bounds, is the calldata's as a whole alone: past its first byte
    // no place of it is known not to wrap (the order's bytes that Wyvern hashes).
    Value from_first_word(Value l, const mem::MemState& st) const {
        if (!l.is(Op::SETMEM, 2) || !l[0].is(Op::RANGE, 2) || !l[1].is(Op::MEM, 1) || !l[1][0].is(Op::RANGE, 2)) return Value();
        const Value n = l[0][1], word = Value::small(32);
        if (n.is_int() || l[1][0][1] != n) return Value();
        const Value d = alg::sub(l[0][0], word), s = alg::sub(l[1][0][0], word), all = alg::add(n, word);
        bool whole = false;
        for (const auto& p : st.pieces()) whole = whole || (p.range[0] == s && p.range[1] == all && !p.value.has_flags(F_MEM));
        if (!whole) return Value();
        const std::optional<Value> there = st.read_word(mem::make_range(d, word));
        if (!there || there->has_flags(F_MEM)) return Value();
        const Value from = mem::make_range(s, word);
        const alg::Facts tests = with_accesses(st, from);
        const std::optional<Value> first = st.read_word(from, nullptr, &tests);
        if (!first || *first != *there) return Value();
        const Value r = mk(Op::SETMEM, mem::make_range(d, all), mk(Op::MEM, mem::make_range(s, all)));
        cx().pcs.inherit(r, l);
        return r;
    }
    // the floors (or none) with the conditions of the path, and where the
    // accesses that ran were: within what memory can be - a piece's length
    // below 2^64, its start too when it holds bytes for sure, the read's
    // own likewise (or the line doesn't run)
    alg::Facts with_accesses(const mem::MemState& st, Value range) const {
        alg::Facts both = with_conds(st.facts());
        const Value top = alg::mul(Value::small(i64(1) << 62), Value::small(4));
        u32 added = 0;
        auto below = [&](Value x) {
            if (x.is_int() || added >= 16) return;
            both = both.with_cond(mk(Op::LT, x, top));
            ++added;
        };
        for (const auto& p : st.pieces()) {
            below(p.range[1]);
            if (p.range[1].is_small() && p.range[1].small_val() > 0) below(p.range[0]);
        }
        below(range[1]);
        if (range[1].is_small() && range[1].small_val() > 0) below(range[0]);
        return both;
    }
    // (r11) r with what the signed tests of the path say of a word as
    // unsigned ones: at least a constant that isn't negative - `x >=' c`,
    // `x >' c`, or `x <' c`, `x <=' c` not holding - the word isn't negative
    // either: below 2^255, and at least c. (The facts' own bounds read a
    // signed test only where the word's range is below 2^255 already; an
    // ABI decoder's `require len >=' 160`, len a word of calldata, bounds
    // nothing there.) For the reads the path's tests place - the bytes at
    // a merge variable's place, a field of a copy of calldata -, not what
    // the lines' conditions simplify with.
    alg::Facts with_signed(alg::Facts r) const {
        SmallVec<alg::Fact, 32> v;
        conds_.to_vector(v);
        const Value top = EvmInt::pow2(255).value();
        for (const alg::Fact& f : v) {
            if (f.kind != alg::FactKind::Cond) continue;
            Value c = f.a;
            bool neg = false;
            while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
                neg ^= c.is(Op::ISZERO, 1);
                c = c[0];
            }
            if (!c.is_expr() || c.size() != 2) continue;
            Op op = c.op();
            if (op != Op::SLT && op != Op::SLE && op != Op::SGT && op != Op::SGE) continue;
            Value a = c[0], b = c[1];
            if (a.is_int() && !b.is_int()) {
                // (c <' x is x >' c)
                std::swap(a, b);
                op = op == Op::SLT ? Op::SGT : op == Op::SGT ? Op::SLT : op == Op::SLE ? Op::SGE : Op::SLE;
            }
            if (neg) op = op == Op::SLT ? Op::SGE : op == Op::SGE ? Op::SLT : op == Op::SGT ? Op::SLE : Op::SGT;
            if ((op != Op::SGE && op != Op::SGT) || a.is_int() || !b.is_small() || b.small_val() < 0) continue;
            r = r.with_cond(mk(op == Op::SGE ? Op::GE : Op::GT, a, b)).with_cond(mk(Op::LT, a, top));
        }
        return r;
    }
    // range (at a constant place, 32 bytes at most) is a word, or the low
    // bytes of one, of a copy of calldata st holds at a constant place: at
    // or past its start, its end a whole number of words from it
    static bool copied_word(const mem::MemState& st, Value range) {
        const i64 lo = range[0].small_val(), hi = lo + range[1].small_val();
        for (const auto& p : st.pieces())
            if (p.value.is(Op::CALLDATA_BYTES, 2) && p.range[0].is_small() && p.range[0].small_val() >= 0 &&
                lo >= p.range[0].small_val() && (hi - p.range[0].small_val()) % 32 == 0)
                return true;
        return false;
    }
    // - noted: given_offsets
    bool left_pointer(Value range) const {
        if (!pointer_place(range)) return false;
        run_flags().kept_places = true;
        return true;
    }
    // the bytes of range (at a constant place) are in a word the trace uses
    // as a pointer
    bool pointer_place(Value range) const {
        const u64 lo = u64(range[0].small_val()), hi = lo + u64(range[1].small_val());
        for (u64 w : pointer_words_)
            if (w < hi && lo < w + 32) return true;
        return false;
    }
    // v is a word, or bytes, of the calldata alone (as it is, sized or
    // masked)
    static bool calldata_alone(Value v) {
        while (v.is(Op::SIZED, 2) || v.is(Op::MASK_SHL, 4)) v = v.is(Op::SIZED, 2) ? v[1] : v[3];
        return v.is(Op::CALLDATALOAD, 1) || v.is(Op::CALLDATA_BYTES, 2);
    }
    // the floors (or none) with the conditions of the path
    alg::Facts with_conds(const alg::Facts* base) const { return with_all(base ? *base : alg::Facts{}, conds_); }
    static alg::Facts with_all(alg::Facts r, const alg::Facts& conds) {
        SmallVec<alg::Fact, 32> v;
        conds.to_vector(v);
        for (const alg::Fact& f : v) r = r.with(f);
        return r;
    }
    // (r7) the floors with the conditions of the path that fix a word to a
    // number (x == c)
    alg::Facts with_equalities(const alg::Facts* base) const {
        alg::Facts r = base ? *base : alg::Facts{};
        SmallVec<alg::Fact, 32> v;
        conds_.to_vector(v);
        for (const alg::Fact& f : v) {
            if (f.kind != alg::FactKind::Cond) continue;
            for (const alg::CondBound& b : alg::cond_bounds(f.a)) {
                const alg::Range rg = b.range();
                if (rg.lo == rg.hi) {
                    r = r.with(f);
                    break;
                }
            }
        }
        return r;
    }
    // the floors with the conditions of the path that bound a word the
    // contract is given from below - a length checked at least 2 - and read
    // nothing else (its calldata, its context: the same wherever they are
    // read; r12: a call's result, the size of what it returned - what a
    // later call changes, kept_conditions drops): a write past a buffer of
    // that length misses the buffer's words by them - `mem[p +
    // ceil32(return_data.size)] = x` past `require return_data.size >=' 96`
    // the three words returned at p. (A length checked from above: its words below 2^64 are the
    // small words' - simplify_trace's - where the check is before any
    // position reads it; used past that, they resolve the free pointer into
    // the sum of the lengths allocated, and keep a call's output where the
    // reads of the data written past it can't place it.)
    alg::Facts with_lower_bounds(const alg::Facts& base) const {
        static const EvmInt top = EvmInt::pow2(256) - EvmInt(1), half = EvmInt::pow2(255) - EvmInt(1);
        alg::Facts r = base;
        SmallVec<alg::Fact, 32> v;
        conds_.to_vector(v);
        for (const alg::Fact& f : v) {
            if (f.kind != alg::FactKind::Cond) continue;
            const EffectSummary& s = summary(f.a);
            if (s.reads_any || (s.reads & ~(S_CALLDATA | S_CTX | S_CALLRES))) continue;
            bool below = false;
            for (const alg::CondBound& b : alg::cond_bounds(f.a)) {
                const alg::Range rg = b.range();
                if (rg.lo.sign() <= 0) continue;
                below = below || rg.hi == top || rg.hi == half;
                // (r12: a length of which one less is checked from above, `n - 1 <=
                // 2^64 - 1`: at least 1 - an array made with the others' elements but
                // the first -, that part of it alone)
                if (rg.hi == EvmInt::pow2(64) && rg.lo == EvmInt(1)) r = r.with(mk(Op::GE, b.x, Value::small(1)), true);
            }
            if (below) r = r.with(f);
        }
        return r;
    }
    // the path's conditions with cond (holds) or its negation, kMaxConds at
    // most (the oldest dropped: fewer facts are as sound); a constant says
    // nothing (where it is false the branch never runs, and a false fact
    // decides anything)
    static constexpr usize kMaxConds = 48;
    static alg::Facts with_cond(const alg::Facts& c, Value cond, bool holds) {
        if (cond.is_int() || cond.is_bool() || cond.is_none()) return c;
        alg::Facts r = c.with(cond, holds);
        if (const Value x = said_besides(cond, holds, c); !x.nil()) r = r.with(x, true);
        if (r.size() <= kMaxConds) return r;
        SmallVec<alg::Fact, 32> v;
        r.to_vector(v);
        return alg::Facts::from(std::span<const alg::Fact>(v.data() + (v.size() - kMaxConds), kMaxConds));
    }
    // (r12) The least and the most the place p of a line's bytes is, where the
    // tests of the path say it: p is k * a + rest, a the smaller side of a test
    // that holds - `idx - start < n` before `arr[idx - start] = x`, `t - 1 < n`
    // before `mem[t + 159 len 1]` -, whose larger side is below 2^64. The place is k
    // times the word of a, plus the rest, mod 2^256, whatever words a is made of;
    // that word is below the test's other side and the rest a sum of positions, so
    // nothing wraps: it is at least what the rest is, and k times the least a is
    // (`t <= n` for `t - 1 < n` where t isn't 0).
    std::optional<std::pair<EvmInt, EvmInt>> place_by_tests(Value p, const alg::Facts& fl) const {
        if (p.is_int() || conds_.empty() || p.has_flags(F_MSIZE)) return std::nullopt;
        static const EvmInt top = EvmInt::pow2(64);
        SmallVec<alg::Fact, 32> v;
        conds_.to_vector(v);
        std::optional<alg::Facts> all;
        Value rest = p;
        EvmInt least(0), most(0);
        bool any = false;
        for (usize i = v.size(); i-- > 0 && !rest.is_int();) {
            if (v[i].kind != alg::FactKind::Cond) continue;
            Value c = v[i].a;
            bool holds = true;
            while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
                holds ^= c.is(Op::ISZERO, 1);
                c = c[0];
            }
            if (!(c.is(Op::LT, 2) || c.is(Op::LE, 2) || c.is(Op::GT, 2) || c.is(Op::GE, 2))) continue;
            const bool less = c.is(Op::LT) || c.is(Op::LE);
            Value a = c[less ? 0 : 1], b = c[less ? 1 : 0];
            bool strict = c.is(Op::LT) || c.is(Op::GT);
            if (!holds) {
                std::swap(a, b);
                strict = !strict;
            }
            const alg::Linear la = alg::linear(a);
            if (la.terms.empty()) continue;
            const alg::Linear lp = alg::linear(rest);
            const Value cp = lp.coeff_of(la.terms[0].term), ca = la.terms[0].coeff;
            if (!cp.is_small() || !ca.is_small() || cp.small_val() == 0 || cp.small_val() % ca.small_val() != 0) continue;
            const i64 k = cp.small_val() / ca.small_val();
            if (k <= 0 || k > (i64(1) << 32)) continue;
            const Value left = alg::sub(rest, alg::mul(Value::small(k), a));
            if (alg::linear(left).terms.size() + la.terms.size() != lp.terms.size()) continue;
            if (!all) all = with_all(fl, conds_);
            const EvmInt high = alg::range(b, alg::Top::Word, &*all).hi - EvmInt(strict ? 1 : 0);
            if (!(high < top)) continue;
            least += EvmInt(k) * alg::range(a, alg::Top::Word, &*all).lo;
            most += EvmInt(k) * high;
            rest = left;
            any = true;
        }
        if (!any) return std::nullopt;
        const alg::Range r = alg::int_range(rest, alg::Top::Memory, &fl);
        if (r.lo.sign() < 0 || !(r.hi < EvmInt::pow2(128))) return std::nullopt;
        // (nothing where the floors say as much: a pointer that an allocation's test
        // is about - each write with facts of its own would be compared anew)
        const alg::Range known = alg::int_range(p, alg::Top::Memory, &fl);
        if (known.lo.sign() >= 0 && known.hi < EvmInt::pow2(256) && !(known.lo < r.lo + least)) return std::nullopt;
        return std::pair{r.lo + least, r.hi + most};
    }
    // the facts of before a write at `range` with what the tests say of its place
    alg::Facts with_place(const alg::Facts& fl, Value range) const {
        if (!kToldPlaces || !range.is(Op::RANGE, 2)) return fl;
        const auto b = place_by_tests(range[0], fl);
        if (!b) return fl;
        return fl.with_cond(mk(Op::GE, range[0], b->first.value())).with_cond(mk(Op::LE, range[0], b->second.value()));
    }
    // (a write that was made had as many bytes as gas pays for: fewer than 2^64)
    void write_made(Value range) {
        if (!kToldPlaces || !range.is(Op::RANGE, 2) || range[1].is_int() || range[1].has_flags(F_MEM | F_MSIZE)) return;
        static const EvmInt top = EvmInt::pow2(64);
        if (alg::range(range[1]).hi < top) return;
        conds_ = with_cond(conds_, mk(Op::LT, range[1], top.value()), true);
    }
    Value line_reads(Value l, const mem::MemState& st) {
        set_ = l.is(Op::SETVAR, 2) ? l : Value();
        const Value r = map_line_exprs(l, [&](Value e, Pos pos) { return reads(e, pos, st); });
        set_ = Value();
        return r;
    }
    // (r12, given_offsets) e with what it reads, where a value stands, inside a
    // copy of what a call returned (or of the calldata) as those bytes: `if
    // mem[_4 + 32] != 1`, `return mem[_4 + _7 + 32 len _8]`. Not in a place
    // (its words have their names by then, or are the place's own).
    Value told(Value e, Pos pos, const mem::MemState& st) const {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM) || e.is(Op::RANGE)) return e;
        if (e.is(Op::MEM, 1)) {
            const Value at = as_sums(e[0]);
            std::optional<Value> v = copied_bytes(at, st, path_facts(st), true);
            // (as many bytes as the trace says: their number by its name)
            if (v && at.is(Op::RANGE, 2) && at[1] != e[0][1] && v->args().back() == at[1]) {
                SmallVec<Value, 4> parts(v->args());
                parts.back() = e[0][1];
                v = mk(v->op(), parts.span());
            }
            if (v && pos == Pos::Word) v = mem::as_word(*v);
            return v && !v->has_flags(F_MEM) ? *v : e;
        }
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (u32 i = 0; i < e.size(); ++i) {
            args.push_back(told(e[i], e.is_list() ? pos : operand_pos(e.op(), i, e.size()), st));
            changed |= args.back() != e[i];
        }
        if (!changed) return e;
        return e.is_list() ? mk_list(args.span(), ListKind(e.node()->op)) : mk_like_checked(e, args.span());
    }
    // (r12, given_offsets) The names the last passes gave sums, each with the sum
    // it is here, by no such name: `_108 = ceil32(return_data.size) +
    // ceil32(_3)`. A place made of one, `mem[_108 + 256]`, is compared with the
    // others as the rounds compared it, before the name was made.
    std::vector<std::pair<Value, Value>> sums_;
    Value as_sums(Value e) const {
        if (sums_.empty() || !e.has_flags(F_VAR)) return e;
        SmallVec<Value, 32> from, to;
        for (const auto& [name, sum] : sums_) {
            from.push_back(name);
            to.push_back(sum);
        }
        return substitute(e, from.span(), to.span());
    }
    // those a line changes, or what they are made of
    void drop_sums(const EffectSummary& w) {
        if (sums_.empty() || !w.writes) return;
        std::erase_if(sums_, [&](const std::pair<Value, Value>& s) {
            if ((w.writes & S_VARS) && ((w.writes_any & S_VARS) || w.var_writes.nil())) return true;
            if (w.writes & S_VARS)
                for (Value n : w.var_writes.args())
                    if (n == s.first) return true;
            return changes(w, summary(s.second));
        });
    }
    // The line l with what it reads told, its places as the trace writes them;
    // the walk moves over it as the sums its names are. (An IF's and a loop's
    // lines are walked in its walk: `line`.)
    Value told_line(Value l, mem::MemState& st, alg::Facts& fl, Value trace, u32 i) {
        if (!l.is_expr()) return l;
        // (a loop's head is met again: what its lines change isn't what it was)
        if (l.is(Op::WHILE)) drop_sums(summary(l));
        if (l.is(Op::LABEL) || l.is(Op::LOOP_PATH)) sums_.clear();
        const Value shown = map_line_exprs(l, [&](Value e, Pos pos) { return told(e, pos, st); });
        const Value x = map_line_exprs(l, [&](Value e, Pos) { return as_sums(e); });
        const Value r = line(x, st, fl, trace, i);
        drop_sums(summary(l));
        if (l.is(Op::SETVAR, 2) && l[0].is_name() && x[1].is_expr() && !x[1].has_flags(F_MEM | F_MSIZE) && !reads_name(x[1], l[0]) &&
            (x[1].is(Op::ADD) || x[1].is(Op::MUL) || x[1].is(Op::MASK_SHL) || x[1].is(Op::MIN) || x[1].is(Op::MAX)))
            sums_.push_back({l[0], x[1]});
        Value out = shown;
        if (l.is(Op::IF) || l.is(Op::MERGED_IF) || l.is(Op::WHILE) || l.is(Op::LOOP_PATH)) {
            if (!r.is(l.op()) || r.size() != l.size()) return r;
            SmallVec<Value, 4> args;
            for (u32 k = 0; k < l.size(); ++k) {
                Value a = shown[k];
                if (arg_kind(l.op(), k) == Arg::Trace) a = r[k];
                // (a loop's test: with what holds at every turn)
                else if (l.is(Op::WHILE) && k == 0) a = r[0] == x[0] ? l[0] : r[0];
                args.push_back(a);
            }
            out = mk_like(l, args.span());
        } else if (l.is(Op::SETVAR, 2) && shown[1].is(Op::MEM, 1) && r.is(Op::SETVAR, 2) &&
                   (r[1].is(Op::CALLDATALOAD, 1) || r[1].is(Op::RETURNDATA_BYTES, 3))) {
            // (a word at a constant place: the walk's own)
            out = mk(Op::SETVAR, l[0], r[1]);
        }
        if (out != l) cx().pcs.inherit(out, l);
        return out;
    }

    Value line(Value l, mem::MemState& st, alg::Facts& fl, Value trace, u32 i) {
        if (!l.is_expr()) return l;
        // (past a check that only one arm of a join gets past: its merge
        // variables' values in that arm - arm_decision)
        if (!subst_from_.empty()) {
            const Value l2 = substitute(l, subst_from_.span(), subst_to_.span());
            if (l2 != l) {
                cx().pcs.inherit(l2, l);
                l = l2;
            }
        }
        // (the variables known to hold what another holds: not past a loop
        // that may set them, nor where paths join)
        if (!renames_.empty() || !copies_.empty() || !known_.empty()) {
            if (l.is(Op::WHILE)) drop_renames(summary(l));
            if (l.is(Op::LABEL) || l.is(Op::LOOP_PATH)) {
                renames_.clear();
                copies_.clear();
                known_.clear();
            }
        }
        // (r6 47) the line reads the names of each class of those - names
        // known to hold one value - as the newest of the class: one name for
        // one value in the trace, so that what was written through one and
        // what is written or read through the other are the same bytes for
        // the decisions about places (`_558 = mem[64]` where `_555` holds
        // the word: `mem[_555 + 100] = 32` writes past the piece at `_558`
        // when it reads `mem[_558 + 100] = 32`)
        // (r12: not in the last walk - the names are those the naming chose)
        if (!renames_.empty() && !held) {
            const Value l2 = map_line_exprs(l, [&](Value e, Pos) { return as_newest(e); });
            if (l2 != l) {
                cx().pcs.inherit(l2, l);
                l = l2;
            }
        }
        // (r6 49) - and a variable known to be such a name plus a constant
        // (Rel::base: a join's `_1788`, mem[64] + 90 on both paths, past the
        // write of the word that `_1852` read again) as that name plus the
        // constant: what was written through the one and what is written
        // or read through the other are placed alike (the encoding's words
        // written at `_1788 + 1135`, its length at `_1852 + 1193`, its hash
        // read at `_1852 + 1225`: `_1852 + 1225` both)
        if (!rels_.empty() && !held) {
            const Value l2 = map_line_exprs(l, [&](Value e, Pos) { return as_base(e); });
            if (l2 != l) {
                cx().pcs.inherit(l2, l);
                l = l2;
            }
        }
        // (r8) - and a variable set to the read of a word a name holds, as
        // that name (copies_: the pieces are at the name the word holds;
        // last - the names the relations above put in too)
        if (!copies_.empty() && !held) {
            const Value l2 = map_line_exprs(l, [&](Value e, Pos) { return as_copied(e); });
            if (l2 != l) {
                cx().pcs.inherit(l2, l);
                l = l2;
            }
        }
        // (r12, a hypothesis' walk) - and one set to a word of memory it
        // knows as that value (known_)
        if (!known_.empty()) {
            const Value l2 = map_line_exprs(l, [&](Value e, Pos) { return as_known(e); });
            if (l2 != l) {
                cx().pcs.inherit(l2, l);
                l = l2;
            }
        }
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                Value cond = read_under(test(l[0], st), st, true);
                // (r7) the snapshots of the struct words an arm's stores call
                // for, taken before the IF and held by the words: both arms
                // hold the name, the join keeps it (one arm's own snapshot,
                // the other's value: the word forgotten where they join -
                // c00989's fee kept in a struct across the payment's branch);
                // set right before the IF (pre_snaps: the walk puts them there)
                SmallVec<Value, 4> pre_snaps;
                if (l.size() == 3) {
                    snapshot(st, summary(l), true);
                    for (Value x : snaps_) pre_snaps.push_back(x);
                    snaps_.clear();
                }
                // (r10: what the test reads of what is known)
                note_reads(st, summary(cond));
                alg::Facts ft = fl, fe = fl;
                mem::MemState st_t = constrained(st, cond), st_e = constrained(st, alg::iszero(cond));
                st_t.set_facts(&ft);
                st_e.set_facts(&fe);
                const auto rn0 = renames_;
                const auto cp0 = copies_;
                const auto kn0 = known_;
                const auto rl0 = rels_;
                const alg::Facts c0 = conds_;
                // (an arm's values taken in a branch: past the IF only when
                // that branch is the one that goes on - arm_decision)
                const SmallVec<Value, 4> sf0 = subst_from_, stt0 = subst_to_;
                const Value se0 = subst_end_;
                // (the path's writes, its named conditions, its last call:
                // each branch from those before the IF - returned_word)
                const std::vector<mem::MemWrite> w0 = writes_;
                const alg::Facts n0 = nconds_;
                const i64 lc0 = last_call_;
                const Value ncond = named_reads(cond, st);
                const bool nc = ncond != cond && !ncond.has_flags(F_MEM);
                conds_ = with_cond(c0, cond, true);
                if (nc) nconds_ = with_cond(n0, ncond, true);
                // (r11: the state the arms begin with - a write of bytes
                // that were there then is the copy, the SETMEM's)
                const mem::MemState* const entry0 = arm_entry_;
                arm_entry_ = &st;
                // (the names each arm's walk makes: [m0, m1) the first's,
                // [m1, m2) the second's - join_names)
                const u32 m0 = fresh_names_.mark();
                std::vector<Watched> watched0;
                if (watch_) watched0 = *watch_;
                Value t = walk(l[1], st_t, ft);
                if (watch_ && ends(t)) *watch_ = watched0;  // (no way back)
                const u32 m1 = fresh_names_.mark();
                const std::vector<mem::MemWrite> w_t = std::move(writes_);
                const alg::Facts n_t = nconds_;
                const i64 lc_t = last_call_;
                writes_ = w0;
                nconds_ = n0;
                last_call_ = lc0;
                const alg::Facts ct = conds_;
                const SmallVec<Value, 4> sf_t = subst_from_, stt_t = subst_to_;
                const Value se_t = subst_end_;
                subst_from_ = sf0;
                subst_to_ = stt0;
                subst_end_ = se0;
                renames_ = rn0;
                copies_ = cp0;
                auto kn_t = std::move(known_);
                known_ = kn0;
                const auto rel_t = rels_;
                rels_ = rl0;
                conds_ = with_cond(c0, cond, false);
                if (nc) nconds_ = with_cond(n0, ncond, false);
                if (watch_) watched0 = *watch_;
                Value e = walk(l[2], st_e, fe);
                if (watch_ && ends(e)) *watch_ = watched0;
                arm_entry_ = entry0;
                const u32 m2 = fresh_names_.mark();
                const std::vector<mem::MemWrite> w_e = std::move(writes_);
                const alg::Facts n_e = nconds_;
                const i64 lc_e = last_call_;
                const alg::Facts ce = conds_;
                const SmallVec<Value, 4> sf_e = subst_from_, stt_e = subst_to_;
                const Value se_e = subst_end_;
                subst_from_ = sf0;
                subst_to_ = stt0;
                subst_end_ = se0;
                renames_ = rn0;
                copies_ = cp0;
                auto kn_e = std::move(known_);
                known_ = kn0;
                const auto rel_e = rels_;
                drop_renames(summary(l));
                // (those of before the IF both branches that go on leave as
                // they are: not set, the word not written)
                {
                    std::vector<Rel> kept;
                    const bool tg = !ends(t), eg = !ends(e);
                    for (const Rel& r : rl0) {
                        auto has = [&](const std::vector<Rel>& v) {
                            for (const Rel& x : v)
                                if (x.name == r.name && x.word == r.word && x.k == r.k && x.base == r.base) return true;
                            return false;
                        };
                        if ((!tg || has(rel_t)) && (!eg || has(rel_e))) kept.push_back(r);
                    }
                    rels_ = std::move(kept);
                }
                const bool t_ends = ends(t), e_ends = ends(e);
                conds_ = c0;
                // (those of the branch that goes on; of both where they
                // agree - the writes where neither branch changed them)
                if (t_ends && !e_ends) {
                    writes_ = std::move(w_e);
                    nconds_ = n_e;
                    last_call_ = lc_e;
                } else if (e_ends && !t_ends) {
                    writes_ = std::move(w_t);
                    nconds_ = n_t;
                    last_call_ = lc_t;
                } else {
                    writes_ = !t_ends && same_writes(w_t, w0) && same_writes(w_e, w0) ? w0 : std::vector<mem::MemWrite>{};
                    nconds_ = t_ends ? n0 : kept_conditions(n0, l);
                    last_call_ = t_ends ? lc0 : lc_t == lc_e ? lc_t : -2;
                }
                if (t_ends && !e_ends) {
                    st = std::move(st_e);
                    fl = fe;
                    known_ = std::move(kn_e);
                    conds_ = ce;
                    subst_from_ = sf_e;
                    subst_to_ = stt_e;
                    subst_end_ = se_e;
                } else if (e_ends && !t_ends) {
                    st = std::move(st_t);
                    fl = ft;
                    known_ = std::move(kn_t);
                    conds_ = ct;
                    subst_from_ = sf_t;
                    subst_to_ = stt_t;
                    subst_end_ = se_t;
                } else if (!t_ends && !e_ends) {
                    // (r12) what the arms leave at the places of their
                    // merge variables (joined.hpp): the state's facts past
                    // the join, the words of a value each a name
                    const Value t0 = t, e0 = e;
                    const Joined joined = join_places(trace, i, t, e, cond, st_t, st_e, ft, fe, m0, m1, m2);
                    // (and where they say nothing of a variable's place, an
                    // arm that a check past the join decides)
                    arm_decision(trace, i, t0, e0, st_t, st_e, ft, fe, ct, ce, rel_t, rel_e, joined);
                    std::vector<Rel> made;
                    join_rels(t, e, st_t, st_e, made);
                    for (const Rel& r : made) rels_.push_back(r);
                    std::vector<std::pair<Value, Value>> flags;
                    zero_flags(st_t, st_e, cond, flags);
                    // (r8) the words each arm leaves with a value of its
                    // own: a name each sets to its word - join_names
                    SmallVec<JoinName, 8> names;
                    join_names(trace, i, t, e, st_t, st_e, ft, fe, names, m0, m1, m2);
                    // (r12: what holds where each arm ends)
                    std::optional<alg::Facts> pt, pe;
                    st_t.meet(st_e, [&](bool ours) -> const alg::Facts& {
                        std::optional<alg::Facts>& f = ours ? pt : pe;
                        if (!f) f = with_all(ours ? ft : fe, ours ? ct : ce);
                        return *f;
                    });
                    for (const Joined::Fact& f : joined.facts) st_t.place(f.range, f.bytes, f.below);
                    hold_rels(made, st_t);
                    for (const Joined::Shift& x : joined.shifts) {
                        rels_.push_back(Rel{x.name, 0, x.add, x.base});
                        if (std::none_of(made.begin(), made.end(), [&](const Rel& r) { return r.name == x.name; }))
                            hold_rels({&rels_.back(), 1}, st_t);
                    }
                    for (const Joined::Miss& m : joined.misses) st_t.note_loss(m.range, m.bytes, m.other);
                    // (r11) the words at constant places both arms hold the
                    // same that weren't there before the if: each arm's own
                    // write - no one write a copy could be told from (the
                    // SETMEM's before_arm)
                    if (!shadow_)
                        for (const auto& p : st_t.pieces())
                            if (p.range[0].is_small() && p.range[1].is_small() && !st.holds(p.range, p.value))
                                joined_.insert(join_key(p.range, p.value));
                    // (r12: a variable that is a word on both paths holds it: the
                    // lines after read the variable, one name for the places the
                    // word and the variable are each the start of)
                    for (const Rel& r : made)
                        if (r.k == Value::small(0)) st_t.alias(r.name, mk(Op::MEM, word_range_of(r.word)));
                    st = std::move(st_t);
                    fl = floor_join(fl, fl, ft, fe);
                    conds_ = kept_conditions(c0, l);
                    st.set_facts(&fl);
                    for (const auto& [range, value] : flags) st.write(range, value);
                    for (const JoinName& n : names) {
                        const std::optional<Value> known = st.read(n.range);
                        if (known && !known->has_flags(F_MEM)) continue;
                        st.put(n.range, n.name);
                    }
                }
                st.set_facts(&fl);
                Value r = mk_like(l, std::span<const Value>({cond, t, e}));
                cx().pcs.inherit(r, l);
                for (Value x : pre_snaps) snaps_.push_back(x);
                return r;
            }
            case Op::WHILE: {
                // (an iteration doesn't begin where the arm around it did)
                const mem::MemState* const entry0 = arm_entry_;
                arm_entry_ = nullptr;
                Value sv = map_line_exprs(mk(Op::CONTINUE, l[2], l[3]), [&](Value e, Pos pos) { return reads(e, pos, st); });
                std::vector<Rel> exit_rels;
                // (r8: what a copy in words leaves where it wrote - word_copied)
                mem::MemWrite copied{Value(), Value()};
                // (r12: the arrays it fills with a function of its index -
                // rows.hpp -, those of before it that it leaves)
                Rows rows;
                bool rowed = false;
                std::vector<mem::MemState::Piece> rows_kept;
                // at its head (any iteration): the floors no iteration
                // changes, what it changes forgotten
                {
                    // (what its lines write decided with the floors of the
                    // variables its body sets too: floor_loop_inside - and
                    // with the conditions of the path that no iteration
                    // changes, true at each of its lines: a write at the
                    // free pointer, at least 64 * n + 192, misses the word at
                    // 32 * n + 192 where n >= 2 was checked - the router's
                    // amounts[0] past its loop of the pairs' reserves)
                    // (r8: the loop with its variables' start values as
                    // they read here - a start made of a word a name holds
                    // is made of that name, as the pieces written through
                    // the word are: `u = mem[64] + 32` where the word is a
                    // join's `_3` starts at `_3 + 32`, past what was
                    // written at `_3`)
                    const Value lw = sv[1] == l[3] ? l : mk(Op::WHILE, l[0], l[1], l[2], sv[1]);
                    copied = word_copied(lw, st, fl);
                    if (copied.range.nil()) copied = filled(lw, st, fl);
                    if (copied.range.nil()) rowed = loop_rows(lw, st, fl, rows, rows_kept);
                    const alg::Facts in = floor_loop_inside(fl, lw);
                    drop_loop_rels(lw, in, &st);
                    loop_rels(lw, st, in, exit_rels);
                    const alg::Facts fl0 = fl;
                    fl = floor_loop(fl, lw);
                    alg::Facts in_c = in;
                    {
                        SmallVec<alg::Fact, 32> v;
                        kept_conditions(conds_, l).to_vector(v);
                        for (const alg::Fact& f : v) in_c = in_c.with(f);
                    }
                    st.set_facts(&in_c);
                    snapshot(st, loops::summary(l).cont_effects);
                    // (r8) what the summary can't place left out: the
                    // hypothesis verified_head checks
                    mem::MemState hyp(st);
                    forget_loop(st, lw, fresh_, in_c, false, false, pointer_words_);
                    for (const auto& q : rows_kept) st.place(q.range, q.value, q.below, q.stride);
                    st.set_facts(&fl);
                    if (!shadow_) {
                        u32 f2 = fresh_;
                        hyp.set_facts(&in_c);
                        forget_loop(hyp, lw, f2, in_c, false, true, pointer_words_);
                        verified_head(lw, hyp, fl0, st, fl);
                        st.set_facts(&fl);
                    }
                }
                // (the loop's snapshots: before it, not before its body's
                // first line)
                std::vector<Value> head_snaps;
                head_snaps.swap(snaps_);
                mem::MemState inside(st);
                alg::Facts fin = fl;
                inside.set_facts(&fin);
                const auto rnh = renames_;
                const auto cph = copies_;
                const auto knh = known_;
                const auto rlh = rels_;
                const alg::Facts ch = kept_conditions(conds_, l);
                conds_ = ch;
                // (nothing of the path's writes past a loop's head: its
                // iterations may write anywhere they're replayed)
                writes_.clear();
                const alg::Facts nh = kept_conditions(nconds_, l);
                nconds_ = nh;
                if (summary(l).writes & S_CALLRES) last_call_ = -2;
                const usize steps0 = in_step_.size();
                if (!shadow_ && snapshots && !sources) in_step(mk(Op::WHILE, l[0], l[1], l[2], sv[1]), in_step_);
                Value cond = !held ? reads(l[0], Pos::Word, inside) : repeated->contains(l) ? l[0] : inside.held_reads(l[0], true);
                // (r12: its test holds where the body starts, as an IF's in its
                // arm - an array's element read at the loop's index, below the
                // array's length)
                conds_ = with_cond(ch, cond, true);
                // (the line of the body whose write its last iteration
                // leaves: noted where the walk puts it - last_piece)
                const std::optional<LastLine> lw = snapshots ? last_write_line(l) : std::nullopt;
                const Value mark_list0 = mark_list_, mark_line0 = mark_line_;
                const u32 mark_index0 = mark_index_;
                if (lw) {
                    mark_list_ = lw->list;
                    mark_index_ = lw->at;
                    mark_line_ = Value();
                }
                Value body = walk(l[1], inside, fin);
                in_step_.resize(steps0);
                const Value lw_line = mark_line_;
                mark_list_ = mark_list0;
                mark_index_ = mark_index0;
                mark_line_ = mark_line0;
                renames_ = rnh;
                copies_ = cph;
                known_ = knh;
                rels_ = rlh;
                arm_entry_ = entry0;
                // (its variables' values at its exit: from there on)
                for (const Rel& x : exit_rels) {
                    std::erase_if(rels_, [&](const Rel& y) { return y.name == x.name; });
                    rels_.push_back(x);
                }
                hold_rels(exit_rels, st);
                conds_ = ch;
                writes_.clear();
                nconds_ = nh;
                if (summary(l).writes & S_CALLRES) last_call_ = -2;
                snaps_.swap(head_snaps);
                Value r = mk(Op::WHILE, cond, body, l[2], sv[1]);
                cx().pcs.inherit(r, l);
                if (lw && !lw_line.nil()) last_piece(r, lw_line, st, fl);
                if (!copied.range.nil()) st.write(copied.range, copied.value);
                if (rowed)
                    for (const Row& w : rows.writes)
                        if (w.by > 0 && !w.bytes.nil())
                            st.place(mem::make_range(w.start, alg::mul(Value::small(w.by), rows.trips)), w.bytes, Value(), w.by);
                // (what its iterations may read of what is known past it)
                note_reads(st, summary(r));
                return r;
            }
            case Op::LABEL: {
                conds_ = alg::Facts{};
                rels_.clear();
                arm_entry_ = nullptr;
                writes_.clear();
                nconds_ = alg::Facts{};
                last_call_ = -2;
                Value r = line_reads(l, st);
                fl = fl.without_floors();
                forget(st, summary(r));
                EffectSummary rest;
                for (u32 j = i + 1; j < trace.size(); ++j) rest = combine(rest, summary(trace[j]), true);
                forget(st, rest);
                return r;
            }
            case Op::LOOP_PATH: {
                conds_ = alg::Facts{};
                rels_.clear();
                const mem::MemState* const entry0 = arm_entry_;
                arm_entry_ = nullptr;
                writes_.clear();
                nconds_ = alg::Facts{};
                last_call_ = -2;
                fl = fl.without_floors();
                forget(st, summary(l));
                note_reads(st, summary(l));
                mem::MemState inside(st);
                alg::Facts fin = fl;
                inside.set_facts(&fin);
                Value t = walk(l[0], inside, fin);
                conds_ = alg::Facts{};
                arm_entry_ = entry0;
                return t == l[0] ? l : mk(Op::LOOP_PATH, t, l[1]);
            }
            case Op::SETMEM: {
                const Value n = sources ? l : narrowed(l);
                Value at = related(n, st);
                if (!sources && !shadow_)
                    if (const Value x = from_first_word(at, st); !x.nil()) at = x;
                Value r = line_reads(at, st);
                if (const Value z = over_zeroes(r, st); !z.nil()) r = z;
                if (const Value z = sources || shadow_ ? Value() : copied_from(r, st); !z.nil()) r = z;
                if (sources && !offsets) r = from_source(r, st);
                // (r10) A write of the bytes its range holds - a piece of
                // that very range, that very value - changes nothing: what
                // is known stays as it is (the pieces a write there might
                // have reached, the names that hold reads). And where a
                // read left in the trace may have read those bytes since
                // they were written - the write that made them stays for it
                // - this one is the line to go: the copy of the range onto
                // itself, which the line rules drop. A frame's words saved
                // before an inner call and written back after it, `_3 =
                // mem[1280]` ... `mem[1280] = _3`: that copy as soon as
                // cleanup_vars reads `_3` as its word, when nothing is known
                // of the word - and `mem[1280] = _50` once the walk knows
                // the word holds `_50` and reads the save as it, a write no
                // line then dropped (Curve3pool's restores after each inner
                // call, 13 words written back unchanged). With no such read
                // between the two, the line stays: the first is the one the
                // backward walk drops, overwritten before anything reads it
                // (the free pointer set twice to one value, the second time
                // past the lines that read through its old value). Not where
                // msize is read: the rule keeps the copy there.
                // (r11) Bytes within one piece the state holds, the same -
                // zeroes written where a word written before has them (the
                // cleared bytes of a selector's word, lines.cpp
                // cleared_bytes): the line goes whatever read them since,
                // the write before it covering more than it. (Not bytes
                // across pieces, nor over memory nothing wrote: what the
                // writes are is how the bytes are read - a selector's word
                // then the word written after its 4 bytes is the error's
                // selector and argument, not one word and 4 bytes.)
                {
                    bool was_read = false;
                    const bool plain = !sources && !run_flags().msize && r.is(Op::SETMEM, 2) && r[0].is(Op::RANGE, 2);
                    const bool exact = plain && st.holds(r[0], r[1], &was_read);
                    const bool within = plain && !exact && !r[1].has_flags(F_MEM | F_MSIZE) && [&] {
                        const auto got = st.read(r[0]);
                        if (!got || *got != mem::sized(r[0][1], r[1])) return false;
                        for (const auto& p : st.pieces())
                            if (mem::contains(p.range, r[0], st.facts()) == Tri::True) return true;
                        return false;
                    }();
                    // (r11) With no such read, the line goes too where the
                    // bytes were there when the arm being walked began: the
                    // write that made them is before the branch, and the
                    // paths that part from this one may read them - whether
                    // it is dead can't be told from here, and where it
                    // isn't both would stay (a mapping's
                    // key and slot written to the scratch words before a
                    // test of the slot and again in each branch that stores
                    // it: 0x's executeTransaction, the second pair gone only
                    // where a read of raw memory stood between the two).
                    // This one is the copy then; what a write of the word
                    // tells of it - its floor, the path's write - is kept.
                    // Words at a constant place the trace reads as no
                    // pointer: where a pointer's word is set is where what
                    // is read through it is placed from - the second of its
                    // writes stays (PoolManagerTest's free pointer, above).
                    // And bytes one write made: those two paths each wrote
                    // before they met (joined_) are two writes to keep for
                    // this one, where the backward walk drops them both
                    // (0x's Staking: a struct's word zeroed on both paths
                    // of an if, and again in the branch that reads it).
                    if (exact || within) {
                        const bool before_arm = exact && !was_read && arm_entry_ && r[0][0].is_small() &&
                                                r[0][0].small_val() >= 0 && r[0][1].is_small() && r[0][1].small_val() > 0 &&
                                                !pointer_place(r[0]) && arm_entry_->holds(r[0], r[1]) &&
                                                !joined_.contains(join_key(r[0], mem::sized(r[0][1], r[1])));
                        if (was_read || within || before_arm) {
                            const Value same = mk(Op::SETMEM, r[0], mk(Op::MEM, r[0]));
                            cx().pcs.inherit(same, l);
                            // (the pieces as the write leaves them, the bytes
                            // the same: where the arms of an if join, the
                            // piece one arm writes is the piece the other
                            // writes - a merge variable for its two values)
                            if (within) st.write(r[0], r[1]);
                            if (before_arm) {
                                fl = floor_transfer(fl, r);
                                path_write(r);
                            }
                            return same;
                        }
                        if (r != l) cx().pcs.inherit(r, l);
                        note_reads(st, summary(r));
                        fl = floor_transfer(fl, r);
                        path_write(r);
                        return r;
                    }
                }
                note_reads(st, summary(r));
                if (r != l) cx().pcs.inherit(r, l);
                drop_rels(summary(r), &fl, &st);
                // (its other effects: none; its write, decided with the
                // floors before it - and with the conditions of the path
                // that bound a word the contract is given from below where it
                // misses a buffer's word: the free pointer moved past the
                // router's amounts, at least 64 * n + 192 where n >= 2 was
                // checked, misses amounts[0] at 32 * n + 192)
                const alg::Facts wf = conds_.empty() ? alg::Facts{} : with_lower_bounds(fl);
                st.set_miss_facts(wf.size() == fl.size() ? nullptr : &wf, &pointer_words_);
                // (r12: the least its place is by the tests before it: what the
                // pieces, the pointer's word among them, and the floors are told by)
                const alg::Facts there = with_place(fl, r[0]);
                const bool told = there.size() != fl.size();
                if (told) st.set_facts(&there);
                if (!r[0].is(Op::RANGE, 2))
                    st.clear();
                else if (keeps(r[0], r[1]))
                    st.write(r[0], r[1]);
                else
                    st.write(r[0], Value());
                st.set_miss_facts(nullptr);
                if (told) st.set_facts(&fl);
                fl = told ? fl.with_floors_of(floor_transfer(there, r)) : floor_transfer(fl, r);
                write_made(r[0]);
                conds_ = kept_conditions(conds_, r);
                nconds_ = kept_conditions(nconds_, r);
                path_write(r);
                return r;
            }
            default: break;
        }
        // (r8, a hypothesis' walk: the state at each way back to the head -
        // before the CONTINUE sets the loop's variables, which nothing of the
        // hypothesis reads)
        if (probe_states_ && (l.is(Op::CONTINUE, 2) || l.is(Op::GOTO, 2) || l.is(Op::BREAK, 1)) && l[0] == probe_id_)
            keep_state(*probe_states_, st, fl);
        call_ = l.is(Op::CALL) || l.is(Op::STATICCALL) || l.is(Op::DELEGATECALL) || l.is(Op::CALLCODE);
        Value r = line_reads(related(l, st), st);
        // (a call's data the reads leave memory: read again from the path's
        // writes with its conditions - called_data)
        if (call_ && !sources)
            if (const Value r2 = called_data(r); r2 != r) {
                cx().pcs.inherit(r2, r);
                r = r2;
            }
        call_ = false;
        // (r12: a variable set to a word of a copy of calldata, of what a call
        // returned - given_offsets)
        if (offsets && r.is(Op::SETVAR, 2) && r[1].is(Op::MEM, 1) && r[1][0].is(Op::RANGE, 2) && r[1][0][1] == Value::small(32))
            if (const std::optional<Value> w = read_at(r[1][0], Pos::Word, st); 
                w && (w->is(Op::CALLDATALOAD, 1) || (w->is(Op::RETURNDATA_BYTES, 3) && (*w)[2] == Value::small(32)))) {
                const Value r2 = mk(Op::SETVAR, r[0], *w);
                cx().pcs.inherit(r2, r);
                r = r2;
            }
        // (a word returned that the reads leave memory: returned_word)
        if (r.is(Op::RETURN, 1) && r[0].is(Op::MEM, 1) && r[0][0].is(Op::RANGE, 2))
            if (const Value v = returned_word(r[0][0]); !v.nil()) {
                const Value r2 = mk_like(r, std::span<const Value>({v}));
                cx().pcs.inherit(r2, r);
                r = r2;
            }
        path_line(r);
        note_reads(st, summary(r));
        drop_rels(summary(r), &fl, &st);
        // a variable set to a read a name holds (MemState::alias: the name
        // was set to it, nothing changed it since) holds that name's value -
        // the free word read again, p = mload(0x40) ... q = mload(0x40): a
        // call's input read at q is read at p too (reads), so that what was
        // written at p is found where the call reads q
        Value same;
        if (r.is(Op::SETVAR, 2) && r[1].is(Op::MEM, 1) && r[0].is_name()) {
            const Value n = st.name_of(r[1]);
            if (!n.nil() && n != r[0]) same = n;
        }
        // (r8) - and one set to the read of a word a name holds (the read
        // resolved to that name: a join's name, a pointer written there) is
        // read as that name from here on (copies_)
        Value held;
        if (r.is(Op::SETVAR, 2) && r[0].is_name() && r[1].is_name() && r[1] != r[0] && l.is(Op::SETVAR, 2) &&
            l[1].is(Op::MEM, 1) && !shadow_)
            held = r[1];
        drop_renames(summary(r));
        if (!same.nil()) renames_.push_back({r[0], same});
        if (!held.nil()) copies_.push_back({r[0], held});
        // (r12: a value of memory a hypothesis' walk knows - known_)
        if (probe_depth_ && !shadow_ && r.is(Op::SETVAR, 2) && l.is(Op::SETVAR, 2) && l[1].has_flags(F_MEM) && r[1] != l[1] &&
            !r[1].has_flags(F_MEM | F_MSIZE) && !reads_name(r[1], r[0]) && known_.size() < kMaxKnown)
            known_.push_back({r[0], r[1]});
        if (r != l) cx().pcs.inherit(r, l);
        // (a store of what its place holds, `future_A = future_A` - the word
        // written back with its fields as they are -, changes no bit of the
        // storage: the words of memory read from it stay)
        if (!same_store(r)) {
            snapshot(st, summary(r), false, r);
            forget(st, summary(r));
        }
        fl = floor_transfer(fl, r);
        conds_ = kept_conditions(conds_, r);
        nconds_ = kept_conditions(nconds_, r);
        // a variable set to a read of memory nothing knows holds it: a write
        // that may change those bytes keeps the pieces reading them as the
        // variable (MemState::alias) - and one set to a read of a word known
        // holds that word: a line that changes what the word's value reads
        // (a store of the slot it was read from) leaves the word the
        // variable (forget_if)
        if (r.is(Op::SETVAR, 2) && r[1].is(Op::MEM, 1) && keeps(r[1][0], Value()))
            st.alias(r[0], r[1]);
        else if (r.is(Op::SETVAR, 2) && l.is(Op::SETVAR, 2) && l[1].is(Op::MEM, 1) && l[1][0].is(Op::RANGE, 2) &&
                 !l[1][0].has_flags(F_MEM) && !l[1].has_flags(F_MSIZE) && keeps(l[1][0], Value()))
            st.alias(r[0], l[1]);
        // - and one set to the value a word of memory is known to hold here
        // (a read of the slot written there: `_8 = stor6[s].field_512` where
        // mem[288] = stor6[s].field_512, whether the line read the word or
        // the slot - a round before resolved the read): a store of the slot,
        // a call, leaves the word that variable (forget_if), not unknown
        else if (r.is(Op::SETVAR, 2) && r[0].is_name() && r[1].has_flags(F_STORAGE | F_STATE) &&
                 !r[1].has_flags(F_MEM | F_MSIZE))
            if (const Value w = range_holding(st, r[1]); !w.nil() && keeps(w, Value())) st.alias(r[0], mk(Op::MEM, w));
        // (r12) - and one set to the read of a slot, a field of one, holds it:
        // what memory was made of the slot, made of the variable past a store
        // of it (a call)
        if (r.is(Op::SETVAR, 2) && r[1].is(Op::STORAGE, 3)) st.hold_slot(r[0], r[1]);
        // - one set to a sum of words, a buffer's place, is that place
        if (r.is(Op::SETVAR, 2) && r[1].is(Op::ADD)) {
            st.hold_sum(r[0], r[1]);
            relate_sum(r[0], r[1]);
        }
        return r;
    }

    // ---- what a copy in words leaves (r8) ----
    //
    // A loop that copies L bytes of memory in words to a place right past
    // them - a call's data made of a buffer that ends where the free pointer
    // is: `mem[p + L + idx] = mem[p + idx]` while idx < L - reads, in its
    // last word, bytes its first iteration wrote: no one SETMEM is what it
    // does (the bytes past L, fewer than 32, depend on whether L is over
    // 32), and loop_to_setmem leaves it a loop. What it leaves in the first
    // L bytes is known all the same: the L bytes at its source as they were
    // before it, no iteration reading one of them that an earlier one wrote
    // (the destination at or below the source, or at least L past it). The
    // walk knows it past the loop: the call that reads those L bytes reads
    // what the buffer held - and the loop, its writes then read by nothing,
    // goes (the backward walk's unread copy, then loops_to_setmems).
    //
    // The write the loop l amounts to on those bytes (st, fl: the memory and
    // the floors before it): {NIL, NIL} when it is no such copy, or what
    // its source held isn't all known.
    mem::MemWrite word_copied(Value l, const mem::MemState& st, const alg::Facts& fl) const {
        if (shadow_ || sources || run_flags().msize) return {Value(), Value()};
        if (!l[1].is_list() || l[1].size() != 2 || !l[1][0].is(Op::SETMEM, 2)) return {Value(), Value()};
        const alg::Facts f = with_conds(&fl);
        const auto c = loops::word_copy(l, &f);
        if (!c) return {Value(), Value()};
        if (alg::le(c->dst, c->src, alg::Top::Memory, &f) != Tri::True &&
            alg::le(alg::add(c->src, c->len), c->dst, alg::Top::Memory, &f) != Tri::True)
            return {Value(), Value()};
        const Value from = mem::make_range(c->src, c->len), to = mem::make_range(c->dst, c->len);
        const std::optional<Value> v = st.read(from, nullptr, &f);
        if (!v || v->has_flags(F_MEM | F_MSIZE) || to.has_flags(F_MEM | F_MSIZE)) return {Value(), Value()};
        // (made of what the loop leaves: not its variables)
        const loops::LoopSummary& ls = loops::summary(l);
        if (!ls.written.nil())
            for (Value n : ls.written.args())
                if (reads_name(*v, n) || reads_name(to, n)) return {Value(), Value()};
        if (changes(ls.effects, summary(*v)) && v->has_flags(F_STORAGE | F_STATE)) return {Value(), Value()};
        return {to, *v};
    }

    // (r12) The write that a loop copying words amounts to past it, each word
    // checked on the way (filled.hpp; st, fl: the memory and the floors
    // before it): {NIL, NIL} when it is none, or when what its source held
    // isn't all known.
    mem::MemWrite filled(Value l, const mem::MemState& st, const alg::Facts& fl) const {
        const mem::MemWrite none{Value(), Value()};
        if (shadow_ || sources || run_flags().msize) return none;
        const alg::Facts f = with_signed(with_conds(&fl));
        mem::MemWrite w = filled_words(l, &f);
        if (w.range.nil()) return none;
        if (w.value.is(Op::MEM, 1)) {
            const std::optional<Value> v = read_at(w.value[0], Pos::Bytes, st);
            w.value = v ? *v : Value();
        }
        if (w.value.nil() || w.value.has_flags(F_MEM | F_MSIZE) || w.range.has_flags(F_MEM | F_MSIZE)) return none;
        // (made of what the loop leaves: not its variables)
        const loops::LoopSummary& ls = loops::summary(l);
        if (!ls.written.nil())
            for (Value n : ls.written.args())
                if (reads_name(w.value, n) || reads_name(w.range, n)) return none;
        return w;
    }

    // (r12) The rows of words the loop l writes (rows.hpp; st, fl: the memory
    // and the floors before it), and the rows known before it that none of
    // its writes, nothing else it changes touches.
    bool loop_rows(Value l, const mem::MemState& st, const alg::Facts& fl, Rows& out,
                   std::vector<mem::MemState::Piece>& kept) const {
        if (shadow_ || sources || !snapshots || run_flags().msize) return false;
        const alg::Facts f = with_signed(with_conds(&fl));
        if (!rows_of(l, &f, out)) return false;
        const loops::LoopSummary& ls = loops::summary(l);
        for (const auto& q : st.placed()) {
            if (!q.stride || changes(ls.effects, summary(q.value)) || changes(ls.effects, summary(q.range))) continue;
            bool ok = true;
            if (!ls.written.nil())
                for (Value n : ls.written.args()) ok = ok && !reads_name(q.value, n) && !reads_name(q.range, n);
            const Row r{q.range[0], q.stride, q.value[0].small_val(), Value()};
            // (its rows as many as its own: any number of trips)
            for (const Row& w : out.writes) ok = ok && beside(q, r, w, out.trips, &f);
            if (ok) kept.push_back(q);
        }
        return true;
    }
    // no byte of the rows q (r: them) is one the loop's row w writes
    static bool beside(const mem::MemState::Piece& q, const Row& r, const Row& w, Value trips, const alg::Facts* f) {
        const Value hull = mem::make_range(w.start, w.by > 0 ? alg::mul(Value::small(w.by), trips) : Value::small(w.len));
        if (mem::overlaps(q.range, hull, f) == Tri::False) return true;
        const Value at = w.by > 0 ? alg::add(w.start, alg::mul(Value::small(w.by), mem::row_index())) : w.start;
        return mem::beside_rows(r.start, r.by, r.len, at, w.len, f);
    }

    // ---- the words two paths leave different where they join: names (r8) ----
    //
    // Where both arms of an IF go on, what the walk knew past it was what
    // the arms agree on: a word each arm wrote with a value of its own - the
    // free pointer moved in one arm, the result an arm's call left in a
    // struct - was lost, every read of it past the join raw memory (`_137 =
    // mem[64]`, `if mem[_182 + 436 len 20] != _param1`), and with it the
    // order of what is written through it and what was written before: one
    // such read keeps every write of the function it may see.
    //
    // The word is a name past the join: set to the arm's word at the end of
    // each arm (the SETVARs are put there as the IF is walked; those no line
    // reads in the end are dropped - without_unused_names), held by the word
    // from the join on (MemState::put), with the floor its values have (the
    // arms' SETVARs' floors, joined). A variable the trace already sets to
    // those very words at the end of both arms - its own merge variable - is
    // that name. Not in a shadow walk, nor where the lines aren't the
    // trace's or stay as they are (snapshots, sources).
    struct JoinName {
        Value range, name;
    };
    std::vector<u32> join_ids_;  // (the names made here, sorted)
    std::vector<u64> pointer_words_;  // (the trace's: pointer_words)
    Value trace_;                                      // (the trace walked: kept_place)
    mutable std::optional<std::vector<u64>> places_;   // (its place_words: made when first asked)
    mutable std::optional<std::vector<u64>> bounded_;  // (its bounded_names: likewise)
    // the name the SETVARs that end the path through list (end_sets) set to v
    // last (nothing after it in them sets it again or a name v reads); NIL
    // when none
    static Value tail_name(Value list, Value v) {
        SmallVec<Value, 16> sets;
        end_sets(list, sets);
        for (u32 i = sets.size(); i-- > 0;) {
            if (sets[i][1] != v || !sets[i][0].is_name()) continue;
            bool ok = true;
            for (u32 j = i + 1; j < sets.size() && ok; ++j)
                ok = sets[j][0] != sets[i][0] && !reads_name(v, sets[j][0]);
            if (ok) return sets[i][0];
        }
        return Value();
    }
    // whether those SETVARs leave the name n set to v (v itself, or set to it
    // last with nothing after it setting a name v reads)
    static bool tail_holds(Value list, Value v, Value n) {
        if (v == n) return true;
        SmallVec<Value, 16> sets;
        end_sets(list, sets);
        for (u32 i = sets.size(); i-- > 0;) {
            if (sets[i][0] != n) continue;
            if (sets[i][1] != v) return false;
            for (u32 j = i + 1; j < sets.size(); ++j)
                if (reads_name(v, sets[j][0])) return false;
            return true;
        }
        return false;
    }
    static Value with_line(Value list, Value line) {
        SmallVec<Value, 32> out(list.args());
        out.push_back(line);
        return mk_trace(out.span());
    }
    // the names of the words st_t and st_e (the arms' ends) hold with values
    // of their own: t and e with their SETVARs, ft and fe with their floors
    // (the IF: line i of list)
    // (m0, m1, m2: the names the walk of t made are numbered in [m0, m1),
    // those of e's in [m1, m2))
    void join_names(Value list, u32 i, Value& t, Value& e, const mem::MemState& st_t, const mem::MemState& st_e,
                    alg::Facts& ft, alg::Facts& fe, SmallVec<JoinName, 8>& out, u32 m0, u32 m1, u32 m2) {
        if (shadow_ || !snapshots || sources || run_flags().msize) return;
        SmallVec<mem::MemState::JoinWord, 8> words;
        st_t.join_words(st_e, words);
        for (const auto& w : words) {
            // (not a word at a constant place - the free memory pointer, the
            // scratch words, a local the code keeps at a fixed address: it
            // stays the word it is, read where it is needed (the pointer at
            // least its floor, what the arms wrote where it points found
            // there: MemState::meet; the allocations past it placed by the
            // floors every pass knows) - a name at every join of two
            // allocations, of two hashes' scratch, would be one more
            // variable for each and the word's writes still there)
            if (w.range[0].is_small() && w.range[0].small_val() >= 0) continue;
            // (the trace's own variable - the one both arms end set to their
            // words, or the name an arm's word is that the other ends set to
            // its own: one no line after the IF sets again - the word would
            // go with it)
            Value name = w.ours.is_name() ? w.ours : tail_name(t, w.ours);
            if (name.nil() || !tail_holds(e, w.theirs, name)) {
                name = w.theirs.is_name() ? w.theirs : Value();
                if (!name.nil() && !tail_holds(t, w.ours, name)) name = Value();
            }
            if (!name.nil() && list.is_list())
                for (u32 j = i + 1; j < list.size() && !name.nil(); ++j)
                    if (sets_name(summary(list[j]), name)) name = Value();
            // (an arm's own join name - the name a join inside that arm
            // left the word, made by this walk in the arm: no line outside
            // the arm sets or reads it - is this join's too, the other arm
            // set to its word at its end: not one more name set to the
            // first, `_47 = _46`, at every level of a chain of ifs that
            // write the word)
            auto own = [&](Value n, u32 lo, u32 hi) {
                return n.is_name(NameKind::TMP) && n.name_id() >= lo && n.name_id() < hi &&
                       std::binary_search(join_ids_.begin(), join_ids_.end(), n.name_id());
            };
            if (name.nil() && own(w.ours, m0, m1)) {
                name = w.ours;
                const Value le = mk(Op::SETVAR, name, w.theirs);
                e = with_line(e, le);
                fe = floor_transfer(fe, le);
            } else if (name.nil() && own(w.theirs, m1, m2)) {
                name = w.theirs;
                const Value lt = mk(Op::SETVAR, name, w.ours);
                t = with_line(t, lt);
                ft = floor_transfer(ft, lt);
            }
            if (name.nil()) {
                name = fresh_names_.make();
                const u32 id = name.name_id();
                join_ids_.insert(std::lower_bound(join_ids_.begin(), join_ids_.end(), id), id);
                const Value lt = mk(Op::SETVAR, name, w.ours), le = mk(Op::SETVAR, name, w.theirs);
                t = with_line(t, lt);
                e = with_line(e, le);
                ft = floor_transfer(ft, lt);
                fe = floor_transfer(fe, le);
            }
            out.push_back({w.range, name});
        }
    }

    // ---- what the arms leave at the places of their merge variables (r11, r12) ----
    //
    // joined.hpp's join_arms on the ends of an if's arms (t, e: walked, line
    // i of list; cond: its test, as it reads here), the words each arm left
    // with a value of its own given the SETVARs of their names (t, e with
    // them, ft, fe with their floors; those no line reads in the end go:
    // without_unused_names). Not in a shadow walk, nor where msize is read.
    const PlaceReads* place_reads_ = nullptr;
    Joined join_places(Value list, u32 i, Value& t, Value& e, Value cond, const mem::MemState& st_t, const mem::MemState& st_e,
                       alg::Facts& ft, alg::Facts& fe, u32 m0, u32 m1, u32 m2) {
        if (shadow_ || !snapshots || sources || run_flags().msize || !place_reads_ || !t.is_list() || !e.is_list() ||
            !list.is_list())
            return {};
        // (what each arm's condition makes 0: x of `iszero(x)` in the arm
        // the condition holds in, the condition in the other - where it is
        // still 0 at the arm's end: nothing the arm does changes what it
        // reads, a store of the slot tested, a variable set, a call)
        const auto stays = [](Value zero, Value arm) {
            return (zero.is_expr() || zero.is_name() || zero.is_leaf()) && !affects(summary(arm), zero) ? zero : Value();
        };
        const auto own = [&](u32 lo, u32 hi) {
            return [this, lo, hi](Value n) {
                return n.is_name(NameKind::TMP) && n.name_id() >= lo && n.name_id() < hi &&
                       std::binary_search(join_ids_.begin(), join_ids_.end(), n.name_id());
            };
        };
        const ArmEnd at{t, &st_t, stays(cond.is(Op::ISZERO, 1) ? cond[0] : Value(), t), own(m0, m1)};
        const ArmEnd ae{e, &st_e, stays(cond, e), own(m1, m2)};
        Joined out = join_arms(at, ae, std::span<const Value>(list.args()).subspan(i + 1), *place_reads_, pointer_words_, [&] {
            const Value n = fresh_names_.make();
            const u32 id = n.name_id();
            join_ids_.insert(std::lower_bound(join_ids_.begin(), join_ids_.end(), id), id);
            return n;
        });
        for (const Joined::Name& n : out.names) {
            if (n.then_set) {
                const Value l = mk(Op::SETVAR, n.name, n.in_then);
                t = with_line(t, l);
                ft = floor_transfer(ft, l);
            }
            if (n.else_set) {
                const Value l = mk(Op::SETVAR, n.name, n.in_else);
                e = with_line(e, l);
                fe = floor_transfer(fe, l);
            }
        }
        return out;
    }

public:
    void set_pointer_words(std::vector<u64> words) { pointer_words_ = std::move(words); }
    void set_place_reads(const PlaceReads* reads) { place_reads_ = reads; }
    void set_trace(Value trace) { trace_ = trace; }
    // t (walked) without the SETVARs of join_names' names that no line
    // reads - but such a SETVAR that goes too
    Value without_unused_names(Value t) const {
        if (join_ids_.empty()) return t;
        // (the names read by a line that isn't one of their SETVARs; then by
        // the SETVARs of those)
        std::vector<u32> live;
        std::vector<std::pair<u32, Value>> sets;  // (id, value)
        {
            MemoSet<Value> seen, seen_ids;
            std::vector<Value> todo{t};
            while (!todo.empty()) {
                const Value v = todo.back();
                todo.pop_back();
                if (!(v.is_list() || (v.is_expr() && has(v.op(), LINE)))) {
                    tmp_ids(v, live, seen_ids);
                    continue;
                }
                if (!seen.add(v)) continue;
                if (v.is(Op::SETVAR, 2) && v[0].is_name(NameKind::TMP) &&
                    std::binary_search(join_ids_.begin(), join_ids_.end(), v[0].name_id())) {
                    sets.push_back({v[0].name_id(), v[1]});
                    continue;
                }
                for (Value x : v.children()) todo.push_back(x);
            }
        }
        auto norm = [](std::vector<u32>& v) {
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
        };
        norm(live);
        for (bool more = true; more;) {
            more = false;
            std::vector<u32> add;
            MemoSet<Value> seen_ids;
            for (const auto& [id, value] : sets)
                if (std::binary_search(live.begin(), live.end(), id)) tmp_ids(value, add, seen_ids);
            norm(add);
            for (u32 id : add)
                if (!std::binary_search(live.begin(), live.end(), id)) {
                    live.insert(std::lower_bound(live.begin(), live.end(), id), id);
                    more = true;
                }
        }
        Memo<Value, Value> memo;
        return without_names(t, live, memo);
    }

private:
    Value without_names(Value t, const std::vector<u32>& live, Memo<Value, Value>& memo) const {
        if (!t.is_list()) return t;
        if (const Value* r = memo.find(t)) return *r;
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        for (Value l : t.args()) {
            if (l.is(Op::SETVAR, 2) && l[0].is_name(NameKind::TMP) &&
                std::binary_search(join_ids_.begin(), join_ids_.end(), l[0].name_id()) &&
                !std::binary_search(live.begin(), live.end(), l[0].name_id())) {
                changed = true;
                continue;
            }
            Value r = l;
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                const Value a = without_names(l[1], live, memo), b = without_names(l[2], live, memo);
                if (a != l[1] || b != l[2]) r = mk_like(l, std::span<const Value>({l[0], a, b}));
            } else if (l.is(Op::WHILE, 4)) {
                const Value b = without_names(l[1], live, memo);
                if (b != l[1]) r = mk(Op::WHILE, l[0], b, l[2], l[3]);
            } else if (l.is(Op::LOOP_PATH, 2)) {
                const Value b = without_names(l[0], live, memo);
                if (b != l[0]) r = mk(Op::LOOP_PATH, b, l[1]);
            }
            if (r != l) {
                cx().pcs.inherit(r, l);
                changed = true;
            }
            out.push_back(r);
        }
        changed |= named_at_writes(out);
        const Value r = changed ? mk_trace(out.span()) : t;
        memo.put(t, r);
        return r;
    }
    // v is what positions are made of: a name, a number, a leaf, a read (of
    // the calldata, of memory, of the storage: a length), one of those cut
    // or rounded by constants (ceil32, uint64), their sums and their
    // multiples - not arithmetic of two words, a hash, a field read at a
    // place that isn't a constant
    static bool position_like(Value v) {
        if (!v.is_expr()) return true;
        check_stack();
        if (v.is_leaf() || v.is(Op::CALLDATALOAD) || v.is(Op::RETURNDATA_BYTES) || v.is(Op::MEM) || v.is(Op::STORAGE)) return true;
        if (v.is(Op::ADD)) {
            const alg::Linear l = alg::linear(v);
            for (const alg::LinTerm& t : l.terms)
                if (!position_like(t.term)) return false;
            return true;
        }
        if (v.is(Op::MASK_SHL, 4)) return v[0].is_int() && v[1].is_int() && v[2].is_int() && position_like(v[3]);
        if ((v.is(Op::MUL) || v.is(Op::DIV) || v.is(Op::MOD)) && v.size() == 2)
            return (v[0].is_int() && position_like(v[1])) || (v[1].is_int() && position_like(v[0]));
        return false;
    }
    // A join's name set where its word is written: the SETVAR join_names
    // put at the end of an arm says the arm's word a second time where a
    // line of the arm wrote that very value - `mem[p + 64] = Mask(64, ...,
    // stor[...])` ... `_11 = Mask(64, ..., stor[...])`, a packed read printed
    // twice. The name is set before that write, which writes the name - the
    // value once: `_11 = Mask(...)`, `mem[p + 64] = _11` (the write gone
    // where nothing reads it: the backward walk's; the name kept as itself
    // by cleanup_vars: kept_tmps) -, where no line between
    // the two changes what the value reads, or reads or sets the name. The
    // write is looked for up the arm's lines, through the checks on the way
    // (an if with a branch that ends: the lines of the one that goes on).
    // (lines: a list's, the names no line reads already out; whether one moved)
    bool named_at_writes(SmallVec<Value, 32>& lines) const {
        bool moved = false;
        for (usize p = lines.size(); p-- > 1;) {
            const Value sv = lines[p];
            if (!sv.is(Op::SETVAR, 2) || !sv[0].is_name(NameKind::TMP) ||
                !std::binary_search(join_ids_.begin(), join_ids_.end(), sv[0].name_id()))
                continue;
            // (not a value positions are made of - a length, a pointer: kept
            // as a name it would stand in the places the lines after
            // compare, which read the sum it is - position_like)
            if (!sv[1].is_expr() || position_like(sv[1])) continue;
            // (the lines before it, the SETVAR put among them where the write is)
            SmallVec<Value, 32> head(std::span<const Value>(lines.data(), p));
            EffectSummary between;
            u32 budget = kWriteLines;
            if (at_write(head, sv, between, budget) != Placed::Yes) continue;
            for (usize k = p + 1; k < lines.size(); ++k) head.push_back(lines[k]);
            lines = head;
            moved = true;
            // (the write reads the name: cleanup_vars keeps it - not the
            // value written out once more, RunFlags::kept_tmps)
            keep({sv[0].name_id()});
            // (the line now at p: the one that was before the SETVAR, or a
            // SETVAR below it - looked at next)
            ++p;
        }
        return moved;
    }
    enum class Placed { Yes, No, Never };  // (No: not in these lines; Never: a line on the way forbids it)
    static constexpr u32 kWriteLines = 512;  // (the lines looked at, per name)
    Placed at_write(SmallVec<Value, 32>& lines, Value sv, EffectSummary& between, u32& budget) const {
        const EffectSummary& reads = summary(sv[1]);
        for (usize k = lines.size(); k-- > 0;) {
            if (budget == 0) return Placed::Never;
            --budget;
            const Value l = lines[k];
            if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][1] == Value::small(32) &&
                mem::as_word(l[1]) == std::optional<Value>(sv[1]) && !reads_name(l[0], sv[0])) {
                const Value w = mk(Op::SETMEM, l[0], mem::sized(l[0][1], sv[0]));
                cx().pcs.inherit(w, l);
                lines[k] = w;
                // (the SETVAR to k, the lines from k on one down)
                lines.push_back(sv);
                std::rotate(lines.begin() + k, lines.end() - 1, lines.end());
                return Placed::Yes;
            }
            if ((l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) && l[1].is_list() && l[2].is_list() &&
                ends(l[1]) != ends(l[2]) && !reads_name(l[0], sv[0])) {
                // (a check: the lines of the branch that goes on are the
                // lines before those after it)
                const u32 go = ends(l[1]) ? 2 : 1;
                SmallVec<Value, 32> inner(l[go].args());
                const Placed got = at_write(inner, sv, between, budget);
                if (got == Placed::Never) return got;
                if (got == Placed::Yes) {
                    const Value b = mk_trace(inner.span());
                    const Value r = mk_like(l, std::span<const Value>({l[0], go == 1 ? b : l[1], go == 2 ? b : l[2]}));
                    cx().pcs.inherit(r, l);
                    lines[k] = r;
                    return got;
                }
                continue;
            }
            const EffectSummary& s = summary(l);
            if (reads_name(l, sv[0]) || sets_name(s, sv[0])) return Placed::Never;
            between = combine(between, s, true);
            if (changes(between, reads)) return Placed::Never;
        }
        return Placed::No;
    }

    // ---- a loop's head verified by the walk itself (r8) ----
    //
    // What holds at a loop's head in every iteration was what the loop's
    // summary leaves of the state before it (forget_loop) and the floors a
    // walk of its body with the path's facts alone keeps (floor_loop). A
    // write through a pointer read from memory is anywhere for both - they
    // know no word of the memory -, so a body that fills the structs it
    // allocates through their fields lost everything at its head: the free
    // pointer's floor, and with it every allocation of the iteration (c00904's
    // market loop: `_3990 = mem[64]` ... `_3992 = mem[64]`, forty pointers
    // with no relation, a call's data `mem[mem[64] len _4048 - mem[64] + 68]`).
    //
    // The walk here knows the memory. So: the hypothesis that the pieces the
    // summary could not place a write against (hyp: forget_loop's, the
    // ranges it can't read left out) and the words' floors before the loop
    // (floor_loop_candidates) hold at the head, added to what is proven
    // (st, fl); the body walked from it by a copy of this walk, thrown away;
    // at each CONTINUE of the loop, and where the body ends without one (the
    // loop left there), the pieces of the hypothesis that are still what they
    // were and the floors still at least theirs are kept, the others dropped,
    // and the body walked again from what is left - until a walk keeps all
    // (they hold at the head of the first iteration: the state before the
    // loop; and at the next head whenever they hold at one: by induction at
    // every head, and where the loop is left), or kHeadRounds walks, or
    // none is left: then what was proven before alone. Nothing of the
    // hypothesis reads what the loop changes but memory (the names it sets,
    // the storage, the calls' results: forgotten first, the floors weakened),
    // so a piece that is what it was at a CONTINUE is what it was at the
    // head it goes back to.
    //
    // The same walk again from the same state (the walk that counts, after
    // the one that verified: the loops inside the body) reads the answer
    // (ProbeShared::memo, keyed by the loop, the state and the path's
    // facts); a function's walks of hypotheses walk kProbeFactor times its
    // lines at most (then no more hypotheses: what is proven without them).
    struct HeadExtra {
        Value range, value;
        bool placed = false;  // (r12: a fact beside the pieces, MemState::place)
        Value below = Value();
        i64 stride = 0;
        bool held = false;  // (r12: the word at range is the variable value's, MemState::alias)
    };
    static void know(mem::MemState& st, const HeadExtra& e) {
        if (e.held)
            st.alias(e.value, mk(Op::MEM, e.range));
        else if (e.placed)
            st.place(e.range, e.value, e.below, e.stride);
        else
            st.write(e.range, e.value);
    }
    struct HeadFloor {
        Value key, floor;
    };
    struct HeadResult {
        std::vector<HeadExtra> pieces;
        std::vector<HeadFloor> floors;
        mem::MemState::LowZeroes zeroes;  // (r12: what of the low memory nothing wrote)
    };
    struct ProbeShared {
        u64 steps = 0, limit = 0;
        // (r12) the walks made for the low memory alone: as many again
        u64 zero_steps = 0;
        bool on_zeroes = false;  // (steps is theirs for now, zero_steps the others')
        std::map<std::vector<u64>, HeadResult> memo;
    };
    // (while it lives, the walks count on the low memory's budget)
    struct OnZeroes {
        ProbeShared& p;
        const bool on;
        OnZeroes(ProbeShared& shared, bool zeroes) : p(shared), on(zeroes && !shared.on_zeroes) { turn(true); }
        ~OnZeroes() { turn(false); }
        void turn(bool to) {
            if (!on) return;
            std::swap(p.steps, p.zero_steps);
            p.on_zeroes = to;
        }
        OnZeroes(const OnZeroes&) = delete;
        OnZeroes& operator=(const OnZeroes&) = delete;
    };
    static constexpr u32 kHeadRounds = 4;
    static constexpr u32 kProbeDepth = 3;
    static constexpr u64 kProbeFactor = 12;
    std::shared_ptr<ProbeShared> probes_ = std::make_shared<ProbeShared>();
    Value probe_id_;
    std::vector<std::pair<mem::MemState, alg::Facts>>* probe_states_ = nullptr;
    u32 probe_depth_ = 0;

public:
    // the lines the hypotheses' walks may walk in all (a function's trace: t)
    void set_probe_limit(u64 lines) { probes_->limit = kProbeFactor * lines + 4096; }

private:
    void head_key(Value l, const mem::MemState& hyp, const alg::Facts& fl0, const mem::MemState& st, const alg::Facts& fl,
                  std::vector<u64>& key) const {
        key.push_back(l.raw());
        key.push_back(fl0.identity());
        key.push_back(fl.identity());
        key.push_back(conds_.identity());
        key.push_back(nconds_.identity());
        key.push_back(u64(last_call_));
        key.push_back(u64(snapshots) | (u64(sources) << 1));
        key.push_back(sums_.size());
        for (const auto& pr : sums_) {
            key.push_back(pr.first.raw());
            key.push_back(pr.second.raw());
        }
        key.push_back(rels_.size());
        for (const Rel& r : rels_) {
            key.push_back(r.name.raw());
            key.push_back(r.base.raw());
            key.push_back(r.word);
            key.push_back(r.k.raw());
        }
        key.push_back(renames_.size());
        for (const auto& pr : renames_) {
            key.push_back(pr.first.raw());
            key.push_back(pr.second.raw());
        }
        key.push_back(copies_.size());
        for (const auto& pr : copies_) {
            key.push_back(pr.first.raw());
            key.push_back(pr.second.raw());
        }
        key.push_back(known_.size());
        for (const auto& pr : known_) {
            key.push_back(pr.first.raw());
            key.push_back(pr.second.raw());
        }
        key.push_back(subst_from_.size());
        for (usize k = 0; k < subst_from_.size(); ++k) {
            key.push_back(subst_from_[k].raw());
            key.push_back(subst_to_[k].raw());
        }
        key.push_back(subst_end_.raw());
        key.push_back(in_step_.size());
        for (const InStep& x : in_step_) {
            key.push_back(x.name.raw());
            key.push_back(x.value.raw());
        }
        hyp.key(key);
        st.key(key);
    }
    // st, fl (the head as proven: forget_loop's, floor_loop's) with the
    // pieces of hyp and the floors of fl0 (before the loop) that a walk of
    // the body verifies
    // (a state of a hypothesis' walk kept past it: read with its own facts,
    // not through the walk's - gone by then)
    static void keep_state(std::vector<std::pair<mem::MemState, alg::Facts>>& states, const mem::MemState& st,
                           const alg::Facts& fl) {
        states.emplace_back(st, fl);
        states.back().first.set_facts(nullptr);
        states.back().first.set_miss_facts(nullptr);
    }
    // (r12) the low memory that a and b both know nothing wrote
    static mem::MemState::LowZeroes shared_zeroes(const mem::MemState::LowZeroes& a, const mem::MemState::LowZeroes& b) {
        mem::MemState::LowZeroes z;
        z.low = std::min(a.low, b.low);
        if (z.low == 0) return z;
        std::vector<std::pair<u64, u64>> all;
        for (const auto* v : {&a.spans, &b.spans})
            for (const auto& s : *v)
                if (s.first < z.low) all.push_back(s);
        std::sort(all.begin(), all.end());
        for (const auto& s : all) {
            if (!z.spans.empty() && s.first <= z.spans.back().second)
                z.spans.back().second = std::max(z.spans.back().second, s.second);
            else
                z.spans.push_back(s);
        }
        return z;
    }
    void verified_head(Value l, const mem::MemState& hyp, const alg::Facts& fl0, mem::MemState& st, alg::Facts& fl) {
        if (probe_depth_ >= kProbeDepth || probes_->limit == 0 || probes_->steps > probes_->limit) return;
        if (pending_) return;
        std::vector<HeadExtra> extras;
        // (r12) A pointer's word that a variable holds, `_307 = mem[64]`, where what the
        // summary says of the loop's writes lets go of it: the variable's past the
        // loop too, where an iteration leaves the word. The code reads the buffer it
        // filled at the word, up to a place past the variable: `mem[mem[64] len _307 -
        // mem[64] + 2112 * n + 64]` is a number of bytes (c00534). (Known before the
        // pieces, which it tells apart: one at the word, one past the variable.)
        hyp.each_alias([&](Value name, Value read) {
            const Value rg = read[0];
            if (name.is_name() && rg.is(Op::RANGE, 2) && rg[0].is_small() && rg[0].small_val() >= 0 && rg[1] == Value::small(32) &&
                pointer_place(rg) && st.name_of(read).nil() && !st.read(rg, nullptr, &fl))
                extras.push_back({rg, name, false, Value(), 0, true});
        });
        for (const auto& q : hyp.pieces()) {
            if (q.value.nil()) continue;
            // (not a pointer the code keeps in a word: past a loop it stays
            // the word it is, at least its floor - what the loops' ends read
            // of it a name, not the sum of the lengths it is made of. A word
            // that is no sum is as short: the length of an array, read in the
            // places past it, `mem[p + ceil32(mem[128])]` - which nothing
            // else tells apart from the pointer the loop writes at)
            if (q.range[0].is_small() && q.range[0].small_val() >= 0 && q.range[1] == Value::small(32) &&
                std::binary_search(pointer_words_.begin(), pointer_words_.end(), u64(q.range[0].small_val())))
                if (const auto w = mem::as_word(q.value); !w || w->is(Op::ADD)) continue;
            const std::optional<Value> got = st.read(q.range, nullptr, &fl);
            if (got && *got == q.value) continue;
            // (nor a word holding what the code computed - arithmetic of
            // words, a hash, a test: past a loop it stays the word, read
            // where it is needed; the computation written out again in
            // every line that reads it would repeat it - position_like)
            if (q.range[1] == Value::small(32))
                if (const auto w = mem::as_word(q.value); w && !position_like(*w)) continue;
            extras.push_back({q.range, q.value});
        }
        const auto rows_known = [](const mem::MemState& s, Value range, Value value, i64 stride) {
            for (const auto& q : s.placed())
                if (q.stride == stride && q.range == range && q.value == value) return true;
            return false;
        };
        for (const auto& q : hyp.placed()) {
            if (q.stride) {
                if (!rows_known(st, q.range, q.value, q.stride)) extras.push_back({q.range, q.value, true, q.below, q.stride});
                continue;
            }
            const std::optional<Value> got = st.read_placed(q.range, &fl);
            if (!(got && *got == q.value)) extras.push_back({q.range, q.value, true, q.below});
        }
        std::vector<HeadFloor> floors;
        {
            const alg::Facts cand = floor_loop_candidates(fl0, l);
            cand.each_newest_first([&](const alg::Fact& x) {
                if (x.kind == alg::FactKind::Floor && fl.floor_of(x.a) != x.b) floors.push_back({x.a, x.b});
                return true;
            });
        }
        // (r12) the low memory nothing wrote before the loop, where the
        // summary's writes leave none known: what of it a walk of the body
        // leaves - the constant the iteration's writes start at, at least, the
        // words at constant places it writes taken out - holds at every head
        mem::MemState::LowZeroes zeroes;
        if (!st.fresh()) zeroes = hyp.low_zeroes();
        if (extras.empty() && floors.empty() && zeroes.low == 0) return;
        std::vector<u64> key;
        head_key(l, hyp, fl0, st, fl, key);
        auto apply = [&](const HeadResult& r) {
            for (const HeadFloor& f : r.floors) fl = fl.with_floor(f.key, f.floor);
            st.set_facts(&fl);
            for (const HeadExtra& e : r.pieces) know(st, e);
            st.set_low_zeroes(r.zeroes);
        };
        if (const auto it = probes_->memo.find(key); it != probes_->memo.end()) {
            apply(it->second);
            return;
        }
        const bool leaves = loops::summary(l).breaks;
        HeadResult res;
        // (r12) What the low memory keeps may still shrink when the rest has
        // settled, and a head may have nothing else to verify: those walks are
        // on a budget of their own, and where they don't settle the rest is
        // verified without it, as if it had not been asked.
        const std::vector<HeadExtra> extras0 = extras;
        const std::vector<HeadFloor> floors0 = floors;
        const u64 spent = probes_->steps;
        bool settled = extras.empty() && floors.empty(), without = zeroes.low == 0;
        for (u32 round = 0; !extras.empty() || !floors.empty() || zeroes.low != 0; ++round) {
            const bool alone = settled && zeroes.low != 0;
            if (round == kHeadRounds || (alone && !probes_->on_zeroes ? probes_->zero_steps : probes_->steps) > probes_->limit) {
                if (without || (extras0.empty() && floors0.empty())) break;
                without = true;
                settled = false;
                zeroes = {};
                extras = extras0;
                floors = floors0;
                round = 0;
                if (!probes_->on_zeroes) {
                    probes_->zero_steps += probes_->steps - spent;
                    probes_->steps = spent;
                }
                if (probes_->steps > probes_->limit) break;
            }
            const OnZeroes meter(*probes_, alone && zeroes.low != 0);
            // the hypothesis: what is proven and what is left of the rest
            mem::MemState h(st);
            alg::Facts hf = fl;
            for (const HeadFloor& f : floors) hf = hf.with_floor(f.key, f.floor);
            h.set_facts(&hf);
            for (const HeadExtra& e : extras) know(h, e);
            h.set_low_zeroes(zeroes);
            std::vector<std::pair<mem::MemState, alg::Facts>> states;
            {
                Forward p(*this);
                const u32 mark = fresh_names_.mark();
                // (the names a walk keeps as themselves: the walk that
                // counts' alone)
                const std::vector<u32> kept_tmps = run_flags().kept_tmps;
                p.probe_id_ = l[2];
                p.probe_states_ = &states;
                ++p.probe_depth_;
                p.snaps_.clear();
                p.mark_list_ = Value();
                p.mark_line_ = Value();
                std::vector<Watched> watched;
                if (mem::why_on() && probe_depth_ == 0 && round == 0) {
                    for (const HeadExtra& e : extras)
                        if (!e.placed && !e.held) watched.push_back({e.range, e.value});
                    for (const HeadFloor& f : floors) watched.push_back({f.key, f.floor, true});
                }
                p.watch_ = watched.empty() ? nullptr : &watched;
                mem::MemState inside(h);
                alg::Facts fin = hf;
                inside.set_facts(&fin);
                p.conds_ = kept_conditions(p.conds_, l);
                p.writes_.clear();
                p.nconds_ = kept_conditions(p.nconds_, l);
                if (summary(l).writes & S_CALLRES) p.last_call_ = -2;
                const Value cond = p.reads(l[0], Pos::Word, inside);
                p.conds_ = with_cond(p.conds_, cond, true);
                (void)p.walk(l[1], inside, fin);
                for (const Watched& w : watched)
                    if (!w.line.nil()) mem::why_head(w.what, w.value, w.line, w.now);
                if (leaves) keep_state(states, inside, fin);
                fresh_names_.reset(mark);
                run_flags().kept_tmps = kept_tmps;
            }
            std::vector<HeadExtra> kept;
            bool weaker = false;
            for (HeadExtra e : extras) {
                bool ok = true;
                for (const auto& sc : states) {
                    if (e.held) {
                        ok = sc.first.name_of(mk(Op::MEM, e.range)) == e.value;
                        if (!ok) break;
                        continue;
                    }
                    if (e.stride) {
                        ok = rows_known(sc.first, e.range, e.value, e.stride);
                        if (!ok) break;
                        continue;
                    }
                    const std::optional<Value> got = sc.first.read(e.range, nullptr, &sc.second);
                    if (!got || *got != e.value) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) continue;
                // (r12: a fact's bytes below a position: said at every way
                // back alike)
                if (!e.below.nil())
                    for (const auto& sc : states) {
                        bool said = false;
                        for (const auto& q : sc.first.placed()) said = said || (q.range == e.range && q.below == e.below);
                        if (said) continue;
                        e.below = Value();
                        weaker = true;
                        break;
                    }
                kept.push_back(e);
            }
            std::vector<HeadFloor> fkept;
            for (const HeadFloor& f : floors) {
                bool ok = true;
                for (const auto& sc : states) {
                    const Value now = sc.second.floor_of(f.key);
                    if (now.nil() || (now != f.floor && alg::le(f.floor, now, alg::Top::Memory, &sc.second) != Tri::True)) {
                        ok = false;
                        break;
                    }
                }
                if (ok) fkept.push_back(f);
            }
            mem::MemState::LowZeroes zkept = zeroes;
            for (const auto& sc : states)
                if (zkept.low != 0) zkept = shared_zeroes(zkept, sc.first.low_zeroes());
            if (kept.size() == extras.size() && fkept.size() == floors.size() && zkept == zeroes && !weaker) {
                res.pieces = std::move(kept);
                res.floors = std::move(fkept);
                res.zeroes = std::move(zkept);
                break;
            }
            settled = kept.size() == extras.size() && fkept.size() == floors.size() && !weaker;
            zeroes = std::move(zkept);
            extras = std::move(kept);
            floors = std::move(fkept);
        }
        apply(res);
        probes_->memo.emplace(std::move(key), std::move(res));
    }

    u32 fresh_ = 0;  // (forget_loop's atoms)
    // the conditions that hold here: the IFs' in their branches, after an
    // IF the one of the branch that goes on where the other ends, each
    // dropped where a line may change what it reads (kept_conditions)
    alg::Facts conds_;
    bool call_ = false;  // (the reads of a call's line)

    // ---- a returned word read again from the writes of its path ----------------------
    //
    // A function that returns the first word of a `bytes` decoded from a
    // call's return data - `abi.decode(manager.unlock(...), (BalanceDelta))`:
    // the return data copied at q, the bytes' offset o and length n read
    // from it and checked by the ABI decoder (`require o + n + 32 <=
    // return_data.size`, `require n >=′ 32` with n checked below 2^64), the
    // bytes copied at the free pointer p, the word at p copied to the next
    // allocation and returned. The floors leave each of those reads open
    // (the copy may reach past the return data, the word at p past the
    // copy): `return memory from _33 + 1152 len 32`. Read again with the
    // path's conditions, it is the return data's word at o + 32. Only for
    // the word a RETURN ends with: deciding the other reads so - the copies,
    // the words a line writes, a log's or a call's data - makes the writes
    // that hold the decoded words' names dead and the forms read from them
    // (an ABI array's length word, a custom error's head) slices of the
    // return data or the calldata.
    //
    // writes_: the SETMEMs walked on the path, as walked, since the last
    // line that may write memory otherwise (a loop, an internal call) or set
    // a name one of them reads (kMaxWrites at most: the oldest dropped - a
    // replay that doesn't know a write reads its bytes as memory). nconds_:
    // the IFs' conditions with their reads of memory that names hold read as
    // those names (`n <= 2^64 - 1` where `mem[q + o] <= 2^64 - 1` was checked
    // right after `n = mem[q + o]`): conditions of the names, which no write
    // of memory drops, kept as conds_ is. last_call_: the id of the last call
    // made on the path (-1 none yet, -2 not known: paths joined after
    // different calls, a loop or an internal call that may make one) - the
    // text reads `ext_call.return_data` as the last call's.
    static constexpr usize kMaxWrites = 64;
    std::vector<mem::MemWrite> writes_;
    alg::Facts nconds_;
    i64 last_call_ = -1;

    static bool same_writes(const std::vector<mem::MemWrite>& a, const std::vector<mem::MemWrite>& b) {
        if (a.size() != b.size()) return false;
        for (usize i = 0; i < a.size(); ++i)
            if (a[i].range != b[i].range || a[i].value != b[i].value) return false;
        return true;
    }
    // the SETMEM r walked: a write of the path
    void path_write(Value r) {
        if (!r.is(Op::SETMEM, 2) || !r[0].is(Op::RANGE, 2)) {
            writes_.clear();
            return;
        }
        if (writes_.size() >= kMaxWrites) writes_.erase(writes_.begin());
        writes_.push_back(mem::MemWrite{r[0], keeps(r[0], r[1]) ? r[1] : Value()});
    }
    // a line but a SETMEM walked (r): the path's writes forgotten where it
    // may write memory, or change what one of them reads - a name set again,
    // (r6 48) a slot stored, the state a call may change (`mem[p] = beacon`
    // then a create2 that may store it: the bytes written are no longer
    // what a replay would read them as, beacon read there); its call the
    // last
    void path_line(Value r) {
        const EffectSummary& s = summary(r);
        if (s.writes & S_MEM) writes_.clear();
        if (!writes_.empty() && (s.writes & ~S_MEM)) {
            bool reads = (s.writes_any & S_VARS) != 0;
            for (usize i = 0; i < writes_.size() && !reads; ++i)
                for (Value x : {writes_[i].range, writes_[i].value})
                    if (!x.nil() && changes(s, summary(x))) reads = true;
            if (reads) writes_.clear();
        }
        if (!(s.writes & S_CALLRES)) return;
        const bool call = r.is(Op::CALL) || r.is(Op::STATICCALL) || r.is(Op::DELEGATECALL) || r.is(Op::CALLCODE) ||
                          r.is(Op::CREATE) || r.is(Op::CREATE2) || r.is(Op::PRECOMPILED);
        if (call && !(s.writes_any & S_CALLRES) && s.call_writes.is_list() && s.call_writes.size() == 1 &&
            s.call_writes[0].is_small())
            last_call_ = s.call_writes[0].small_val();
        else
            last_call_ = -2;
    }
    // v is fixed once call k is made: numbers, call k's leaves, pure
    // operations of them
    static bool fixed_by(Value v, i64 k) {
        if (v.is_int()) return true;
        if (v.is_leaf()) return v.op() == Op::RETURNDATASIZE && i64(v.leaf_n()) == k;
        if (!v.is_expr() || !alg::is_pure(v.op())) return false;
        for (Value a : v.args())
            if (!fixed_by(a, k)) return false;
        return true;
    }
    // v holds no read of a call's return data that the text would take for
    // another call's: of the last call made on the path, or at a place its
    // own call fixes (the printer names those: output's snapshots)
    bool results_plain(Value v) const {
        if (!(v.is_expr() || v.is_list())) return true;
        if (v.is(Op::RETURNDATA_BYTES, 3)) {
            if (!v[0].is_small()) return false;
            const i64 k = v[0].small_val();
            return (last_call_ >= 0 && k == last_call_) || (fixed_by(v[1], k) && fixed_by(v[2], k));
        }
        for (Value a : v.args())
            if (!results_plain(a)) return false;
        return true;
    }
    // e with the reads of memory a name holds here (MemState::name_of: the
    // variable set to that read, nothing changed it since) as that name,
    // the outermost first; e itself when none
    static Value named_reads(Value e, const mem::MemState& st) {
        if (!e.has_flags(F_MEM) || !e.is_expr()) return e;
        if (e.is(Op::MEM, 1)) {
            const Value n = st.name_of(e);
            if (!n.nil()) return n;
        }
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            Value x = named_reads(a, st);
            changed |= x != a;
            args.push_back(x);
        }
        return changed ? mk_like_checked(e, args.span()) : e;
    }
    // the conditions of f that hold for the values the path's writes are
    // made of wherever they were written - those of names, calldata, the
    // context, calls' results (not memory, storage...: read where the
    // condition was, not where the write was) -, with each signed
    // comparison whose operands they keep below 2^255 unsigned too (`n >=′
    // 32`, n below 2^64: n >= 32 - the comparisons of places are unsigned)
    static void replay_facts(const alg::Facts& f, alg::Facts& out) {
        SmallVec<alg::Fact, 32> v;
        f.to_vector(v);
        for (const alg::Fact& x : v) {
            if (x.kind != alg::FactKind::Cond) continue;
            const EffectSummary& s = summary(x.a);
            if (s.reads_any || (s.reads & ~(S_CALLDATA | S_CTX | S_VARS | S_CALLRES))) continue;
            out = out.with(x);
        }
    }
    static alg::Facts unsigned_too(const alg::Facts& f) {
        SmallVec<alg::Fact, 32> v;
        f.to_vector(v);
        alg::Facts r = f;
        const Value h = Word256{{0, 0, 0, u64(1) << 63}}.to_value();
        u32 added = 0;
        for (const alg::Fact& x : v) {
            if (x.kind != alg::FactKind::Cond || added >= 16) continue;
            Value c = x.a;
            bool neg = false;
            if (c.is(Op::ISZERO, 1)) {
                c = c[0];
                neg = true;
            }
            Op u;
            switch (c.is_expr() ? c.op() : Op::INVALID) {
                case Op::SLT: u = neg ? Op::GE : Op::LT; break;
                case Op::SGT: u = neg ? Op::LE : Op::GT; break;
                case Op::SLE: u = neg ? Op::GT : Op::LE; break;
                case Op::SGE: u = neg ? Op::LT : Op::GE; break;
                default: continue;
            }
            if (c.size() != 2) continue;
            if (alg::lt(c[0], h, alg::Top::Word, &f) != Tri::True || alg::lt(c[1], h, alg::Top::Word, &f) != Tri::True)
                continue;
            r = r.with_cond(mk(u, c[0], c[1]));
            ++added;
        }
        return r;
    }
    // the word (32 bytes at most) a RETURN reads at range, which the reads
    // left memory: the path's writes replayed with its conditions (those of
    // replay_facts) - where that makes it of no memory and of no call's
    // return data the text would take for another's; NIL otherwise
    Value returned_word(Value range) const {
        if (writes_.empty() || !range[1].is_small() || range[1].small_val() <= 0 || range[1].small_val() > 32 ||
            range[0].is_int())
            return Value();
        alg::Facts f;
        replay_facts(conds_, f);
        replay_facts(nconds_, f);
        if (f.empty()) return Value();
        f = unsigned_too(f);
        mem::MemState rs(false, &f);
        for (const mem::MemWrite& w : writes_) rs.write(w);
        std::optional<Value> v = rs.read(range);
        // (a word the replayed writes hold as a read of another word - a
        // word copied, `mem[p'] = mem[p]` -: that word read there too, the
        // pieces' values being what memory holds where the read is)
        for (int k = 0; k < 4 && v && v->has_flags(F_MEM) && range[1] == Value::small(32); ++k) {
            const Value x = v->is(Op::SIZED, 2) && (*v)[0] == Value::small(32) ? (*v)[1] : *v;
            if (!x.is(Op::MEM, 1) || !x[0].is(Op::RANGE, 2) || x[0][1] != Value::small(32) || x[0] == range) break;
            v = rs.read(x[0]);
        }
        if (!v || v->has_flags(F_MEM | F_MSIZE) || !results_plain(*v)) return Value();
        return *v;
    }

    // (r12) The writes of the path that may say what the ranges hold, in
    // their order: those that may meet one of them, or memory such a write
    // reads itself - its place, its value -, until no more are found. The
    // others change none of these bytes: a replay without them reads the
    // same. (A call's data after a function's 4,000 writes, 180 calls:
    // c00564's execute, 40% of its time was replays.)
    std::vector<mem::MemWrite> writes_to(SmallVec<Value, 16> ranges) const {
        std::vector<char> in(writes_.size());
        for (usize from = 0; from < ranges.size();) {
            const usize to = ranges.size();
            for (usize k = 0; k < writes_.size(); ++k) {
                if (in[k]) continue;
                poll();
                const mem::MemWrite& w = writes_[k];
                bool meets = w.range.nil();
                for (usize r = from; r < to && !meets; ++r) meets = mem::overlaps(w.range, ranges[r]) != Tri::False;
                if (!meets) continue;
                in[k] = 1;
                MemoSet<Value> seen;
                if (!w.range.nil()) read_ranges(w.range, seen, ranges);
                if (!w.value.nil()) read_ranges(w.value, seen, ranges);
            }
            from = to;
        }
        std::vector<mem::MemWrite> out;
        for (usize k = 0; k < writes_.size(); ++k)
            if (in[k]) out.push_back(writes_[k]);
        return out;
    }
    // the ranges of memory e reads, added to out
    static void read_ranges(Value e, MemoSet<Value>& seen, SmallVec<Value, 16>& out) {
        if (!e.has_flags(F_MEM) || !(e.is_expr() || e.is_list()) || !seen.add(e)) return;
        check_stack();
        if (e.is(Op::MEM, 1) && std::find(out.begin(), out.end(), e[0]) == out.end()) out.push_back(e[0]);
        for (Value a : e.args()) read_ranges(a, seen, out);
    }

    // ---- a call's data read again from the writes of its path (r6 48) ----
    //
    // A call that passes bytes decoded from an earlier call's return data -
    // console.log(key, vm.toString(x)): the return data copied at q, the
    // string's offset o and length n read from it and checked by the ABI
    // decoder (`require o + n + 32 <= return_data.size`, on the names that
    // hold them), the bytes copied at the free pointer p, then into the
    // call's buffer. The floors leave the first copy's source open (it may
    // reach past the return data) and the write past the copy may change it:
    // the call's data read the copy at p, `Array(len=_55, data=mem[p len
    // _55])`. Read again from the path's writes replayed with its conditions
    // (returned_word's), it is the return data's bytes at o + 32. A call's
    // data only (returned_word: a RETURN's word): the other lines keep what
    // the floors decide - deciding the copies' values, a log's, a return's,
    // a revert's data so (package 42) merges an ABI array's length word into
    // a slice of the return data, a custom error's head into calldata's.
    Value called_data(Value r) const {
        if (writes_.empty() || !r.has_flags(F_MEM)) return r;
        const bool value = r.is(Op::CALL) || r.is(Op::CALLCODE);
        if (!value && !r.is(Op::STATICCALL) && !r.is(Op::DELEGATECALL)) return r;
        // (its selector and params: CALL's 4 and 5, STATICCALL's 3 and 4)
        const u32 at = value ? 4 : 3;
        if (r.size() != at + 2 || !(r[at].has_flags(F_MEM) || r[at + 1].has_flags(F_MEM))) return r;
        // (a part that no write of the path may meet reads nothing the
        // replay writes: where none may, no replay - the same result, a
        // third to a half of its time on c00625, c00794)
        bool meets = false;
        auto may_meet = [&](Value e) {
            if (meets || !e.is(Op::MEM, 1) || !e[0].is(Op::RANGE, 2)) return;
            for (const mem::MemWrite& w : writes_)
                if (w.range.nil() || mem::overlaps(w.range, e[0]) != Tri::False) {
                    meets = true;
                    return;
                }
        };
        for (u32 i = at; i < at + 2; ++i) {
            const Value b = r[i];
            if (b.is(Op::DATA))
                for (Value e : b.args()) may_meet(e);
            else
                may_meet(b);
        }
        if (!meets) return r;
        alg::Facts f;
        replay_facts(conds_, f);
        replay_facts(nconds_, f);
        if (f.empty()) return r;
        f = unsigned_too(f);
        mem::MemState rs(false, &f);
        SmallVec<Value, 16> ranges;
        MemoSet<Value> seen;
        for (u32 i = at; i < at + 2; ++i) read_ranges(r[i], seen, ranges);
        for (const mem::MemWrite& w : writes_to(ranges)) rs.write(w);
        SmallVec<Value, 8> args(r.args());
        bool changed = false;
        for (u32 i = at; i < at + 2; ++i) {
            const Value b = reread(args[i], rs);
            changed |= b != args[i];
            args[i] = b;
        }
        return changed ? mk_like_checked(r, args.span()) : r;
    }
    // the _N of ids kept as themselves by cleanup_vars (RunFlags::kept_tmps)
    static void keep(const std::vector<u32>& ids) {
        std::vector<u32>& kept = run_flags().kept_tmps;
        for (u32 id : ids)
            if (!std::binary_search(kept.begin(), kept.end(), id))
                kept.insert(std::lower_bound(kept.begin(), kept.end(), id), id);
    }
    // b (bytes) with its parts that read memory read in rs instead, each
    // where it reads no memory there and holds no call's return data the
    // text would take for another's (results_plain). The names such a part
    // is made of - the decoded bytes' offset and length, the length the word
    // of the data before them (an ABI array's) - are kept as themselves
    // (RunFlags::kept_tmps): the copies that held them dead, cleanup_vars
    // would put their values, reads of memory, in their places - the length
    // word a slice of memory, `mem[q]`, the printer decodes no array from
    // (Array(len=...) is read from a word).
    Value reread(Value b, const mem::MemState& rs) const {
        auto part = [&](Value e) -> Value {
            if (!e.is(Op::MEM, 1) || !e[0].is(Op::RANGE, 2)) return e;
            const std::optional<Value> v = rs.read(e[0]);
            if (!v || v->has_flags(F_MEM | F_MSIZE) || !results_plain(*v)) return e;
            std::vector<u32> ids;
            MemoSet<Value> seen;
            tmp_ids(*v, ids, seen);
            keep(ids);
            return *v;
        };
        if (!b.is(Op::DATA)) return part(b);
        SmallVec<Value, 16> parts;
        bool changed = false;
        for (Value e : b.args()) {
            const Value n = part(e);
            changed |= n != e;
            parts.push_back(n);
        }
        return changed ? mem::concat(parts.span()) : b;
    }
    // the variables known to be a word of memory at a constant address
    // plus a constant here (a join's merge variables: join_rels), while
    // neither is set or written again
    struct Rel {
        Value name;
        u64 word;
        Value k;  // (a constant, or what reads no memory: a loop's lengths - loop_rels)
        // (r6 49) NIL: name is the word plus k; else a name that held the
        // word where a line wrote it over (rebase) - name is base plus k,
        // whatever the memory holds since
        Value base = Value();
        bool own = false;  // (r12: the variable's own value - relate_sum)
    };
    std::vector<Rel> rels_;
    // (r12) The variable set to a word of memory at a constant address and more,
    // `var135172 = mem[384] + ceil32(s) + 859`: the place an encoder's last loop
    // writes at, where the free pointer is `mem[384] + ceil32(s) + 475`. The
    // algebra gives a variable no value that reads memory; while neither the word
    // nor the variable changes the two are 384 apart (relate).
    static constexpr usize kOwnRels = 16;
    void relate_sum(Value name, Value v) {
        if (!name.is_name() || !v.has_flags(F_MEM) || v.has_flags(F_MSIZE) || reads_name(v, name)) return;
        Value word;
        for (const alg::LinTerm& t : alg::linear(v).terms) {
            if (!t.term.has_flags(F_MEM)) continue;
            if (!word.nil() || EvmInt(t.coeff) != EvmInt(1) || !t.term.is(Op::MEM, 1)) return;
            const Value rg = t.term[0];
            if (!rg.is(Op::RANGE, 2) || !rg[0].is_small() || rg[0].small_val() < 0 || rg[1] != Value::small(32)) return;
            word = t.term;
        }
        if (word.nil()) return;
        const Value k = alg::sub(v, word);
        if (k.has_flags(F_MEM) || exp_size(k, 64) >= 64) return;
        if (usize(std::count_if(rels_.begin(), rels_.end(), [](const Rel& r) { return r.own; })) >= kOwnRels)
            rels_.erase(std::find_if(rels_.begin(), rels_.end(), [](const Rel& r) { return r.own; }));
        rels_.push_back(Rel{name, u64(word[0][0].small_val()), k, Value(), true});
    }
    static Value word_range_of(u64 a) { return mem::make_range(Value::small(i64(a)), Value::small(32)); }
    // (r12) The relations made, as sums in the state of the memory there: what is
    // written past the variable leaves what lies past the word, and what is read
    // past the one is what was written past the other (MemState::hold_sum) - the
    // two paths of an if that end with the free pointer a number past what they
    // set the variable to, an encoder writing at the one, the call reading at the
    // other.
    static void hold_rels(std::span<const Rel> rels, mem::MemState& st) {
        for (const Rel& r : rels)
            st.hold_sum(r.name, alg::add(r.base.nil() ? mk(Op::MEM, word_range_of(r.word)) : r.base, r.k));
    }
    // (r6 49) r, about to go with its word written over (st: the memory
    // before the write), kept as name = base + k where a name holds the
    // word there - a variable set to a read of it that nothing changed
    // since (MemState::alias): the free pointer read again past a join of
    // two allocations (`_1852 = mem[64]`, the join's `_1788` mem[64] + 90)
    // - both names hold what they held, the word moves on. False when none
    // does (the relation goes).
    static bool rebase(Rel& r, const mem::MemState* st) {
        if (!r.base.nil()) return true;
        if (!st) return false;
        // (a place in the buffer the name points to, k >= 0: one before it
        // - the previous allocation's last word - is a place the floors
        // don't put past what is before it, read through the newer name)
        if (!r.k.is_small() || r.k.small_val() < 0) return false;
        const Value q = st->name_of(mk(Op::MEM, word_range_of(r.word)));
        if (q.nil() || !q.is_name() || q == r.name) return false;
        r.base = q;
        return true;
    }
    // e with the names of the relations to a name read as that name plus
    // their constant (rebase)
    Value as_base(Value e) const {
        if (!e.has_flags(F_VAR) || !(e.is_expr() || e.is_list() || e.is_name())) return e;
        SmallVec<Value, 8> from, to;
        for (const Rel& r : rels_)
            if (!r.base.nil() && reads_name(e, r.name)) {
                from.push_back(r.name);
                to.push_back(alg::add(r.base, r.k));
            }
        if (from.empty()) return e;
        const Value x = substitute(e, from.span(), to.span());
        return x == e ? e : simplify_exp(x);
    }
    // those a line (its summary) may change dropped (facts: those it is
    // decided with, null: none; st: the memory before it - one to a word
    // the line may write kept as one to the name that holds it, rebase)
    void drop_rels(const EffectSummary& s, const alg::Facts* facts, const mem::MemState* st = nullptr) {
        if (rels_.empty()) return;
        // (what k reads changed: memory it doesn't read)
        if (s.writes) std::erase_if(rels_, [&](const Rel& r) { return !r.k.is_int() && changes(s, summary(r.k)); });
        if (s.writes & S_VARS) {
            if ((s.writes_any & S_VARS) || s.var_writes.nil()) {
                rels_.clear();
                return;
            }
            std::erase_if(rels_, [&](const Rel& r) {
                for (Value w : s.var_writes.args())
                    if (w == r.name || w == r.base) return true;
                return false;
            });
        }
        if (s.writes & S_MEM) {
            const bool any = (s.writes_any & S_MEM) || s.mem_writes.nil();
            std::vector<Rel> kept;
            for (Rel r : rels_) {
                bool hit = r.base.nil() && any;
                if (r.base.nil() && !hit) {
                    const Value w = word_range_of(r.word);
                    // (r12: a place a relation gives, by the word it is past)
                    for (Value x : s.mem_writes.args())
                        if (!x.is(Op::RANGE, 2) ||
                            (mem::overlaps(x, w, facts) != Tri::False && (!st || mem::overlaps(st->as_sums(x), w, facts) != Tri::False)))
                            hit = true;
                }
                if (!hit || rebase(r, st)) kept.push_back(r);
            }
            rels_ = std::move(kept);
        }
    }
    // those a loop (the paths that go on) may change dropped (facts: the
    // floors inside it, with which its writes are decided; st: the memory
    // before it - rebase)
    void drop_loop_rels(Value loop, const alg::Facts& inside, const mem::MemState* st = nullptr) {
        if (rels_.empty()) return;
        // (what the loop does to a piece holding each word, as it does to
        // the pieces of the memory it meets - a write whose length the loop
        // changes, from its start on: a copy loop over a string whose length
        // word is read before it leaves the free pointer's word, below its
        // destination, r6 49)
        mem::MemState probe(false, &inside);
        for (usize i = 0; i < rels_.size(); ++i)
            probe.write(word_range_of(rels_[i].word),
                        mem::sized(Value::small(32), Value::name(NameKind::LOOP, 0xffd00000u + u32(i))));
        u32 fresh = 0;
        forget_loop(probe, loop, fresh, inside, true);
        const loops::LoopSummary& ls = loops::summary(loop);
        std::vector<Rel> kept;
        for (usize i = 0; i < rels_.size(); ++i) {
            Rel r = rels_[i];
            if (r.base.nil()) {
                const auto w = probe.read_word(word_range_of(r.word));
                if ((!w || *w != Value::name(NameKind::LOOP, 0xffd00000u + u32(i))) && !rebase(r, st)) continue;
            }
            if (!r.k.is_int() && changes(summary(loop), summary(r.k))) continue;
            bool set = false;
            if (!ls.written.nil())
                for (Value n : ls.written.args()) set = set || n == r.name || n == r.base;
            if (!set) kept.push_back(r);
        }
        rels_ = std::move(kept);
    }
    // The relations a loop makes at its exit (out): its variables whose
    // value there - the induction's endvars, or its endvars_mem where the
    // loop leaves what they read - is a word at a constant address plus
    // what reads no memory (`t = mem[64] + 100 + 32 * n`: a loop that
    // encodes an array from the free pointer on), or the name that holds
    // that word here (st: the memory before the loop) plus it; while the
    // loop leaves the word (decided as drop_loop_rels does, with the floors
    // inside it). The array that follows, from `t + 32` on, ends at `t + 32
    // + 32 * n2`: a call's data `mem[mem[64] len t + 32 * n2 - mem[64] +
    // 32]` is `mem[mem[64] len 32 * n + 32 * n2 + 132]` (relate).
    void loop_rels(Value loop, const mem::MemState& st, const alg::Facts& inside, std::vector<Rel>& out) {
        if (run_flags().msize) return;
        std::optional<loops::Induction> ind = loops::induction(loop);
        // (r12: the length its test reads from memory, where the floors say no
        // write of it is there)
        if (!ind && loop[0].has_flags(F_MEM)) {
            Value bound;
            ind = loops::induction_reading(loop, &inside, bound);
            if (ind && !bound.nil() && changes(summary(loop), summary(bound), &inside)) ind.reset();
        }
        if (!ind || ind->trips.nil()) return;
        struct Cand {
            Value name;
            u64 word;
            Value k;
        };
        SmallVec<Cand, 4> cands;
        for (Value list : {ind->endvars, ind->endvars_mem}) {
            if (!list.is_list()) continue;
            for (Value e : list.args()) {
                if (!e.is(Op::SETVAR, 2) || !e[1].is(Op::ADD) || cands.size() >= 8) continue;
                const alg::Linear lin = alg::linear(e[1]);
                for (const alg::LinTerm& t : lin.terms) {
                    if (EvmInt(t.coeff) != EvmInt(1)) continue;
                    // (the word itself, or the name that holds it here)
                    Value read = t.term;
                    if (read.is_name()) read = st.read_held(read);
                    if (!read.is(Op::MEM, 1)) continue;
                    const Value rg = read[0];
                    if (!rg.is(Op::RANGE, 2) || !rg[0].is_small() || rg[0].small_val() < 0 || rg[1] != Value::small(32))
                        continue;
                    const u64 a = u64(rg[0].small_val());
                    if (!scope_word(a)) continue;
                    Value k = alg::sub(e[1], t.term);
                    // (r12: a length read from memory - the loop's trips - as
                    // the variable that holds it here, not one the loop sets)
                    if (k.has_flags(F_MEM)) {
                        k = st.named(k);
                        if (changes(summary(loop), summary(k))) continue;
                    }
                    if (k.has_flags(F_MEM | F_MSIZE) || exp_size(k, 64) >= 64) continue;
                    cands.push_back(Cand{e[0], a, k});
                    break;
                }
            }
        }
        if (cands.empty()) return;
        // (what the loop does to a piece holding each word, and to the
        // names that hold them)
        mem::MemState probe(false, &inside);
        for (usize i = 0; i < cands.size(); ++i)
            probe.write(word_range_of(cands[i].word),
                        mem::sized(Value::small(32), Value::name(NameKind::LOOP, 0xffd00000u + u32(i))));
        u32 fresh = 0;
        forget_loop(probe, loop, fresh, inside);
        for (usize i = 0; i < cands.size(); ++i) {
            const auto w = probe.read_word(word_range_of(cands[i].word));
            if (!w || *w != Value::name(NameKind::LOOP, 0xffd00000u + u32(i))) continue;
            out.push_back(Rel{cands[i].name, cands[i].word, cands[i].k});
        }
    }
    // e with the variables of rels_ read as their words (mem[64] + k) where
    // that takes memory reads out of it (a difference of the two reads of
    // the free pointer): else e
    Value relate(Value e, const mem::MemState& st) {
        if (rels_.empty() || !(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
        SmallVec<Value, 8> from, to, to_word, from_name, to_name;
        bool any_held = false;
        const auto by_name = [&](const Rel& r, Value base) {
            if (!r.k.is_int() || r.own) return;
            from_name.push_back(r.name);
            to_name.push_back(alg::add(base, r.k));
        };
        for (const Rel& r : rels_) {
            if (std::find(from.begin(), from.end(), r.name) != from.end()) continue;  // (r12: its word first)
            from.push_back(r.name);
            // (r6 49: one rebased on a name, that name)
            if (!r.base.nil()) {
                to.push_back(alg::add(r.base, r.k));
                to_word.push_back(to.back());
                by_name(r, r.base);
                continue;
            }
            const Value word = mk(Op::MEM, word_range_of(r.word));
            // (the name that holds the word here, when a variable does: the
            // expression then has no more reads than it had)
            const Value held = st.name_of(word);
            to.push_back(alg::add(held.nil() ? word : held, r.k));
            to_word.push_back(alg::add(word, r.k));
            any_held = any_held || !held.nil();
            if (!held.nil()) by_name(r, held);
        }
        const Value e0 = substitute(e, from.span(), to.span());
        if (e0 == e && !any_held) return e;
        const u64 size = exp_size(e, 100000);
        const u32 reads = mem_reads(e);
        Value best = e;
        u64 best_size = size;
        auto consider = [&](Value x) {
            const Value y = simplify_exp(x);
            const u64 n = exp_size(y, 100000);
            if (n < best_size && mem_reads(y) <= reads) {
                best = y;
                best_size = n;
            }
        };
        consider(e0);
        // (and the word itself where a name holds it: the two reads of the
        // word cancel where the expression reads the word, not the name)
        if (any_held) consider(substitute(e, from.span(), to_word.span()));
        // (r12) A place past the variable, the pointer the code read once the two
        // paths met holding what it is a number away from: written past that one,
        // as the places written after it are. What lies between two of them is a
        // number then, whichever of the two each was reached from (the text of
        // an image built in two dozen pieces, c00092: its length `_1788 - _1852 -
        // 38` where only the last one's end was still past the variable).
        if (best == e && !from_name.empty()) {
            const Value y = simplify_exp(in_sums(e, from_name.span(), to_name.span()));
            if (y != e && exp_size(y, 100000) <= size + 1 && mem_reads(y) <= reads) return y;
        }
        return best;
    }
    // e with the variables from, where they are terms of a sum, as to
    static Value in_sums(Value e, std::span<const Value> from, std::span<const Value> to) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
        check_stack();
        const auto as = [&](Value v) {
            const auto it = std::find(from.begin(), from.end(), v);
            return it == from.end() ? v : to[usize(it - from.begin())];
        };
        const bool sum = e.is(Op::ADD);
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            Value n = a;
            if (a.is_name())
                n = sum ? as(a) : a;
            else if (sum && a.is(Op::MUL, 2) && a[0].is_int() && a[1].is_name())
                n = as(a[1]) == a[1] ? a : alg::mul(a[0], as(a[1]));
            else
                n = in_sums(a, from, to);
            changed |= n != a;
            args.push_back(n);
        }
        return !changed ? e : sum ? alg::add(args.span()) : mk_like_checked(e, args.span());
    }
    Value related(Value l, const mem::MemState& st) {
        if (sources || rels_.empty()) return l;
        const Value r = map_line_exprs(l, [&](Value e, Pos) { return relate(e, st); });
        // (not a rewrite that leaves a slice of a few bytes at the pointer
        // where the length was an expression: that data, no longer taken for
        // a call's arguments, would show as a function's selector)
        return r != l && short_slices(r) > short_slices(l) ? l : r;
    }
    // The relations a join makes: the variables the SETVARs that end the
    // path through each branch that goes on (past checks whose other branch
    // ends) set to the value of a word at a constant address there plus the
    // same constant - the words each branch knows (pieces), different on the
    // two. (t, e: the branches walked; st_t, st_e: the memory at their ends.)
    void join_rels(Value t, Value e, const mem::MemState& st_t, const mem::MemState& st_e, std::vector<Rel>& out) const {
        if (run_flags().msize) return;
        SmallVec<Value, 16> tt, et;
        end_sets(t, tt, !set_words.empty());
        end_sets(e, et, !set_words.empty());
        if (tt.empty() || et.empty()) return;
        struct Word {
            u64 addr;
            Value vt, ve;
        };
        SmallVec<Word, 4> words;
        // (r12: the word itself where a branch doesn't know its value - the
        // variable is set to the read of it, `_419 = mem[64]`, there, to the sum
        // that the word is on the other path, `_164 + 576`)
        const auto add_word = [&](i64 a) {
            if (words.size() >= (set_words.empty() ? 4 : 8) || a < 0) return;
            if (!scope_word(u64(a)) && std::ranges::find(set_words, u64(a)) == set_words.end()) return;
            for (const Word& w : words)
                if (w.addr == u64(a)) return;
            const Value rng = word_range_of(u64(a)), raw = mk(Op::MEM, rng);
            // (or, once two paths left it, the variable that is the word there: a
            // chain of joins, each with a variable of its own for the pointer)
            const auto value = [&](const mem::MemState& st) {
                const auto w = st.read_word(rng);
                return w && !w->has_flags(F_MEM) ? *w : kToldPlaces ? st.named(raw) : raw;
            };
            const Value wt = value(st_t), we = value(st_e);
            if (wt != we || wt == raw) words.push_back(Word{u64(a), wt, we});
        };
        const auto known_words = [&](const mem::MemState& st) {
            for (const auto& p : st.pieces())
                if (p.range.is(Op::RANGE, 2) && p.range[0].is_small() && p.range[1] == Value::small(32)) add_word(p.range[0].small_val());
        };
        known_words(st_t);
        for (const auto& sets : {tt.span(), et.span()})
            for (Value x : sets) {
                if (!x[1].has_flags(F_MEM)) continue;
                for (const alg::LinTerm& t : alg::linear(x[1]).terms)
                    if (t.term.is(Op::MEM, 1) && t.term[0].is(Op::RANGE, 2) && t.term[0][0].is_small() && t.term[0][1] == Value::small(32) &&
                        EvmInt(t.coeff) == EvmInt(1))
                        add_word(t.term[0][0].small_val());
            }
        // (r12: and those the other branch alone knows: this one has a variable
        // that is the word, from a join in it)
        if (kToldPlaces) known_words(st_e);
        if (words.empty()) return;
        for (u32 i = 0; i < tt.size(); ++i) {
            const Value x = tt[i][0], vt = tt[i][1];
            bool last = true;
            for (u32 j = i + 1; j < tt.size(); ++j) last = last && tt[j][0] != x;
            if (!last || reads_set(vt, tt.span().subspan(i + 1))) continue;
            u32 k = et.size();
            for (u32 j = 0; j < et.size(); ++j)
                if (et[j][0] == x) k = j;
            if (k == et.size()) continue;
            const Value ve = et[k][1];
            if (vt == ve || reads_set(ve, et.span().subspan(k + 1))) continue;
            for (const Word& w : words) {
                const auto dt = alg::const_diff(kToldPlaces ? st_t.named(vt) : vt, w.vt), de = alg::const_diff(kToldPlaces ? st_e.named(ve) : ve, w.ve);
                if (!dt || !de || *dt != *de || !dt->is_small() || dt->small_val() <= -(i64(1) << 32) ||
                    dt->small_val() >= (i64(1) << 32))
                    continue;
                out.push_back(Rel{x, w.addr, *dt});
                break;
            }
        }
    }
    // (r12) What memory holds at range, where the read of it as it stands
    // (got) leaves it open: read again at the place written past a variable
    // that is the word the place is reached from less a constant (rels_, or
    // what the name that holds the word is past it). The two paths of an if
    // that allocate each at a place of its own leave what they wrote at the
    // places of their merge variable, `_2864 + 288` (joined.hpp), and the
    // free pointer that constant past it: a call's data read at `mem[64]` is
    // what lies at `_2864 + 288` - the same place, by the relation, whatever
    // the values. Taken where all of it is known then, or - the bytes of a
    // call - where it begins with bytes that are, which it didn't (its
    // selector: an array a loop fills past it may stay memory).
    std::optional<Value> read_from_related(Value range, Pos pos, const mem::MemState& st, std::optional<Value> got) {
        const auto begins_known = [](const Value v) {
            return v.is(Op::DATA) && v.size() && !v[0].has_flags(F_MEM);
        };
        // (where the word it is reached from is known now: how long it is, by the
        // variables that are that word and more)
        if (const Value at = relate(range, st); at != range) {
            const std::optional<Value> v = read_at(at, pos, st);
            if (v && (!v->has_flags(F_MEM) || (pos != Pos::Word && begins_known(*v) && !(got && begins_known(*got))))) return v;
        }
        for (const Rel& r : rels_) {
            if (!r.k.is_int()) continue;
            const Value from = r.base.nil() ? mk(Op::MEM, word_range_of(r.word)) : r.base;
            SmallVec<Value, 2> of{from};
            if (r.base.nil())
                if (const Value held = st.name_of(from); !held.nil() && held != r.name) of.push_back(held);
            const Value x = alg::sub(r.name, r.k);
            SmallVec<Value, 2> to;
            for (u32 i = 0; i < of.size(); ++i) to.push_back(x);
            const Value at = substitute(range, of.span(), to.span());
            if (at == range) continue;
            const std::optional<Value> v = read_at(simplify_exp(at), pos, st);
            if (!v) continue;
            if (!v->has_flags(F_MEM) || (pos != Pos::Word && begins_known(*v) && !(got && begins_known(*got)))) return v;
        }
        return got;
    }
    // the variables known to hold what another holds here (one set to a
    // read a name held), while neither is set again
    std::vector<std::pair<Value, Value>> renames_;
    // (r8) the variables set to the read of a word of memory a name holds
    // there (first: the variable, second: the name - a join's name, a
    // pointer the code wrote there), while neither is set again: the lines
    // that follow read the variable as the name (as_copied) - one name for
    // one value, the one the pieces written through the word's value are at
    // (`_3 = 160 | 192` where the arms join, `_1 = mem[64]` and `_2 =
    // mem[64]` both _3: what is written at _1 + 84 is read at _2 + 84)
    std::vector<std::pair<Value, Value>> copies_;
    Value as_copied(Value e) const {
        if (copies_.empty() || !e.has_flags(F_VAR)) return e;
        SmallVec<Value, 8> from, to;
        for (const auto& [f, t] : copies_) {
            from.push_back(f);
            to.push_back(t);
        }
        return substitute(e, from.span(), to.span());
    }
    // (r12, a hypothesis' walk: verified_head) the variables set to what the
    // walk knows memory to hold there - a pointer a field of a struct holds,
    // `p = mem[s + 64]` -, each with that value, while nothing changes either:
    // the lines that follow read the value. The algebra has such a variable as
    // what the trace sets it to, the read, and a write of the body through it,
    // `mem[p + 32 * i + 32] = x`, would be one anywhere: the pieces at the
    // head gone with the field, no loop that fills an array a struct points to
    // verified. (The walk that counts writes the value in the line: the next
    // round's variable is the value.)
    static constexpr usize kMaxKnown = 32;
    std::vector<std::pair<Value, Value>> known_;
    Value as_known(Value e) const {
        if (!e.has_flags(F_VAR)) return e;
        SmallVec<Value, 8> from, to;
        for (const auto& [f, t] : known_) {
            from.push_back(f);
            to.push_back(t);
        }
        const Value x = substitute(e, from.span(), to.span());
        return x == e ? e : simplify_exp(x);
    }
    void drop_known(const EffectSummary& s) {
        if (known_.empty() || !s.writes) return;
        const bool any = (s.writes & S_VARS) && ((s.writes_any & S_VARS) || s.var_writes.nil());
        std::erase_if(known_, [&](const std::pair<Value, Value>& p) {
            if (any) return true;
            if (s.writes & S_VARS)
                for (Value w : s.var_writes.args())
                    if (w == p.first) return true;
            return changes(s, summary(p.second));
        });
    }
    // e with each of those read as the other
    Value renamed(Value e) const {
        SmallVec<Value, 8> from, to;
        for (const auto& [f, t] : renames_) {
            from.push_back(f);
            to.push_back(t);
        }
        return substitute(e, from.span(), to.span());
    }
    // (r6 47) the words at constant places one branch of an if wrote with a
    // value and the other left zero (both known, 32 bytes), one of them a
    // flag - set to 1: after the join each word is its value where the
    // condition held, zero else - bool(cond) * value (a flag and its fields,
    // written together: `if c: mem[352] = x; mem[384] = 1`, then `if
    // mem[384]: f(mem[352])` - the flag the condition, a field read where
    // the path decides it: zero_read); a value and a condition that read no
    // memory (as the pieces' values: forgotten where what they read changes)
    void zero_flags(const mem::MemState& a, const mem::MemState& b, Value cond,
                    std::vector<std::pair<Value, Value>>& out) {
        if (cond.has_flags(F_MEM | F_MSIZE)) return;
        auto word_at = [](const mem::MemState& st, Value range) -> Value {
            for (const auto& p : st.pieces())
                if (p.range == range) return p.value;
            return Value();
        };
        auto zero = [](Value v) { return v.is(Op::SIZED, 2) && v[0] == Value::small(32) && v[1] == Value::small(0); };
        auto plain = [](Value v) {
            return !v.nil() && v.is(Op::SIZED, 2) && v[0] == Value::small(32) && !v[1].has_flags(F_MEM | F_MSIZE) &&
                   !mem::is_bytes(v[1]);
        };
        for (int side = 0; side < 2; ++side) {
            const mem::MemState& w = side == 0 ? a : b;
            const mem::MemState& z = side == 0 ? b : a;
            // (the words of the branch: one of them a flag - 1 -, or none)
            std::vector<std::pair<Value, Value>> words;
            bool flag = false;
            for (const auto& p : w.pieces()) {
                if (!p.range.is(Op::RANGE, 2) || !p.range[0].is_small() || p.range[1] != Value::small(32)) continue;
                if (!plain(p.value) || zero(p.value)) continue;
                if (!zero(word_at(z, p.range))) continue;
                words.push_back({p.range, p.value[1]});
                flag = flag || p.value[1] == Value::small(1);
            }
            if (!flag) continue;
            const Value c = side == 0 ? alg::iszero(alg::iszero(cond)) : alg::iszero(cond);
            for (const auto& [range, x] : words) {
                const Value v = alg::mul(c, x);
                out.push_back({range, mk(Op::SIZED, Value::small(32), v)});
                if (x != Value::small(1)) zero_sel_.push_back({v, c, x});
            }
        }
    }
    // (zero_flags: the values made of a field that isn't a constant, the
    // condition and the field - read as the field or zero where the path
    // decides the condition, else left a read: zero_read)
    std::vector<std::array<Value, 3>> zero_sel_;
    // got, what a read found, with zero_flags' values in it as their fields
    // or zero where the path's conditions decide their conditions; nullopt
    // where one's isn't decided (a field read past the join with its flag
    // undecided: the read as it is)
    std::optional<Value> zero_read(Value got) const {
        if (zero_sel_.empty()) return got;
        bool undecided = false;
        Memo<Value, Value> memo;
        const Value r = zero_sub(got, undecided, memo);
        if (undecided) return std::nullopt;
        return r;
    }
    Value zero_sub(Value e, bool& undecided, Memo<Value, Value>& memo) const {
        if (undecided || !(e.is_expr() || e.is_list())) return e;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        for (const auto& sel : zero_sel_)
            if (sel[0] == e) {
                const Tri t = alg::eval_bool(sel[1], &conds_);
                if (t == Tri::None) {
                    undecided = true;
                    return e;
                }
                const Value x = t == Tri::True ? sel[2] : Value::small(0);
                memo.put(e, x);
                return x;
            }
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value n = zero_sub(a, undecided, memo);
            changed |= n != a;
            args.push_back(n);
        }
        const Value r = changed ? mk_like_checked(e, args.span()) : e;
        memo.put(e, r);
        return r;
    }
    // e with each name of a class of those read as the newest of the class
    // (a pair's names hold one value; a name is in one pair as the one set
    // at most - drop_renames before each: the classes are chains, q holds
    // p's value, r q's; the newest, the last one set: r)
    Value as_newest(Value e) const {
        if (renames_.empty() || !e.has_flags(F_VAR)) return e;
        const usize n = renames_.size();
        // (the name at the end of each pair's chain: its class)
        SmallVec<Value, 8> roots;
        for (const auto& pr : renames_) {
            Value root = pr.second;
            for (usize k = 0; k < n; ++k) {
                const auto it = std::find_if(renames_.begin(), renames_.end(), [&](const auto& x) { return x.first == root; });
                if (it == renames_.end()) break;
                root = it->second;
            }
            roots.push_back(root);
        }
        SmallVec<Value, 8> from, to;
        auto add = [&](Value x, Value newest) {
            if (x == newest || std::find(from.begin(), from.end(), x) != from.end()) return;
            from.push_back(x);
            to.push_back(newest);
        };
        for (usize i = 0; i < n; ++i) {
            Value newest;
            for (usize j = 0; j < n; ++j)
                if (roots[j] == roots[i]) newest = renames_[j].first;
            add(renames_[i].first, newest);
            add(roots[i], newest);
        }
        return substitute(e, from.span(), to.span());
    }
    // those a line (its summary) may set dropped
    void drop_renames(const EffectSummary& s) {
        drop_known(s);
        if ((renames_.empty() && copies_.empty()) || !(s.writes & S_VARS)) return;
        if ((s.writes_any & S_VARS) || s.var_writes.nil()) {
            renames_.clear();
            copies_.clear();
            return;
        }
        const auto set = [&](const std::pair<Value, Value>& p) {
            for (Value w : s.var_writes.args())
                if (w == p.first || w == p.second) return true;
            return false;
        };
        std::erase_if(renames_, set);
        std::erase_if(copies_, set);
    }
};

}  // namespace

namespace {

// the lines of a trace, those of its branches and loops' bodies with them
u64 count_lines(Value t) {
    if (!t.is_list()) return 0;
    check_stack();
    u64 n = t.size();
    for (Value l : t.args()) {
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3))
            n += count_lines(l[1]) + count_lines(l[2]);
        else if (l.is(Op::WHILE, 4))
            n += count_lines(l[1]);
    }
    return n;
}

}  // namespace

bool writes_memory_hashes(Value trace) {
    if (!(trace.is_expr() || trace.is_list()) || !trace.has_flags(F_MEM)) return false;
    std::vector<Value> todo{trace};
    MemoSet<Value> seen;
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM) || !seen.add(v)) continue;
        if (v.is(Op::SETMEM, 2)) {
            if (v[0].is(Op::RANGE, 2) && v[0][1] == Value::small(32) && !v[0][0].is_int())
                if (const auto w = mem::as_word(v[1]); w && memory_hash(*w)) return true;
            continue;
        }
        if (v.is_expr() && !has(v.op(), LINE)) continue;
        for (Value x : v.children()) todo.push_back(x);
    }
    return false;
}

namespace {

// where msize is read, a write no read sees is dropped only where msize
// isn't read after it or where it doesn't move it: within what the entry
// lines wrote - the memory is that large on every path
u64 entry_msize() {
    u64 lo = 0;
    if (run_flags().msize && run_flags().entry_lines.is_list())
        for (Value l : run_flags().entry_lines.args())
            if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][0].is_small() && l[0][1].is_small()) {
                const i64 p = l[0][0].small_val(), n = l[0][1].small_val();
                if (p >= 0 && n > 0 && p <= (i64(1) << 40) && n <= (i64(1) << 40)) lo = std::max(lo, (u64(p + n) + 31) & ~u64(31));
            }
    return lo;
}

// The exact walk on t, or t where that walk made it: what it leaves is read,
// and a round that changes nothing else has nothing for it - the walk again
// for no line, a sixth of the time of the rounds that need it (c00638).
Value exact_walk(Value t, const alg::Facts& floors) {
    RunFlags& f = run_flags();
    if (t.raw() == f.exact_done && !mem::why_flags().on) return t;
    const Value r = drop_dead_writes(t, floors, entry_msize());
    f.exact_done = r.raw();
    return r;
}

}  // namespace

Value drop_unread_writes(Value trace) {
    if (!trace.is_list()) return trace;
    const FloorScope scope(trace);
    const alg::Facts floors = entry_floors();
    const ExactWrites exact;
    return exact_walk(trace, floors);
}

Value cleanup_mems(Value trace) {
    if (!trace.is_list()) return trace;
    trace = told_exactly(trace);
    const FloorScope scope(trace);
    const bool msize = run_flags().msize;
    // (where msize is read, a read of memory nothing wrote touches it: not
    // zeroes)
    std::vector<u64> read_words;
    {
        MemoSet<Value> seen;
        constant_reads(trace, read_words, seen);
    }
    const PlaceReads place_reads(trace);
    // (the floors where the trace starts, for the backward walk's)
    alg::Facts entry;
    // the forward walk (opaque: the hashes of memory read as the words that
    // hold them; again: those its reads resolved twice or more - hash_words)
    auto forward = [&](bool count, std::vector<u64> folded, std::vector<u64>* again) {
        mem::MemState st(run_flags().fresh && !msize);
        alg::Facts fl;  // the floors (simplify/floor.hpp)
        st.set_facts(&fl);
        FreshNames fresh(trace);
        Forward fw(fresh, read_words);
        fw.set_probe_limit(count_lines(trace));
        fw.set_pointer_words(pointer_words(trace));
        fw.set_place_reads(&place_reads);
        fw.set_trace(trace);
        fw.set_fold(count, std::move(folded));
        // what the lines before the trace wrote (the dispatcher's)
        if (run_flags().entry_lines.is_list()) {
            fw.snapshots = false;
            (void)fw.walk(run_flags().entry_lines, st, fl);
            fw.snapshots = true;
        } else {
            fl = entry_floors();
        }
        entry = fl;
        const Value t = fw.without_unused_names(fw.place_lasts(fw.walk(trace, st, fl)));
        if (again) *again = fw.hashes_read_again();
        return t;
    };
    const std::vector<u32> kept_tmps = run_flags().kept_tmps;
    // (the walk after the rounds: the hashes of memory two lines or more
    // hold folded back - a first walk counts them)
    const bool fold = run_flags().fold_hashes && !msize;
    std::vector<u64> again;
    Value t = forward(fold, {}, fold ? &again : nullptr);
    if (!again.empty()) {
        // (the first walk's names: gone with it)
        run_flags().kept_tmps = kept_tmps;
        t = forward(false, std::move(again), nullptr);
    }
    return run_flags().exact_writes ? exact_walk(t, entry) : drop_dead_writes(t, entry, entry_msize());
}

namespace {

// a SETMEM of bytes in two parts or more in v (any depth)
bool has_parted_write(Value v, MemoSet<Value>& seen) {
    if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return false;
    if (v.is(Op::SETMEM, 2)) return v[1].is(Op::DATA) && v[1].size() >= 2;
    if (v.is_expr() && !(v.is(Op::IF) || v.is(Op::MERGED_IF) || v.is(Op::WHILE) || v.is(Op::LOOP_PATH))) return false;
    for (Value a : v.args())
        if (has_parted_write(a, seen)) return true;
    return false;
}

}  // namespace

// (r6 40) The writes whose bytes a range of memory holds where they are -
// copies the rounds resolved into what they copy - written as the copy of
// that range (Forward::from_source); nothing else changes: the lines as
// they are, what they write known as cleanup_mems' forward walk knows it.
// A final pass (display: the rounds resolve the copies' reads, so that the
// lines that read the copy find the bytes); not where msize is read.
// (r12) The reads of memory that a variable of the trace still holds - the word
// it was set to, nothing written there since -, and those of a part of such a
// word, as the variable: `address(_29)` for `mem[ceil32(_1) + 172 len 20]`,
// `_29 = mem[ceil32(_1) + 160]` set before. The rounds put a variable's value
// where the floors show its word unchanged, for the passes that read through
// it; the text says what the code named.
Value named_raw(Value trace);
namespace {
// (r12) the words at constant places that lines of v set a variable to
void words_set_to(Value v, std::vector<u64>& out, MemoSet<Value>& seen) {
    if (!v.is_list() || !seen.add(v)) return;
    check_stack();
    for (Value l : v.args()) {
        if (l.is(Op::SETVAR, 2) && l[1].is(Op::MEM, 1) && l[1][0].is(Op::RANGE, 2) && l[1][0][0].is_small() && l[1][0][0].small_val() >= 0 &&
            l[1][0][1] == Value::small(32))
            if (const u64 a = u64(l[1][0][0].small_val()); std::ranges::find(out, a) == out.end()) out.push_back(a);
        for (u32 i = 0; l.is_expr() && i < l.size(); ++i)
            if (arg_kind(l.op(), i) == Arg::Trace) words_set_to(l[i], out, seen);
    }
}
}  // namespace
Value held_reads(Value trace) {
    if (!trace.is_list() || run_flags().msize || !trace.has_flags(F_MEM)) return trace;
    const FloorScope scope(trace);
    std::vector<u64> set_words;
    {
        MemoSet<Value> seen;
        words_set_to(trace, set_words, seen);
    }
    MemoSet<Value> repeated;
    repeated_lines(trace, repeated, true);
    std::unordered_map<u64, Value> shared;
    const auto walk = [&](bool gather) {
        mem::MemState st(run_flags().fresh);
        alg::Facts fl;
        st.set_facts(&fl);
        FreshNames fresh(trace);
        Forward fw(fresh, {});
        fw.set_probe_limit(count_lines(trace));
        fw.snapshots = false;
        fw.sources = true;
        if (run_flags().entry_lines.is_list()) (void)fw.walk(run_flags().entry_lines, st, fl);
        fw.held = true;
        fw.set_words = set_words;
        fw.repeated = &repeated;
        fw.shared = &shared;
        fw.gather = gather;
        return fw.walk(trace, st, fl);
    };
    // (the walk that finds what the lines of more than one place are at each:
    // the one that counts where none of them changes)
    Value r = walk(true);
    for (const auto& [line, now] : shared)
        if (!now.nil() && now.raw() != line) {
            r = walk(false);
            break;
        }
    return named_raw(r);
}

namespace {

// how many lines of v read each word of a buffer, each part of one (Forward::
// raw_words_of)
void count_raw(Value v, std::unordered_map<u64, std::pair<Value, u32>>& n) {
    if (!v.is_list()) return;
    check_stack();
    for (Value l : v.args()) {
        SmallVec<Value, 8> ws;
        Forward::raw_words_of(l, ws);
        Forward::raw_words_of(l, ws, true);
        for (Value w : ws) {
            auto& [word, k] = n[w.raw()];
            word = w;
            ++k;
        }
        for (u32 i = 0; l.is_expr() && i < l.size(); ++i)
            if (arg_kind(l.op(), i) == Arg::Trace) count_raw(l[i], n);
    }
}
void count_names(Value v, std::unordered_map<u64, u32>& n) {
    if (v.is_name()) {
        ++n[v.raw()];
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return;
    check_stack();
    for (Value a : v.is(Op::SETVAR, 2) ? v.args().subspan(1) : v.args()) count_names(a, n);
}
// t without the lines that set the names of back, each read as its value
Value names_as_values(Value t, const std::unordered_map<u64, Value>& back, Memo<Value, Value>& memo) {
    if (t.is_name()) {
        const auto it = back.find(t.raw());
        return it == back.end() ? t : names_as_values(it->second, back, memo);
    }
    if (!(t.is_expr() || t.is_list()) || !t.has_flags(F_VAR)) return t;
    if (const Value* r = memo.find(t)) return *r;
    check_stack();
    SmallVec<Value, 16> args;
    bool changed = false;
    for (Value a : t.args()) {
        if (t.is_list() && a.is(Op::SETVAR, 2) && back.contains(a[0].raw())) {
            changed = true;
            continue;
        }
        const Value n = names_as_values(a, back, memo);
        changed |= n != a;
        args.push_back(n);
    }
    const Value r = !changed ? t : t.is_list() ? mk_list(args.span(), ListKind(t.node()->op)) : mk_like_checked(t, args.span());
    memo.put(t, r);
    return r;
}

}  // namespace

// (r12) The words of buffers that two lines or more still read as raw memory,
// `mem[_92]` in a loop's test, in the place of the zeroes past its bytes and in the
// length of a call's data, with a name: one variable set to the word before the
// first of them, read by the others while it holds (Forward::name_raw). The code
// had that variable; the rounds put its value in its readers, showing with every
// floor and sum they know that nothing wrote there between them, and the naming
// (name_values), which knows less, takes a write for one that may be there and
// gives each reader a name of its own, read once, put back. This walk knows what
// the rounds knew. A name one line alone reads in the end is put back.
Value named_raw(Value trace) {
    std::unordered_map<u64, std::pair<Value, u32>> reads;
    count_raw(trace, reads);
    MemoSet<Value> words, parts;
    bool any = false;
    for (const auto& [raw, x] : reads)
        if (x.second >= 2) any |= (x.first[0][1] == Value::small(32) ? words : parts).add(x.first);
    if (!any) return trace;
    MemoSet<Value> repeated;
    repeated_lines(trace, repeated, true);
    mem::MemState st(run_flags().fresh);
    alg::Facts fl;
    st.set_facts(&fl);
    FreshNames fresh(trace);
    Forward fw(fresh, {});
    fw.set_probe_limit(count_lines(trace));
    fw.snapshots = false;
    fw.sources = true;
    if (run_flags().entry_lines.is_list()) (void)fw.walk(run_flags().entry_lines, st, fl);
    fw.held = true;
    fw.repeated = &repeated;
    fw.raw_words = &words;
    fw.raw_parts = &parts;
    Value t = fw.walk(trace, st, fl);
    if (fw.raw_names.empty()) return trace;
    // (read once: by the line after it, or by none - a loop's test the loop
    // changes)
    std::unordered_map<u64, u32> n;
    count_names(t, n);
    std::unordered_map<u64, Value> values, back;
    {
        SmallVec<Value, 64> todo{t};
        MemoSet<Value> seen;
        while (!todo.empty()) {
            const Value x = todo.back();
            todo.pop_back();
            if (!(x.is_expr() || x.is_list()) || !seen.add(x)) continue;
            if (x.is(Op::SETVAR, 2)) values[x[0].raw()] = x[1];
            for (Value a : x.args()) todo.push_back(a);
        }
    }
    for (Value k : fw.raw_names)
        if (n[k.raw()] < 2) back[k.raw()] = values[k.raw()];
    if (!back.empty()) {
        Memo<Value, Value> memo;
        t = names_as_values(t, back, memo);
    }
    // (those a check decided past here leaves one reader: put_back_words)
    for (Value k : fw.raw_names)
        if (k.is_name(NameKind::TMP) && !back.contains(k.raw())) run_flags().word_tmps.push_back(k.name_id());
    return t;
}

Value copies_from_sources(Value trace) {
    if (!trace.is_list() || run_flags().msize) return trace;
    {
        MemoSet<Value> seen;
        if (!has_parted_write(trace, seen)) return trace;
    }
    const FloorScope scope(trace);
    mem::MemState st(run_flags().fresh);
    alg::Facts fl;
    st.set_facts(&fl);
    FreshNames fresh(trace);
    Forward fw(fresh, {});
    fw.set_probe_limit(count_lines(trace));
    fw.snapshots = false;
    fw.sources = true;
    if (run_flags().entry_lines.is_list())
        (void)fw.walk(run_flags().entry_lines, st, fl);
    else
        fl = entry_floors();
    return fw.walk(trace, st, fl);
}

// (r12) A final pass (display, after the names are made): `_13 = mem[_10 +
// 192]`, an offset or a length the code read back from its copy of the
// calldata, or of what a call returned, is the word of those it is, `_13 =
// cd[_param3 + _10 + 68]`, `_7 = ext_call.return_data[0]`, where the tests of
// the path put the read inside the copy. The rounds left it
// memory's (Forward::kept_place, and the words at constant places the trace
// reads as pointers), and the places read the variable: nothing after this
// asks where they are.
Value given_offsets(Value trace) {
    if (!trace.is_list() || !run_flags().kept_places || run_flags().msize) return trace;
    const FloorScope scope(trace);
    mem::MemState st(run_flags().fresh);
    alg::Facts fl;
    st.set_facts(&fl);
    FreshNames fresh(trace);
    Forward fw(fresh, {});
    fw.set_probe_limit(count_lines(trace));
    fw.snapshots = false;
    fw.sources = fw.offsets = true;
    if (run_flags().entry_lines.is_list())
        (void)fw.walk(run_flags().entry_lines, st, fl);
    else
        fl = entry_floors();
    return fw.walk(trace, st, fl);
}

}  // namespace pan::simplify
