// The slots a compiler hashed in advance (internal.hpp: OwnHashes): a
// mapping's element at a constant key - keccak(key . slot) folded into a
// constant, `poolIds[WETH]`, `_roles[MINTER_ROLE]` - a member of it (plus a
// small offset), the data of an array at a constant slot (keccak(slot) +
// i). The fixed table (paths.cpp) holds the hashes of small keys and slots;
// these are the contract's own: its constants hashed with the slots it
// names, compared with the constant slots its accesses read. A match is an
// equality of hashes (as the table's): the constant is that element. The
// forms' check proves each form again (check.cpp: a hash of constant bytes
// is its number).
#include <algorithm>
#include <set>

#include "core/context.hpp"
#include "evm/decoder.hpp"
#include "exec/machine.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

constexpr u32 MAX_DELTA = 1u << 16;  // (the table's: a member's offset, an index)
constexpr u64 SMALL_SLOTS = 64;      // the slots of mappings always tried: 0..63
// the most hashes made for a contract (keys x slots, ~50 ms): past it, the
// keys found last are left out - the keys the code hashes at runtime come
// first, then the ints of its traces, then its PUSH constants
constexpr usize MAX_PAIRS = usize(1) << 18;
constexpr usize MAX_SLOTS = 1024;

// a slot above 2^32: no slot a compiler lays out (2^32 variables), a hash
bool above_2_32(const Word256& c) noexcept { return (c.limb[1] | c.limb[2] | c.limb[3]) != 0 || (c.limb[0] >> 32) != 0; }

// words kept once each, in the order they come
class Words {
public:
    void add(const Word256& w) {
        if (set_.insert(w).second) list_.push_back(w);
    }
    std::span<const Word256> list() const noexcept { return list_; }

private:
    std::set<Word256> set_;
    std::vector<Word256> list_;
};

// what the accesses' slots are made of, read as Parser::compute reads them:
// the constant slots (targets: those above 2^32 the table doesn't hold),
// the slots of mappings hashed at runtime and the constant slots above 2^32
// (slots), every constant slot (data: keccak(slot) tried), the keys hashed
// at runtime, the constants hashed at runtime as a mapping's slot (maps) or
// an array's (arrays)
struct Collect {
    explicit Collect(const Orders& o) : orders(o) {}
    const Orders& orders;
    Words targets, slots, data, keys, maps, arrays, plain;
    Memo<Value, u8> seen;

    void constant(const Word256& c) {
        data.add(c);
        if (!above_2_32(c)) return;
        slots.add(c);
        if (!hash_constant(c, orders, c.to_value(), nullptr)) targets.add(c);
    }

    void slot(Value idx0) {
        check_stack();
        const Value idx = word(idx0);
        if (idx.is_int()) {
            constant(Word256::from_value(idx));
            return;
        }
        if (!idx.is_expr() || !seen.add(idx)) return;
        if (idx.is(Op::LOC, 1)) {
            if (idx[0].is_int()) constant(Word256::from_value(idx[0]));
            return;
        }
        if (idx.is(Op::LENGTH, 1)) {
            slot(idx[0]);
            return;
        }
        if (idx.is(Op::SHA3)) {
            std::span<const Value> parts = idx.args();
            if (parts.size() == 1 && parts[0].is(Op::DATA)) parts = parts[0].args();
            if (parts.empty()) return;
            const bool one = parts.size() == 1;
            const Value s = one || !orders.slot_first(idx) ? parts.back() : parts.front();
            if (!is_word(s)) return;
            if (word(s).is_int()) (one ? arrays : maps).add(Word256::from_value(word(s)));
            if (!one) {
                if (word(s).is_int()) slots.add(Word256::from_value(word(s)));
                for (Value k : parts)
                    if (k != s && is_word(k) && word(k).is_int()) keys.add(Word256::from_value(word(k)));
            }
            slot(s);
            return;
        }
        if (idx.is(Op::ADD))
            for (Value t : idx.args()) {
                if (t.is(Op::ADD))
                    for (Value u : t.args()) term(u);
                else
                    term(t);
            }
    }
    void term(Value t) {
        if (t.is_int())
            constant(Word256::from_value(t));
        else if (t.is(Op::SHA3))
            slot(t);
    }

    // every int of the traces (an ASM line's stack apart)
    void ints(Value v, Memo<Value, u8>& done) {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || v.is(Op::ASM) || !done.add(v)) return;
        poll();
        for (Value c : v.children()) {
            if (c.is_int())
                keys.add(Word256::from_value(c));
            else
                ints(c, done);
        }
    }
};

void push_constant(const Insn& in, void* data) {
    if (kClass[in.op] == InsnClass::Push) static_cast<Words*>(data)->add(push_word(in));
}

}  // namespace

OwnHashes::OwnHashes(std::vector<Word256> targets, std::span<const Word256> keys,
                     std::span<const Word256> slots, std::span<const Word256> data, std::span<const Word256> maps,
                     std::span<const Word256> arrays, std::span<const Word256> plain) {
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    if (targets.empty()) return;
    std::vector<std::optional<OwnHit>> best(targets.size());
    // h's targets: those within 2^16 above it, each the nearest hash below it
    auto match = [&](const Word256& h, const Word256& slot, const Word256* key, bool slot_first) {
        for (auto it = std::lower_bound(targets.begin(), targets.end(), h); it != targets.end(); ++it) {
            const auto d = pan::sub(*it, h).as_u64();
            if (!d || *d >= MAX_DELTA) break;
            std::optional<OwnHit>& b = best[usize(it - targets.begin())];
            if (!b || *d < b->delta) b = OwnHit{slot, key ? std::optional<Word256>(*key) : std::nullopt, u32(*d), slot_first};
        }
    };
    // the hashes of the messages of `of`'s slots, matched in their order
    std::vector<u8> messages;
    std::vector<const Word256*> of;
    std::vector<Word256> hashes;
    auto match_all = [&](usize size, const Word256* key, bool slot_first) {
        poll();
        hashes.resize(of.size());
        exec::keccak256_each(messages, size, hashes);
        for (usize i = 0; i < of.size(); ++i) match(hashes[i], *of[i], key, slot_first);
        messages.clear();
        of.clear();
    };
    auto word_of = [&](const Word256& w) {
        const usize at = messages.size();
        messages.resize(at + 32);
        w.to_be(messages.data() + at);
    };
    for (const Word256& s : data) {
        word_of(s);
        of.push_back(&s);
        if (of.size() == 1024) match_all(32, nullptr, false);
    }
    match_all(32, nullptr, false);
    // keccak(key . slot), and keccak(slot . key) (each hash is read in its own
    // order: the constant says none; an equality of hashes either way)
    const std::set<Word256> plain_slots(plain.begin(), plain.end());
    std::vector<const Word256*> tried[2];  // the slots after a key, before one
    for (const Word256& s : slots) {
        tried[0].push_back(&s);
        if (!plain_slots.count(s)) tried[1].push_back(&s);
    }
    for (const Word256& k : keys)
        for (const bool slot_first : {false, true}) {
            of = tried[slot_first];
            for (const Word256* s : of) {
                word_of(slot_first ? *s : k);
                word_of(slot_first ? k : *s);
            }
            match_all(64, &k, slot_first);
        }
    // An element stays the slots it is, every member, when a member past its
    // first holds a mapping or an array - that member's slot hashed in turn,
    // at runtime or in advance (a hit's data): no form reaches them through a
    // struct's member (SF holds no SI), and one struct isn't printed half as
    // the mapping's element, half under its hash's name. And when its first
    // member is an array or a bytes whose data are hashed: its length read as
    // the element's (m[c].length) would print the key at each read - a
    // 32-byte role id three times in an ABI encoding's line - where the
    // slot's name is short, beside its data's ranges printed raw anyway (no
    // form for a range of words)
    std::set<Word256> arrayed(arrays.begin(), arrays.end());
    for (const auto& b : best)
        if (b && !b->key) arrayed.insert(b->slot);
    std::set<Word256> rooted(maps.begin(), maps.end());
    rooted.insert(arrayed.begin(), arrayed.end());
    std::set<std::pair<Word256, Word256>> whole;  // (key, slot): such elements
    for (usize i = 0; i < targets.size(); ++i)
        if (best[i] && best[i]->key && (best[i]->delta ? rooted : arrayed).count(targets[i]))
            whole.emplace(*best[i]->key, best[i]->slot);
    for (usize i = 0; i < targets.size(); ++i)
        if (best[i] && !(best[i]->key && whole.count({*best[i]->key, best[i]->slot}))) hits_.emplace_back(targets[i], *best[i]);
}

std::optional<OwnHit> OwnHashes::find(const Word256& c) const {
    const auto it = std::lower_bound(hits_.begin(), hits_.end(), c,
                                     [](const std::pair<Word256, OwnHit>& e, const Word256& x) { return e.first < x; });
    if (it == hits_.end() || it->first != c) return std::nullopt;
    return it->second;
}

OwnHashes own_hashes(const Accesses& accesses, std::span<const Value> traces, std::span<const u8> code, const Orders& orders) {
    Collect c(orders);
    for (u64 n = 0; n < SMALL_SLOTS; ++n) c.slots.add(Word256::of(n));
    for (usize i = 0; i < accesses.size(); ++i) {
        poll();
        if (const Value w = word(accesses[i].idx); w.is_int() && !above_2_32(Word256::from_value(w)))
            c.plain.add(Word256::from_value(w));
        c.slot(accesses[i].idx);
    }
    if (c.targets.list().empty()) return OwnHashes();
    {
        Memo<Value, u8> done;
        for (Value t : traces) c.ints(t, done);
    }
    for_each_insn(code, push_constant, &c.keys);
    std::span<const Word256> slots = c.slots.list(), keys = c.keys.list(), data = c.data.list();
    if (slots.size() > MAX_SLOTS) slots = slots.first(MAX_SLOTS);
    if (data.size() > MAX_PAIRS / 4) data = data.first(MAX_PAIRS / 4);
    const usize most = (MAX_PAIRS - data.size()) / (2 * slots.size());
    if (keys.size() > most) keys = keys.first(most);
    const auto t = c.targets.list();
    return OwnHashes(std::vector<Word256>(t.begin(), t.end()), keys, slots, data, c.maps.list(), c.arrays.list(), c.plain.list());
}

}  // namespace pan::storage::detail
