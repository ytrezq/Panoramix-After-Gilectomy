// The printer's parts (lot 10, internal): the text being made (Out: the
// colors as python's add_color and the terminal's, the characters python's
// colors take - the priority of a function is the length of its colored
// text), the names of a function (python's set_names, var_name, NICE_NAMES,
// the ABI's params), the expression printer (python prettify, pretty_memory,
// pretty_bytes) and the line printer (pretty_line, pprint_logic). Nothing
// here makes a Value: the printer reads the contract's context from any
// thread.
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "core/base.hpp"
#include "core/contract.hpp"
#include "core/evmint.hpp"
#include "core/value.hpp"
#include "output/output.hpp"

namespace pan::sigdb {
class Database;
class Entry;
class Type;
}  // namespace pan::sigdb

namespace pan {
struct StorageLayout;  // storage/storage.hpp (lot 9)
struct SafeMathTable;  // analysis/safemath.hpp (lot 8)
}  // namespace pan

namespace pan::output::detail {

// ---- colors -----------------------------------------------------------------------

// python's helpers.C
enum class Col : u8 { header, blue, okgreen, warning, fail, bold, underline, green, gray, asm_code, green_back, blue_back };
std::string_view col_code(Col c) noexcept;
inline constexpr std::string_view END = "\033[0m";

// The text being made. `emit`: the terminal's codes written (else plain
// text); `add_color`: python's flag where the text is made (whether python's
// text has codes there) - both count the characters python's codes take
// (pycodes: the length of python's colored text, the functions' priority).
class Out {
public:
    explicit Out(bool emit) : emit_(emit) {}
    std::string s;
    bool add_color = true;

    bool emit() const noexcept { return emit_; }
    u64 pycodes() const noexcept { return pycodes_; }

    void put(std::string_view t) { s += t; }
    void put(char c) { s += c; }
    void spaces(usize n) { s.append(n, ' '); }
    // python's color(t, c, add_color): nothing for an empty t
    void col(Col c, std::string_view t) {
        if (t.empty()) return;
        if (add_color) code(c);
        s += t;
        if (add_color) end();
    }
    // a color python writes whatever add_color is (COLOR_WARNING + "delegate" + ENDC)
    void raw_col(Col c, std::string_view t) {
        code(c);
        s += t;
        end();
    }
    // a code alone (python's COLOR_GREEN + ... + ENDC around text it builds)
    void code(Col c) {
        const std::string_view k = col_code(c);
        pycodes_ += k.size();
        if (emit_) s += k;
    }
    void end() {
        pycodes_ += END.size();
        if (emit_) s += END;
    }
    // another Out's text and its codes after this one's
    void append(const Out& o) {
        s += o.s;
        pycodes_ += o.pycodes_;
    }
    // an Out for a part of this one (the same terminal, the same add_color)
    Out sub() const {
        Out o(emit_);
        o.add_color = add_color;
        return o;
    }
    // python's len(clean_color(text)): the characters of the text alone
    u64 visible_chars() const noexcept;
    // python's len(text) of its colored text
    u64 python_chars() const noexcept { return visible_chars() + pycodes_; }
    void clear() {
        s.clear();
        pycodes_ = 0;
    }

private:
    bool emit_;
    u64 pycodes_ = 0;
};

// add_color set for a scope
class AddColor {
public:
    AddColor(Out& o, bool on) : o_(o), prev_(o.add_color) { o.add_color = on; }
    ~AddColor() { o_.add_color = prev_; }
    AddColor(const AddColor&) = delete;
    AddColor& operator=(const AddColor&) = delete;

private:
    Out& o_;
    bool prev_;
};

// UTF-8 code points of a text (python's len)
u64 code_points(std::string_view s) noexcept;

// ---- text from outside (escape.rl) -----------------------------------------------

// A name or a type of the signature database, as the text prints it (the
// asm's db_intern): valid UTF-8 as it is, but C0, DEL, C1 (U+0080..U+009F),
// U+061C, U+200E, U+200F, U+2028..U+202E, U+2066..U+2069 and the bytes of no
// valid UTF-8 - each byte \xNN.
void append_db_text(std::string& out, std::string_view raw);
std::string db_text(std::string_view raw);
// python's pretty_text(b, short): the bytes as a string literal ('...' with
// \\ \' \n \r \t) if they're text - the printable ASCII and \n \r \t only,
// a letter or a digit among them (or, short, at most 2 of them)
std::optional<std::string> pretty_text(std::span<const u8> b, bool short_ok = false);
// python safemath.failure's message: the string of an Error(string) revert's
// data (its selector, 32, its length, the words of its bytes) as a string
// literal, if it's text
std::optional<std::string> error_message_text(Value data);

// ---- numbers ------------------------------------------------------------------------

// python's precedences (prettify.OPERATOR_PRECEDENCE), the higher binding tighter
// (P_COND: python's conditional expression, `a if c else b` - a select;
// P_SHIFTED: what a shift moves - a sum in parentheses, though it binds
// tighter: `(x - 128) << 64`, `x >> (n - 127)`, never `x - 128 << 64`)
enum Prec : int { P_NONE = 0, P_COND = 1, P_OR, P_AND, P_NOT, P_CMP, P_BOR, P_BXOR, P_BAND, P_SHIFTED, P_SHIFT, P_ADD, P_MUL, P_UNARY, P_POW, P_ATOM };
// how far a shift moves
constexpr int P_SHIFT_BY = P_ADD + 1;

// python's str() / hex() of an int
std::string int_dec(const EvmInt& x);
std::string int_hex(const EvmInt& x);
// hex() in whole bytes, the text's hex constants (an even number of digits:
// 0x01ffc9a7 << 224 is 0x01ffc9a700..., never 0x1ffc9a700... whose first 8
// digits read as another selector)
std::string hex_bytes(const EvmInt& x);
// python's padded_hex(x, n): "0x" + n digits ("?" * n when it has more)
std::string padded_hex(const EvmInt& x, u32 digits);
// python's pretty_num(x) (ints only): hex past 8**50, 10**k * m, decimal
// below 8**30 as a word, hex else (or its negative decimal) - hex in whole
// bytes (hex_bytes)
std::string pretty_num(const EvmInt& x);
// python's num_precedence of pretty_num's text
int num_precedence(std::string_view text) noexcept;
// An int as python's trace has it, the IR keeping words in [0, 2^256):
// python's simplify_exp makes one in (2^256 - 8**22, 2^256) its negative
// (to_real_int) - `!= -1`, `const MAX_UINT = -1` - but unsigned comparisons
// print their words (`x < 0xff..ff`: the asm's texts)
EvmInt display_int(const EvmInt& x);
// python's str() of a term of its IR, as python's --repr and its prettifier's
// fallback print one: ('storage', 256, 0, 7) - numbers decimal, the leaves
// 'caller', the VM's variables ('var', '_1'), lists [...]
void python_repr(std::string& out, Value v);

// ---- the names of a function ----------------------------------------------------------

// A word of the head of the calldata a known function's params take
// (python's calldata_params / head_words): the params' words, a static
// tuple's or array's all of them (name.member, name[2]), a dynamic one's
// offset.
struct ParamWord {
    i64 offset = 0;           // its place: 4 + 32 k
    std::string name;         // python's: name, name.member, name[2]
    std::string type;         // its type's text (the element's, the member's)
    bool has_length = false;  // bytes, string, T[]: the data it points to starts with its length
    bool array_of_words = false;  // T[] of one head word each: name[k] is its k-th
};

// What the contract's analyses made that the text names (lots 8 and 9):
// the storage's variables (python Storage.names: a getter's name, else
// stor<slot>, made unique), the functions of its SafeMath.
struct ContractNames {
    const StorageLayout* storage = nullptr;
    const SafeMathTable* safemath = nullptr;
    std::vector<std::string> storage_names;  // vars[i]'s, as printed
    // the members of vars[i]'s structs named after the getter that returns
    // them (StorageVar::named), as printed
    struct Member {
        u32 bit = 0;
        u16 size = 0;
        u8 keys = 0;
        std::string name;
    };
    std::vector<std::vector<Member>> members;
};
ContractNames contract_names(const StorageLayout* storage, const SafeMathTable* safemath, const sigdb::Database* db);
// a function of the SafeMath as its calls name it: add, add2, sub...
std::string safemath_name(const SafeMathTable& t, u32 index);

// The text's view of a function's ast (printing only, not the IR's
// semantics): the text names no call by its id, so an if whose branches
// print the same (but for their calls' ids and gas reads: the VM's choice of
// the return data of the call its path made, `if _20 == 1: ... else: ...`)
// and whose condition can't fail prints as its then-branch; the _N only such
// conditions read aren't set (their SETVARs not printed).
struct TextView {
    std::unordered_set<u64> one_branch;  // IF / MERGED_IF lines
    std::unordered_set<u64> unset;       // Name(TMP)s
};
TextView text_view(Value ast);  // (makes no value: functions print on threads)

// What the printer knows of the function printed (python's set_names,
// set_func): the names its text has for its params and loop variables, the
// call kinds of its call ids, the database, the contract's names; the text's
// view of its ast (when set).
class FnEnv {
public:
    FnEnv(const FunctionInfo* fn, const sigdb::Database* db, Value trace, const ContractNames* names = nullptr);

    void set_view(TextView v) { view_ = std::move(v); }
    bool one_branch(Value if_line) const noexcept { return view_.one_branch.contains(if_line.raw()); }
    bool unset(Value name) const noexcept { return view_.unset.contains(name.raw()); }

    const FunctionInfo* fn() const noexcept { return fn_; }
    const sigdb::Database* db() const noexcept { return db_; }
    const ContractNames* names() const noexcept { return names_c_; }
    const SafeMathTable* safemath() const noexcept { return names_c_ ? names_c_->safemath : nullptr; }

    // python's _names["taken"]: BUILTIN_NAMES, the storage's names, the params'
    bool taken(std::string_view name) const noexcept;
    // the text of a Name (python's var_name, NICE_NAMES, param names); the
    // color it's printed with
    const std::string& name_text(Value name) const;
    // the name of the member of a variable's struct that `size` bits at the
    // place SF(element, bit) are (ContractNames::members); null: none
    const std::string* member_name(Value place, Value size) const noexcept;
    Col name_color(Value name) const noexcept;
    // a variable named `base` (python's var_name: `_` added while taken)
    std::string var_name(std::string_view base) const;

    // the kind of the call line of an id (CALL, STATICCALL, DELEGATECALL,
    // CALLCODE, CREATE, CREATE2, PRECOMPILED), the precompile's address
    Op call_kind(u32 id) const noexcept;
    u32 precompile_address(u32 id) const noexcept;

    // the params of the function, as its header names them: (type, name)
    struct Param {
        std::string type, name;
    };
    const std::vector<Param>& params() const noexcept { return params_; }
    // the database's entry of the function, when it knows it (Entry::known: verified or repaired)
    bool known() const noexcept { return known_; }
    // the head word of the known function's params at a calldata offset
    const ParamWord* word_at(i64 offset) const noexcept;
    // Name(PARAM, k)'s word (FunctionInfo::params[k]'s offset)
    const ParamWord* word_of_param(u32 k) const noexcept;

private:
    void scan(Value trace);
    const FunctionInfo* fn_;
    const sigdb::Database* db_;
    const ContractNames* names_c_;
    std::vector<std::string> taken_;  // sorted
    std::vector<Param> params_;
    std::vector<ParamWord> words_;  // by offset
    bool known_ = false;
    struct CallRec {
        u32 id;
        Op kind;
        u32 addr;
    };
    std::vector<CallRec> calls_;  // by id
    TextView view_;
    struct NameCache {
        u64 raw;
        std::string text;
    };
    mutable std::vector<NameCache> names_;
    mutable std::vector<std::string> nice_free_;  // NICE_NAMES not taken
    mutable bool nice_made_ = false;
};

// the names the text has for what the EVM gives (python BUILTIN_NAMES)
bool builtin_name(std::string_view name) noexcept;

// the name of a param of a function the database doesn't know: _paramN for
// the N-th word of the calldata's head, its place (4 + 32 (N - 1)) - the
// words it doesn't read leave their numbers out
std::string word_param_name(const ParamInfo& p);

// The bytes of data (the elements after a selector), as far as its elements
// say - no Value made: the printer's: the sum of the widths that are known
// ints, and whether every width was one (a MEM of a computed length, an
// Array: not).
struct DataWidth {
    u64 known = 0;
    bool exact = true;
    // the words at its start (kDataWords at most): each one known where its
    // 32 bytes are constants
    std::vector<std::optional<Word256>> words{};
};
inline constexpr usize kDataWords = 32;
DataWidth data_width(std::span<const Value> els);
// The database's entry of a selector agrees with the data after it: the data
// holds the head of the ABI encoding of its params (32 bytes a word) - what
// the callee's decoder reads first. Only a width known exactly can be
// shorter. (Longer data agrees: a callee may read past its params - packed
// data, a suffix appended to a call, a forwarded payload - and a call may
// leave a dynamic param's tail out on purpose: no length refutes a name
// there.) A selector is 4 bytes of 2^32 and the database names 1.5 million:
// a name whose params the data can't hold names another function (c00946:
// a custom error the database doesn't know, reverted bare, named after a
// function of two params). Nor does an entry agree with constants no
// encoding of its params has where theirs are (word_encodes, round 12): a
// creation's code passed to a proxy, `0x6080604052610284...`, its first 4
// bytes the selector of atInversebrah(int248,uint48[],...), whose int248
// would be 0x5261... and whose array's offset past 2^64.
bool abi_data_agrees(const sigdb::Entry& e, const DataWidth& data);
// a word may be the head of the ABI encoding of a value of the type: a
// number of its width, its sign extended, an address, a truth value, bytes
// followed by zeroes; the offset of a dynamic type's, below 2^64
bool word_encodes(const sigdb::Type& t, const Word256& w);
// python's known_fname(sel): the function (or error) of a selector as printed
// after an address (its params' types gray, their names but the _paramN
// ones) written to o; false (nothing written: the selector is printed then)
// when the database doesn't know it, when its params disagree with the data
// after the selector (abi_data_agrees), and for 0x00000000. (An event's
// entry names a selector as well: its key, its topic's first 4 bytes, is
// the selector of a function or an error of the same signature.)
// (r12: params false, the name alone, `fillOrder(..)`)
bool known_fname(Out& o, const sigdb::Database* db, u32 selector, const DataWidth& data, bool params = true);
// (r12) the entry known_fname names a selector by; nullopt where it doesn't
std::optional<sigdb::Entry> known_function(const sigdb::Database* db, u32 selector, const DataWidth& data);
// (r12) the words of the head of e's parameters: whether each is a bytesN's,
// where a constant that reads as a text is one (not a bytes4's, a selector,
// nor one or two bytes')
std::vector<bool> text_words(const sigdb::Entry& e);
// the name of a function as its header prints it (python's color_name)
void function_header_name(Out& o, const FunctionInfo& fn, const FnEnv& env);

// ---- the expression printer ----------------------------------------------------------

struct MemoryOpts {
    bool abi_text = false;  // the data of a return or a revert
    bool selector = false;  // the data of a revert or a call: its first 4 bytes a selector
    // (the text after the lead printed with the zeros that pad it to its
    // word even where they end the data - a write of the word, not an
    // Array's data, whose end pads itself)
    bool pad_text = false;
    // (r12) the words after the selector, or of the data that has none, that
    // are a bytesN parameter's (text_words): one that holds a text and zeros is
    // the number the text is, however short, `'WETH' << 224` (one of any
    // parameter where it has five letters: text_and_zeros)
    const std::vector<bool>* texts = nullptr;
};

// (r12) The first bytes of the word v, before its zeros: how many they are,
// where they may be a text (a word's zeros after it, or none): not four - a
// selector may read as a word of letters - unless `four`, one alone where it
// is a letter, a digit or a mark that isn't a power of two ('0' of a number
// written out, '/' of an address; '@' is 2^254). 0 otherwise.
i64 text_run(Value v, bool four = false);

// A parameter's place in the head of an ABI encoding: a word it is (a
// static type of one word), or the offset of its encoding after the heads
// (a dynamic type: an ARR element of the data)
enum class AbiSlot : u8 { word, dynamic };

// The bytes a bytes expression is (an element of a data, a DATA of them)
// when every part says how many (an ARR: its offset in the head, its tail
// elsewhere - not known)
std::optional<u64> data_width(Value data) noexcept;

// The XOR e prints as the select it is: `min(a, b)`, `a if c else b`, abs(a)
// (t: the functions its checked arithmetic calls)
bool prints_select(Value e, const SafeMathTable* t);

class Printer {
public:
    Printer(Out& o, const FnEnv& env) : o_(o), env_(env) {}

    Out& out() noexcept { return o_; }
    const FnEnv& env() const noexcept { return env_; }

    // python's prettify(e, rem_bool, parentheses=ctx): ctx 0 for none
    void exp(Value e, int ctx = P_NONE, bool rem_bool = false);
    // python's pretty_memory(e, add_color, abi_text, selector): its items' texts
    void memory(Value e, const MemoryOpts& m, std::vector<Out>& items);
    // pretty_memory(("data",) + els)
    void memory_elements(std::span<const Value> els, const MemoryOpts& m, std::vector<Out>& items);
    // the items joined with ", "
    void memory_joined(Value e, const MemoryOpts& m);
    // the words of n slots: stor[slot len n], name[i len n]
    void slot_range(Value first, Value n);
    // A word of text after the word of its length len (a write of the word
    // right after the write of its length: `mem[p] = 14`, `mem[p + 32] =
    // 0x5245534f...`): the text and the zeros that pad it, `'RESOLV
    // CLEANUP', Bytes(18, 0)` - the same 32 bytes. false, nothing printed,
    // when the word's bytes aren't len bytes of text then zeros.
    bool text_word(Value val, i64 len);
    // data as the head of an ABI encoding of parameters in these slots, an
    // item per parameter: the one value its word is (its bytes regrouped:
    // zeroes and a value's low bytes, a word of a longer piece of memory),
    // the ARR a dynamic one is - false when the data isn't that many words,
    // or a word isn't one value or one ARR's place
    bool abi_words(Value data, std::span<const AbiSlot> slots, std::vector<Out>& items);
    // data as its words, an item each, when its elements are cut elsewhere
    // than at words (a piece across words, zeroes and a value's low bytes)
    // and each word is one value; false otherwise
    bool data_words(Value data, std::vector<Out>& items);
    // python's prettify(is_zero(e), rem_bool=True)
    void negated(Value e, int ctx = P_NONE);
    // python's prettify(x) of an int
    void integer(const EvmInt& x, int ctx = P_NONE);
    // the value of n bytes of memory (mem[a len n] = ..., n < 32): a number
    // as Bytes(n, v) shows it, without the width the range says - its n
    // bytes in hex, or their text (a selector 0xa9059cbb, never 2835717307)
    void bytes_of_width(Value val, i64 n);

    // names printed as others for a scope (sequential_setvars' _old copies)
    using Subst = std::vector<std::pair<Value, std::string>>;
    class SubstScope {
    public:
        SubstScope(Printer& p, const Subst& s) : p_(p), prev_(p.subst_) { p.subst_ = &s; }
        ~SubstScope() { p_.subst_ = prev_; }
        SubstScope(const SubstScope&) = delete;
        SubstScope& operator=(const SubstScope&) = delete;

    private:
        Printer& p_;
        const Subst* prev_;
    };
    const Subst* subst() const noexcept { return subst_; }

    // python's view of a trace before its function's traits and storage
    // (--explain's sections; the stacks of --verbose's lines, strings python
    // made in its VM): the calldata as cd[k] - no param names -, a storage
    // read as python's tuple ('storage', size, off, slot)
    class RawView {
    public:
        explicit RawView(Printer& p, bool on = true) : p_(p), prev_(p.raw_view_) { p.raw_view_ = on; }
        ~RawView() { p_.raw_view_ = prev_; }
        RawView(const RawView&) = delete;
        RawView& operator=(const RawView&) = delete;

    private:
        Printer& p_;
        bool prev_;
    };
    bool raw_view() const noexcept { return raw_view_; }
    // (r12) e prints as a name - a variable of the storage, a param or its
    // length, a word of the call or the block -, or one in a cast
    bool names(Value e);
    // python's pretty_line / pprint_logic: the lines of a trace at an
    // indentation (loops: the loops it's in)
    struct LoopRef {
        Value id;   // Name(LOOP_ID, k)
        int label;  // 0: none, else loopN
    };
    void lines(Value trace, u32 indent, std::span<const LoopRef> loops = {}, bool add_breaks = false);
    // one line's text lines (python pretty_line), each at indent
    void line(Value l, u32 indent, std::span<const LoopRef> loops);
    // python safemath.pretty_defs: the lines of the functions of the
    // contract's `def SafeMath:` block
    void safemath_defs(const SafeMathTable& t);

private:
    friend struct ExpImpl;
    Out& o_;
    const FnEnv& env_;
    const Subst* subst_ = nullptr;
    bool raw_view_ = false;
};

// (exp.cpp) output.hpp choice_of
std::optional<Choice> as_choice(Value e, const SafeMathTable* t);

// ---- the contract's text (contract.cpp) --------------------------------------------------

// One function's text (python Function.print / InternalFunction.print): its
// lines joined with "\n"; r: the contract's result (an internal function's
// record, the storage's and the SafeMath's names), may be null; names: the
// contract's names when they're made already (else made of r's)
Out function_text(const driver::ContractResult* r, const FunctionInfo& fn, const PrintOptions& s,
                  const ContractNames* names = nullptr);
// the contract's `def storage:` block (python decompiler.py's), and its
// `def SafeMath:` block: nothing when it has none
void storage_block(Out& t, const ContractNames& names);
void safemath_block(Out& t, const ContractNames& names, const sigdb::Database* db);
// the whole text (python decompiler.py's)
std::string contract_text(const driver::ContractResult& r, const PrintOptions& s);
// python's pprint_repr (--repr): the lines as S-expressions
void repr_lines(std::string& out, Value trace, u32 indent);
// the JSON (json.cpp)
std::string contract_json(const driver::ContractResult& r, const PrintOptions& s);

}  // namespace pan::output::detail
