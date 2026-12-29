// The storage of a contract (lot 9; python storage.py, runtrace.py; asm
// storage.s, storage_vars.s, storage_check.s, storage_getter.s): what its
// variables are, from every access of its functions - STORAGE(size, off,
// slot) read, STORE(size, off, slot, value) written - each at a path from a
// variable (its slot, an element of a mapping or of an array, a member of a
// struct...); their types (from the most of their accesses), their names
// (from the getters); then every access rewritten as its path, the form the
// printer prints (name[key], name[i].field_N, name.length) - checked: the
// form must denote the slot and bits the access reads, else it is printed
// raw (stor[slot]), which always does.
//
// ---- The forms (spec/ops.def 0x160-0x16b, 0x183; ir.md 1.4, 4.3) ----------------
//
// A location (loc) is one of
//   SV(Name(STORVAR, i))  the variable vars[i]: (vars[i].slot, vars[i].off)
//   SI(base, key)         base[key], by the TYPE of base (locate below); a base of
//                         no type (SR, SF, such an SI): the element of a mapping
//                         there hashed key first - a storage pointer's mapping,
//                         stor[_param1][key]
//   SL(base)              base.length: an array's length, the word at base's slot
//   SBL(base)             base.length: a bytes/string's length, DECODED from the
//                         word at base's slot (solidity: s odd -> s >> 1, even ->
//                         (s & 0xff) >> 1)
//   SF(base, n)           base.field_n: the bits from bit n of base on (n a small
//                         int): slot(base) + (bit(base) + n) // 256, bit (bit(base)
//                         + n) % 256 (floor division: n may be negative); of the
//                         type of base's member there, when it has one
//                         (StorageType::members): name[key].field_256[k],
//                         name[key].field_512.length
//   SR(slot)              stor[slot]: the word at the slot (an expression)
// and the reads and writes are
//   ST(size, loc, width)  the `size` bits (a small int, 0..256) at the place
//                         of loc: (word >> bit) & (2^size - 1), word = the
//                         slot's (SBL: the decoded length). width (a small int
//                         or None) is the printer's: how wide what is at loc is
//                         (size < width: a cast); no meaning in the semantics.
//   SET(ST(size, loc, width), v)   a line: the bits [bit, bit + size) of the
//                         slot (those under 256) set to the low bits of v, the
//                         others kept (read-modify-write; SBL: a bug)
//   SALL(loc)             a bytes expression: the bytes/string at loc's slot
//                         as solidity's copy to the memory reads it, whatever
//                         the slot holds: len = its length as SBL decodes it;
//                         short or long by the length (not by the low bit):
//                         below 32 the slot word's len high bytes, else len
//                         bytes of the words from keccak(slot) on - in a
//                         getter's ARR(len, SALL(loc)), zero padded: the ABI
//                         encoding it returns
//   SW(loc, i)            loc.words[i]: the word i of the data of the array at
//                         loc, whatever its elements - a slot several are packed
//                         in, copied or cleared whole; one of an element's -; of
//                         the struct at loc (a range of its slots); of a slot
//                         no variable is at (SR: a pointer's), its data as an
//                         array's or a string's
//   SLOT_OF(loc)          loc.slot, a word: the slot loc is at (bit 0) - what a
//                         variable is set to that the accesses take for one,
//                         `_24 = stor3[_param1].slot`, then stor[_24].field_160
// SV SI SL SBL SF SR SW are never words: only inside ST, SET's target, SALL,
// SLOT_OF, and as the base of another loc.
//
// After this stage a function's trace has no STORAGE / STORE / LENGTH /
// LOC / SBYTES left (but in ASM lines - --verbose's stacks, as they were -
// and in the entry's lines, EntryCondition, not rewritten): every access is
// one of these forms. An access that can't be printed as its path, or whose
// path doesn't check, is raw: ST(size, SR(slot), 256), ST(size, SF(SR(slot),
// off), 256 - off) for 0 < off < 256, MASK_SHL(size, off, -off, ST(256,
// SR(slot), 256)) for an offset computed at runtime (MASK_SHL(size, 0, -off,
// ST(size, SR(slot), 256)) for a negative one), ST(256, SBL(SR(slot)), 256)
// for a bytes length; a write of bits no form names sets the whole word:
// SET(ST(256, SR(slot), 256), OR(AND(ST(256, SR(slot), 256), NOT(mask)),
// MASK_SHL(size, 0, off, v))).
#pragma once

#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "core/base.hpp"
#include "core/contract.hpp"
#include "core/evmint.hpp"
#include "core/value.hpp"

namespace pan {

// A member of what is at a place that is read as more than its words - a
// mapping, an array, a bytes (python had none: its struct is words only) -:
// what is `slot` slots after the place, .field_N with N = 256 * slot, is of
// this type (an index of StorageLayout::types).
struct StorageMember {
    u64 slot = 0;
    u32 type = 0;
    bool operator==(const StorageMember&) const = default;
};

// What is at a location (python storage.py's types): a node of the layout's
// type table, StorageLayout::types[i].
struct StorageType {
    enum class Kind : u8 {
        Value,    // a number of `width` bits at the bit 0 of the place
        Struct,   // words read by their bits (.field_N), over `slots` slots
        Mapping,  // elem at keccak(key . slot) - slot_first: keccak(slot . key); a word
                  // key as its 32 bytes, a bytes key (a DATA: a string's) as its bytes
        Array,    // a dynamic array: its length at the slot, element i at
                  // keccak(slot) + i * stride - or packed (packed_width): w bits
                  // each, 256 / w per slot
        Fixed,    // a fixed array: element i at slot + i * stride, or packed
        Bytes,    // a bytes/string: its word at the slot (solidity: short /
                  // long), its data words at keccak(slot) + i (SI's key: i)
    };
    Kind kind = Kind::Value;
    u16 width = 256;             // Value: its bits, 1..256 (160: an address)
    std::optional<u64> slots;    // Struct: the slots it spans (none: not known)
    u32 elem = 0;                // Mapping, Array, Fixed: the element's type (an index of types)
    u64 stride = 1;              // Array, Fixed: the slots of an element (1 when packed)
    std::optional<u64> length;   // Fixed: its length, when the code checks its indexes
                                 // against one (python fixed_lengths: printed uint8[N])
    bool fields = false;         // Array: its slot's word is written at bits past the bit 0
                                 // too - fields packed in a word, not a length only: its
                                 // low bits are printed .field_0, the whole word .length
    bool slot_first = false;     // Mapping: its slot hashed first, the key after it -
                                 // each mapping's own order, read from its accesses
    // the members that are more than words, by their slot (distinct): a
    // Struct's; those of a struct that starts with this Mapping, Array or
    // Bytes (a set: its values' array, then the mapping of their positions;
    // the slot 0: what is hashed with the place itself, beside what the
    // type says of it)
    std::vector<StorageMember> members;

    bool operator==(const StorageType&) const = default;
};

// A member of the struct a variable's element is that a getter returns -
// proposalSnapshot(id), one of the words of _proposals[id] -: the text names
// it so, stor1[id].proposalSnapshot, where `size` bits are read or written at
// it (SF(element, bit)), the element the one past `keys` keys.
struct NamedMember {
    u32 bit = 0;
    u16 size = 0;
    u8 keys = 0;
    bool strip_get = false;  // (as StorageVar's)
    u32 getter = 0;

    bool operator==(const NamedMember&) const = default;
};

// What a slot hashed of constants alone is hashed from: a slot, and bytes
// shorter than a word that are no text.
struct SeededRoot {
    Word256 slot{};
    std::vector<u8> seed;
    bool slot_first = true;  // keccak(slot . seed), not keccak(seed . slot)

    bool operator==(const SeededRoot&) const = default;
};

// A variable of the contract: a root slot, or a field of a slot whose bits
// hold several (packed: `uint8 a; address b;` in one slot).
struct StorageVar {
    Word256 slot{};  // its slot (any word: EIP-1967's hashes are)
    u16 off = 0;     // its first bit in the slot (0..255): a field of a packed slot
    u32 type = 0;    // its type (an index of StorageLayout::types); a field is a Value
    // Its name (text: lot 10's only):
    //  - getter set: the name of that function's signature (the signature
    //    database's entry of the selector, known(): verified or repaired), python's
    //    f.name.split("(")[0] - without its "get" when strip_get (getBalance ->
    //    balance: the 4th character lowercased, the 3 first dropped). A
    //    variable read by several getters is named by the one with the
    //    smallest selector (python's: the first of the names sorted as text;
    //    rule 1: the selectors are the functions' ids, no ordering by text);
    //  - else python's default: stor<slot> (slot < 2^32, decimal), else
    //    "stor" + the first 4 hex digits of the slot, uppercase (storA66D);
    //    a field at off > 0: + "_<off>" (stor0_160).
    // Names may collide (two getters of one name, a getter named like a
    // default): python's unique() is the printer's - the vars in this order,
    // a name already taken + "_<slot>" (slot < 2^32 decimal, else its first 8
    // hex digits), then "_2", "_3"... while taken.
    // (a mapping of structs a getter returns one member of is not its
    // namesake: the member is, NamedMember - unless the code reads nothing
    // else of the struct.)
    std::optional<u32> getter;
    bool strip_get = false;
    // a slot the code hashes from another and constant bytes (a set's root,
    // keccak(slot . seed)): what it is hashed from - its default name is that
    // slot's, + "_root" (stor5_root), its line of `def storage:` says it
    std::optional<SeededRoot> root_of;
    // a slot the code computes of constants alone (the base of a namespace, a
    // text's hash): the expression it is computed from, its line of `def
    // storage:` says it. NIL: none
    Value computed;
    std::vector<NamedMember> named;  // by keys, then bit; no two of the same bits

    bool operator==(const StorageVar&) const = default;
};

// The contract's storage: what the forms SV and SI refer to - lot 11's
// machine computes the slots from it (storage::locate), lot 10 prints the
// `def storage:` block (python's header: one line per var, in this order)
// and the names. Immutable once made (shared between the stages' results).
struct StorageLayout {
    // (each Mapping type says its own order: the order of its accesses'
    // hashes, never a language's)
    std::vector<StorageType> types;
    std::vector<StorageVar> vars;  // Name(STORVAR, i) is vars[i]; sorted by (slot, off), distinct

    // a packed element's width (python elem_width): a Value type of w bits,
    // 8 <= w < 256, w dividing 256 -> w; anything else 256 (not packed)
    u16 packed_width(u32 type) const noexcept;
    // the type of what is n bits from the bit `bit` of a place of this type
    // (none: no type): its member there (SF's type)
    std::optional<u32> member_type(std::optional<u32> type, u32 bit, i64 n) const noexcept;
};

namespace storage {

// ---- the analysis --------------------------------------------------------------------

struct Options {
    i64 deadline_ns = 0;        // monotonic (0: none): Timeout past it, checked as it goes
    bool bytes_getters = true;  // python bytes_getter: the getters of a bytes/string run and rewritten
};

// The storage analysis of a contract (python rewrite_functions; lot 12's
// contract phase, Stage::Analysed): every function's and internal
// function's trace (those with a problem or no trace skipped) rewritten in
// place to the forms above, and the layout they refer to. On cx(); every
// trace is made aside first and swapped in at the end: an exception
// (Error, Timeout...) leaves every trace as it was. The order of each
// mapping's hashes is read from its accesses (analyse.cpp, decide_orders),
// not one for the contract - from what the hashes' words show, never from
// a language (the metadata's is no input).
std::shared_ptr<const StorageLayout> analyse(std::span<FunctionInfo> functions, std::span<FunctionInfo> internals,
                                             const ContractShared& shared, const Options& opts = {});

// python rewrite_raw (the analysis failed: "Storage postprocessing failed.
// This is very bad!"): every access as the slot it is - ST(size, SR(slot), 256)
// and the like - with a layout of no variable. In place, made aside first as
// analyse.
std::shared_ptr<const StorageLayout> rewrite_raw(std::span<FunctionInfo> functions, std::span<FunctionInfo> internals);

// ---- the semantics of the forms on concrete values -------------------------------------
// (the trace machine's, and the analysis' own check: one definition)

// What locate needs of its caller: the word and the bytes of an expression
// (the machine's ev / evb; the check's random worlds).
class Eval {
public:
    virtual Word256 word(Value e) = 0;
    // e's bytes appended (a bytes expression: DATA, SIZED, MEM... - a mapping's bytes key)
    virtual void bytes(Value e, std::vector<u8>& out) = 0;

protected:
    ~Eval() = default;
};

// The place a location form is at.
struct Place {
    Word256 slot{};
    u32 bit = 0;                // 0..255
    bool length = false;        // SBL: the decoded bytes length of the slot is read there
    std::optional<u32> type;    // what is at it (SV, SI, SF: a type of the layout); none:
                                // SR, SL, SBL, a SF at no member
};

// The place of loc (SV SI SL SBL SF SR SW) - InternalError when it isn't one
// the layout has (the machine's Status::Bug): a STORVAR past vars, an SI
// over a length or a place of a Value/Struct, an SW over what is no array
// nor struct,
// anything else than a location. Eval's own exceptions go through.
//   SI(base, key) by base's type (base's bit ignored):
//     Mapping: keccak(K ++ w32(slot)) (slot_first: w32(slot) ++ K), K = bytes(key)
//              when key is a bytes expression, else w32(word(key)); type elem
//     none (SR, SF, an SI of no type): keccak(K ++ w32(slot)), no type - the
//              element of a mapping at a slot no variable names (a storage
//              pointer the function is given), key first
//     Bytes:   keccak(w32(slot)) + word(key); no type
//     Array:   start = keccak(w32(slot)); Fixed: start = slot; i = word(key);
//              packed (w = packed_width(elem) < 256, per = 256 / w): start + i / per,
//              bit w * (i % per); else start + i * stride, bit 0; type elem
//   SW(base, i): start + word(i), start an Array's or a Fixed's as above, a
//              Struct's slot; of no type: an Array's; no type
// (all mod 2^256)
Place locate(const StorageLayout& layout, Value loc, Eval& eval);

// solidity's length of the bytes at a slot from its word s: s odd -> s >> 1,
// else (s & 0xff) >> 1 (SBL)
Word256 bytes_length(const Word256& word) noexcept;

// keccak-256 of a word's 32 bytes, big-endian (the data of an array, a bytes)
Word256 keccak_word(const Word256& w) noexcept;

}  // namespace storage
}  // namespace pan
