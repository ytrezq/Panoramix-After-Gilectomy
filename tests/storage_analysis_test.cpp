// The storage analysis (lot 9: storage::analyse) on hand-made traces: the
// layout it finds (variables, types, names), the forms the accesses become -
// and, every time, the rewritten traces run by the trace machine against the
// raw ones on storage worlds: the same ends, the same writes.
#include <doctest/doctest.h>

#include <lzma.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "sigdb.hpp"
#include "storage/check.hpp"
#include "storage/internal.hpp"
#include "storage/names.hpp"
#include "storage/storage.hpp"

using namespace pan;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture() {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

using Kind = StorageType::Kind;

// a world of random storage words (small ones in odd worlds) and calldata
class HashWorld final : public exec::SimpleHost {
public:
    HashWorld(u64 seed, u32 selector) : seed_(seed) {
        calldata = {u8(selector >> 24), u8(selector >> 16), u8(selector >> 8), u8(selector)};
        for (int i = 0; i < 6; ++i) {
            u8 w[32];
            const Word256 v = seed & 1 ? Word256::of((seed * 7 + u64(i) * 13) & 0xff) : mix(u64(i) + 100);
            v.to_be(w);
            calldata.insert(calldata.end(), w, w + 32);
        }
        call_env.caller = Word256{{0xaaaabbbbccccddddull + seed, 0x1111, 0x22, 0}};
        call_env.callvalue = Word256::of(seed);
    }
    Word256 initial(const Word256& slot) override {
        u8 buf[32];
        slot.to_be(buf);
        Word256 h = exec::keccak256(std::span<const u8>(buf, 32));
        h.limb[0] ^= seed_;
        return seed_ & 1 ? Word256::of(h.limb[0] & 0xffff) : h;
    }

private:
    Word256 mix(u64 k) const {
        Word256 w;
        for (u64 i = 0; i < 4; ++i) w.limb[i] = hash_mix(k * 31 + i + seed_ * 1000003);
        return w;
    }
    u64 seed_;
};

// the effects as the stage checks compare them (validate/effects.hpp): the
// events but the storage writes in their order, and the storage at the end
bool same_effects(exec::SimpleHost& a, exec::SimpleHost& b) {
    auto events = [](const exec::SimpleHost& h) {
        std::vector<exec::SimpleHost::Effect> e;
        for (const auto& x : h.effects)
            if (!std::holds_alternative<exec::SimpleHost::Sstore>(x)) e.push_back(x);
        return e;
    };
    if (events(a) != events(b)) return false;
    for (const auto* h : {&a, &b})
        for (const auto& [slot, value] : h->storage) {
            (void)value;
            if (a.sload(slot) != b.sload(slot)) return false;
        }
    return true;
}

FunctionInfo fn(u32 selector, std::string_view trace) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = selector;
    f.entry.selector = selector;
    f.trace = V(trace);
    return f;
}

struct Analysed {
    std::vector<FunctionInfo> before, after;
    std::shared_ptr<const StorageLayout> layout;
};

Analysed analyse(std::vector<FunctionInfo> fns) {
    Analysed a;
    a.before = fns;
    a.after = fns;
    ContractShared shared;
    std::vector<FunctionInfo> internals;
    a.layout = storage::analyse(a.after, internals, shared);
    return a;
}

// every function, raw and rewritten, the same in 8 worlds
void same_runs(const Analysed& a) {
    REQUIRE(a.before.size() == a.after.size());
    for (usize i = 0; i < a.before.size(); ++i) {
        exec::Program p0, p1;
        p0.functions = a.before;
        p1.functions = a.after;
        p1.layout = a.layout.get();
        exec::Machine m0(p0), m1(p1);
        for (u64 seed = 0; seed < 8; ++seed) {
            HashWorld w0(seed, a.before[i].selector), w1(seed, a.before[i].selector);
            const exec::Outcome o0 = m0.run(w0, a.before[i]);
            const exec::Outcome o1 = m1.run(w1, a.after[i]);
            INFO("function ", i, " seed ", seed, ": ", dump(a.after[i].trace), " / ", o0.note, " / ", o1.note);
            CHECK(o1.status != exec::Status::Bug);
            CHECK(o0.status == o1.status);
            CHECK(o0.data == o1.data);
            CHECK(same_effects(w0, w1));
        }
    }
}

bool has(Value v, Value part) {
    if (v == part) return true;
    for (Value c : v.children())
        if (has(c, part)) return true;
    return false;
}

// no access left raw: no STORAGE, STORE, LENGTH, LOC
bool no_pre_p(Value v) {
    switch (v.op()) {
        case Op::STORAGE:
        case Op::STORE:
        case Op::LENGTH:
        case Op::LOC:
        case Op::SBYTES:
            return false;
        default:
            break;
    }
    for (Value c : v.children())
        if (!no_pre_p(c)) return false;
    return true;
}

}  // namespace

TEST_CASE("storage: getter names (Ragel)") {
    using storage::detail::getter_name;
    using storage::detail::good_name;
    auto bytes = [](std::string_view s) { return std::span<const u8>(reinterpret_cast<const u8*>(s.data()), s.size()); };
    CHECK(good_name(bytes("balanceOf")));
    CHECK(good_name(bytes("owner")));
    CHECK(good_name(bytes("get")));
    CHECK(good_name(bytes("x_1")));
    CHECK(good_name(bytes("storage")));  // (not the word stor)
    CHECK(good_name(bytes("integer")));
    CHECK(!good_name(bytes("")));
    CHECK(!good_name(bytes("stor")));
    CHECK(!good_name(bytes("stor5")));
    CHECK(!good_name(bytes("storA66D")));
    CHECK(!good_name(bytes("storA66D_3")));
    CHECK(!good_name(bytes("stor0_160")));
    CHECK(!good_name(bytes("uint256")));
    CHECK(!good_name(bytes("int")));
    CHECK(!good_name(bytes("bytes32")));
    CHECK(!good_name(bytes("_owner")));
    CHECK(!good_name(bytes("unknown1234")));
    CHECK(!good_name(bytes("address")));
    CHECK(!good_name(bytes("max")));
    CHECK(!good_name(bytes("1abc")));
    CHECK(!good_name(bytes("a-b")));
    CHECK(!good_name(bytes("caf\xc3\xa9")));  // (ASCII names only)
    auto gn = getter_name(bytes("getBalance"));
    CHECK(gn.good);
    CHECK(gn.strip);
    gn = getter_name(bytes("getStor5"));
    CHECK(!gn.good);
    CHECK(gn.strip);
    gn = getter_name(bytes("getaway"));
    CHECK(gn.good);
    CHECK(!gn.strip);
    gn = getter_name(bytes("getMax"));
    CHECK(!gn.good);
    gn = getter_name(bytes("getX"));
    CHECK(gn.good);
    CHECK(gn.strip);
}

TEST_CASE("storage: the hash table - exec's keccak, sorted, every entry found in its order") {
    using storage::detail::hash_constant;
    // one table keyed by the order of the hash: keccak(n), keccak(k . n) (the key first), keccak(n . k)
    // (the slot first)
    const auto t = storage::detail::hash_table_entries();
    REQUIRE(t.size() == 4096 + 2 * 16 * 64);
    std::vector<u8> seen(t.size(), 0);
    u8 buf[64] = {};
    bool good = true;
    usize both = 0;
    for (usize i = 0; i < t.size(); ++i) {
        const auto& [hash, h, slot_first] = t[i];
        Word256 k;
        if (!h.key) {
            REQUIRE(h.n < 4096);
            REQUIRE(!slot_first);
            Word256::of(h.n).to_be(buf);
            k = exec::keccak256(std::span<const u8>(buf, 32));
            ++seen[h.n];
        } else {
            REQUIRE(h.n < 64);
            REQUIRE(*h.key < 16);
            Word256::of(slot_first ? h.n : *h.key).to_be(buf);
            Word256::of(slot_first ? *h.key : h.n).to_be(buf + 32);
            k = exec::keccak256(std::span<const u8>(buf, 64));
            ++seen[4096 + (slot_first ? 1024 : 0) + h.n * 16 + *h.key];
        }
        good &= k == hash && h.delta == 0;
        // (sorted; two of one hash only for keccak(a . b), a and b < 16: once in each order)
        if (i > 0 && t[i - 1].hash == hash) {
            good &= !t[i - 1].slot_first && slot_first && h.n < 16 && *h.key == t[i - 1].hit.n && h.n == *t[i - 1].hit.key;
            ++both;
        } else {
            good &= i == 0 || t[i - 1].hash < hash;
        }
    }
    CHECK(good);
    CHECK(both == 16 * 16);
    CHECK(std::all_of(seen.begin(), seen.end(), [](u8 s) { return s == 1; }));
    // a hash and up to 2^16 - 1 past it: its entry and the delta in its order; 2^16 past it, none
    for (const usize i : {usize(0), usize(1), usize(777), usize(4500), usize(5800), t.size() - 1}) {
        const auto& [hash, h, slot_first] = t[i];
        for (const u64 d : {u64(0), u64(1), u64(65535)}) {
            const auto hits = hash_constant(pan::add(hash, Word256::of(d)));
            REQUIRE(hits);
            const auto& hit = slot_first ? hits.slot_first : hits.key_first;
            REQUIRE(hit);
            CHECK(hit->n == h.n);
            CHECK(hit->key == h.key);
            CHECK(hit->delta == d);
            // keccak(n): the same in either order; a mapping's element: in its own only (or both, a
            // hash of both)
            if (!h.key) CHECK((hits.key_first && hits.slot_first && !hits.slot_first->key));
        }
        CHECK(!hash_constant(pan::add(hash, Word256::of(65536))));
    }
    CHECK(!hash_constant(Word256::of(5)));
    CHECK(!hash_constant(pan::sub(t[0].hash, Word256::of(1))));
    // keccak(w32(0)): the data of slot 0
    const auto z = hash_constant(
        Word256{{0x362f93160ef3e563u, 0x4ba6bc95484008f6u, 0xd60345a988386fc8u, 0x290decd9548b62a8u}});
    REQUIRE(z.key_first);
    CHECK(z.key_first->n == 0);
    CHECK(!z.key_first->key);
    CHECK(z.key_first->delta == 0);
    // keccak(3 . 2): the key 3 of the mapping at 2 and the key 2 of the mapping at 3
    u8 b2[64] = {};
    Word256::of(3).to_be(b2);
    Word256::of(2).to_be(b2 + 32);
    const auto both_orders = hash_constant(exec::keccak256(std::span<const u8>(b2, 64)));
    REQUIRE(both_orders.key_first);
    REQUIRE(both_orders.slot_first);
    CHECK(both_orders.key_first->n == 2);
    CHECK(both_orders.key_first->key == 3u);
    CHECK(both_orders.slot_first->n == 3);
    CHECK(both_orders.slot_first->key == 2u);
    // keccak(20 . 3): the key 3 of the mapping at 20, slot first (no key 20 < 16 of the key-first order)
    Word256::of(20).to_be(b2);
    Word256::of(3).to_be(b2 + 32);
    const auto one = hash_constant(exec::keccak256(std::span<const u8>(b2, 64)));
    CHECK(!one.key_first);
    REQUIRE(one.slot_first);
    CHECK(one.slot_first->n == 20);
    CHECK(one.slot_first->key == 3u);
}

TEST_CASE("storage: a token - values, mappings, mappings of mappings") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        fn(0x313ce567, "{(return (sized 32 (storage 8 0 2)))}"),
        fn(0x70a08231, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 3)))))}"),
        fn(0xdd62ed3e,
           "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (mask_shl 160 0 0 (calldataload 36))) (sized 32 (sha3 (sized "
           "32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 4)))))))}"),
        fn(0xa9059cbb,
           "{(if (lt (storage 256 0 (sha3 (sized 32 caller) (sized 32 3))) (calldataload 36)) {(revert None)} {"
           "(store 256 0 (sha3 (sized 32 caller) (sized 32 3)) (add (mul -1 (calldataload 36)) (storage 256 0 (sha3 (sized 32 "
           "caller) (sized 32 3)))))"
           "(store 256 0 (sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 3)) (add (calldataload 36) (storage 256 0 "
           "(sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 3)))))"
           "(return (sized 32 1))})}"),
        fn(0x095ea7b3,
           "{(store 256 0 (sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 (sha3 (sized 32 caller) (sized 32 4)))) "
           "(calldataload 36)) (return (sized 32 1))}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    REQUIRE(l.vars.size() == 3);
    CHECK(l.vars[0].slot == Word256::of(2));
    CHECK(l.types[l.vars[0].type].kind == Kind::Value);
    CHECK(l.types[l.vars[0].type].width == 8);
    CHECK(l.vars[1].slot == Word256::of(3));
    CHECK(l.types[l.vars[1].type].kind == Kind::Mapping);
    CHECK(l.types[l.types[l.vars[1].type].elem].kind == Kind::Value);
    CHECK(l.vars[2].slot == Word256::of(4));
    CHECK(l.types[l.vars[2].type].kind == Kind::Mapping);
    CHECK(l.types[l.types[l.vars[2].type].elem].kind == Kind::Mapping);
    // the forms
    CHECK(a.after[0].trace == V("{(return (sized 32 (st 8 (sv stor0) 8)))}"));
    CHECK(has(a.after[3].trace, V("(st 256 (si (sv stor1) caller) 256)")));
    CHECK(has(a.after[4].trace, V("(set (st 256 (si (si (sv stor2) caller) (mask_shl 160 0 0 (calldataload 4))) 256) (calldataload 36))")));
    same_runs(a);
}

TEST_CASE("storage: packed fields, split stores regrouped") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        // uint112 at 0, uint112 at 112, uint32 at 224 (UniswapV2's reserves)
        fn(0x0902f1ac,
           "{(return (data (sized 32 (storage 112 0 8)) (sized 32 (storage 112 112 8)) (sized 32 (storage 32 224 8))))}"),
        fn(0x11111111, "{(store 112 0 8 (calldataload 4)) (store 112 112 8 (calldataload 36)) (store 32 224 8 timestamp) (stop)}"),
        // an address at 0 and a flag at 160 of slot 1: a delete of the slot, split
        fn(0x22222222, "{(return (sized 32 (storage 160 0 1)))}"),
        fn(0x33333333, "{(return (sized 32 (storage 8 160 1)))}"),
        fn(0x44444444, "{(store 160 0 1 caller) (store 8 160 1 (iszero (calldataload 4))) (stop)}"),
        fn(0x55555555, "{(store 160 0 1 0) (store 96 160 1 0) (stop)}"),
        // two numbers in one variable (a split store of 0x0102 in a uint16): one store
        fn(0x66666666, "{(return (sized 32 (storage 16 0 2)))}"),
        fn(0x77777777, "{(store 16 0 2 (calldataload 4)) (stop)}"),
        fn(0x88888888, "{(store 8 0 2 2) (store 8 8 2 1) (stop)}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    // slot 1: the address, the flag, the bits the delete clears above them;
    // slot 2: the uint16; slot 8: the reserves
    REQUIRE(l.vars.size() == 7);
    CHECK(l.vars[0].slot == Word256::of(1));
    CHECK(l.vars[0].off == 0);
    CHECK(l.types[l.vars[0].type].width == 160);
    CHECK(l.vars[1].slot == Word256::of(1));
    CHECK(l.vars[1].off == 160);
    CHECK(l.types[l.vars[1].type].width == 8);
    CHECK(l.vars[2].off == 168);
    CHECK(l.vars[3].slot == Word256::of(2));
    CHECK(l.types[l.vars[3].type].width == 16);
    CHECK(l.vars[4].off == 0);
    CHECK(l.vars[5].off == 112);
    CHECK(l.vars[6].off == 224);
    CHECK(a.after[0].trace ==
          V("{(return (data (sized 32 (st 112 (sv stor4) 112)) (sized 32 (st 112 (sv stor5) 112)) (sized 32 (st 32 (sv stor6) 32))))}"));
    // the split number regrouped
    CHECK(a.after[8].trace == V("{(set (st 16 (sv stor3) 16) 258) (stop)}"));
    same_runs(a);
}

TEST_CASE("storage: dynamic arrays, packed arrays, fixed arrays, structs in mappings") {
    Fixture f;
    // keccak(5) (the data of the array at 5) as the simplifier leaves it: a sha3 of the slot
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 256 0 5)))}"),
        fn(0x02020202, "{(if (lt (calldataload 4) (storage 256 0 5)) {(return (sized 32 (storage 256 0 (add (calldataload 4) (sha3 (sized 32 5))))))} {(revert None)})}"),
        fn(0x03030303, "{(store 256 0 (add (calldataload 4) (sha3 (sized 32 5))) (calldataload 36)) (stop)}"),
        // a mapping of structs of 3 words: members 0 and 2
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 7)))))}"),
        fn(0x05050505, "{(return (sized 32 (storage 256 0 (add 2 (sha3 (sized 32 caller) (sized 32 7))))))}"),
        fn(0x06060606, "{(store 256 0 (add 2 (sha3 (sized 32 caller) (sized 32 7))) 9) (stop)}"),
        // a fixed array of 4 words at 10, its index checked
        fn(0x07070707, "{(if (lt (calldataload 4) 4) {(return (sized 32 (storage 256 0 (add 10 (calldataload 4)))))} {(revert None)})}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    bool array = false, mapping = false, fixed = false;
    for (const StorageVar& v : l.vars) {
        const StorageType& t = l.types[v.type];
        if (v.slot == Word256::of(5)) array = t.kind == Kind::Array;
        if (v.slot == Word256::of(7)) mapping = t.kind == Kind::Mapping && l.types[t.elem].kind == Kind::Struct;
        if (v.slot == Word256::of(10)) fixed = t.kind == Kind::Fixed && t.length == std::optional<u64>(4);
    }
    CHECK(array);
    CHECK(mapping);
    CHECK(fixed);
    CHECK(has(a.after[0].trace, V("(st 256 (sl (sv stor0)) 256)")));
    same_runs(a);
}

TEST_CASE("storage: a bytes whose data is copied as a range of slots - a bytes, not a struct") {
    Fixture f;
    // solidity's copy of a storage bytes to memory, its loop made a range
    // of the data's slots (sha3 of the slot): the short form's length and
    // the copy read as the loop did - bytes (uniswap's test contracts)
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(if (iszero (storage 1 0 3)) {(return (sized 32 (storage 7 1 3)))} "
           "{(setmem (range 0 64) (storage_range (sha3 (sized 32 3)) 2)) (return (mem (range 0 64)))})}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    bool bytes = false;
    for (const StorageVar& v : l.vars)
        if (v.slot == Word256::of(3)) bytes = l.types[v.type].kind == Kind::Bytes;
    CHECK(bytes);
    same_runs(a);
}

TEST_CASE("storage: the slot first in the hashes - a mapping hashed keccak(slot . key)") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        fn(0x70a08231, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 3) (sized 32 (mask_shl 160 0 0 (calldataload 4)))))))}"),
        fn(0xa9059cbb, "{(store 256 0 (sha3 (sized 32 3) (sized 32 caller)) (calldataload 36)) (stop)}"),
    };
    const Analysed a = analyse(fns);
    REQUIRE(a.layout->vars.size() == 1);
    CHECK(a.layout->types[a.layout->vars[0].type].kind == Kind::Mapping);
    CHECK(a.layout->types[a.layout->vars[0].type].slot_first);
    CHECK(has(a.after[1].trace, V("(st 256 (si (sv stor0) caller) 256)")));
    same_runs(a);
}

TEST_CASE("storage: an array of structs laid out from a slot - one variable, not one per field") {
    Fixture f;
    // Vyper's DynArray of structs of 8 slots: its length at 4, element i at
    // 5 + 8 i - fields 0, 3, 4 read at a checked index; the last element
    // (index n - 1) written as 8 n - 3 and 8 n + 1; a new element's
    // address kept in a variable, a member written through it
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 256 0 4)))}"),
        fn(0x02020202,
           "{(if (lt (calldataload 4) (storage 256 0 4)) {(return (data (sized 32 (storage 256 0 (add 5 (mul 8 "
           "(calldataload 4))))) (sized 32 (storage 256 0 (add 8 (mul 8 (calldataload 4))))) (sized 32 (storage 256 0 "
           "(add 9 (mul 8 (calldataload 4)))))))} {(revert None)})}"),
        fn(0x03030303,
           "{(store 256 0 (add -3 (mul 8 (storage 256 0 4))) (calldataload 4)) (store 256 0 (add 1 (mul 8 (storage 256 "
           "0 4))) (calldataload 36)) (stop)}"),
        fn(0x04040404,
           "{(setvar tmp1 (add 5 (mul 8 (storage 256 0 4)))) (store 256 0 (add 3 tmp1) caller) (store 256 0 4 (add 1 "
           "(storage 256 0 4))) (stop)}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    std::vector<std::string> vars;
    for (const StorageVar& v : l.vars) {
        const StorageType& t = l.types[v.type];
        std::string s = v.slot.to_value().is_small() ? std::to_string(v.slot.to_value().small_val()) : "big";
        s += t.kind == Kind::Fixed ? (l.types[t.elem].kind == Kind::Struct ? " fixed struct " : " fixed ") : " other ";
        s += std::to_string(t.stride);
        vars.push_back(s);
    }
    std::string all;
    for (const auto& v : vars) all += v + "; ";
    INFO(all);
    // the length, and the array at 5 of structs of 8 slots - nothing at the
    // fields' slots, nothing near 2^256
    CHECK(vars == std::vector<std::string>{"4 other 1", "5 fixed struct 8"});
    // its fields read and written as the array's
    CHECK(!has(a.after[1].trace, V("(storage 256 0 (add 8 (mul 8 (calldataload 4))))")));
    CHECK(no_pre_p(a.after[1].trace));
    CHECK(!has(a.after[2].trace, V("(add -3 (mul 8 (storage 256 0 4)))")));
    same_runs(a);
}

TEST_CASE("storage: a fixed array whose length the code checks - the arrays inside it its own") {
    Fixture f;
    // Vyper's uint256[3] at 15 and Rewards[3] at 18 (structs of 2 slots),
    // their indexes checked below 3, each also reached with an index plus one
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(if (lt (calldataload 4) 3) {(return (data (sized 32 (storage 256 0 (add 18 (mul 2 (calldataload 4))))) "
           "(sized 32 (storage 256 0 (add 19 (mul 2 (calldataload 4)))))))} {(revert None)})}"),
        fn(0x02020202, "{(store 256 0 (add 20 (mul 2 (mask_shl 1 0 0 (calldataload 4)))) (calldataload 36)) (stop)}"),
        fn(0x03030303,
           "{(if (lt (calldataload 4) 3) {(return (sized 32 (storage 256 0 (add 15 (calldataload 4)))))} {(revert "
           "None)})}"),
        fn(0x04040404, "{(store 256 0 (add 16 (mask_shl 1 0 0 (calldataload 4))) 7) (stop)}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    std::vector<std::string> vars;
    for (const StorageVar& v : l.vars) {
        const StorageType& t = l.types[v.type];
        std::string s = v.slot.to_value().is_small() ? std::to_string(v.slot.to_value().small_val()) : "big";
        s += t.kind == Kind::Fixed ? " fixed " : " other ";
        s += std::to_string(t.stride);
        vars.push_back(s);
    }
    std::string all;
    for (const auto& v : vars) all += v + "; ";
    INFO(all);
    CHECK(vars == std::vector<std::string>{"15 fixed 1", "18 fixed 2"});
    CHECK(no_pre_p(a.after[1].trace));
    CHECK(no_pre_p(a.after[3].trace));
    same_runs(a);
}

TEST_CASE("storage: what no path reads stays raw - and runs the same") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        // a slot read from the storage, a slot of the calldata, runtime offsets
        fn(0x01010101, "{(return (sized 32 (storage 256 0 (storage 256 0 9))))}"),
        fn(0x02020202, "{(store 8 (mask_shl 5 0 3 (calldataload 4)) 12 7) (stop)}"),
        fn(0x03030303, "{(return (sized 32 (storage 8 (mask_shl 5 0 3 (calldataload 4)) 12)))}"),
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (length (loc 13)))))}"),
        fn(0x05050505, "{(store 16 -8 14 0xffff) (stop)}"),
        // bits past the word, a field wider than it
        fn(0x06060606, "{(store 8 300 15 1) (return (sized 32 (storage 8 300 15)))}"),
        fn(0x07070707, "{(store 300 0 16 (calldataload 4)) (return (sized 32 (storage 256 0 16)))}"),
    };
    const Analysed a = analyse(fns);
    for (const FunctionInfo& fi : a.after) {
        INFO(dump(fi.trace));
        CHECK(no_pre_p(fi.trace));
    }
    same_runs(a);
}

TEST_CASE("storage: rewrite_raw - every access as its slot") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        fn(0x313ce567, "{(return (sized 32 (storage 8 0 2)))}"),
        fn(0xa9059cbb, "{(store 256 0 (sha3 (sized 32 caller) (sized 32 3)) (add 1 (storage 256 0 (sha3 (sized 32 caller) (sized 32 3))))) (stop)}"),
        fn(0x01010101, "{(return (sized 32 (storage 256 0 (length (loc 13)))))}"),
        fn(0x02020202, "{(store 8 (mask_shl 5 0 3 (calldataload 4)) 12 7) (stop)}"),
    };
    Analysed a;
    a.before = fns;
    a.after = fns;
    std::vector<FunctionInfo> internals;
    a.layout = storage::rewrite_raw(a.after, internals);
    CHECK(a.layout->vars.empty());
    CHECK(a.after[0].trace == V("{(return (sized 32 (st 8 (sr 2) 256)))}"));
    for (const FunctionInfo& fi : a.after) {
        INFO(dump(fi.trace));
        CHECK(no_pre_p(fi.trace));
    }
    same_runs(a);
}

TEST_CASE("storage: packed arrays indexed by a field, reads at runtime offsets, ASM lines") {
    Fixture f;
    using pan::Value;
    auto small = [](i64 n) { return Value::small(n); };
    auto storage = [&](i64 size, i64 off, Value slot) { return mk(Op::STORAGE, small(size), small(off), slot); };
    // a uint32[14] at 3 - 8 a slot - read as solidity does: the word at
    // 3 + i / 8, the 32 bits at (i % 8) * 32 (a runtime offset)
    auto element = [&](Value i) {
        const Value off = alg::mask(3, 0, 5, i);
        const Value word = storage(256, 0, alg::add(small(3), alg::mask(253, 3, -3, i)));
        return alg::mask(small(32), off, alg::mul(small(-1), off), word);
    };
    const Value cd4 = mk(Op::CALLDATALOAD, small(4));
    // its index a uint16 field of slot 9 (the algebra makes masks of it one mask)
    const Value field = storage(16, 224, small(9));
    std::vector<FunctionInfo> fns(4);
    for (u32 i = 0; i < fns.size(); ++i) {
        fns[i].kind = FunctionInfo::Kind::Selector;
        fns[i].selector = 0x01010101 * (i + 1);
    }
    // cooldowns(i): its index checked below 14
    fns[0].trace = mk_trace({mk(Op::IF, alg::cmp(Op::LT, cd4, small(14)),
                                mk_trace({mk(Op::RETURN, mk(Op::SIZED, small(32), element(cd4)))}),
                                mk_trace({mk(Op::REVERT, None)}))});
    fns[1].trace = mk_trace({mk(Op::RETURN, mk(Op::SIZED, small(32), element(field)))});
    fns[2].trace = mk_trace({mk(Op::STORE, small(16), small(224), small(9), cd4), mk(Op::STOP)});
    // an ASM line (--verbose) keeps its stack as it is
    const Value asm_line = mk(Op::ASM, small(1), small(0x54), small(0), mk_list({storage(256, 0, small(77))}));
    fns[3].trace = mk_trace({asm_line, mk(Op::RETURN, mk(Op::SIZED, small(32), storage(256, 0, small(5))))});
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    bool cooldowns = false;
    for (const StorageVar& v : l.vars) {
        const StorageType& t = l.types[v.type];
        if (v.slot == Word256::of(3))
            cooldowns = t.kind == Kind::Fixed && l.types[t.elem].kind == Kind::Value && l.types[t.elem].width == 32 &&
                        t.length == std::optional<u64>(14);
        CHECK(v.slot != Word256::of(77));  // (no variable of the ASM's stack)
    }
    CHECK(cooldowns);
    for (const FunctionInfo& fi : a.after) {
        INFO(dump(fi.trace));
        bool raw = false;
        for (Value l2 : fi.trace.args())
            if (!l2.is(Op::ASM) && !no_pre_p(l2)) raw = true;
        CHECK(!raw);
    }
    CHECK(a.after[3].trace[0] == asm_line);
    same_runs(a);
}

namespace {

// a signature database of a few functions, built in a directory of its own
struct MiniDb {
    std::filesystem::path dir;
    std::unique_ptr<sigdb::Database> db;
    explicit MiniDb(std::string_view dump_text) {
        static const unsigned tag = std::random_device{}();
        dir = std::filesystem::temp_directory_path() / ("storage_test." + std::to_string(tag));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::string xz(dump_text.size() + dump_text.size() / 2 + 4096, '\0');
        std::size_t pos = 0;
        REQUIRE(lzma_easy_buffer_encode(6, LZMA_CHECK_CRC64, nullptr, reinterpret_cast<const std::uint8_t*>(dump_text.data()),
                                        dump_text.size(), reinterpret_cast<std::uint8_t*>(xz.data()), &pos, xz.size()) == LZMA_OK);
        xz.resize(pos);
        {
            std::ofstream f(dir / "abi_dump.xz", std::ios::binary | std::ios::trunc);
            f.write(xz.data(), std::streamsize(xz.size()));
            REQUIRE(f.good());
        }
        sigdb::build(dir / "abi_dump.xz", dir / "sigdb2.bin");
        db = sigdb::Database::open(dir / "sigdb2.bin");
    }
    ~MiniDb() {
        db.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

}  // namespace

TEST_CASE("storage: review 2026-11-02 F5 - a slot read by several getters is named by the smallest selector") {
    Fixture f;
    // owner() 0x8da5cb5b and admin() 0xf851a440 both return slot 0: python
    // names it by the first of the names sorted as text (admin); here by
    // the first selector (rule 1: no ordering by text) - owner
    MiniDb mini("{\"selector\": \"0x8da5cb5b\", \"abi\": {\"name\": \"owner\", \"type\": \"function\", \"inputs\": []}}\n"
                "{\"selector\": \"0xf851a440\", \"abi\": {\"name\": \"admin\", \"type\": \"function\", \"inputs\": []}}\n");
    REQUIRE(mini.db);
    REQUIRE(mini.db->function(0x8da5cb5b));
    REQUIRE(mini.db->function(0xf851a440));
    for (const bool admin_first : {false, true}) {
        std::vector<FunctionInfo> fns;
        for (const u32 sel : admin_first ? std::vector<u32>{0xf851a440, 0x8da5cb5b} : std::vector<u32>{0x8da5cb5b, 0xf851a440}) {
            FunctionInfo g = fn(sel, "{(return (sized 32 (storage 256 0 0)))}");
            g.getter = g.read_only = true;
            fns.push_back(g);
        }
        std::vector<FunctionInfo> after = fns, internals;
        ContractShared shared;
        shared.db = mini.db.get();
        const auto layout = storage::analyse(after, internals, shared);
        REQUIRE(layout->vars.size() == 1);
        CHECK(layout->vars[0].slot == Word256::of(0));
        CHECK(layout->vars[0].getter == 0x8da5cb5bu);  // (whatever the dispatcher's order)
        CHECK(!layout->vars[0].strip_get);
    }
}

// A function that returns an array of the slot alone names it, not one that returns
// several things made of it, whatever their selectors (c00434: getPoolTokens,
// getPoolTokenInfo - r12, whose four arrays the text shows now).
TEST_CASE("storage: a slot named by the getter that returns it alone") {
    Fixture f;
    MiniDb mini("{\"selector\": \"0x10000001\", \"abi\": {\"name\": \"getPoolTokenInfo\", \"type\": \"function\", \"inputs\": []}}\n"
                "{\"selector\": \"0x20000002\", \"abi\": {\"name\": \"getPoolTokens\", \"type\": \"function\", \"inputs\": []}}\n");
    REQUIRE(mini.db);
    const std::string slot = "(sha3 (sized 32 (calldataload 4)) (sized 32 3))", len = "(storage 256 0 " + slot + ")",
                      tokens = "(arr " + len + " (storage_range (sha3 (sized 32 " + slot + ")) " + len + "))",
                      rates = "(arr " + len + " (mem (range 8192 (mul 32 " + len + "))))";
    std::vector<FunctionInfo> fns;
    for (const auto& [sel, data] : {std::pair<u32, std::string>{0x10000001, tokens + " " + rates}, {0x20000002, tokens}}) {
        FunctionInfo g = fn(sel, ("{(return (data " + data + "))}").c_str());
        g.getter = g.read_only = true;
        fns.push_back(g);
    }
    // (an element of it, its index checked: what says that the slot is an array's)
    fns.push_back(fn(0x30000003, ("{(if (ge (calldataload 36) " + len + ") {(revert None)} {}) (return (sized 32 (storage 160 0 (add (calldataload 36) (sha3 (sized 32 " +
                                  slot + "))))))}").c_str()));
    std::vector<FunctionInfo> after = fns, internals;
    ContractShared shared;
    shared.db = mini.db.get();
    const auto layout = storage::analyse(after, internals, shared);
    REQUIRE(layout->vars.size() == 1);
    CHECK(layout->vars[0].getter == 0x20000002u);
}

// The top bit of a word that is read whole too, a flag kept above a number: no field
// of a struct (c01060's counters in a mapping, whose other keys lost their names).
TEST_CASE("storage: the top bit of a number is no field") {
    Fixture f;
    const std::string key = "(sha3 (sized 32 (calldataload 4)) (sized 32 3))";
    const auto kind_of_element = [&](const std::string& bit) {
        std::vector<FunctionInfo> fns{
            fn(0x11111111, ("{(return (sized 32 (storage 256 0 " + key + ")))}").c_str()),
            fn(0x22222222, ("{(return (sized 32 (storage 1 " + bit + " " + key + ")))}").c_str()),
            fn(0x33333333, ("{(store 256 0 " + key + " (calldataload 36)) (stop)}").c_str()),
        };
        const Analysed a = analyse(fns);
        const StorageLayout& l = *a.layout;
        REQUIRE(l.vars.size() == 1);
        same_runs(a);
        return l.types[l.types[l.vars[0].type].elem].kind;
    };
    CHECK(kind_of_element("255") == StorageType::Kind::Value);
    CHECK(kind_of_element("160") == StorageType::Kind::Struct);
}

TEST_CASE("storage: a form is proven to read as its access, or refused - never sampled") {
    Fixture f;
    using storage::detail::Access;
    using storage::detail::Checker;
    // uint256[] at slot 0, mapping(uint256 => mapping(address => uint256)) at 5, mapping(address => uint256) at 3
    StorageLayout L;
    L.types.push_back(StorageType{});  // 0: uint256
    StorageType arr, map, map2;
    arr.kind = Kind::Array;
    arr.elem = 0;
    map.kind = Kind::Mapping;
    map.elem = 0;
    L.types.push_back(arr);  // 1
    L.types.push_back(map);  // 2
    map2.kind = Kind::Mapping;
    map2.elem = 2;
    L.types.push_back(map2);  // 3
    const std::vector<std::pair<u64, u32>> vars{{0, 1}, {5, 3}, {3, 2}};
    for (const auto& [slot, type] : vars) {
        StorageVar v;
        v.slot = Word256::of(slot);
        v.type = type;
        L.vars.push_back(v);
    }
    const Value w = Value::small(256), zero = Value::small(0);
    Checker c;
    // as solc writes the slots: keccak(0) + 3, keccak(0) + i (the hash a number,
    // the terms in another order), keccak(caller . keccak(0 . 5)) with the inner
    // hash a number, a hash of a DATA
    CHECK(c.check(L, V("(st 256 (si (sv stor0) 3) 256)"), Access{w, zero, V("0x290decd9548b62a8d60345a988386fc84ba6bc95484008f6362f93160ef3e566")}));
    CHECK(c.check(L, V("(st 256 (si (sv stor0) (calldataload 4)) 256)"),
                  Access{w, zero, V("(add 0x290decd9548b62a8d60345a988386fc84ba6bc95484008f6362f93160ef3e563 (calldataload 4))")}));
    CHECK(c.check(L, V("(st 64 (sf (si (si (sv stor1) 0) caller) 64) 192)"),
                  Access{Value::small(64), Value::small(64),
                         V("(sha3 (sized 32 caller) (sized 32 0x5b8ccbb9d4d8fb16ea74ce3c29a41f1b461fbdaff4714a0d9a8eb05499746bc))")}));
    CHECK(c.check(L, V("(st 256 (si (sv stor2) caller) 256)"), Access{w, zero, V("(sha3 (data (sized 32 caller) (sized 32 3)))")}));
    CHECK(c.proven() == 4);
    // another element, another bit; a slot that is the access's but where no
    // random world would look (max(x, 1) is x but at 0), a hash of other bytes
    CHECK_FALSE(c.check(L, V("(st 256 (si (sv stor0) 3) 256)"), Access{w, zero, V("0x290decd9548b62a8d60345a988386fc84ba6bc95484008f6362f93160ef3e567")}));
    CHECK_FALSE(c.check(L, V("(st 64 (sf (si (si (sv stor1) 0) caller) 64) 192)"),
                        Access{Value::small(64), Value::small(0),
                               V("(sha3 (sized 32 caller) (sized 32 0x5b8ccbb9d4d8fb16ea74ce3c29a41f1b461fbdaff4714a0d9a8eb05499746bc))")}));
    CHECK_FALSE(c.check(L, V("(st 256 (sr (calldataload 4)) 256)"), Access{w, zero, V("(max (calldataload 4) 1)")}));
    CHECK_FALSE(c.check(L, V("(st 256 (si (sv stor2) caller) 256)"), Access{w, zero, V("(sha3 (data (sized 20 caller) (sized 32 3)))")}));
    CHECK(c.refused() == 4);
}

TEST_CASE("storage: the hashes solc computes at compile time - the forms proven, run the same") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        // uint256[] at 0: its length, element i (checked), element 3
        fn(0x01010101, "{(return (sized 32 (storage 256 0 0)))}"),
        fn(0x02020202,
           "{(if (lt (calldataload 4) (storage 256 0 0)) {(return (sized 32 (storage 256 0 (add "
           "0x290decd9548b62a8d60345a988386fc84ba6bc95484008f6362f93160ef3e563 (calldataload 4)))))} {(revert None)})}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 0x290decd9548b62a8d60345a988386fc84ba6bc95484008f6362f93160ef3e566)))}"),
        // a mapping of mappings at 5, its key 0 a number: keccak(0 . 5)
        fn(0x04040404,
           "{(return (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 (sha3 (sized 32 (calldataload 4)) (sized 32 5)))))))}"),
        fn(0x05050505,
           "{(return (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 "
           "0x5b8ccbb9d4d8fb16ea74ce3c29a41f1b461fbdaff4714a0d9a8eb05499746bc)))))}"),
    };
    const Analysed a = analyse(fns);
    for (const FunctionInfo& fi : a.after) {
        INFO(dump(fi.trace));
        CHECK(no_pre_p(fi.trace));
    }
    CHECK(has(a.after[1].trace, V("(st 256 (si (sv stor0) (calldataload 4)) 256)")));
    CHECK(has(a.after[2].trace, V("(st 256 (si (sv stor0) 3) 256)")));
    CHECK(has(a.after[4].trace, V("(st 256 (si (si (sv stor1) 0) caller) 256)")));
    same_runs(a);
}

namespace {

// solc's legacy getter of a string at slot 0 (WETH's name()): its copy to the
// memory (short or long by the length), the ABI encoding with the last word's
// bytes past the length cleared
constexpr std::string_view LEGACY_GETTER =
    "(if (mul 2 (storage 256 0 (length (loc 0)))) {(if (lt 31 (storage 256 0 (length (loc 0)))) {(setmem (range 128 32) "
    "(sized 32 (storage 256 0 (sha3 (sized 32 0))))) (setmem (range 160 (mask_shl 251 5 0 (add -129 (max 160 (add 128 "
    "(storage 256 0 (length (loc 0)))))))) (storage_range (add 1 (sha3 (sized 32 0))) (mask_shl 251 5 -5 (add -129 (max "
    "160 (add 128 (storage 256 0 (length (loc 0)))))))))} {(setmem (range 128 32) (sized 32 (mul 256 (storage 248 8 "
    "0))))})} {}) (setmem (range (add 192 (mask_shl 251 5 0 (add 31 (storage 256 0 (length (loc 0)))))) (mask_shl 251 5 0 "
    "(add 31 (storage 256 0 (length (loc 0)))))) (mem (range 128 (mask_shl 251 5 0 (add 31 (storage 256 0 (length (loc "
    "0)))))))) (if (iszero (storage 5 0 (length (loc 0)))) {(return (data (sized 32 32) (sized 32 (storage 256 0 (length "
    "(loc 0)))) (mem (range (add 192 (mask_shl 251 5 0 (add 31 (storage 256 0 (length (loc 0)))))) (storage 256 0 (length "
    "(loc 0)))))))} {(setmem (range (add 192 (mask_shl 251 5 0 (add 31 (storage 256 0 (length (loc 0))))) (mul 32 (storage "
    "251 5 (length (loc 0))))) 32) (sized 32 (and (not (add -1 (exp 256 (add 32 (mul -1 (storage 5 0 (length (loc "
    "0)))))))) (mem (range (add 192 (mask_shl 251 5 0 (add 31 (storage 256 0 (length (loc 0))))) (mul 32 (storage 251 5 "
    "(length (loc 0))))) 32))))) (return (data (arr (storage 256 0 (length (loc 0))) (mem (range (add 192 (mask_shl 251 5 0 "
    "(add 31 (storage 256 0 (length (loc 0)))))) (add 32 (mul 32 (storage 251 5 (length (loc 0))))))))))})";

// slot 0 holding a string of len bytes in the long form (its words from keccak(0) on)
class LongString final : public exec::SimpleHost {
public:
    explicit LongString(u64 len) {
        calldata = {0x06, 0xfd, 0xde, 0x03};
        storage[Word256{}] = Word256::of(2 * len + 1);
        u8 zero[32] = {};
        const Word256 base = exec::keccak256(std::span<const u8>(zero, 32));
        for (u64 i = 0; 32 * i < len + 32; ++i) storage[add(base, Word256::of(i))] = Word256{{hash_mix(i), 7, 7, 7}};
    }
};

bool has_op(Value v, Op op) {
    if (v.is(op)) return true;
    for (Value c : v.children())
        if (has_op(c, op)) return true;
    return false;
}

}  // namespace

TEST_CASE("storage: a bytes getter is checked on a complete set of boundary worlds - a turn at a length no sample drew") {
    Fixture f;
    // the getter with a wrong turn first - '' for some lengths: of residue 13
    // (mod 32) past 64 bytes (77, 109, ...), or past 300,000 bytes. The old
    // worlds (some lengths, those around the trace's numbers) drew none of
    // them and took `return stor0[all]` for the whole function: the boundary
    // worlds (every L to 159, every residue at M = 3, 4, 2^13 and 16,320
    // words) see them, and keep the turn
    const std::string turns[] = {
        "(if (and (eq (storage 5 0 (length (loc 0))) 13) (lt 64 (storage 256 0 (length (loc 0))))) "
        "{(return (data (sized 32 32) (sized 32 0)))} {})",
        "(if (lt 300000 (storage 256 0 (length (loc 0)))) {(return (data (sized 32 32) (sized 32 0)))} {})",
    };
    for (const u64 len : {u64(109), u64(32 * 16320 + 13)}) {
        const std::string& turn = turns[len > 300000];
        FunctionInfo g = fn(0x06fdde03, "{" + turn + " " + std::string(LEGACY_GETTER) + "}");
        g.read_only = true;
        const Analysed a = analyse({g});
        INFO(dump(a.after[0].trace));
        // still `return stor0[all]` after the turn (the getter keeps its name)
        CHECK(has_op(a.after[0].trace, Op::SALL));
        CHECK(a.layout->vars.size() == 1);
        // and '' at that length, as the raw getter
        exec::Program p0, p1;
        p0.functions = a.before;
        p1.functions = a.after;
        p1.layout = a.layout.get();
        exec::Machine m0(p0), m1(p1);
        LongString w0(len), w1(len);
        const exec::Outcome o0 = m0.run(w0, a.before[0]);
        const exec::Outcome o1 = m1.run(w1, a.after[0]);
        CHECK(o0.status == exec::Status::Return);
        CHECK(o0.data.size() == 64);
        CHECK(o1.status == o0.status);
        CHECK(o1.data == o0.data);
        same_runs(a);
    }
}
