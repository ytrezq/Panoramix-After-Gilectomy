// The simplifier's own helpers, shared by its files (not a public API).
#pragma once

#include <functional>
#include <vector>

#include <functional>
#include <optional>
#include <span>

#include "algebra/facts.hpp"
#include "core/base.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "core/value.hpp"

namespace pan::mem {
class MemState;
}

namespace pan::simplify {

// ---- expressions (exp.cpp) ------------------------------------------------------------

// where an expression stands: a word, a byte element (bytes: its width
// explicit), or either (a SIZED's or a SETMEM's value: a word is its low
// bytes, bytes are themselves)
enum class Pos : u8 { Word, Bytes, Any };
// the position of operand i of an expression or a line of op
Pos operand_pos(Op op, u32 i, u32 n);
Value simplify_word(Value e);
Value simplify_bytes(Value e);
Value simplify_at(Value e, Pos pos);
// (r12) d, the bytes of a DATA, with each value that runs over the edge of
// two parts - its bytes beside a number's in one word, the rest in the next
// part - as one part of its own (lines.cpp over_edge): the same bytes
Value whole_values(Value d);
// x = MUL(c, y) zero exactly when y is: c odd (a bijection mod 2^256), or y
// below 2^(256 - the trailing zeros of c) - y then; nullopt otherwise
std::optional<Value> same_truth_factor(Value x);
// (r12) the comparison an expression a - b is 0 exactly when it holds, of
// two fields at the top of their words (`Mask(16, 240, x) - (y << 240)`: x
// >> 240 == y); nullopt: not such a difference
std::optional<Value> fields_eq(Value e);

// lot 4's mem::overlaps, memoized per pair until the context's caches are
// cleared (effects.cpp)
Tri overlaps(Value r1, Value r2);

// ---- lines (lines.cpp) ----------------------------------------------------------------

// what an operand of a line is
enum class Arg : u8 {
    Expr,     // an expression (word or bytes: operand_pos)
    Trace,    // a TRACE (IF's branches, WHILE's body)
    Setvars,  // a LIST of SETVAR lines (WHILE CONTINUE LABEL GOTO)
    Values,   // a LIST of word expressions (INTERNAL's arguments, LEAVE's values, ASM's stack)
    Raw,      // left as it is (ids, names, pcs, reasons)
};
Arg arg_kind(Op op, u32 i);

// the line with its expressions simplified (and the traces in it); NIL: it
// does nothing (dropped)
Value simplify_line(Value line);

// (r8) out: the lines the trace holds in more than one place - the endings two
// branches share, which the folder writes once after the if: a name one path
// holds for what they read and the other doesn't would make them two
// (r12: nested: with the lines of their own branches and loops; each: told of
// each line, once)
void repeated_lines(Value trace, MemoSet<Value>& out, bool nested = false, const std::function<void(Value)>& each = {});

// a line rebuilt with f applied to each expression operand (Expr operands,
// Setvars' values, Values' items): f(Value expr, Pos pos) -> Value; traces
// left to the caller (as they are). The line itself when nothing changes.
template <class F>
Value map_line_exprs(Value line, F&& f);

// what the run of simplify_trace says of its trace
struct RunFlags {
    bool msize = false;    // the trace reads MSIZE: memory reads and writes stay where they are
    bool dubious = false;  // SimplifyOptions::dubious
    Value entry_lines;     // SimplifyOptions::entry_lines
    bool fresh = false;    // SimplifyOptions::fresh_memory
    const CallFacts* called = nullptr;  // SimplifyOptions::called
    // the ids of the _N the algebra was given values of (set_variables: the
    // trace's as simplify_trace got it), sorted - a name made later (name_values)
    // is none of them, the ranges would read it as that old variable
    std::vector<u32> installed_tmps;
    // (r12) those of them given a value that reads memory, sorted: the ranges
    // know nothing of it, whatever the memory pass finds the read to be
    std::vector<u32> unread_tmps;
    // the ids of the _N the memory pass made to name a loop's last write
    // (mems.cpp place_lasts), sorted: cleanup_vars keeps their names - the
    // write in the loop reads the name, as the reads past the loop do, not
    // the value written out once more
    std::vector<u32> kept_tmps;
    // (r12) the ids of the _N that two arms of an if set to one value
    // (arms.cpp agreeing_arms), sorted: the if gone, the variable the paths met
    // in keeps its name where a line would print wide with the value in it
    std::vector<u32> met_tmps;
    // cleanup_mems' walk after the rounds (simplify.cpp): the hashes of
    // memory read back from the words they were written in folded into
    // those reads (mems.cpp hash_fold)
    bool fold_hashes = false;
    // (r12) the passes on loops are on: cleanup_mems makes a copy in words
    // that nothing reads one write before it drops it
    bool loops = false;
    // the backward walk is the exact one (deadwrites.cpp): ExactWrites'
    bool exact_writes = false;
    // the trace that walk made last (as a word to compare with; 0: none since
    // the context compacted): it has none to drop
    u64 exact_done = 0;
    // that walk dropped writes of the trace (simplify.cpp): what they said of
    // the variables is to be found in the variables (floor.cpp place_past)
    bool unread_gone = false;
    // the names the naming made for words of memory (vars.cpp), sorted, and
    // those of the walk after it (mems.cpp named_raw): put_back_words
    std::vector<u32> word_tmps;
    // (r12) the memory pass left memory's a word that is the calldata's, for
    // the places made of it (mems.cpp kept_place), or one that may be a call's
    // (copied_bytes): given_offsets
    bool kept_places = false;
    // (r12) - and read words at places that are no constant back from copies of
    // the calldata, as the calldata's: the names they had (vars.cpp element_cd)
    bool copied_words = false;
    // (r12) the least values of a trace (bounds.hpp) are asked for. Switched off
    // for now: asked from the first round on they read a tenth of the references
    // to memory the floors leave, and take something from 35 functions of 1,309
    // texts - a call's name whose 4 bytes are at a place that is a long sum by
    // then, a power's loop, a text's word -, which the rounds read without them.
    // On again once they lose nothing; their tests turn them on.
    bool least_values = false;
};
RunFlags& run_flags();
// the floors where the trace starts (floor.hpp; in the pass's FloorScope):
// those the lines before it leave, or an internal function's calls have
alg::Facts entry_floors();
// for its scope, cleanup_mems' backward walk is the exact one
struct ExactWrites {
    bool was = run_flags().exact_writes;
    ExactWrites() { run_flags().exact_writes = true; }
    ~ExactWrites() { run_flags().exact_writes = was; }
    ExactWrites(const ExactWrites&) = delete;
    ExactWrites& operator=(const ExactWrites&) = delete;
};

// ---- reads in a copy whose length is no number (copies.cpp, r12) -----------------------------
// what holds at a read of a range, made when asked: the floors, the tests of
// the path, where the accesses that ran were
using ReadFacts = std::function<alg::Facts(Value range)>;
// the bytes of range, at a place that is no constant, where they are inside a
// copy of calldata st holds - an element of a `bytes` argument, `mem[p + n - 1
// len 1]`, a field of what an offset in it points to -; nullopt otherwise.
// At the end (at_end: given_offsets) inside a copy of what a call returned
// too: a decoder's words read at the offsets it was given, each in a variable
// by then; before, noted (RunFlags::kept_places)
std::optional<Value> copied_bytes(Value range, const mem::MemState& st, const ReadFacts& facts, bool at_end);
// the word (or fewer bytes, a number) range holds where a copy of calldata
// ends in it, zeroes after its bytes: `~(-1 >> 8 * j) & cd[s]`; NIL otherwise
Value copied_word_end(Value range, const mem::MemState& st, const ReadFacts& facts);
// e, a word read under the mask of its first bytes, or the first bytes of a
// word moved to its top, where these bytes are the copy's; NIL otherwise
Value copied_top_bytes(Value e, const mem::MemState& st, const ReadFacts& facts);
// The words of memory the places of a trace are made of (MEM nodes, sorted by
// identity): read in the start or the length of a range, in an offset in the
// calldata, or in what a variable read there is set to or a word read there, at
// a constant place - the free pointer -, was given, through others too.
std::vector<u64> place_words(Value trace);
// the variables set to such a word, as the calldata's word it is (a final pass)
Value given_offsets(Value trace);
// what a test, true (holds) or not where the facts hold, says besides itself
// of two lengths: a condition that holds too; NIL otherwise
Value said_besides(Value cond, bool holds, const alg::Facts& facts);

// (checked_words.cpp, r12) the words the contract is given that every position
// of the trace depending on them is on a path past a check of - below 2^64
// there: small words for the algebra (alg::set_variables). Among them words
// that are others at each turn of a loop, checked at that turn. values:
// variable_values'; once(id): the call id runs once at most, what it returned
// one word wherever it is read
std::vector<Value> checked_words(Value trace, const std::vector<std::pair<Value, Value>>& values,
                                 const std::function<bool(Value id)>& once);

// (mems.cpp) the trace writes a word with a hash of memory the trace doesn't know
bool writes_memory_hashes(Value trace);
// (deadwrites.cpp) e with each read `from` (a MEM node, hash-consed) replaced by `to`
Value replace_read(Value e, Value from, Value to);
// (deadwrites.cpp) the trace without the writes of memory no read may see
// (cleanup_mems' backward walk: the quick one, or the exact one -
// RunFlags::exact_writes); entry_floors: the floors before it (floor.hpp);
// msize_lo, where msize is read: the bytes msize is at least everywhere in it
// lines: how many the exact walk may walk before it takes bounds for its
// loops' heads (the tests'; < 0: its own, by the trace's size).
Value drop_dead_writes(Value trace, const alg::Facts& entry_floors, u64 msize_lo, i64 lines = -1);
// (mems.cpp) the exact walk alone, for a trace the rounds are done with (the
// run's entry lines before it)
Value drop_unread_writes(Value trace);
class LiveMemory;
// (deadwrites.cpp) the memory the trace may read before it writes it - by
// every line it has, those a walk would drop with them (live.hpp) -, of the
// ranges `only`, where they are at constant places
LiveMemory live_before(Value trace, const alg::Facts& entry_floors, std::span<const Value> only);

// (arms.cpp) the arm of `if cond: t else: e` that is the if whatever cond:
// the other one, where it runs, is the same lines; NIL where neither is
// (before: the line before the if, or NIL)
Value agreeing_arms(Value cond, Value t, Value e, Value before = Value());
// the variables an arm two paths meet in sets to a value it computes: theirs to
// keep (RunFlags::met_tmps)
void met_in(Value arm);
// - name one of them, set to v on both
void met_with(Value name, Value v);

// (products.cpp) the trace with the products of two words taken whole, 512
// bits, and divided by hand read for the numbers they are: mulhi(x, y),
// muldiv(x, y, d)
Value whole_products(Value trace);

// (conds.cpp) the one value the two arms of an if on a count's alignment give a
// variable - t where cond (`q + n`, not n % 32), e where not (`q + floor32(n) +
// 32`) -: `q + ceil32(n)` on both paths; NIL where they aren't that
Value aligned_value(Value cond, Value t, Value e);

// python exp_size (the tree's leaves and heads), counted up to cap
u32 exp_size(Value e, u32 cap);

// (vars.cpp) whether a line of these expressions, depth levels deep, and rest
// characters more, prints past readability's long lines and margin
// characters more (about the characters each prints with: vars.cpp Widths)
bool prints_long(std::span<const Value> es, u32 depth, u32 rest, u32 margin = 0);

// a trace from lines
Value make_trace(std::span<const Value> lines);
// (r12) the trace with more lines at the end of the path that goes on past
// it: its last ones, or - its own last line an if only one arm of which goes
// on - that arm's (nothing of the trace runs after it). The lines after such
// an if are in its arm in all of the trace, and the folder makes a guard of
// the other arm: left after the if, they'd keep the rest of the function
// nested in it, the failure in its else.
Value append_lines(Value trace, std::span<const Value> more);
// (r12, coalesce.cpp) v reads a product that a check on the way to the end of the
// arm divides back, `65 * n / n == 65`: one operation with its check, in that arm
bool checked_product(Value arm, Value v);

// e with the names from[i] replaced by to[i] (all at once)
Value substitute(Value e, std::span<const Value> from, std::span<const Value> to);
// the variables a line assigns and their values (all at once): a SETVAR's,
// the setvars of a CONTINUE / GOTO / LABEL (the WHILE's: setvars_of(l[3]));
// false when it assigns none that way
bool assignments(Value line, SmallVec<Value, 8>& names, SmallVec<Value, 8>& values);
void setvars_of(Value setvars, SmallVec<Value, 8>& names, SmallVec<Value, 8>& values);

// (r12, shared.cpp) the if x = list[from - 1] with the lines from `from` to a
// call or a log its branches share (used: how many) at the end of each branch,
// where the branches give it different functions or events; NIL elsewhere
Value split_shared(Value x, Value list, u32 from, const alg::Facts& then_floors, const alg::Facts& else_floors,
                   u32& used);

// ---- template ---------------------------------------------------------------------------

Value mk_like_checked(Value orig, std::span<const Value> args);
// (r12) orig's node made again of other arguments - a read resolved, a name
// read as another -: a sum is its normal form (its terms in their order, the
// terms of a sum put in it among them), so that a place written at `_162 +
// ceil32(n)` and one read at `_21 + ceil32(n)`, the two names one, compare
// the same
Value rebuilt(Value orig, std::span<const Value> args);

template <class F>
Value map_line_exprs(Value line, F&& f) {
    if (!line.is_expr()) return line;
    const Op op = line.op();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (u32 i = 0; i < line.size(); ++i) {
        Value a = line[i];
        Value n = a;
        switch (arg_kind(op, i)) {
            case Arg::Expr: n = f(a, operand_pos(op, i, line.size())); break;
            case Arg::Setvars:
            case Arg::Values: {
                if (!a.is_list()) break;
                SmallVec<Value, 8> items;
                bool ch = false;
                for (Value x : a.args()) {
                    Value y = x;
                    if (x.is(Op::SETVAR, 2)) {
                        Value e = f(x[1], Pos::Word);
                        if (e != x[1]) y = mk(Op::SETVAR, x[0], e);
                    } else if (arg_kind(op, i) == Arg::Values) {
                        y = f(x, Pos::Word);
                    }
                    if (y != x) ch = true;
                    items.push_back(y);
                }
                if (ch) n = mk_like(a, items.span());
                break;
            }
            case Arg::Trace:
            case Arg::Raw: break;
        }
        if (n != a) changed = true;
        args.push_back(n);
    }
    return changed ? mk_like_checked(line, args.span()) : line;
}

}  // namespace pan::simplify
