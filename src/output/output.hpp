// The outputs (lot 10; python folder.py, prettify.py, contract.py,
// decompiler.py's printing, function.py's print / serialize; asm folder.s,
// prettify.s, pretty_line.s, pretty_mem.s, contract.s, explain.s, data.s):
// the only place where program values become text (AGENTS.md rule 1).
//
//  1. The ast of a function (python Contract.make_ast): its entry checks and
//     body, lot 7's short_circuits, the folder (the paths of the trace
//     folded back into ifs: shared prefixes and suffixes once, if-without-
//     else where a branch ends, REQUIRE / ASSERT where one only reverts or
//     is invalid, merged ifs' common lines hoisted by lot 7's effect
//     summaries), python's display rewrites. The ast stays executable
//     (ir.md section 4; lot 11's trace machine runs it: M3): REQUIRE(cond[,
//     data]), ASSERT(cond), LAND / LOR, MASK, BREAK are ops of the IR.
//  2. The text (python's display style, as the asm prints it - its outputs
//     on the corpus): expressions by python's precedences (prec of the
//     operators, parentheses only where needed), lines (pretty_line,
//     pprint_logic), memory data (pretty_memory: strings, ABI arrays,
//     Bytes(n, v), selectors), names made from the integer ids at print
//     time (_N, idx s t u..., the ABI's params, _paramN, storage names,
//     collision suffixes), numbers (decimal / hex, 10**k * m, n * 3600),
//     colors (a policy: none or the terminal's), everything from outside
//     (the contract's strings, the signature database's names) escaped:
//     C0, DEL, C1 and the bidi controls as \xNN / \uNNNN. The printer never
//     makes a Value (it can read the contract's context from any thread).
//  3. The contract's text (python decompiler.py): the header, `I failed
//     with these:`, the consts, `def storage:`, `def SafeMath:`, the getters,
//     the regular functions by priority, the recursive internal functions;
//     --repr, --returns; --verbose's ASM lines as comments.
//  4. JSON (rule 7: the format is ours): python's decompilation.json's keys,
//     each trace as a shallow table of its distinct nodes (below).
//  5. --explain: the text of a trace after a stage (python's explain), of
//     the function's traits (explain_text); the driver (lot 12) calls them.
//
// What lots 8 and 9 add (FunctionInfo's traits and params, the storage
// layout, the SafeMath table) is printed when it is there: lot 9's forms
// (ST, SET, SALL over SV SI SL SBL SF SR) by the layout's names - a getter's,
// else stor<slot> - with `def storage:`; lot 8's SAFEMATH calls with `def
// SafeMath:`, Name(PARAM, k) by the name of its head word. Without them the
// storage reads as the asm prints it when its storage analysis fails
// (STORAGE(size, off, slot) as stor[slot], casts and fields), the calldata
// as cd[k].
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/base.hpp"
#include "core/budget.hpp"
#include "core/contract.hpp"
#include "core/value.hpp"

namespace pan::sigdb {
class Database;  // src/sigdb.hpp
}
namespace pan::driver {
struct ContractResult;  // driver/pipeline.hpp (lot 12)
}
namespace pan {
struct StorageLayout;  // storage/storage.hpp (lot 9)
struct SafeMathTable;  // analysis/safemath.hpp (lot 8)
}  // namespace pan

namespace pan::output {

// ---- 1. the ast --------------------------------------------------------------------

struct AstOptions {
    bool fold = true;            // the folder (false: the trace's own ifs, the rewrites only)
    bool short_circuits = true;  // lot 7's short_circuits first (python make_ast)
    bool entry_checks = true;    // the entry's checks (EntryCondition::entry_lines' IFs) before the body
    // the fold's own context's memory (the asm's FOLD_LIMIT): past it, the
    // trace is left unfolded (the rest of make_ast still applies)
    usize fold_limit = limits::FOLD_LIMIT;
    // the fold's deadline (monotonic; 0: none): Timeout past it
    i64 deadline_ns = 0;
};

// The folder alone (python folder.fold) on cx(): a trace (IF / WHILE ...)
// folded. Equivalent to it (the same effects on every input: ir.md 4); the
// trace itself when the fold can't (an Error inside: python's "folder
// failed", the trace unfolded).
Value fold(Value trace);

// The ast of a function (python make_ast) on cx(): fn's entry checks and
// trace through short_circuits, fold (on a context of its own of
// opts.fold_limit bytes, the result imported back), the display rewrites.
// fn.trace NIL: NIL. Errors: the Budget's (MemoryLimit, Timeout).
Value make_ast(const FunctionInfo& fn, const AstOptions& opts = {});

struct AstStageOptions {
    usize threads = 1;     // the functions made at once (the results are the same at any count)
    i64 deadline_ns = 0;   // the post-processing's deadline (monotonic; 0: none): Timeout past it
    AstOptions ast;
    const ContractShared* shared = nullptr;  // the contexts' (may be null)
};

// The Folded stage of a contract (lot 12's contract phase): out = in, each
// trace made its ast (make_ast), min(threads, n) at a time, each on a
// context and budget of its own (the caller's budget's memory limit
// bounds what is imported back), on the caller's context (cx()) in the
// end. A function that failed before (problem, or NIL trace) is copied as
// it is; a function whose ast can't be made (an Error) keeps its trace as
// it was. Throws Timeout past the deadline, MemoryLimit of the caller's
// budget.
void ast_stage(std::span<const FunctionInfo> in, std::vector<FunctionInfo>& out, const AstStageOptions& opts = {});

// The last display rewrite of an ast, on cx() (after lot 8's SafeMath, whose
// calls may leave a check's read used once): a read of the gas left (a
// variable set where the code reads it: vm.hpp) that the next line uses once
// where every run of the line evaluates it, and no other line, printed in
// that line - `require gas_remaining >= 5000` - the same read at the same
// place. Equivalent (the trace machine runs both alike, a gas left that
// changes at every read included); the trace itself when there's none.
Value inline_gas_reads(Value trace);

// (r10) The same for a word of memory lot 8 or the fold left one read (trace:
// an ast after lot 8; before: the trace before the fold). The naming names a
// word two reads of the trace share - a checked operation's test and the
// operation, the line both arms of a test begin with (r12: `_17 = mem[64]`,
// then `mem[64] = _17 + 64` in each) -, the SafeMath call folds the test, the
// folder prints the line once before the if: a variable set to a read of one word of
// memory, `_70 = mem[p]`, that one line of `trace` reads once as an operand
// of a value - of what a write stores, of what a variable is set to, of a
// check; not a place, not bytes the printer decodes, not the whole of what a
// write stores - and no other line, where that line is the next one or
// follows only lines that set such variables (none of them one the word's
// place reads), is that read in the line: `mem[p] = SafeMath.mul(mem[p], x) /
// 10**18`. Not a variable `before` has so already: the trace's own, read
// once where the code read the word, stays; nor in a line that would then
// print past the long line's width (ctx: the printer's, for that width).
// Equivalent (no line between them changes memory; the line evaluates the
// read before it writes).
struct TraceContext;
Value inline_word_reads(Value trace, Value before, const TraceContext& ctx);
Value inline_word_reads(Value trace, Value before);

// (r12) A sum steered by a flag - a * (1 - c) + b * c, y + c * (x - y), c a
// comparison or a variable only set to truth values - as the choice it is
// (selects.cpp), in the branchless select's form that prints `a if c else b`,
// min(a, b) or max(a, b), where that is shorter (ctx: the printer's, for
// what each prints as). Equivalent.
Value read_selects(Value trace, const TraceContext& ctx);

// (r12) The last: the expressions the ast writes out again and again, named
// where it pays (repeats.cpp) - set to a variable before the first line that
// reads them, read by it there and wherever they still have that value; one
// a variable of the ast's own was set to reads as that variable. ctx: the
// printer's, for what each prints as. Equivalent; the trace itself when
// there's none, or where it reads msize.
Value name_repeats(Value trace, const TraceContext& ctx);

// An event's data read by its ABI types (after inline_gas_reads): a word is
// an offset only where the type is dynamic. A log whose event the database
// knows by its topic0 - as many indexed inputs as topics after the first,
// the others static words each - whose data lot 7's ABI reading made arrays
// of (simplify's abi_array: a head word whose value is the place of a
// length after the head - here a static input's word: Compound's
// Failure(9, 64, 0), info 64 the place after two words, detail 0 there)
// logs that data as those words (abi_static_words). The same bytes; the
// trace itself when there's none, or no database.
Value typed_log_data(Value trace, const sigdb::Database* db);
// The bytes of an ABI data with arrays (a DATA with ARR elements: each one's
// offset in its place, its tail after the head - exec/machine.cpp's
// encoding) as n words, DATA(SIZED(32, w)...): an element that is a word in
// its place as it is, the others' bytes read as words; nullopt when the
// data has no ARR, a width isn't a number, or its bytes aren't 32 n.
std::optional<Value> abi_static_words(Value data, usize n);

// (r12) The results of calls the text of an ast would take for another call's
// (returned.cpp): its ext_call.success, return_data.size, ext_call.return_data
// [...], create.new_address are the last call's made on the path, the IR's say
// whose they are. The last rewrite of an ast, when nothing moves its lines any
// more: each such read from a variable set right after its call - the bytes it
// returned, SETBYTES(_2, k) (`_2 = ext_call.return_data[all]`), read by
// RETURNDATA_BYTES(_2, off, n) (`_2[off len n]`), or the word a size, a
// success, an address is. Equivalent; the ast itself when there's none.
Value name_results(Value ast);
// Those reads, where they are: none after name_results (stagecheck counts
// them as the text's bugs).
struct Misread {
    Value read;  // the result read (a SETBYTES: a variable set after another call)
    Value line;  // the line that reads it
};
std::vector<Misread> misread_results(Value ast);
// (r12) x and y one variable where a line `y = x` is and no line needs both with
// two values (one_name.cpp: the interference of a register allocator): the copy
// gone, and the arm that only held it - `x = a; if c: x = b` as the source has
// it, not `if c: y = b else: y = x`. Equivalent; the ast itself when there's
// none. After name_results.
Value one_name(Value ast);
// (r12) The ast without the lines that set a variable no line reads, to a value
// that only reads (unread.cpp). After one_name. Equivalent.
Value without_unread(Value ast, const TraceContext& ctx);
// (r12) An if whose two arms set one variable and do nothing else, in one line
// where that is short (selects.cpp): `v = a if c else b`, min(a, b), max(a, b),
// `v = c or b`, `v = c and b`, and SafeMath.mul(x, y) for the 0 that the arm of
// x = 0 sets (ctx: the printer's, its SafeMath). After one_name. Equivalent.
Value read_ifs(Value ast, const TraceContext& ctx);
// (r12) A condition a line sets a variable to and the next line's test alone
// reads, in the test (tests_read.cpp): `require a or b`, not `_2 = a or b`,
// `require _2`; a word the next line alone returns, returned. Not where it
// would print long (ctx: the printer's).
// Equivalent; the ast itself when there's none. The last rewrite.
Value tests_read(Value ast, const TraceContext& ctx);
// PANORAMIX_RESULTS=1, a developer's report on stderr: what name_results
// named in a function (`named`), what it left (`misread`), or that the
// function ran out of its limits before that was known (`unchecked`)
void report_results(std::string_view function, Value before, Value after);
bool results_reported() noexcept;

// ---- 2. text ---------------------------------------------------------------------------

struct PrintOptions {
    bool color = true;       // the terminal's color codes (python's C.*)
    bool repr = false;       // python's --repr: the Simplified trace after each function
    bool returns = false;    // python's --returns: its return lines after each function
    usize threads = 1;       // the functions printed at once (the text is the same at any count)
    const sigdb::Database* db = nullptr;  // the names (functions, events, errors); null: none known
    // the post-processing's deadline (monotonic; 0: none): Timeout past it
    i64 deadline_ns = 0;
};

// python's "# No code found for this contract."
std::string no_code_text(bool color);

// The contract's text (python decompiler.py's, without print()'s last
// newline): the header, the problems, the consts (lower-case names first),
// def storage (lot 9's layout), def SafeMath (lot 8's table), the getters,
// "#  Regular functions" and the others by priority (the self-destructing
// first, then by the length of their colored text, stable), "#  Internal
// functions". The functions of r's last stage (Folded when made). Makes no
// Value: safe while other threads read r's context.
std::string print_contract(const driver::ContractResult& r, const PrintOptions& opts);

// One function's text (python Function.print / InternalFunction.print): its
// header (def name(params) payable: # comment) and its body's lines.
// internal: the record of a recursive internal function (its params, frame).
std::string print_function(const driver::ContractResult& r, const FunctionInfo& fn, const PrintOptions& opts);

// What the printer needs of a function beside its trace (names, call
// kinds): the trace's own FunctionInfo, or null for a bare trace; the
// contract's storage layout and SafeMath (ContractResult::storage,
// ::safemath) for the names of their variables and functions, when there.
struct TraceContext {
    const FunctionInfo* fn = nullptr;
    const sigdb::Database* db = nullptr;
    bool color = false;
    const StorageLayout* storage = nullptr;
    const SafeMathTable* safemath = nullptr;
};
// A trace's lines (python pprint_logic), each indented by indent spaces and
// ended by "\n" (python pprint_ast: "  stop" for an empty one).
std::string print_trace(Value trace, const TraceContext& ctx = {}, u32 indent = 2);
// One expression (python prettify(exp, parentheses=False)).
std::string print_exp(Value e, const TraceContext& ctx = {});
// whether it prints as a name - `owner`, `_data.length`, `block.timestamp`,
// `address(owner)`: a word that says what it is
bool prints_name(Value e, const TraceContext& ctx = {});

// (r12) e as the condition of a statement prints it: its truth alone
std::string print_test(Value e, const TraceContext& ctx = {});

// (r12) A word that prints as a choice or an absolute value: `min(a, b)`,
// `max(a, b)`, `a if c else b` for the branchless select b ^ (c * (a ^ b)),
// `abs(x)` for x + (x >>' 255) ^ x >>' 255. The node holds each of these words
// several times, the text once: what counts the words the text reads of it, or
// writes others in their place, asks for them here.
struct Choice {
    Value abs;                 // x (NIL: a select)
    Value a, b;                // its arms (a NIL: a number made of the constants)
    std::vector<Value> conds;  // the condition: all of them hold
    bool minmax = false;       // min, max: the condition isn't printed
    u32 arm = 0, factor = 0;   // b is the node's operand arm; a in the factor-th factor of the other
    std::vector<Value> printed() const;  // the words the text shows, the numbers left out
};
// (t: the contract's checks - a min of two that fail alike is one -, or null)
std::optional<Choice> choice_of(Value e, const SafeMathTable* t);

// ---- 3. JSON -----------------------------------------------------------------------------

// python's decompilation.json, as JSON text (the python module hands it to
// json.loads):
//   {"problems": {hash: name}, "stor_defs": [SDEF...], "lang": the metadata's (unknown, solidity, vyper),
//    "functions": [{"hash", "name", "color_name", "abi_name", "length": [lines, chars],
//                   "getter": bool, "const": text|null, "payable", "value_fails",
//                   "print": colored text, "params": {"offset": [type, name]},
//                   "trace": TRACE}],
//    "safemath": text, "internal": [{"name", "entry", "params", "results",
//                   "frame", "print", "trace": TRACE}]}
// SDEF (python Storage.header's): ["sdef", name, slot, off, TYPE] - slot a
// number, or {"int": "0x..."} past 2^53; TYPE ["value", width], ["struct",
// slots|null], ["mapping", TYPE], ["array", TYPE, stride], ["fixed", TYPE,
// stride(, length)], ["bytes"]; a type whose struct has members that are more
// than words, one item more: {"members": [[slot, TYPE]...]}; a variable whose
// struct has members that getters name, one item more: [[keys, bit, size,
// name]...]. "safemath": the
// `def SafeMath:` block's
// lines (colored), joined by "\n" - only when the contract has one.
// TRACE: {"root": id, "nodes": [node...]}, the trace's distinct nodes once
// each, operands before their users (ids: indexes in nodes); a node is
//   ["op", operand...]   an EXPR (op: spec/ops.def's name)
//   ["list", item...] / ["trace", line...]
//   an operand: a number (an int that fits 53 bits), "0x..." (a bigger int:
//   {"int": "0x..."}), {"n": id} (a node), true / false / null (None), {"leaf":
//   "op", "n": k}, {"name": kind, "id": k}, {"bytes": "hex"}.
std::string to_json(const driver::ContractResult& r, const PrintOptions& opts);

// ---- 4. --explain ------------------------------------------------------------------------

// python's explain(title, trace): "\n" + C.green_back + " title: " + C.end
// + "\n\n" + the trace's lines (pprint_trace) + "\n\n" appended to out - as
// python prints them while the function is decompiled: the calldata as
// cd[k] (no param names yet), a storage read as python's tuple ('storage',
// 256, 0, 7) (no storage analysis yet). --verbose's ASM lines print their
// stacks so everywhere (python made them strings in its VM).
void explain_trace(std::string& out, std::string_view title, Value trace, const TraceContext& ctx);
// python's explain_text(title, params): "\n" + C.blue_back + " title: " +
// C.end + "\n\n" + a line " name: value" each + "\n".
void explain_text(std::string& out, std::string_view title,
                  std::span<const std::pair<std::string, std::string>> items, bool color);
// python's "function traits" (Function.analyse's explain_text): the return
// lines (python's str() of them: its IR's tuples), payable, read_only,
// const, getter of fn (lot 8's traits).
void explain_traits(std::string& out, const FunctionInfo& fn, const TraceContext& ctx);

}  // namespace pan::output
