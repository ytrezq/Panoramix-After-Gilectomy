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

// python find_accesses' False / "const" / True
enum class Written : u8 { No, Const, Yes };

// The accesses of traces, in the order they are found (python's dict):
// lookups by key, iteration by order (never the table's).
class Accesses {
public:
    // python find_accesses on a trace (any line, any depth)
    void find(Value trace);
    usize size() const noexcept { return list_.size(); }
    const Access& operator[](usize i) const noexcept { return list_[i]; }
    Written written(usize i) const noexcept { return written_[i]; }
    std::optional<usize> index(const Access& a) const noexcept {
        if (const u32* k = map_.find(a.key())) return *k - 1;
        return std::nullopt;
    }
    bool contains(const Access& a) const noexcept { return map_.find(a.key()) != nullptr; }
    void add(const Access& a, Written w);

private:
    void walk(Value v, Memo<Value, u8>& seen);
    std::vector<Access> list_;
    std::vector<Written> written_;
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

// the order of each hash the paths of the traces' accesses read (analyse.cpp):
// out's entries, out.fallback the rest's - what the hashes' words show,
// nothing else (no language, no metadata)
void decide_orders(std::span<const Value> traces, Orders& out);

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
    // but none of the members of an element one member of which past the
    // first is the slot of a mapping or an array, or whose first is an
    // array's (maps, arrays: the constants hashed at runtime as a mapping's
    // slot, as an array's; a hit's data: an array's). A slot a word of is
    // read or written itself (plain) holds no mapping: keccak(slot . key)
    // read slot first would make a constant of a small slot and a hash a
    // mapping there, where keccak(key . slot) - the slot a hash - is the
    // reading the constant of one hash allows (c00943: keccak(0 . h) the
    // key 0 of the mapping at h, not the key h of one at 0, the owner's slot)
    OwnHashes(std::vector<Word256> targets, std::span<const Word256> keys, std::span<const Word256> slots,
              std::span<const Word256> data, std::span<const Word256> maps = {}, std::span<const Word256> arrays = {},
              std::span<const Word256> plain = {});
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
OwnHashes own_hashes(const Accesses& accesses, std::span<const Value> traces, std::span<const u8> code, const Orders& orders);

// python steps(parse(idx)), memoized per idx: each hash in its own order
// (orders); own: the contract's hashed slots (none: the table's only)
class Parser {
public:
    explicit Parser(const Orders& orders, const OwnHashes* own = nullptr) : orders_(orders), own_(own) {}
    std::optional<Path> parse(Value idx);
    const Orders& orders() const noexcept { return orders_; }

private:
    std::optional<Path> compute(Value idx);
    // a constant slot that is a hash (the table's, own_'s): its path and the delta
    // (at: the node the order of the table's hash is decided at)
    std::optional<std::pair<Path, u32>> hashed(const Word256& c, Value at);
    const Orders& orders_;
    const OwnHashes* own_ = nullptr;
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
    u32 structure(std::optional<u64> slots);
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
};

// python typeof() (an Error when it can't: python's exceptions there)
u32 type_of(Types& types, std::span<const RootAccess> accs);

// python layout(): the variables (off, end) of a slot from its accesses
struct Range {
    i64 off, end;
    bool operator==(const Range&) const = default;
};
std::vector<Range> fields_layout(std::span<const RootAccess> accs);
std::vector<Range> merge_ranges(std::span<const std::pair<i64, i64>> fields);  // (size, off)

// ---- forms -------------------------------------------------------------------------

struct FormCtx {
    const Types& types;
};
// python form(base, t, st, size, off); NIL: Fail
Value form(const FormCtx& c, Value base, u32 type, std::span<const Step> st, i64 size, Value off);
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

}  // namespace pan::storage::detail
