// The decompiled text as a program (text_parser.rl makes it, text_interp
// runs it): the storage it declares, its SafeMath, its functions, their
// statements and expressions - by what they mean, not how they're printed.
//
// Expressions and statements live in flat arrays of the Program, referred to
// by index. Names are integer ids: a local variable is an index into the
// frame of its function, a param an index into its params, a storage
// variable an index into the definitions. The text of the names stays only
// for the display.
#pragma once

#include "validate/world.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace validate::text
{
using ExprId = std::uint32_t;
using StmtId = std::uint32_t;
inline constexpr std::uint32_t none = 0xffffffffu;

/// What an expression is. The number of operands (Expr::n) and Expr::aux
/// are said for each.
enum class Op : std::uint16_t
{
    // leaves
    num,        ///< a number: Program::nums[aux]
    big,        ///< a number of more than 256 bits (code: Bytes(420, 0x6080...)): its
                ///< big-endian bytes Program::strs[aux]
    str,        ///< 'text': the bytes Program::strs[aux]
    var,        ///< a local variable: its id aux
    param,      ///< a param of the function: its index aux
    stor_var,   ///< a storage variable: its definition aux
    selector,   ///< a 4-byte selector (Error(string reason), unknown12345678(?)): aux
    sm_param,   ///< a param of a SafeMath function: its index aux

    // what the EVM gives (no operands)
    caller,
    origin,
    gas_price,
    call_value,
    func_hash,
    calldata_size,
    return_data_size,
    this_address,
    gas,
    chain_id,
    msize,
    number,
    timestamp,
    coinbase,
    difficulty,
    gas_limit,
    base_fee,
    blob_base_fee,
    call_success,    ///< ext_call.success and the like: the last call's success
    create_address,  ///< create.new_address, create2.new_address

    // unary
    neg,      ///< -x
    bit_not,  ///< ~x
    not_,     ///< not x

    // binary (2 operands)
    add,
    sub,
    mul,
    div,
    mod,
    pow,
    shl,
    shr,
    sar,
    bit_and,
    bit_or,
    bit_xor,
    eq,
    ne,
    lt,
    gt,
    le,
    ge,
    slt,
    sgt,
    sle,
    sge,
    sadd,
    smul,
    sdiv,
    smod,
    land,  ///< python's and: the first operand when it's 0, else the second
    lor,   ///< python's or: the first operand when it isn't 0, else the second
    range, ///< a len n: inside brackets only (mem[a len n]...), gone after parsing
    range_to, ///< a ..< b: inside an element's brackets only (name[a ..< b]), gone after parsing
    select,     ///< python's a if c else b: c, a, b - a when c isn't 0, else b (one arm run)
    select_if,  ///< a if c, its else to come: the parser's only, gone after parsing

    // functions
    to_bool,        ///< bool(x)
    cast_uint,      ///< uintN(x), address(x): the low aux bits
    cast_int,       ///< intN(x): the low aux bits sign-extended
    mask,           ///< Mask(size, offset, x)
    ceil32,
    floor32,
    min,            ///< n >= 1 operands
    max,
    abs,            ///< abs(x): x + (x >>' 255) ^ x >>' 255, the signed absolute value as a word
    byte,           ///< byte(i, x)
    clz,
    signextend,     ///< signextend(b, x)
    shift,          ///< shift(x, n)
    addmod,
    mulmod,
    mulhi,          ///< mulhi(a, b): a * b whole (512 bits), its high word
    muldiv,         ///< muldiv(a, b, c): a * b whole over c, the quotient's low word (0 for c = 0)
    sha3,           ///< sha3(data...): n elements of data
    concat,         ///< concat(data...)
    array,          ///< Array(len=l, data=...): the length, then the elements
    bytes,          ///< Bytes(n, v)
    repeat,         ///< repeat(v, n): the word v n times
    words,          ///< address[](data...): the words of the data, each read as a value - aux how
                    ///< * 512 + n: 0 its low n bits, 1 those sign-extended, 2 its high n bits,
                    ///< 3 whether it isn't 0
    balance,        ///< eth.balance(a)
    ext_code_size,  ///< ext_code.size(a)
    ext_code_hash,  ///< ext_code.hash(a)
    ext_code,       ///< ext_code(a) - only before .data[...]
    ext_code_copy,  ///< ext_code(a).data[s len n]: a, s, n
    block_hash,
    blob_hash,
    panic,          ///< Panic(n) in a revert's data: the selector and the word n
    safemath,       ///< SafeMath.f(...): the definition aux, its operands

    // memory, calldata, return data, code, transient storage
    mem,          ///< mem[a]: the word at a
    mem_range,    ///< mem[a len n]
    cd,           ///< cd[a]: the word of calldata at a
    call_data,    ///< call.data[a len n] (n 32 when written call.data[a])
    return_data,  ///< ext_call.return_data[a len n] (32: [a])
    return_data_all,  ///< ext_call.return_data[all]: all the bytes the last call returned
    var_data,     ///< x[a len n], x a local variable set to such bytes: n of them from a on
                  ///< (zeroes past their end); aux: the variable. Where x holds a word, the
                  ///< mem_words of it
    mem_words,    ///< base[a len n], base a path in memory: the words of n elements of the
                  ///< array there from the a-th on, mem[base + 32 * a + 32 len 32 * n]
    code_data,    ///< code.data[a len n]
    transient,    ///< transient[k]

    memory_at,    ///< mem128: the object kept at the constant place 128 of memory (aux: the
                  ///< number) - only as the base of a path

    // the places of the storage (and of the params): a path from a storage
    // variable (stor_var), a slot (stor_raw) or a param - or of memory: a
    // path from a word that is an object's place there (a local variable, an
    // internal function's param, mem[a], memory_at, such a path itself):
    // x.length is mem[x], x[k] mem[x + 32 * k + 32], x.field_N the bits of
    // mem[x + 32 * (N / 256)] from N % 256 on, x[all] mem[x + 32 len mem[x]]
    stor_raw,  ///< stor[slot]
    stor_range,  ///< stor[slot len n]: the words of the n slots from slot on (a copy of them);
                 ///< aux 1: name[i len n], from the slot of the element name[i] on (an array of
                 ///< one slot an element, a bytes' words); aux 2: name[i ..< j], from it up to the
                 ///< slot of the element name[j], that one not (none when it is no further)
    index,     ///< base[key]
    length,    ///< base.length
    slot,      ///< base.slot: the slot the place is at, a number
    data_words,  ///< base.words: the slots of the data of the array at base, whatever its
                 ///< elements, of the struct there - only indexed, base.words[i] (an index of it)
    field,     ///< base.field_N: N = aux
    all,       ///< base[all]
    member,    ///< base.name (a member of a struct param): the name Program::names[aux]

    // the address of an external call and what it calls (call ... with:)
    callee_sig,  ///< addr.f(sig): the address, the selector aux
    callee_mem,  ///< addr.mem[a len 4]: the address, the range
};

struct Expr
{
    Op op = Op::num;
    std::uint16_t n = 0;     ///< the number of operands
    std::uint32_t aux = 0;   ///< see Op
    std::uint32_t kids = 0;  ///< the first operand: Program::kids[kids + i]
};

/// What a statement is.
enum class St : std::uint16_t
{
    assign,         ///< a = b; mem[...] = list (a list of data); aux 1 (2): the words of a range of
                    ///< memory, each read once those before it are written, the first (last) first
    add_assign,     ///< a += b
    sub_assign,     ///< a -= b
    inc,            ///< a++
    dec,            ///< a--
    if_,            ///< if a: body else: orelse
    while_,         ///< [label:] while a: body (aux: its label, 0 none)
    continue_,      ///< continue [label] (aux: the label, 0 the innermost loop)
    break_,
    require,        ///< a
    assert_,        ///< a
    revert,         ///< revert [with list] (aux 1: the list is an Error(string)'s text)
    return_,        ///< return list
    revert_memory,  ///< revert with memory from a len b (aux 1: from a to b)
    return_memory,  ///< return memory from a len b (aux 1: from a to b)
    stop,
    invalid,
    selfdestruct,   ///< a: the beneficiary
    log,            ///< topics: list2, data: list
    call,           ///< aux: CallKind; a: the address (callee_sig / callee_mem /
                    ///< other), b: funct (none), c: the value (none: 0); list: args
                    ///< (has_args: whether there's an args line)
    create,         ///< aux: CreateKind; a: the value, b: the salt; list: the code
    precompiled,    ///< var = name(list) # precompiled: aux the address, vars[0]
    internal_call,  ///< vars = internal_0x..(list): aux the function
    leave,          ///< return list (of a recursive internal function)
    aborted,        ///< ...  # Decompilation aborted
};

struct Stmt
{
    St kind = St::stop;
    std::uint16_t aux = 0;
    bool has_args = false;      ///< a call's args line
    std::uint32_t line = 0;     ///< its line in the text
    ExprId a = none;
    ExprId b = none;
    ExprId c = none;
    std::vector<ExprId> list;
    std::vector<ExprId> list2;
    std::vector<std::uint32_t> vars;
    std::vector<StmtId> body;
    std::vector<StmtId> orelse;
};

/// A type of the storage (def storage:).
struct SType
{
    enum Kind : std::uint8_t
    {
        value,     ///< width bits (uint8, address...)
        struct_,   ///< width: its slots (0: not said)
        mapping,   ///< of elem
        array,     ///< of elem: its length at the slot, its elements from keccak(slot)
        fixed,     ///< of elem: its elements from the slot (length: said, 0 not)
        bytes,
    };
    Kind kind = value;
    std::uint32_t width = 256;
    std::uint32_t elem = none;  ///< an index into Program::types
    std::uint64_t length = 0;
    bool slot_first = false;    ///< mapping (slot first): keccak(slot . key)
    /// the members that are more than words (`name[key].field_256 is mapping
    /// of uint256`): the slot past the place, an index into Program::types
    std::vector<std::pair<std::uint32_t, std::uint32_t>> members{};
};

struct StorageDef
{
    std::string name;
    Word slot;
    std::uint32_t offset = 0;  ///< in bits
    std::uint32_t type = none; ///< an index into Program::types
    std::uint32_t line = 0;
    /// the members of its element's struct with a name (`stor1[key].deadline
    /// is uint64 at field_64`): the element's keys, the bits
    struct Member
    {
        std::string name;
        std::uint32_t keys = 0;
        std::uint32_t bit = 0;
        std::uint32_t width = 0;
    };
    std::vector<Member> members{};
};

/// A type of a param (of the calldata), for where its words are.
struct PType
{
    std::string canonical;           ///< as in a signature: (uint256,address)[3]
    bool dynamic = false;            ///< its head is an offset
    std::uint32_t words = 1;         ///< its words in the head (1 when dynamic)
    std::uint32_t count = 0;         ///< of a static array: its elements
    std::uint32_t elem_words = 1;    ///< of an array: the head words of an element
    bool elem_dynamic = false;
    bool is_array = false;           ///< T[] or T[k] (or the decompiler's `array`)
    bool has_length = false;         ///< bytes, string, T[], array: p.length
    std::vector<PType> components;   ///< of a tuple, without their names
};

struct Param
{
    std::string name;
    PType type;
    std::uint32_t position = 4;  ///< the calldata offset of its first head word
    bool typed = true;           ///< its type printed (not a _paramN of _fallback(?): a word)
};

struct Function
{
    enum Kind : std::uint8_t
    {
        regular,
        constant,  ///< const name = data
        fallback,  ///< _fallback(?)
        internal,  ///< def internal_0x..(_param1, ...): recursive
    };
    Kind kind = regular;
    std::string name;             ///< as printed (the signature)
    std::uint32_t selector = 0;   ///< regular, constant
    bool payable = true;
    bool value_invalid = false;   ///< # not payable (invalid): an invalid opcode
    bool unknown_params = false;  ///< f(?): its params, _param1..., the words it reads
    /// The text doesn't say where its params are - unknown1234abcd(...),
    /// f(?), _fallback(?): the words of calldata it reads, in their order;
    /// at 4 + 32 i unless side information placed them (place_params).
    bool places_unknown = false;
    bool placed = false;          ///< its params placed by side information
    std::vector<Param> params;
    std::vector<StmtId> body;
    std::vector<ExprId> data;     ///< a constant's data
    std::uint64_t entry = 0;      ///< internal: its code offset
    std::uint32_t frame = 0;      ///< internal: the stack words a call takes
    std::vector<std::string> vars;  ///< the names of its local variables, by id
    std::uint32_t line = 0;
};

/// A function of `def SafeMath:` - its params a (b), errorMessage...
struct SafeMathDef
{
    std::string name;
    std::uint32_t words = 2;      ///< the operands: 1 for inc and dec
    std::uint32_t messages = 0;   ///< the errorMessage params after them
    bool panics = false;          ///< `# fails with Panic`: its checks revert with Panic(code)
    std::vector<StmtId> body;
    std::uint32_t line = 0;
};

struct Program
{
    std::vector<Expr> exprs;
    std::vector<ExprId> kids;
    std::vector<Word> nums;
    std::vector<Bytes> strs;
    std::vector<std::string> names;  ///< members of struct params
    std::vector<Stmt> stmts;

    std::vector<SType> types;
    std::vector<StorageDef> storage;
    std::vector<SafeMathDef> safemath;
    std::vector<Function> functions;

    /// "line N: what" for each line that couldn't be parsed.
    std::vector<std::string> errors;

    const Expr& expr(ExprId e) const { return exprs[e]; }
    ExprId kid(ExprId e, unsigned i) const { return kids[exprs[e].kids + i]; }
};
}  // namespace validate::text
