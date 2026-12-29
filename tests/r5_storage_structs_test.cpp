// Round 5, package 08: the members of a struct whose base the code computes
// - a hash held in a variable, a loop's variable, a namespace's base
// (keccak(..) & ~0xff) - read and written at b + k. The storage analysis
// took b + k for the element b of a fixed array at slot k: `def storage`
// declared arrays at slots 1..11 the contract hasn't (c00616's stor1 ..
// stor11, c00650's stor1 and stor3, c00985's `fixed array of struct of 256
// slots at storage 1`), one name over members of different structs. Member
// k of the struct at b it is: raw, its bits printed as the struct's,
// stor[b].field_N with N = 256 k + the bit (the numbers a struct's members
// have in name[key].field_N), and no variable at k. Every case run by the
// trace machine, raw and rewritten, on storage worlds: the same ends, the
// same writes.
// (Round 12: where the variable's place is known - its hash read at the
// access, or its key carried in it (storage/held.cpp, storage/keys.cpp) -
// the member is the typed element's, name[key].field_N: stor[b].field_N is
// left to a variable of two mappings' elements.)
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

// a world of random storage words (small ones in odd worlds: a loop's
// counter ends) and calldata
class World final : public exec::SimpleHost {
public:
    World(u64 seed, u32 selector) : seed_(seed) {
        calldata = {u8(selector >> 24), u8(selector >> 16), u8(selector >> 8), u8(selector)};
        for (int i = 0; i < 4; ++i) {
            u8 w[32];
            Word256::of(0x1234567 * u64(i + 1) + seed).to_be(w);
            calldata.insert(calldata.end(), w, w + 32);
        }
        call_env.caller = Word256{{0xaaaabbbbccccddddull + seed, 0x1111, 0x22, 0}};
    }
    Word256 initial(const Word256& slot) override {
        u8 buf[32];
        slot.to_be(buf);
        Word256 h = exec::keccak256(std::span<const u8>(buf, 32));
        h.limb[0] ^= seed_;
        return seed_ & 1 ? Word256::of(h.limb[0] & 7) : h;
    }

private:
    u64 seed_;
};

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
            World w0(seed, a.before[i].selector), w1(seed, a.before[i].selector);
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

// the slots of the layout's variables below 2^16: those the members'
// offsets would have made arrays at
std::vector<u64> small_slots(const StorageLayout& l) {
    std::vector<u64> r;
    for (const StorageVar& v : l.vars)
        if (const auto s = v.slot.as_u64(); s && *s < (u64(1) << 16)) r.push_back(*s);
    return r;
}

}  // namespace

TEST_CASE("r5 storage structs: members behind a hash a variable holds - no fixed array at their offsets") {
    Fixture f;
    // c00616's handleDeposit: tmp1 = keccak(r . keccak(caller . 151)), r a
    // word of the storage (the reward a list holds) - the struct
    // distribution[caller].rewards[r]; its members 1 (a mapping), 3 and 8
    // (32 bits at the bit 64), and a second variable holding such a hash
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(setvar tmp1 (sha3 (sized 32 (storage 160 0 2)) (sized 32 (sha3 (sized 32 caller) (sized 32 151)))))"
           " (return (data (sized 32 (storage 256 0 (add 3 tmp1))) (sized 32 (storage 32 64 (add 8 tmp1)))"
           " (sized 32 (storage 160 0 (sha3 (sized 32 (calldataload 4)) (sized 32 (add 1 tmp1)))))))}"),
        fn(0x02020202,
           "{(setvar tmp2 (sha3 (sized 32 (storage 160 0 2)) (sized 32 (sha3 (sized 32 caller) (sized 32 151)))))"
           " (store 256 0 (add 3 tmp2) (calldataload 4)) (store 32 64 (add 8 tmp2) timestamp)"
           " (store 160 0 (sha3 (sized 32 (calldataload 36)) (sized 32 (add 1 tmp2))) caller) (stop)}"),
        // the same members where no variable holds the hash: the mapping's
        fn(0x03030303,
           "{(return (sized 32 (storage 256 0 (add 3 (sha3 (sized 32 (calldataload 4)) (sized 32 (sha3 (sized 32 caller)"
           " (sized 32 151))))))))}"),
        // a variable that is an element of one mapping or of another
        fn(0x04040404,
           "{(if (calldataload 68) {(setvar tmp3 (sha3 (sized 32 (calldataload 4)) (sized 32 151)))}"
           " {(setvar tmp3 (sha3 (sized 32 (calldataload 4)) (sized 32 152)))})"
           " (store 32 64 (add 8 tmp3) timestamp) (return (data (sized 32 (storage 256 0 (add 3 tmp3))) (sized 32"
           " (storage 160 0 (sha3 (sized 32 (calldataload 36)) (sized 32 (add 1 tmp3)))))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace), " / ", dump(a.after[1].trace), " / ", dump(a.after[3].trace));
    // no variable at 1, 3, 8: the roots are the reward's word at 2 and the mapping at 151
    CHECK(small_slots(*a.layout) == std::vector<u64>{2, 151});
    // the members of distribution[caller].rewards[r], the mapping at its member 1's elements
    CHECK(has(a.after[0].trace, V("(st 256 (sf (si (si (sv stor1) caller) (st 160 (sv stor0) 160)) 768) 256)")));
    CHECK(has(a.after[0].trace, V("(st 32 (sf (si (si (sv stor1) caller) (st 160 (sv stor0) 160)) 2112) 192)")));
    CHECK(has(a.after[0].trace, V("(st 160 (si (sf (si (si (sv stor1) caller) (st 160 (sv stor0) 160)) 256) (calldataload 4)) 160)")));
    // (r in the variable where lines write between its reads)
    CHECK(has(a.after[1].trace, V("(setvar tmp2 (st 160 (sv stor0) 160))")));
    CHECK(has(a.after[1].trace, V("(set (st 256 (sf (si (si (sv stor1) caller) tmp2) 768) 256) (calldataload 4))")));
    CHECK(has(a.after[1].trace, V("(set (st 32 (sf (si (si (sv stor1) caller) tmp2) 2112) 192) timestamp)")));
    // the members of the struct at tmp3: stor[tmp3].field_768, uint32(stor[tmp3].field_2112);
    // the mapping at its member 1: stor[tmp3 + 1][_param2] (round 12: a mapping known by its slot alone)
    CHECK(has(a.after[3].trace, V("(st 256 (sf (sr tmp3) 768) 256)")));
    CHECK(has(a.after[3].trace, V("(set (st 32 (sf (sr tmp3) 2112) 192) timestamp)")));
    CHECK(has(a.after[3].trace, V("(st 160 (si (sr (add 1 tmp3)) (calldataload 36)) 256)")));
    same_runs(a);
}

TEST_CASE("r5 storage structs: a loop's variable holding a hash - members of the element its key is at") {
    Fixture f;
    // c00650's processWithdrawalRequests: t = keccak(start . 7) before the
    // loop and at each turn, start counted up - the request's members 1
    // and 3 read and written through t
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(while (lt (storage 256 0 5) 9) {(store 256 0 (add 1 loop1) (add 1 (storage 256 0 (add 3 loop1))))"
           " (store 256 0 5 (add 1 (storage 256 0 5)))"
           " (continue loopid1 {(setvar loop1 (sha3 (sized 32 (storage 256 0 5)) (sized 32 7)))})}"
           " loopid1 {(setvar loop1 (sha3 (sized 32 (storage 256 0 5)) (sized 32 7)))}) (stop)}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 (add 1 (sha3 (sized 32 (calldataload 4)) (sized 32 7))))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace));
    CHECK(small_slots(*a.layout) == std::vector<u64>{5, 7});
    CHECK(has(a.after[0].trace, V("(setvar loop1 (st 256 (sv stor0) 256))")));
    CHECK(has(a.after[0].trace, V("(set (st 256 (sf (si (sv stor1) loop1) 256) 256) (add 1 (st 256 (sf (si (sv stor1) loop1) 768) 256)))")));
    same_runs(a);
}

TEST_CASE("r5 storage structs: a namespace's base computed at run time - a variable per member, the true slots") {
    Fixture f;
    // c00985 / c00774 (ERC-7201): B = keccak(keccak("ns") - 1) & ~0xff
    // computed by the code, its members at B + k - not a `fixed array of
    // struct of 256 slots at storage 1` indexed by B / 256 (every field one
    // slot off). Round 12: B is a number, each member the variable at its
    // slot, its mapping member's elements stor1[caller]
    const std::string base = "(mask_shl 248 8 0 (sha3 (sized 32 (add -1 (sha3 b\"ns.storage\")))))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (data (sized 32 (storage 8 0 (add 8 " + base + "))) (sized 32 (storage 256 0 (add 7 " + base +
                           "))) (sized 32 (storage 160 0 " + base + "))))}"),
        fn(0x02020202, "{(store 256 0 (add 7 " + base + ") (calldataload 4)) (store 8 0 (add 8 " + base +
                           ") 1) (store 256 0 (sha3 (sized 32 caller) (sized 32 (add 3 " + base + "))) 5) (stop)}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace), " / ", dump(a.after[1].trace));
    CHECK(small_slots(*a.layout).empty());
    // the variables at B, B + 3, B + 7 and B + 8, in the slots' order
    REQUIRE(a.layout->vars.size() == 4);
    const Word256 b = a.layout->vars[0].slot;
    CHECK((b.limb[0] & 0xff) == 0);
    CHECK(a.layout->vars[1].slot == pan::add(b, Word256::of(3)));
    CHECK(a.layout->vars[2].slot == pan::add(b, Word256::of(7)));
    CHECK(a.layout->vars[3].slot == pan::add(b, Word256::of(8)));
    CHECK(has(a.after[0].trace, V("(st 160 (sv stor0) 160)")));
    CHECK(has(a.after[0].trace, V("(st 8 (sv stor3) 8)")));
    CHECK(has(a.after[0].trace, V("(st 256 (sv stor2) 256)")));
    CHECK(has(a.after[1].trace, V("(set (st 256 (sv stor2) 256) (calldataload 4))")));
    CHECK(has(a.after[1].trace, V("(set (st 256 (si (sv stor1) caller) 256) 5)")));
    same_runs(a);
}

TEST_CASE("r5 storage structs: a mapping's value whose slot a hash written out is - its slot's sum") {
    Fixture f;
    // c00616's stor[sha3(_param3, _234) + 5]: the parent mapping's slot in a
    // variable of no one place (an element of one mapping or of another), no
    // path - member 5 of the element of the mapping whose slot the variable
    // is: stor[_1][_param2].field_1280 (round 12; stor[h + 5] before)
    const std::string read = " (return (sized 32 (storage 128 0 (add 5 (sha3 (sized 32 (calldataload 36)) (sized 32 tmp1))))))}";
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(if (calldataload 4) {(setvar tmp1 (sha3 (sized 32 (storage 160 0 9)) (sized 32 151)))}"
           " {(setvar tmp1 (sha3 (sized 32 (storage 160 0 9)) (sized 32 152)))})" + read),
        // (a hash of a word the code read: its element - round 12)
        fn(0x02020202, "{(setvar tmp1 (sha3 (sized 32 (storage 160 0 9)) (sized 32 151)))" + read),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace), " / ", dump(a.after[1].trace));
    CHECK(has(a.after[0].trace, V("(st 128 (sf (si (sr tmp1) (calldataload 36)) 1280) 256)")));
    CHECK(has(a.after[1].trace, V("(st 128 (sf (si (si (sv stor1) (st 160 (sv stor0) 160)) (calldataload 36)) 1280) 256)")));
    same_runs(a);
}

TEST_CASE("r5 storage structs: what is no struct's base stays as it was") {
    Fixture f;
    // an index the code checks: the fixed array at 10; an array's data
    // (keccak of one word) plus a constant: its element, not a member;
    // a variable holding a number: no base
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(if (lt (calldataload 4) 4) {(return (sized 32 (storage 256 0 (add 10 (calldataload 4)))))} {(revert None)})}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 (add 3 (sha3 (sized 32 12))))))}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 12)))}"),
        fn(0x04040404, "{(setvar tmp1 (mul 2 (calldataload 4))) (return (sized 32 (storage 256 0 (add 20 tmp1))))}"),
    };
    const Analysed a = analyse(fns);
    bool fixed10 = false, array12 = false;
    for (const StorageVar& v : a.layout->vars) {
        const StorageType& t = a.layout->types[v.type];
        if (v.slot == Word256::of(10)) fixed10 = t.kind == StorageType::Kind::Fixed;
        if (v.slot == Word256::of(12)) array12 = t.kind == StorageType::Kind::Array;
    }
    CHECK(fixed10);
    CHECK(array12);
    for (const FunctionInfo& fi : a.after) {
        INFO(dump(fi.trace));
        CHECK(!has(fi.trace, V("(sf (sr (sha3 (sized 32 12))) 768)")));
    }
    same_runs(a);
}

TEST_CASE("r5 storage structs: a variable holding one hash its whole call long - the path of the slot it is") {
    Fixture f;
    // c00814's redeem: _181 = keccak(_param3 . 260), the push onto the
    // mapping of arrays at 260 through it - `stor[_181]`, `stor[_184 +
    // sha3(_181)]` - is stor260[_param3].length and its element, as where
    // no variable holds the hash; the keys keep their variables
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(setvar tmp1 (sha3 (sized 32 (calldataload 36)) (sized 32 260)))"
           " (setvar tmp2 (storage 256 0 tmp1))"
           " (store 256 0 tmp1 (add 1 tmp2))"
           " (store 256 0 (add tmp2 (sha3 (sized 32 tmp1))) (calldataload 68)) (stop)}"),
        fn(0x02020202,
           "{(if (lt (calldataload 36) (storage 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 260))))"
           " {(return (sized 32 (storage 256 0 (add (calldataload 36) (sha3 (sized 32 (sha3 (sized 32 (calldataload 4))"
           " (sized 32 260))))))))} {(revert None)})}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace));
    CHECK(small_slots(*a.layout) == std::vector<u64>{260});
    CHECK(has(a.after[0].trace, V("(setvar tmp2 (st 256 (sl (si (sv stor0) (calldataload 36))) 256))")));
    CHECK(has(a.after[0].trace, V("(set (st 256 (sl (si (sv stor0) (calldataload 36))) 256) (add 1 tmp2))")));
    CHECK(has(a.after[0].trace, V("(si (si (sv stor0) (calldataload 36)) tmp2)")));
    same_runs(a);
}

TEST_CASE("r5 storage structs: a variable holding one hash - typed where its slot's path is, its mapping member too") {
    Fixture f;
    // c00616's handleDeposit: _11 = keccak(caller . 151), distribution[caller]:
    // its members 3 and 8 through _11 are the mapping's, as where no variable
    // holds the hash; so is an element of its mapping member 1 (round 12: a
    // struct's type has its members that are mappings)
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(setvar tmp1 (sha3 (sized 32 caller) (sized 32 151)))"
           " (return (data (sized 32 (storage 256 0 (add 3 tmp1))) (sized 32 (storage 32 64 (add 8 tmp1)))"
           " (sized 32 (storage 160 0 (sha3 (sized 32 (calldataload 4)) (sized 32 (add 1 tmp1)))))))}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 (add 3 (sha3 (sized 32 caller) (sized 32 151))))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace));
    CHECK(small_slots(*a.layout) == std::vector<u64>{151});
    CHECK(has(a.after[0].trace, V("(st 256 (sf (si (sv stor0) caller) 768) 256)")));
    CHECK(has(a.after[0].trace, V("(st 32 (sf (si (sv stor0) caller) 2112) 192)")));
    CHECK(has(a.after[0].trace, V("(st 160 (si (sf (si (sv stor0) caller) 256) (calldataload 4)) 160)")));
    same_runs(a);
}

TEST_CASE("r5 storage structs: a variable two hashes set, or one of what changes - the element its key is at") {
    Fixture f;
    // c00986's _4: keccak(_param2 . B) in one arm, keccak(_param3 . B) in
    // the other, read after them; a hash of a word of the storage written
    // before the read - the hash at the read is another: the variable is
    // the key each line that sets it takes (round 12, storage/keys.cpp)
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(if (calldataload 68) {(setvar tmp1 (sha3 (sized 32 (calldataload 4)) (sized 32 7)))}"
           " {(setvar tmp1 (sha3 (sized 32 (calldataload 36)) (sized 32 7)))})"
           " (return (sized 32 (storage 256 0 (add 9 tmp1))))}"),
        fn(0x02020202,
           "{(setvar tmp1 (sha3 (sized 32 (storage 256 0 3)) (sized 32 7))) (store 256 0 3 5)"
           " (return (sized 32 (storage 256 0 (add 1 tmp1))))}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 (add 1 (sha3 (sized 32 caller) (sized 32 7))))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace), " / ", dump(a.after[1].trace));
    CHECK(has(a.after[0].trace, V("(setvar tmp1 (calldataload 4))")));
    CHECK(has(a.after[0].trace, V("(st 256 (sf (si (sv stor1) tmp1) 2304) 256)")));
    CHECK(has(a.after[1].trace, V("(setvar tmp1 (st 256 (sv stor0) 256))")));
    CHECK(has(a.after[1].trace, V("(st 256 (sf (si (sv stor1) tmp1) 256) 256)")));
    same_runs(a);
}

TEST_CASE("r12 storage words: a word read whole whose bits the code cuts itself - a number, no struct of one slot") {
    Fixture f;
    // c00997's stor7: a list's word that is a next key, a number of 50 bits at
    // the bit 116 and flags, written whole and read whole - and once its bits
    // at 116 alone: `struct of 1 slot` was the type, `.field_116` the reading
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 7)))))}"),
        fn(0x02020202,
           "{(store 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 7)) (calldataload 36))"
           " (return (sized 32 (storage 50 116 (sha3 (sized 32 (calldataload 68)) (sized 32 7)))))}"),
        // a member read at a byte's place: the struct's, as it was
        fn(0x03030303, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 8)))))}"),
        fn(0x04040404, "{(return (sized 32 (storage 48 160 (sha3 (sized 32 (calldataload 4)) (sized 32 8)))))}"),
        // and bits the code writes: the word is written in parts, no one number
        fn(0x05050505, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 9)))))}"),
        fn(0x06060606, "{(store 50 116 (sha3 (sized 32 (calldataload 4)) (sized 32 9)) (calldataload 36)) (stop)}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[1].trace), " / ", dump(a.after[3].trace), " / ", dump(a.after[5].trace));
    const StorageLayout& l = *a.layout;
    REQUIRE(l.vars.size() == 3);
    auto element = [&](usize var) {
        const StorageType& t = l.types[l.vars[var].type];
        REQUIRE(t.kind == StorageType::Kind::Mapping);
        return l.types[t.elem];
    };
    CHECK(element(0).kind == StorageType::Kind::Value);
    CHECK(element(0).width == 256);
    CHECK(element(1).kind == StorageType::Kind::Struct);
    CHECK(element(2).kind == StorageType::Kind::Struct);
    same_runs(a);
}
