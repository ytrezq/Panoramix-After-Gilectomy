// Round 5, package 06: the order of a mapping's hash, read per access (not
// per contract). keccak(key . slot) or keccak(slot . key): each hash in its
// own order - the one its words show (a slot against what is no slot), else
// its family's, else the most of the contract's hashes' (round 6: never a
// language - the metadata's was the tie-break) - and each mapping's type in
// its accesses' order (storage::locate, the check and the text hash in it).
// Review t02, c00811: `_offsets[h][token][true]`, keccak(1 . p) with p a
// hash held in a variable, was read slot first - the mapping at 1 - because
// some other hashes of the contract hash their slot first (a set's root,
// keccak(slot . seed), as c00670 and c00731 have): the whole contract
// `def storage (vyper):`, phantom mappings at 0 and 1.
#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "output/print.hpp"
#include "storage/check.hpp"
#include "storage/internal.hpp"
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
class World final : public exec::SimpleHost {
public:
    World(u64 seed, u32 selector) : seed_(seed) {
        calldata = {u8(selector >> 24), u8(selector >> 16), u8(selector >> 8), u8(selector)};
        for (u64 i = 0; i < 4; ++i) {
            u8 w[32];
            Word256::of(seed & 1 ? (seed * 7 + i * 13) & 0xff : 0x1234567 * (i + 1) + seed).to_be(w);
            calldata.insert(calldata.end(), w, w + 32);
        }
        call_env.caller = Word256{{0xaaaabbbbccccddddull + seed, 0x1111, 0x22, 0}};
    }
    Word256 initial(const Word256& slot) override {
        u8 buf[32];
        slot.to_be(buf);
        Word256 h = exec::keccak256(std::span<const u8>(buf, 32));
        h.limb[0] ^= seed_;
        return seed_ & 1 ? Word256::of(h.limb[0] & 0xffff) : h;
    }

private:
    u64 seed_;
};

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

// every function, raw and rewritten, the same ends and writes in 8 worlds
void same_runs(const Analysed& a) {
    for (usize i = 0; i < a.before.size(); ++i) {
        exec::Program p0, p1;
        p0.functions = a.before;
        p1.functions = a.after;
        p1.layout = a.layout.get();
        exec::Machine m0(p0), m1(p1);
        for (u64 seed = 0; seed < 8; ++seed) {
            World w0(seed, a.before[i].selector), w1(seed, a.before[i].selector);
            const exec::Outcome o0 = m0.run(w0, a.before[i]);
            const exec::Outcome o1 = m1.run(w1, a.after[i]);
            INFO("function ", i, " seed ", seed, ": ", dump(a.after[i].trace), " / ", o1.note);
            CHECK(o1.status != exec::Status::Bug);
            CHECK(o0.status == o1.status);
            CHECK(o0.data == o1.data);
            CHECK(w0.effects == w1.effects);
        }
    }
}

bool has(Value v, Value part) {
    if (v == part) return true;
    for (Value c : v.children())
        if (has(c, part)) return true;
    return false;
}

// the variables: "slot kind" each, a mapping's order after it (K / S)
std::string vars_of(const StorageLayout& l) {
    std::string s;
    for (const StorageVar& v : l.vars) {
        const auto slot = v.slot.as_u64();
        s += slot ? std::to_string(*slot) : std::string("big");
        u32 t = v.type;
        for (int depth = 0; depth < 8 && t < l.types.size(); ++depth) {
            const StorageType& T = l.types[t];
            if (T.kind != Kind::Mapping) break;
            s += T.slot_first ? " S" : " K";
            t = T.elem;
        }
        s += "; ";
    }
    return s;
}

// keccak(w32(a) ++ w32(b)), as a constant
Value hash2(u64 a, u64 b) {
    u8 buf[64] = {};
    Word256::of(a).to_be(buf);
    Word256::of(b).to_be(buf + 32);
    return exec::keccak256(std::span<const u8>(buf, 64)).to_value();
}

std::string storage_text(const StorageLayout& l) {
    output::detail::Out o(false);
    output::detail::storage_block(o, output::detail::contract_names(&l, nullptr, nullptr));
    return o.s;
}

// c00811's shape: _offsets[h][token][1] - keccak(1 . p), p a hash held in a
// variable (keccak(token . keccak(h . 4))) - and a set's root, keccak(5 .
// seed) with a 4-byte seed (slot first: no other reading), and balanceOf at
// 3 (key first): more accesses hash a constant first than last
// (made on the test's context: the values are hash-consed per context)
std::vector<FunctionInfo> c00811_shape() {
    return {
        fn(0x01010101,
           "{(setvar tmp1 (sha3 (sized 32 caller) (sized 32 4))) (setvar tmp2 (sha3 (sized 32 (calldataload 4)) (sized 32 "
           "tmp1))) (return (data (sized 32 (storage 216 0 (sha3 (sized 32 1) (sized 32 tmp2)))) (sized 32 (storage 40 216 "
           "(sha3 (sized 32 1) (sized 32 tmp2)))) (sized 32 (storage 216 0 (sha3 (sized 32 0) (sized 32 tmp2))))))}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 5) (sized 4 0x978aab92)))))}"),
        fn(0x03030303, "{(store 256 0 (sha3 (sized 32 5) (sized 4 0x978aab92)) (calldataload 4)) (stop)}"),
        fn(0x70a08231,
           "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 3)))))}"),
    };
}

}  // namespace

TEST_CASE("r5 storage order: c00811 - a constant key over a hash in a variable is no mapping at the constant") {
    Fixture f;
    const Analysed a = analyse(c00811_shape());
    const StorageLayout& l = *a.layout;
    // balanceOf at 3 key first, _offsets at 4 (key first all three levels: the innermost,
    // keccak(1 . p), p the hash the variable holds - the code's `_offsets[h][token][true]`), the
    // set's root, a slot of its own (round 12: hashed of constants alone, it was the element
    // `[concat(Bytes(4, 0x978aab92))]` of a mapping at 5 slot first) - nothing at 0 or 1 (the old
    // vote declared them, the contract Vyper)
    CHECK(vars_of(l) == "3 K; 4 K K K; big; ");
    // the hash over the variable is read through it: stor4[caller][cd[4]][1]
    CHECK(has(a.after[0].trace, V("(st 216 (sf (si (si (si (sv stor1) caller) (calldataload 4)) 1) 0) 256)")));
    CHECK(has(a.after[0].trace, V("(st 40 (sf (si (si (si (sv stor1) caller) (calldataload 4)) 1) 216) 40)")));
    CHECK(has(a.after[1].trace, V("(st 256 (sv stor2) 256)")));
    CHECK(has(a.after[3].trace, V("(st 256 (si (sv stor0) (mask_shl 160 0 0 (calldataload 4))) 256)")));
    // a mapping key first: the header no language's
    CHECK(storage_text(l).starts_with("def storage:\n"
                                      "  stor3 is mapping of uint256 at storage 3\n"
                                      "  stor4 is mapping of mapping of mapping of struct of 1 slot at storage 4\n"
                                      "  stor5_root is uint256 at storage 0x"));
    CHECK(storage_text(l).ends_with("  # sha3(5, Bytes(4, 0x978aab92))\n\n"));
    same_runs(a);
}

TEST_CASE("r5 storage order: the decisions - a slot against no slot, ties by the family, then the most hashes") {
    Fixture f;
    std::vector<Value> traces;
    for (const FunctionInfo& x : c00811_shape()) traces.push_back(x.trace);
    storage::detail::Orders o;
    storage::detail::decide_orders(traces, o);
    CHECK(!o.slot_first(V("(sha3 (sized 32 1) (sized 32 tmp2))")));
    CHECK(!o.slot_first(V("(sha3 (sized 32 0) (sized 32 tmp2))")));
    CHECK(o.slot_first(V("(sha3 (sized 32 5) (sized 4 0x978aab92))")));
    CHECK(!o.slot_first(V("(sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 3))")));
    // (one hash read key first, one slot first by their words: no more of either - key first)
    CHECK(!o.fallback);
    // more of the contract's hashes read slot first by their words: the ties slot first, the
    // others as their words say - the evidence of the code, no language's
    traces.push_back(V("{(return (sized 32 (storage 256 0 (sha3 (sized 32 7) (sized 32 caller)))))}"));
    traces.push_back(V("{(return (sized 32 (storage 256 0 (sha3 (sized 32 8) (sized 32 origin)))))}"));
    storage::detail::Orders v;
    storage::detail::decide_orders(traces, v);
    CHECK(v.fallback);
    CHECK(v.slot_first(V("(sha3 (sized 32 1) (sized 32 tmp2))")));
    CHECK(v.slot_first(V("(sha3 (sized 32 5) (sized 4 0x978aab92))")));
    CHECK(!v.slot_first(V("(sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 3))")));
}

TEST_CASE("r5 storage order: a loop's counter is no slot, whatever its numbers (aave311_EModeLogic)") {
    Fixture f;
    // a library's mapping whose slot is a param, read at keys 0, 1, 2 by a
    // counter (0, then itself plus 1): keccak(i . p) - the counter no slot,
    // the param no evidence: the contract's order (key first), as before -
    // not slot first at the counter (raw)
    const Value h = V("(sha3 (sized 32 loop1) (sized 32 (calldataload 4)))");
    std::vector<FunctionInfo> fns{
        fn(0x07070707,
           "{(setvar tmp1 0) (while (lt loop1 3) {(setvar tmp1 (add tmp1 (storage 160 0 " + dump(h) +
               "))) (continue loopid1 {(setvar loop1 (add loop1 1))})} loopid1 {(setvar loop1 0)}) (return (sized 32 "
               "tmp1))}"),
    };
    std::vector<Value> traces{fns[0].trace};
    storage::detail::Orders o;
    storage::detail::decide_orders(traces, o);
    CHECK(!o.slot_first(h));
    const Analysed a = analyse(fns);
    CHECK(!has(a.after[0].trace, V("(sr " + dump(h) + ")")));
    same_runs(a);
}

TEST_CASE("r5 storage order: a variable's values are its function's (c00614); x - 1 is no slot (c00809)") {
    Fixture f;
    // keccak(1 . tmp1) where tmp1 holds a hash (a tie: key first, raw); another
    // function's tmp1 holds a word of the storage - not this one's value: the
    // owner at slot 1 stays an address, no mapping hashed slot first there
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(setvar tmp1 (sha3 (sized 32 (calldataload 4)) (sized 32 (sha3 (sized 32 caller) (sized 32 8))))) (return (data "
           "(sized 32 (storage 256 0 (sha3 (sized 32 1) (sized 32 tmp1)))) (sized 32 (storage 128 0 (add 1 (sha3 (sized 32 1) "
           "(sized 32 tmp1)))))))}"),
        fn(0x02020202, "{(setvar tmp1 (storage 256 0 9)) (return (sized 32 (add tmp1 (storage 160 0 1))))}"),
        fn(0x03030303, "{(store 160 0 1 caller) (stop)}"),
        // keccak((x - 1) . caller): x - 1 no slot (no array at 2^256 - 1), caller none - the contract's order
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (add -1 (storage 256 0 7))) (sized 32 caller)))))}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    for (const StorageVar& v : l.vars) {
        CAPTURE(vars_of(l));
        CHECK(v.slot.as_u64());                                 // (none at 2^256 - 1)
        if (v.slot == Word256::of(1)) CHECK(l.types[v.type].kind == Kind::Value);
    }
    // (keccak(1 . tmp1): a tie, key first - the variable holds a hash, read through it:
    // the mapping at 8, three levels, key first, as the code made it)
    CHECK(has(a.after[0].trace, V("(st 256 (sf (si (si (si (sv stor2) caller) (calldataload 4)) 1) 0) 256)")));
    CHECK(vars_of(l) == "1; 7; 8 K K K; 9; ");
    std::vector<Value> traces;
    for (const FunctionInfo& x : fns) traces.push_back(x.trace);
    storage::detail::Orders o;
    storage::detail::decide_orders(traces, o);
    CHECK(!o.slot_first(V("(sha3 (sized 32 1) (sized 32 tmp1))")));
    CHECK(!o.slot_first(V("(sha3 (sized 32 (add -1 (storage 256 0 7))) (sized 32 caller))")));
    same_runs(a);
}

TEST_CASE("r5 storage order: a set's root - its values at offsets typed, its positions read key first") {
    Fixture f;
    // a set as c00670, c00731 and c00703 keep them: its root R = keccak(5 .
    // seed) (slot first: the seed is 4 bytes), its values at R + 1, R + 2 and
    // R + i, its positions keccak(v . R) (key first - read so now, the
    // values' typing kept: the reads at offsets are counted together against
    // the mapping's, one fixed array). Round 12: the root is a slot of its
    // own, the fixed array there, the positions its member 0 - they were raw
    const std::string R = "(sha3 (sized 32 5) (sized 4 0x978aab92))";
    u8 root5[36] = {};
    root5[31] = 5;
    root5[32] = 0x97, root5[33] = 0x8a, root5[34] = 0xab, root5[35] = 0x92;
    auto at = [&](std::string_view off) { return "(add " + std::string(off) + " " + R + ")"; };
    auto pos = [&](std::string_view key) { return "(sha3 (sized 32 " + std::string(key) + ") (sized 32 " + R + "))"; };
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 160 96 " + at("1") + ")))}"),
        fn(0x02020202, "{(return (sized 32 (storage 160 96 " + at("2") + ")))}"),
        fn(0x03030303, "{(return (sized 32 (storage 160 96 " + at("(calldataload 4)") + ")))}"),
        fn(0x04040404, "{(return (sized 32 (storage 160 96 " + at("(calldataload 36)") + ")))}"),
        fn(0x05050505, "{(return (sized 32 (storage 256 0 " + pos("caller") + ")))}"),
        fn(0x06060606, "{(store 256 0 " + pos("(mask_shl 160 0 0 (calldataload 4))") + " 1) (stop)}"),
        fn(0x07070707, "{(store 256 0 " + pos("origin") + " 0) (stop)}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    // the positions key first (no mapping at the value v), the root slot first
    std::vector<Value> traces;
    for (const FunctionInfo& x : fns) traces.push_back(x.trace);
    storage::detail::Orders o;
    storage::detail::decide_orders(traces, o);
    CHECK(o.slot_first(V(R)));
    CHECK(!o.slot_first(V(pos("caller"))));
    // one variable, at the root: a fixed array (the values), the mapping hashed with it beside
    REQUIRE(l.vars.size() == 1);
    CHECK(l.vars[0].slot == exec::keccak256(std::span<const u8>(root5, 36)));
    REQUIRE(l.vars[0].root_of);
    CHECK(l.vars[0].root_of->slot == Word256::of(5));
    CHECK(l.vars[0].root_of->seed == std::vector<u8>{0x97, 0x8a, 0xab, 0x92});
    CHECK(l.vars[0].root_of->slot_first);
    const StorageType& m = l.types[l.vars[0].type];
    CHECK(m.kind == Kind::Fixed);
    REQUIRE(m.members.size() == 1);
    CHECK(m.members[0].slot == 0);
    CHECK(l.types[m.members[0].type].kind == Kind::Mapping);
    CHECK(!l.types[m.members[0].type].slot_first);
    // the values typed, the positions too
    for (usize i = 0; i < 4; ++i) {
        INFO(dump(a.after[i].trace));
        CHECK(!has(a.after[i].trace, V("(sr " + at(i == 0 ? "1" : i == 1 ? "2" : i == 2 ? "(calldataload 4)" : "(calldataload 36)") + ")")));
    }
    CHECK(has(a.after[4].trace, V("(st 256 (si (sf (sv stor0) 0) caller) 256)")));
    same_runs(a);
}

TEST_CASE("r5 storage order: ties decided by the family - before the most hashes, constants of both orders") {
    Fixture f;
    // a mapping at 9 hashed slot first (its key a param: the slot is the
    // constant), its elements 1 and 2 ties (keccak(9 . 1) a hash, keccak(9 . 2)
    // the number - both tables have it); a mapping at 6 hashed key first, its
    // elements 2 and 1 ties (keccak(1 . 6) the number)
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 9) (sized 32 (calldataload 4))))))}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 9) (sized 32 1)))))}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 6)))))}"),
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 2) (sized 32 6)))))}"),
        fn(0x05050505, "{(return (sized 32 (storage 256 0 " + dump(hash2(1, 6)) + ")))}"),
        fn(0x06060606, "{(store 256 0 " + dump(hash2(9, 2)) + " (calldataload 4)) (stop)}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    CHECK(vars_of(l) == "6 K; 9 S; ");
    CHECK(has(a.after[1].trace, V("(st 256 (si (sv stor1) 1) 256)")));
    CHECK(has(a.after[3].trace, V("(st 256 (si (sv stor0) 2) 256)")));
    CHECK(has(a.after[4].trace, V("(st 256 (si (sv stor0) 1) 256)")));
    CHECK(has(a.after[5].trace, V("(st 256 (si (sv stor1) 2) 256)")));
    same_runs(a);
}

TEST_CASE("r5 storage order: every mapping slot first - each says so, no language named") {
    Fixture f;
    // balanceOf at 3, a mapping of mappings at 7 - its element [caller][1] a
    // tie its family decides (the hashes of [caller][x] slot first)
    std::vector<FunctionInfo> fns{
        fn(0x70a08231, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 3) (sized 32 (mask_shl 160 0 0 (calldataload 4)))))))}"),
        fn(0xa9059cbb, "{(store 256 0 (sha3 (sized 32 3) (sized 32 caller)) (calldataload 36)) (stop)}"),
        fn(0x01010101,
           "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (sha3 (sized 32 7) (sized 32 caller))) (sized 32 (calldataload "
           "4))))))}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (sha3 (sized 32 7) (sized 32 caller))) (sized 32 1)))))}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    CHECK(vars_of(l) == "3 S; 7 S S; ");
    CHECK(has(a.after[3].trace, V("(st 256 (si (si (sv stor1) caller) 1) 256)")));
    // (python's `def storage (vyper):` named a language for it: each mapping says its order now)
    CHECK(storage_text(l) == "def storage:\n"
                             "  stor3 is mapping (slot first) of uint256 at storage 3\n"
                             "  stor7 is mapping (slot first) of mapping (slot first) of uint256 at storage 7\n"
                             "\n");
    same_runs(a);
}

TEST_CASE("r5 storage order: the printed header and marks follow the mappings' orders") {
    Fixture f;
    StorageLayout l;
    StorageType u256, key_first, slot_first;
    key_first.kind = slot_first.kind = Kind::Mapping;
    slot_first.slot_first = true;
    l.types = {u256, key_first, slot_first};
    StorageVar a, b;
    a.slot = Word256::of(1);
    a.type = 1;
    b.slot = Word256::of(2);
    b.type = 2;
    l.vars = {a, b};
    // mixed: the mapping hashed slot first marked
    CHECK(storage_text(l) == "def storage:\n"
                             "  stor1 is mapping of uint256 at storage 1\n"
                             "  stor2 is mapping (slot first) of uint256 at storage 2\n"
                             "\n");
    // every mapping slot first: still marked one by one - no header names an order, nor a language
    l.vars = {b};
    CHECK(storage_text(l) == "def storage:\n"
                             "  stor2 is mapping (slot first) of uint256 at storage 2\n"
                             "\n");
}

TEST_CASE("r5 storage order: a form is proven in its mapping's own order") {
    Fixture f;
    using storage::detail::Access;
    using storage::detail::Checker;
    // a layout with one mapping hashed slot first at 5
    StorageLayout L;
    StorageType u256, sf;
    sf.kind = Kind::Mapping;
    sf.slot_first = true;
    L.types = {u256, sf};
    StorageVar v;
    v.slot = Word256::of(5);
    v.type = 1;
    L.vars = {v};
    const Value w = Value::small(256), zero = Value::small(0);
    Checker c;
    CHECK(c.check(L, V("(st 256 (si (sv stor0) caller) 256)"), Access{w, zero, V("(sha3 (sized 32 5) (sized 32 caller))")}));
    CHECK_FALSE(c.check(L, V("(st 256 (si (sv stor0) caller) 256)"), Access{w, zero, V("(sha3 (sized 32 caller) (sized 32 5))")}));
    // the semantics the machine runs: the same slot
    struct Ev final : storage::Eval {
        Word256 word(Value) override { return Word256::of(0x77); }
        void bytes(Value, std::vector<u8>&) override {}
    } ev;
    const storage::Place p = storage::locate(L, V("(si (sv stor0) caller)"), ev);
    CHECK(p.slot == Word256::from_value(hash2(5, 0x77)));
}
