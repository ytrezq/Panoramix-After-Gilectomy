// The storage analysis' own parts (lot 9 only): the accesses, the paths
// of their slots, the types, the forms and their check, the regrouping of
// split stores, the getters. Python storage.py's functions, by name.
#pragma once

#include <memory_resource>
#include <optional>
#include <span>
#include <vector>

#include "core/base.hpp"
#include "core/contract.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "core/value.hpp"
#include "storage/storage.hpp"

namespace pan::storage::detail {

// ---- accesses ----------------------------------------------------------------------

// STORAGE(size, off, idx) read, STORE(size, off, idx, value) written: the
// key of an access (python's (size, off, idx) tuples)
struct Access {
    Value size, off, idx;
    bool operator==(const Access&) const = default;
    Key3 key() const noexcept { return {size.raw(), off.raw(), idx.raw()}; }
};

// (r12) the access of the words of slots each read as a value (WORDS of a
// STORAGE_RANGE): that of the first slot's; nullopt: v is something else
std::optional<Access> words_access(Value v);

// the bytes a word is, at the slot of a `bytes` or a `string`, as solidity
// keeps those of 1 to 31: them first, zeroes, twice as many in its last byte -
// 'ostiumLP', zeroes, 16 -: SIZED(n, them). NIL: another word
Value short_bytes(Value word);

// python find_accesses' False / "const" / True
enum class Written : u8 { No, Const, Yes };

// the bits [off, end) of a word
struct Range {
    i64 off, end;
    bool operator==(const Range&) const = default;
};

// The accesses of traces, in the order they are found (python's dict):
// lookups by key, iteration by order (never the table's).
class Accesses {
public:
    // python find_accesses on a trace (any line, any depth)
    void find(Value trace);
    usize size() const noexcept { return list_.size(); }
    const Access& operator[](usize i) const noexcept { return list_[i]; }
    Written written(usize i) const noexcept { return written_[i]; }
    // every value written there may be cut in the fields it covers, each
    // written on its own: what it reads, no write of the slot changes
    bool cut(usize i) const noexcept { return !whole_[i]; }
    // it is read (written or not)
    bool read(usize i) const noexcept { return read_[i]; }
    // the bits the numbers written there are written over with those of the
    // lines beside, side by side in the slot: one number that a split cut (1
    // in the low byte of eight, 0 in the seven above it) - where they are
    // each time, the fewest: its own bits when one is written alone. {0, 0}:
    // no number is
    Range together(usize i) const noexcept { return together_[i]; }
    // each write of it is one of the writes side by side that put the whole
    // word there: what a split made of one write
    bool whole_word(usize i) const noexcept { return !alone_[i]; }
    // values as wide as it are read from it on, as many to a slot as it holds
    // (WORDS, Packed): the first element of an array of them
    bool packed(usize i) const noexcept { return packed_[i]; }
    void pack(const Access& a) {
        if (const auto i = index(a)) packed_[*i] = true;
    }
    // a number the code computes is written there, a sum, a product
    bool computed(usize i) const noexcept { return computed_[i]; }
    void compute(const Access& a) {
        if (const auto i = index(a)) computed_[*i] = true;
    }
    // each value written there is 0 or 1
    bool truth(usize i) const noexcept { return !number_[i]; }
    void number(const Access& a) {
        if (const auto i = index(a)) number_[*i] = true;
    }
    // the slots from its own on that each access of it takes at once, the most
    // of them - a copy, so many words read as values -, kMany: a number the
    // code computes; 0: it is read or written alone somewhere, 1: nothing said
    static constexpr i64 kMany = -1;
    i64 side(usize i) const noexcept { return side_[i]; }
    // ... the most of them an access takes, a number, whatever the others do
    i64 span(usize i) const noexcept { return span_[i]; }
    void beside(const Access& a, i64 slots) {
        if (const auto i = index(a)) {
            i64& s = side_[*i];
            s = s == 0 || slots == 0 ? 0 : s == kMany || slots == kMany ? kMany : std::max(s, slots);
            span_[*i] = std::max(span_[*i], slots);
        }
    }
    // the slots stored at once from a constant one on, and how many (side)
    struct Stored {
        Value slot;
        i64 slots;
    };
    std::span<const Stored> stored() const noexcept { return stored_; }
    std::optional<usize> index(const Access& a) const noexcept {
        if (const u32* k = map_.find(a.key())) return *k - 1;
        return std::nullopt;
    }
    bool contains(const Access& a) const noexcept { return map_.find(a.key()) != nullptr; }
    void add(const Access& a, Written w, bool cut = true, bool read = true, Range together = {0, 0}, bool alone = false);

private:
    void walk(Value v, Memo<Value, u8>& seen);
    void numbers(Value lines);
    std::vector<Access> list_;
    std::vector<Written> written_;
    std::vector<bool> whole_;  // (a value written there stays one)
    std::vector<bool> read_;
    std::vector<Range> together_;
    std::vector<bool> alone_, packed_, computed_, number_;
    std::vector<i64> side_, span_;
    std::vector<Stored> stored_;
    Memo<Key3, u32> map_;  // key -> index + 1
};

// the bytes expression test (python memloc.sized): SIZED DATA MEM CALLDATA_BYTES... BYTES
bool is_bytes_expr(Value v) noexcept;
// python word(): a word of a data as its value (SIZED(32, v) of a word v: v)
Value word(Value e);
// python is_word(): e, as an element of a data, is a word (SIZED(32, v) of a word v)
bool is_word(Value e);
// python from_calldata(): a param, a calldata word, or masks of one
bool from_calldata(Value e);

// ---- the paths of the slots --------------------------------------------------------

struct Step {
    enum class Kind : u8 { Map, Data, Off, Blen };
    Kind kind = Kind::Off;
    Value e;                  // Map: the key (a word, or a DATA of a bytes key); Off: the offset
    bool bytes_key = false;   // Map: a bytes key (python kind "bytes")
    bool slot_first = false;  // Map: keccak(slot . key), not keccak(key . slot)
    bool operator==(const Step&) const = default;
};
using Steps = std::vector<Step>;

// python steps(parse(idx)): the root slot and the steps from it; none: raw
struct Path {
    Word256 root{};
    Steps steps;
    // a mapping's element at a slot a variable holds that nothing says - one
    // of two by a flag -: from slot 0, that variable the first step's offset.
    // No variable of the contract's: printed from the slot (pointer_form)
    bool reference = false;
    bool operator==(const Path&) const = default;
};

// python hash_constant: (path, delta) when c is delta < 2^16 after a hash
// of the table - keccak(n) n < 4096 (the data at n), keccak(k . n) (the key
// first) or keccak(n . k) (the slot first) k < 16, n < 64 (the element k of
// the mapping at n) - in each order of the hash: keccak(n) is in both, a
// mapping's element in its own (both when the hash is of both: keccak(a .
// b), a and b < 16)
struct HashHit {
    u32 n = 0;
    std::optional<u32> key;  // none: keccak(n) (data); else the mapping's key
    u32 delta = 0;
};
struct HashHits {
    std::optional<HashHit> key_first, slot_first;
    explicit operator bool() const noexcept { return key_first || slot_first; }
};
HashHits hash_constant(const Word256& c);
// the table's entries in its order, (hash, its n and key, its order) - the tests'
struct HashEntry {
    Word256 hash{};
    HashHit hit;
    bool slot_first = false;
};
std::vector<HashEntry> hash_table_entries();

// The order each hash of the accesses is read in (analyse.cpp,
// decide_orders): a SHA3 node - or a constant of the hash table - to its
// order, slot first (keccak(slot . key)) or key first (keccak(key . slot));
// one it doesn't name, the fallback's
struct Orders {
    Memo<Value, u8> of;  // the hash -> 1 key first, 2 slot first
    bool fallback = false;
    bool slot_first(Value h) const noexcept {
        if (const u8* o = of.find(h)) return *o == 2;
        return fallback;
    }
    void set(Value h, bool slot_first) { of.put(h, slot_first ? 2 : 1); }
};

// a constant of the hash table, in the order `orders` reads it: a hash of
// both orders (keccak(a . b), a and b < 16) by its order, else its one order's
std::optional<HashHit> hash_constant(const Word256& c, const Orders& orders, Value h, bool* slot_first);

class Held;  // storage/held.hpp: what the variables in the accesses' slots hold there

// the order of each hash the paths of the traces' accesses read (analyse.cpp):
// out's entries, out.fallback the rest's - what the hashes' words show,
// nothing else (no language, no metadata). held: the traces' slots tagged by
// it (a tag read as what it holds)
void decide_orders(std::span<const Value> traces, Orders& out, const Held* held = nullptr);

// The slots a contract hashed in advance that the table doesn't hold
// (hashed.cpp): a constant slot that is keccak(key . slot) + delta (or
// keccak(slot . key): either order), the element key of the mapping at slot, or
// keccak(slot) + delta, the data of the array (or bytes) at slot - the key a
// constant of the contract, the slot one it names (hashes at runtime,
// reads, or a small one): found by hashing those pairs, an equality of
// hashes, exact by construction.
struct OwnHit {
    Word256 slot{};
    std::optional<Word256> key;  // none: keccak(slot)
    u32 delta = 0;               // < 2^16, the table's
    bool slot_first = false;     // key . slot hashed in that order: keccak(slot . key)
};
class OwnHashes {
public:
    OwnHashes() = default;
    // the slots to explain (targets) among the hashes keccak(key . slot) of
    // keys x slots (in either order) and keccak(slot) of data: for each
    // target, the hash nearest below it within 2^16 (poll()ed as it goes) -
    // but none of the members of an element whose first is an array's
    // (arrays: the constants hashed at runtime as an array's slot; a hit's
    // data: an array's). A slot a word of is
    // read or written itself (plain) holds no mapping: keccak(slot . key)
    // read slot first would make a constant of a small slot and a hash a
    // mapping there, where keccak(key . slot) - the slot a hash - is the
    // reading the constant of one hash allows (c00943: keccak(0 . h) the
    // key 0 of the mapping at h, not the key h of one at 0, the owner's slot)
    // key_first, slot_first: the orders tried
    OwnHashes(std::vector<Word256> targets, std::span<const Word256> keys, std::span<const Word256> slots,
              std::span<const Word256> data, std::span<const Word256> arrays = {}, std::span<const Word256> plain = {},
              bool key_first = true, bool slot_first = true);
    std::optional<OwnHit> find(const Word256& c) const;
    usize size() const noexcept { return hits_.size(); }

private:
    std::vector<std::pair<Word256, OwnHit>> hits_;  // by target
};
// The contract's (hashed.cpp): the targets are the constant slots its
// accesses read (as Parser::compute reads a slot: a number, a sum's term, a
// hash's slot part) above 2^32 that the table doesn't hold; the slots of
// mappings those above 2^32, those it hashes at runtime and 0..63; the data
// every constant slot; the keys those it hashes at runtime, the ints of its
// traces, its code's PUSH constants - bounded (2^18 hashes at most). None
// when no slot is to explain.
OwnHashes own_hashes(const Accesses& accesses, std::span<const Value> traces, std::span<const u8> code, const Orders& orders,
                     const Held* held = nullptr);

// the bytes of a constant element of a hash's data, as the machine's evb
// makes them; false: not constant
bool const_bytes(Value e, std::vector<u8>& out);

// The slots the code hashes of constants alone: a slot and bytes shorter
// than a word that are no text - keccak(slot . 0x978aab92), the root a set
// library keeps a set at -, each a constant slot of its own (its elements
// from it on, the mappings hashed with it), where these bytes are all the
// code hashes with that slot: a mapping there would have other keys.
class SeededSlots {
public:
    SeededSlots() = default;
    explicit SeededSlots(const Accesses& accesses);
    // the slot such a hash is; nullopt: not one
    std::optional<Word256> find(Value hash) const;
    // what such a slot is hashed from; nullopt: not one
    std::optional<SeededRoot> root_of(const Word256& slot) const;

private:
    Memo<Value, u32> index_;  // the hash -> its slot's index + 1
    std::vector<std::pair<Word256, SeededRoot>> slots_;  // (the hash, what is in it)
};

// python steps(parse(idx)), memoized per idx: each hash in its own order
// (orders); own: the contract's hashed slots (none: the table's only); held:
// the variables of the slots as what they hold there (Held's tags: a slot
// through one is the slot it is; a key one, the tag - its variable printed);
// seeded: the hashes that are constant slots of their own
class Parser {
public:
    explicit Parser(const Orders& orders, const OwnHashes* own = nullptr, const Held* held = nullptr,
                    const SeededSlots* seeded = nullptr)
        : orders_(orders), own_(own), held_(held), seeded_(seeded) {}
    std::optional<Path> parse(Value idx);
    const Orders& orders() const noexcept { return orders_; }
    const SeededSlots* seeded() const noexcept { return seeded_; }

private:
    std::optional<Path> compute(Value idx);
    // a constant slot that is a hash (the table's, own_'s): its path and the delta
    // (at: the node the order of the table's hash is decided at)
    std::optional<std::pair<Path, u32>> hashed(const Word256& c, Value at);
    const Orders& orders_;
    const OwnHashes* own_ = nullptr;
    const Held* held_ = nullptr;
    const SeededSlots* seeded_ = nullptr;
    Memo<Value, u32> memo_;
    std::vector<std::optional<Path>> paths_;
};

// python linear(): e == stride * index + constant (stride 0: a constant)
struct Lin {
    Value index;    // NIL when stride is 0
    EvmInt stride;  // >= 0
    EvmInt c;
};
Lin linear(Value e);

// python packed(): the index of an element of `width` bits at slot + e,
// bits off, of an array packed 256 / width a slot; NIL if it isn't one
Value packed(Value e, Value off, Value width);

// ---- the turns of loops (turns.cpp, round 12) ----------------------------------------
// The variables a loop keeps below a number wherever a line reads an access:
// `i = s; while ..: ..; if i + 1 != n: i = i + 1, continue; break`, s < n -
// i < n at every head by induction: s is, and where i is and isn't n - 1, i + 1
// is -, or the loop's own test, `while i < n`, in its body.
class Turns {
public:
    void find(Value trace) { lines(trace); }
    // the number v is below at every read and write of a; none: not at each
    std::optional<u64> below(const Access& a, Value v) const;

private:
    void lines(Value trace);
    void exps(Value v);
    void exp(Value v, Memo<Value, u8>& seen);
    void note(const Access& a, bool range);

    std::vector<std::pair<Value, u64>> here_;  // of the loops around the line
    Memo<Key3, u32> map_;                      // an access -> its index in seen_, + 1
    std::vector<std::vector<std::pair<Value, u64>>> seen_;
};

// ---- types (python's tuples: an index of the analysis' type table) ------------------

class Types {
public:
    explicit Types(std::vector<StorageType>& table) : t_(table) {}
    u32 intern(const StorageType& t);
    const StorageType& operator[](u32 i) const noexcept { return t_[i]; }
    u32 value(u16 width);
    u32 structure(std::optional<u64> slots, std::vector<StorageMember> members = {});
    u32 bytes();
    u32 mapping(u32 elem, bool slot_first);
    u32 array(StorageType::Kind kind, u32 elem, u64 stride);
    // python elem_width
    u16 elem_width(u32 t) const noexcept;
    std::vector<StorageType>& table() noexcept { return t_; }

private:
    std::vector<StorageType>& t_;
};

// an access of the slot class / root: (steps from the root, size, off, written)
struct RootAccess {
    Steps steps;
    Value size, off;
    Written written = Written::No;
    u32 weight = 1;  // the (line, word) pairs of the code it stands for: type_of's weight of its kind
    bool cut = true;   // the values written there may be cut in fields (Accesses::cut)
    bool read = true;  // it is read (Accesses::read)
    Range together{0, 0};  // the bits its numbers are written over (Accesses::together)
    bool whole_word = false;  // written only as a part of the whole word (Accesses::whole_word)
    bool packed = false;      // the first of values packed in its slot and the next (Accesses::packed)
    bool computed = false;    // a number the code computes is written there (Accesses::computed)
    bool truth = true;        // each value written there is 0 or 1 (Accesses::truth)
    i64 side = 1;             // the slots each access of it takes at once (Accesses::side)
    i64 span = 1;             // the most one takes (Accesses::span)
};

// python typeof() (an Error when it can't: python's exceptions there)
u32 type_of(Types& types, std::span<const RootAccess> accs);

// whether a value written in a slot may be written field by field: no write
// of the slot changes what it reads, and reading it does nothing
bool cut_in_fields(Value v, Value slot);

// python layout(): the variables (off, end) of a slot from its accesses - the
// bits its writes set together; a variable that is so only because a write
// covers several fields at once - a slot written whole, two flags set by one
// constant - the fields the reads take of it, and those of the bits no write
// sets that the reads take (round 12)
std::vector<Range> fields_layout(std::span<const RootAccess> accs);
// Whether a slot is one word to the code though its writes were split: each
// read takes all of it, each write puts all of it, one value there and
// numbers in the bits beside it - a hash's 240 bits under a version.
bool one_word(std::span<const RootAccess> accs);
std::vector<Range> merge_ranges(std::span<const std::pair<i64, i64>> fields);  // (size, off)

// ---- forms -------------------------------------------------------------------------

struct FormCtx {
    const Types& types;
    // a slot of an array's data as the word it is there, SW, also where an
    // element starts at it, and one of a struct's (a range of slots over
    // several: Analysis::range_place)
    bool words = false;
};
// python form(base, t, st, size, off); NIL: Fail
Value form(const FormCtx& c, Value base, u32 type, std::span<const Step> st, i64 size, Value off);
// keccak(x) + i, x no number: the word i of the data of what is at the slot x -
// an array's, a string's, at a slot a variable holds -, stor[x].words[i]:
// SW(SR(x), i). NIL: no such slot
Value data_place(Value slot);
// where a raw access is: data_place's, or SR(slot)
Value raw_place(Value slot);
// python raw(size, off, idx, write) for a read; the target of a write
// (NIL: the whole word, set with the bits around kept - python's merged)
Value raw_read(Value size, Value off, Value idx);
Value raw_target(Value size, Value off, Value idx);

// the forms' Values
Value st_form(i64 size, Value loc, std::optional<i64> width);
Value sv_form(u32 var);


// ---- small helpers -------------------------------------------------------------------

inline Value small(i64 n) { return Value::small(n); }
inline bool is_small(Value v, i64 n) { return v.is_small() && v.small_val() == n; }
// a small int's value
inline std::optional<i64> small_of(Value v) {
    if (v.is_small()) return v.small_val();
    return std::nullopt;
}
// (x, m) of x and-ed with a constant m; (NIL, 0): not that
inline std::pair<Value, Word256> and_constant(Value v) {
    if (v.is(Op::AND, 2))
        for (const u32 i : {0u, 1u})
            if (v[i].is_int() && !v[1 - i].is_int()) return {v[1 - i], Word256::from_value(v[i])};
    return {Value(), Word256{}};
}

}  // namespace pan::storage::detail
