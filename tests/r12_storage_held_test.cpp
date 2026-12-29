// Round 12, T29: a slot reached through a variable - `_24 = sha3(token, 9)`,
// then stor[_24], stor[_24 + 2] - printed as the place it is, markets[token]
// .field_512 (tranche 3: 12,905 `stor[_N].field_M` and 3,504 `stor[_N]` in
// the review corpus' texts). The variable's value is read where the access
// is (storage/held.cpp): it was set to that hash on every path there, and
// nothing since changed what the hash reads - the counterexamples below,
// one line each, keep the variable. Every case run by the trace machine,
// raw and rewritten.
#include "r12_storage_util.hpp"

#include "algebra/construct.hpp"
#include "storage/held.hpp"

using namespace pan;
using namespace r12_storage;

namespace {

// markets[x] at 9: { flag: uint8; factor: uint256; members: mapping }
const std::string markets_getter =
    "{(return (data (sized 32 (storage 8 0 (sha3 (sized 32 param0) (sized 32 9)))) (sized 32 (storage 256 0 (add 1 (sha3 (sized 32"
    " param0) (sized 32 9)))))))}";

}  // namespace

TEST_CASE("r12 storage held: a hash of a word of memory a variable holds - the mapping's element, its members") {
    Fixture f;
    // Compound's enterMarkets: in a loop, `_1 = mem[...]; _2 = sha3(_1, 9)`,
    // the flag at _2, the caller's membership at sha3(caller, _2 + 2)
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(setmem (range 128 32) (sized 32 param1)) (setmem (range 160 32) (sized 32 param2))"
           " (while (lt loop1 2) {(setvar tmp1 (mem (range (add 128 (mul 32 loop1)) 32)))"
           " (setvar tmp2 (sha3 (sized 32 tmp1) (sized 32 9)))"
           " (if (storage 8 0 tmp2) {(if (storage 8 0 (sha3 (sized 32 caller) (sized 32 (add 2 tmp2)))) {(revert None)}"
           " {(store 8 0 (sha3 (sized 32 caller) (sized 32 (add 2 tmp2))) 1)})}"
           " {(store 256 0 (add 1 tmp2) (add 1 (storage 256 0 (add 1 tmp2))))})"
           " (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)}) (stop)}"),
        fn(0x02020202, markets_getter),
    };
    const Analysed a = analyse(fns);
    const std::string t = text(a, 0);
    INFO(t);
    CHECK(t.find("if uint8(stor9[_1].field_0):") != std::string::npos);
    CHECK(t.find("require not stor9[_1].field_512[caller]\n") != std::string::npos);
    CHECK(t.find("stor9[_1].field_512[caller] = 1") != std::string::npos);
    CHECK(t.find("stor9[_1].field_256++") != std::string::npos);
    // (the variable, read by nothing now, is gone)
    CHECK(t.find("_2 = ") == std::string::npos);
    CHECK(!has_op(a.after[0].trace, Op::SR));
    same_runs(a);
}

TEST_CASE("r12 storage held: a key that changed since - no place of the variable's; its key, the variable (keys.cpp)") {
    Fixture f;
    const std::string set = "(setvar tmp1 (storage 256 0 3)) (setvar tmp2 (sha3 (sized 32 tmp1) (sized 32 9)))",
                      use = " (store 256 0 (add 1 tmp2) 7) (stop)}";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{" + set + use),
        // the variable of the key set again
        fn(0x02020202, "{" + set + " (setvar tmp1 param0)" + use),
        // ... on one path to the access only
        fn(0x03030303, "{" + set + " (if param1 {(setvar tmp1 param0)} {})" + use),
        // the slot's variable set to another mapping's element on one path
        fn(0x04040404, "{" + set + " (if param1 {(setvar tmp2 (sha3 (sized 32 param0) (sized 32 8)))} {})" + use),
        // a key read from the storage, written since; from another slot: it holds
        fn(0x05050505, "{(setvar tmp2 (sha3 (sized 32 (storage 256 0 3)) (sized 32 9))) (store 256 0 3 param1)" + use),
        fn(0x06060606, "{(setvar tmp2 (sha3 (sized 32 (storage 256 0 3)) (sized 32 9))) (store 256 0 4 param1)" + use),
        // a key read from memory, a write at a place it may be since
        fn(0x07070707, "{(setmem (range 0 32) (sized 32 param0)) (setvar tmp2 (sha3 (mem (range param1 32)) (sized 32 9)))"
                       " (setmem (range param2 32) (sized 32 1))" + use),
        // set in a loop's body: past the loop, another iteration's key
        fn(0x08080808, "{(setvar tmp1 param0) (setvar tmp2 (sha3 (sized 32 tmp1) (sized 32 9)))"
                       " (while (lt loop1 3) {(setvar tmp1 loop1) (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1"
                       " {(setvar loop1 0)})" + use),
        // one more line of the storage that knows the mapping
        fn(0x0a0a0a0a, markets_getter),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2), text(a, 3), text(a, 4), text(a, 5), text(a, 6), text(a, 7));
    CHECK(text(a, 0).find("stor9[_1].field_256 = 7") != std::string::npos);
    CHECK(text(a, 5).find("stor9[stor3].field_256 = 7") != std::string::npos);
    // (a key taken where the slot was: another variable than the key's own)
    for (const usize i : {1, 2, 4, 7}) CHECK(text(a, i).find("stor9[_2].field_256 = 7") != std::string::npos);
    CHECK(text(a, 1).find("_2 = _1\n") != std::string::npos);
    CHECK(text(a, 4).find("_2 = stor3\n") != std::string::npos);
    CHECK(text(a, 6).find("_2 = mem[_param2]\n") != std::string::npos);
    CHECK(text(a, 6).find("stor9[_2].field_256 = 7") != std::string::npos);
    // (two mappings: the slot's variable)
    CHECK(text(a, 3).find("stor[_2].field_256 = 7") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage held: each path's own value, and a pointer moved to a member") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        // two mappings by a flag, a member through each path's variable; past
        // the join neither (a storage pointer the source has too): the
        // variable, the pointer moved by 3 counted from it
        fn(0x01010101,
           "{(if param1 {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 3))) (store 256 0 (add 1 tmp1) 5)}"
           " {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 4))) (store 256 0 (add 1 tmp1) 6)})"
           " (setvar tmp2 (add 3 tmp1))"
           " (return (data (sized 32 (storage 256 0 (add 1 tmp1))) (sized 32 (storage 8 8 (add 2 tmp2))) (sized 32 (storage 256 0"
           " tmp2))))}"),
        // the element of an inner mapping through a variable of the outer one's
        fn(0x02020202,
           "{(setvar tmp1 (sha3 (sized 32 param0) (sized 32 3))) (setvar tmp2 (sha3 (sized 32 (storage 256 0 7)) (sized 32 (add 6"
           " tmp1)))) (store 256 0 tmp2 (add 1 (storage 256 0 tmp2))) (store 256 0 (add 2 tmp1) 1) (stop)}"),
        // the digest a mapping is keyed by: its variable is the key
        fn(0x03030303,
           "{(setvar tmp1 (sha3 (sized 32 param0) (sized 32 param1) (sized 32 param2)))"
           " (store 256 0 (sha3 (sized 32 tmp1) (sized 32 2)) 1) (return (sized 32 tmp1))}"),
    };
    const Analysed a = analyse(fns);
    const std::string t = text(a, 0);
    INFO(t, text(a, 1), text(a, 2));
    CHECK(t.find("stor3[_param1].field_256 = 5") != std::string::npos);
    CHECK(t.find("stor4[_param1].field_256 = 6") != std::string::npos);
    CHECK(t.find("return stor[_1].field_256, uint8(stor[_1].field_1288), stor[_1].field_768") != std::string::npos);
    CHECK(text(a, 1).find("stor3[_param1].field_1536[stor7]++") != std::string::npos);
    CHECK(text(a, 1).find("stor3[_param1].field_512 = 1") != std::string::npos);
    CHECK(text(a, 2).find("stor2[_1] = 1") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage held: the tags - what a variable holds where it is read, none left") {
    Fixture f;
    using storage::detail::Held;
    const Value t = V("{(setvar tmp1 (sha3 (sized 32 param0) (sized 32 3))) (store 256 0 (add 2 tmp1) tmp1)"
                      " (setvar tmp5 (add 4 tmp1)) (store 256 0 (add 1 tmp5) 1) (setvar tmp1 9) (store 256 0 tmp1 1) (stop)}");
    const std::vector<Value> ts{t};
    Held h(ts);
    const Value g = h.tagged(t);
    REQUIRE(h.any());
    // (the names past the trace's: tmp6...; the value a line stores stays the variable)
    const Value k = g[1][2][1];
    CHECK(h.variable(k) == V("tmp1"));
    CHECK(h.value(k) == V("(sha3 (sized 32 param0) (sized 32 3))"));
    CHECK(h.hashed(k));
    CHECK(g[1][3] == V("tmp1"));
    CHECK(h.value(g[3][2][1]) == alg::add(Value::small(4), k));
    // (past the line that sets it to a number: the variable)
    CHECK(g[5] == V("(store 256 0 tmp1 1)"));
    CHECK(h.untagged(g) == t);
    // (the names the traces take since: no tag's, the next past them)
    const u32 tags = h.count();
    h.past(h.tag(tags).name_id() + 3);
    CHECK(h.count() == tags + 3);
    CHECK(h.value(h.tag(tags)).nil());
    CHECK(h.untagged(h.tag(tags)) == h.tag(tags));
    // the sums and hashes some variables are set to, marked as slots
    MemoSet<Value> slots, numbers;
    slots.add(V("tmp5"));
    slots.add(V("tmp1"));
    const Value m = h.marked(g, slots, numbers);
    CHECK(m[0][1] == V("(loc (sha3 (sized 32 param0) (sized 32 3)))"));
    REQUIRE(m[2][1].is(Op::LOC, 1));
    CHECK(m[2][1] != V("(loc (add 4 tmp1))"));
    CHECK(h.untagged(m[2][1]) == V("(loc (add 4 tmp1))"));
    CHECK(m[2][1][0][1].name_id() >= h.tag(tags).name_id() + 3);
    CHECK(m[4] == V("(setvar tmp1 9)"));
    numbers.add(V("tmp1"));
    CHECK(h.marked(g, slots, numbers)[4] == V("(setvar tmp1 (loc 9))"));
}

TEST_CASE("r12 storage held: a library's storage pointers - the params the slots, against what can't be one") {
    Fixture f;
    // Aave's PoolLogic: mapping(address => Reserve) storage reserves, mapping(uint256 => address) storage list
    const std::string asset = "(mask_shl 160 0 0 param2)";
    const Analysed a = analyse({
        fn(0x01010101, "{(if (eq param2 " + asset + ") {(store 128 0 (add 1 (sha3 (sized 32 param2) (sized 32 param0))) 7) (store 160 0 (sha3"
                       " (sized 32 (mask_shl 16 0 0 param3)) (sized 32 param1)) param2) (return (sized 32 (storage 160 0 (sha3 (sized 32 0)"
                       " (sized 32 param1)))))} {(revert None)})}"),
        // (an element's own member, its key read from the other mapping)
        fn(0x02020202, "{(return (sized 32 (storage 8 168 (add 3 (sha3 (sized 32 (storage 160 0 (sha3 (sized 32 param3) (sized 32 param1))))"
                       " (sized 32 param0))))))}"),
    });
    INFO(text(a, 0), text(a, 1), storage_text(*a.layout));
    CHECK(text(a, 0).find("uint128(stor[_param1][_param3].field_256) = 7") != std::string::npos);
    CHECK(text(a, 0).find("stor[_param2][uint16(_param4)]") != std::string::npos);
    CHECK(text(a, 0).find("stor[_param2][0]") != std::string::npos);
    CHECK(text(a, 1).find("stor[_param1][address(stor[_param2][_param4])].field_936") != std::string::npos);
    CHECK((text(a, 0) + text(a, 1)).find("sha3(") == std::string::npos);
    CHECK(a.layout->vars.empty());
    same_runs(a);
    // mappings at constant slots, slot first: theirs still, whatever their keys
    const Analysed b = analyse({fn(0x01010101, "{(if (eq param2 " + asset + ") {(return (sized 32 (storage 256 0 (sha3 (sized 32 3) (sized 32 param2)))))}"
                                               " {(revert None)})}"),
                                fn(0x02020202, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 4) (sized 32 param1)))))}")});
    INFO(text(b, 0), text(b, 1));
    CHECK(text(b, 0).find("return stor3[_param3]") != std::string::npos);
    CHECK(text(b, 1).find("return stor4[_param2]") != std::string::npos);
    same_runs(b);
}

TEST_CASE("r12 storage held: a hash that is a mapping's key - its words say nothing of storage pointers") {
    Fixture f;
    // c00597: `used[keccak(id . nonce . account)]` in one function, `delays[id]` in another - id, the first word of a hash whose last is an
    // address, was taken for a library's pointer, and `delays[id]` for the element of its mapping: raw
    const Analysed a = analyse({
        fn(0x01010101, "{(store 8 0 (sha3 (sized 32 (sha3 (sized 32 param0) (sized 32 param1) (sized 32 (mask_shl 160 0 0 param2)))) (sized 32 272)) 1)"
                       " (stop)}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 param0) (sized 32 278)))))}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 0x7607f5053d01557adb731d4aad009009bba2bf77a5b5f779733919451d426336) (sized 32"
                       " 278)))))}"),
    });
    INFO(text(a, 0), text(a, 1), text(a, 2));
    CHECK(text(a, 0).find("stor272[sha3(_param1, _param2, address(_param3))]") != std::string::npos);
    CHECK(text(a, 1) == "  return stor278[_param1]\n");
    CHECK(text(a, 2).find("return stor278[0x7607f505") != std::string::npos);
    same_runs(a);
}
