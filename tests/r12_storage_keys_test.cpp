// Round 12, T29: the slots a variable holds of which no place is known where
// they are read - another element at each turn of a loop, on each path; a key
// read from a storage or a memory written since - as the variable of the
// element's key (storage/keys.cpp): `_731 = keccak(stor7[caller] . 4)`, then
// stor[_731 + 1], is `_731 = stor7[caller]`, then stor4[_731].field_256
// (tranche 3: c00101, c00154, c00021, c00986...). Each case run by the trace
// machine, raw and rewritten; the counterexamples keep their variable.
#include "r12_storage_util.hpp"

#include "storage/keys.hpp"

using namespace pan;
using namespace r12_storage;
using storage::detail::carry_keys;

namespace {

// the mapping at 4 of structs, the one at 7 of words: read whole elsewhere
const std::string getters =
    "{(return (data (sized 32 (storage 256 0 (sha3 (sized 32 param0) (sized 32 4)))) (sized 32 (storage 256 0 (add 1 (sha3 (sized 32"
    " param0) (sized 32 4)))))))}";
const std::string key7 = "(storage 256 0 (sha3 (sized 32 caller) (sized 32 7)))";

}  // namespace

TEST_CASE("r12 storage keys: a key read from a storage written since - the variable holds the key") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(setvar tmp1 (sha3 (sized 32 " + key7 + ") (sized 32 4)))"
                       " (store 256 0 (add 1 tmp1) (add param0 (storage 256 0 (add 1 tmp1))))"
                       " (store 256 0 (sha3 (sized 32 caller) (sized 32 7)) param1) (store 256 0 tmp1 param2) (stop)}"),
        fn(0x02020202, getters),
    };
    const Value t = carry_keys(fns[0].trace);
    CHECK(t[0] == V("(setvar tmp1 " + key7 + ")"));
    const Analysed a = analyse(fns);
    const std::string s = text(a, 0);
    INFO(s);
    CHECK(s.find("_1 = stor7[caller]") != std::string::npos);
    CHECK(s.find("stor4[_1].field_256 += _param1") != std::string::npos);
    CHECK(s.find("stor4[_1].field_0 = _param3") != std::string::npos);
    CHECK(s.find("sha3(") == std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: another element at each turn of a loop, on each path") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        // a list linked through the first word: s = the slot of the next
        fn(0x01010101,
           "{(while (storage 8 0 (add 1 loop1)) {(store 256 0 (add 1 loop1) (add 1 (storage 256 0 (add 1 loop1))))"
           " (continue loopid1 {(setvar loop1 (sha3 (sized 32 (storage 256 0 loop1)) (sized 32 4)))})}"
           " loopid1 {(setvar loop1 (sha3 (sized 32 param0) (sized 32 4)))}) (stop)}"),
        fn(0x02020202, "{(if param1 {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 4)))}"
                       " {(setvar tmp1 (sha3 (sized 32 caller) (sized 32 4)))}) (store 256 0 (add 1 tmp1) 5) (store 256 0 tmp1 6) (stop)}"),
        // (the elements of an array of two words each)
        fn(0x03030303, "{(if param1 {(setvar tmp1 (add (mul 2 param0) (sha3 (sized 32 9))))}"
                       " {(setvar tmp1 (add (mul 2 param2) (sha3 (sized 32 9))))}) (store 256 0 (add 1 tmp1) 5) (store 256 0 tmp1 6) (stop)}"),
        fn(0x04040404, getters),
        fn(0x05050505, "{(if (lt param0 (storage 256 0 9)) {(return (data (sized 32 (storage 256 0 (add (mul 2 param0) (sha3 (sized 32 9)))))"
                       " (sized 32 (storage 256 0 (add 1 (mul 2 param0) (sha3 (sized 32 9)))))))} {(revert None)})}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2), storage_text(*a.layout));
    CHECK(text(a, 0).find("stor4[s].field_256++") != std::string::npos);
    CHECK(text(a, 0).find("s = stor4[s].field_0") != std::string::npos);
    CHECK(text(a, 1).find("stor4[_1].field_256 = 5") != std::string::npos);
    CHECK(text(a, 1).find("_1 = caller") != std::string::npos);
    CHECK(text(a, 2).find("stor9[_1].field_256 = 5") != std::string::npos);
    for (int i = 0; i < 3; ++i) CHECK(text(a, i).find("stor[") == std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: the variable stays where no key is one for all its reads") {
    Fixture f;
    const std::string rest = " (store 256 0 (add 1 tmp1) 5) (stop)}";
    const std::string set = "(setvar tmp1 (sha3 (sized 32 " + key7 + ") (sized 32 4)))", other = " (store 256 0 param3 1)";
    for (const std::string& t : {
             // two mappings
             "{(if param1 {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 4)))} {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 5)))})" + rest,
             // no hash on a path
             "{(if param1 {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 4)))} {(setvar tmp1 param2)})" + rest,
             // read by many more lines than its one slot's
             "{" + set + other + " (setmem (range 0 32) (sized 32 tmp1)) (setmem (range 32 32) (sized 32 tmp1)) (setmem (range 64 32) (sized 32 tmp1))"
                 " (setmem (range 96 32) (sized 32 tmp1)) (store 256 0 (add 1 tmp1) 5) (return (mem (range 0 128)))}",
             // the keys of both of its hashes changed since
             "{(setvar tmp1 (sha3 (sized 32 (storage 256 0 3)) (sized 32 (add 2 (sha3 (sized 32 (storage 256 0 4)) (sized 32 4))))))" + other + rest,
         }) {
        const Value v = V(t);
        INFO(t);
        CHECK(carry_keys(v) == v);
        same_runs(analyse({fn(0x01010101, t), fn(0x04040404, getters)}));
    }
    // the outer key changed since, the inner one not: the outer's variable
    const Value n = carry_keys(V("{(setvar tmp1 (sha3 (sized 32 (storage 256 0 3)) (sized 32 (add 2 (sha3 (sized 32 param0) (sized 32 4))))))" +
                                 other + rest));
    CHECK(n[0] == V("(setvar tmp1 (storage 256 0 3))"));
    // the inner one changed since, by a variable set again: the inner's
    const Value m = carry_keys(V("{(setvar tmp2 (storage 256 0 3)) (setvar tmp1 (sha3 (sized 32 param0) (sized 32 (add 2 (sha3 (sized 32"
                                 " tmp2) (sized 32 4)))))) (setvar tmp2 param1) (store 256 0 tmp2 9)" + rest));
    CHECK(m[1] == V("(setvar tmp1 tmp2)"));
}

TEST_CASE("r12 storage keys: a long key written once") {
    Fixture f;
    // (the address a struct's member holds, the key of another mapping)
    const std::string key = "(mask_shl 160 0 0 (storage 160 0 (add 2 (sha3 (sized 32 caller) (sized 32 7)))))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(setvar tmp1 (sha3 (sized 32 " + key + ") (sized 32 4))) (store 256 0 (add 1 tmp1) (storage 256 0 tmp1))"
                       " (return (sized 32 (storage 256 0 tmp1)))}"),
        fn(0x02020202, "{(setvar tmp1 (sha3 (sized 32 param0) (sized 32 4))) (store 256 0 (add 1 tmp1) (storage 256 0 tmp1))"
                       " (return (sized 32 (storage 256 0 tmp1)))}"),
        fn(0x04040404, getters),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1));
    CHECK(text(a, 0).find("stor4[_1].field_256 = stor4[_1].field_0") != std::string::npos);
    CHECK(text(a, 1).find("stor4[_param1].field_256 = stor4[_param1].field_0") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: a few reads outside slots, many in them - the key all the same") {
    Fixture f;
    // c00986's _4: a scratch word of a hash to come, `mem[0] = _4 + 3` - the member's slot, by its name
    const std::string set = "{(setvar tmp1 (sha3 (sized 32 " + key7 + ") (sized 32 4))) (store 256 0 (sha3 (sized 32 caller) (sized 32 7))"
                            " param1)",
                      scratch = " (setmem (range 32 32) (sized 32 (add 3 tmp1)))", end = " (return (mem (range 32 32)))}";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, set + " (store 256 0 (add 1 tmp1) 5) (store 256 0 (add 2 tmp1) 5)" + scratch + " (store 256 0 tmp1 6)" + end),
        fn(0x02020202, set + scratch + " (store 256 0 tmp1 6)" + end),
        fn(0x04040404, getters),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1));
    CHECK(text(a, 0).find("mem[32] = stor4[_1].field_768.slot\n") != std::string::npos);
    CHECK(text(a, 0).find("stor4[_1].field_512 = 5") != std::string::npos);
    // (as many outside as in)
    CHECK(text(a, 1).find("mem[32] = stor4[_1].field_768.slot\n") != std::string::npos);
    CHECK(text(a, 1).find("stor4[_1].field_0 = 6") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: a mapping's slot put in the memory where the next is hashed - its name there, its key the variable's") {
    Fixture f;
    const std::string balances = "(sha3 (sized 32 caller) (sized 32 (sha3 (sized 32 param0) (sized 32 4))))";
    std::vector<FunctionInfo> fns{
        // balances[id][caller][mem[0]][to], each hash made of the memory (c01040, c00016, c00456): the last but
        // one with a key the memory no longer has where it is read
        fn(0x01010101, "{(setmem (range 0 32) (sized 32 param1)) (setvar tmp1 " + balances + ") (setmem (range 32 32) (sized 32 tmp1))"
                       " (setvar tmp2 (sha3 (mem (range param3 32)) (sized 32 tmp1))) (setmem (range 0 32) (sized 32 param2))"
                       " (setmem (range 32 32) (sized 32 tmp2)) (store 256 0 (sha3 (sized 32 param2) (sized 32 tmp2)) 5) (return (mem (range 0 64)))}"),
        // ... the hash of it and a key, no variable's
        fn(0x02020202, "{(setmem (range 0 32) (sized 32 param1)) (setvar tmp1 (sha3 (mem (range param3 32)) (sized 32 6))) (setmem (range 0 32)"
                       " (sized 32 param2)) (setmem (range 32 32) (sized 32 (sha3 (sized 32 param2) (sized 32 tmp1)))) (store 256 0 (sha3 (sized 32"
                       " param2) (sized 32 tmp1)) 5) (return (mem (range 0 64)))}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 param2) (sized 32 (sha3 (sized 32 param1) (sized 32 " + balances +
                       ")))))))}"),
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 param1) (sized 32 (sha3 (sized 32 param0) (sized 32 6)))))))}"),
    };
    bool marks = false;
    const Value t = carry_keys(fns[0].trace, &marks);
    CHECK(marks);
    CHECK(t[3] == V("(setvar tmp2 (mem (range param3 32)))"));
    CHECK(t[5] == V("(setmem (range 32 32) (sized 32 (loc (sha3 (sized 32 tmp2) (sized 32 tmp1)))))"));
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1));
    CHECK(text(a, 0).find("_2 = mem[_param4]\n") != std::string::npos);
    CHECK(text(a, 0).find("mem[32] = stor4[_param1][caller][_2].slot\n") != std::string::npos);
    CHECK(text(a, 0).find("stor4[_param1][caller][_2][_param3] = 5\n") != std::string::npos);
    CHECK(text(a, 1).find("mem[32] = stor6[_1][_param3].slot\n") != std::string::npos);
    CHECK(text(a, 1).find("stor6[_1][_param3] = 5\n") != std::string::npos);
    for (const usize i : {usize(0), usize(1)}) CHECK(!has_op(a.after[i].trace, Op::LOC));
    same_runs(a);
    // (nothing reads the variable but slots: no mark)
    marks = false;
    CHECK(carry_keys(V("{(setvar tmp1 (sha3 (sized 32 " + key7 + ") (sized 32 4))) (store 256 0 (sha3 (sized 32 caller) (sized 32 7)) param1)"
                       " (store 256 0 tmp1 param2) (stop)}"), &marks)[0] == V("(setvar tmp1 " + key7 + ")"));
    CHECK(!marks);
}

TEST_CASE("r12 storage keys: a constant key at an element a variable is - the variable the slot, in the order its hash has") {
    Fixture f;
    // `limiter = limits[pool][isOut]; limiter[0]` (c00614: 60 of `stor[_138][0].field_160`)
    const std::string limits = "(sha3 (sized 32 param0) (sized 32 8))", first = "(sha3 (sized 32 0) (sized 32 tmp1))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(if param1 {(setvar tmp1 (sha3 (sized 32 (bool param2)) (sized 32 " + limits + ")))} {(setvar tmp1 (sha3 (sized 32"
                       " (iszero param3)) (sized 32 " + limits + ")))}) (setmem (range 32 32) (sized 32 tmp1)) (store 256 0 " + first +
                       " caller) (store 256 0 (add 1 " + first + ") 5) (return (mem (range 32 32)))}"),
        fn(0x02020202, "{(return (data (sized 32 (storage 256 0 (sha3 (sized 32 1) (sized 32 (sha3 (sized 32 (bool param1)) (sized 32 " + limits +
                       "))))))  (sized 32 (storage 256 0 (add 1 (sha3 (sized 32 1) (sized 32 (sha3 (sized 32 (bool param1)) (sized 32 " + limits +
                       ")))))))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), storage_text(*a.layout));
    CHECK(text(a, 0).find("_1 = bool(_param3)\n") != std::string::npos);
    CHECK(text(a, 0).find("_1 = not _param4\n") != std::string::npos);
    CHECK(text(a, 0).find("mem[32] = stor8[_param1][_1].slot\n") != std::string::npos);
    CHECK(text(a, 0).find("stor8[_param1][_1][0].field_0 = caller\n") != std::string::npos);
    CHECK(text(a, 0).find("stor8[_param1][_1][0].field_256 = 5\n") != std::string::npos);
    same_runs(a);
    // (hashes with the slot first: the constant is one, the variable its key; the key first, and a hash the key)
    for (const std::string& t : {
             "{(setvar tmp1 (sha3 (sized 32 7) (sized 32 " + key7 + "))) (store 256 0 (sha3 (sized 32 caller) (sized 32 7)) 1) (store 256 0"
             " (sha3 (sized 32 5) (sized 32 tmp1)) 2) (stop)}",
             "{(setvar tmp1 (sha3 (sized 32 " + key7 + ") (sized 32 7))) (store 256 0 (sha3 (sized 32 caller) (sized 32 7)) 1) (store 256 0"
             " (sha3 (sized 32 tmp1) (sized 32 5)) 2) (stop)}",
         }) {
        INFO(t);
        CHECK(carry_keys(V(t)) == V(t));
        same_runs(analyse({fn(0x01010101, t)}));
    }
}

TEST_CASE("r12 storage keys: a key that is 32 bytes of the memory - the word they are") {
    Fixture f;
    // c00616: `_1845 = keccak(mem[0 len 32] . slot)`, the memory written since
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(setmem (range 0 32) (sized 32 param0)) (setvar tmp1 (sha3 (mem (range param1 32)) (sized 32 4)))"
                       " (setmem (range 0 64) (data (sized 32 7) (sized 32 8))) (store 256 0 (add 1 tmp1) 5) (store 256 0 tmp1 6) (stop)}"),
        fn(0x04040404, getters),
    };
    const Value t = carry_keys(fns[0].trace);
    CHECK(t[1] == V("(setvar tmp1 (mem (range param1 32)))"));
    const Analysed a = analyse(fns);
    INFO(text(a, 0));
    CHECK(text(a, 0).find("stor4[_1].field_256 = 5") != std::string::npos);
    CHECK(text(a, 0).find("stor[") == std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: a loops' variable named again by the next loop - each its own values") {
    Fixture f;
    // Foundry's StdInvariant, in every test contract of the npm corpus (2,663 accesses): the first
    // loop's variable walks an array from its data's slot, a constant the compiler hashed, the next
    // loop's of the same name the memory
    const std::string data = "0xd833147d7dc355ba459fc788f669e58cfaf9dc25ddcd0702e87d69c7b5124289";  // keccak(22)
    auto loop = [](const std::string& id, const std::string& body, const std::string& start, const std::string& step) {
        return "(while (lt loop2 3) {" + body + " (continue " + id + " {(setvar loop1 (add " + step + " loop1)) (setvar loop2 (add 1"
               " loop2))})} " + id + " {(setvar loop1 " + start + ") (setvar loop2 0)})";
    };
    const std::string first = loop("loopid1", "(setmem (range (add 160 (mul 32 loop2)) 32) (sized 32 (storage 160 0 loop1)))", data, "1");
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{" + first + " " +
                           loop("loopid2", "(setmem (range (add 96 loop1) 32) (sized 32 (mem (range loop1 32))))", "160", "32") +
                           " (return (mem (range 256 96)))}"),
        // two arrays, one after the other
        fn(0x02020202, "{" + first + " " +
                           loop("loopid2", "(store 160 0 loop1 caller)", "(sha3 (sized 32 23))", "1") + " (return (mem (range 160 96)))}"),
        // (c00157) the index a loop leaves made a slot, the next loop walking from it
        fn(0x07070707, "{(while (lt loop1 3) {(continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)})"
                       " (setvar loop1 (add loop1 (sha3 (sized 32 23)))) (while (lt loop2 (add 9 (sha3 (sized 32 23)))) {(store 160 0 loop2"
                       " caller) (continue loopid2 {(setvar loop2 (add 1 loop2))})} loopid2 {(setvar loop2 loop1)}) (stop)}"),
        // ... read itself, not walked: what the name was before is in what it is
        fn(0x08080808, "{(while (lt loop1 3) {(continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)})"
                       " (setvar loop1 (add loop1 (sha3 (sized 32 23)))) (if param3 {(store 160 0 loop1 caller)} {(store 160 0 (add 1"
                       " loop1) caller)}) (stop)}"),
        // the key's place read through such a variable, set again before the slot is read: the slot
        fn(0x03030303, "{(setvar loop3 param2) (if param3 {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 (add 1 (sha3 (sized 32 loop3)"
                       " (sized 32 4))))))} {(setvar tmp1 (sha3 (sized 32 param1) (sized 32 (add 1 (sha3 (sized 32 loop3) (sized 32"
                       " 4))))))}) (setvar loop3 7) (store 256 0 loop3 1) (store 256 0 tmp1 5) (stop)}"),
        fn(0x04040404, "{(if (lt param0 (storage 256 0 22)) {(return (sized 32 (storage 160 0 (add param0 (sha3 (sized 32 22))))))}"
                       " {(revert None)})}"),
        fn(0x05050505, "{(if (lt param0 (storage 256 0 23)) {(return (sized 32 (storage 160 0 (add param0 (sha3 (sized 32 23))))))}"
                       " {(revert None)})}"),
        fn(0x06060606, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 param0) (sized 32 (add 1 (sha3 (sized 32 param1) (sized 32"
                       " 4))))))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2), text(a, 3), storage_text(*a.layout));
    CHECK(text(a, 0).find("= address(stor22[") == std::string::npos);
    CHECK(text(a, 0).find("stor22[s]") != std::string::npos);
    CHECK(text(a, 0).find("mem[s]") != std::string::npos);
    CHECK(text(a, 0).find("s = 160") != std::string::npos);
    CHECK(text(a, 1).find("stor22[s]") != std::string::npos);
    CHECK(text(a, 1).find("stor23[s] = caller") != std::string::npos);
    CHECK((text(a, 0) + text(a, 1)).find("stor[") == std::string::npos);
    // (the hash the compiler made, as the hash)
    CHECK((text(a, 0) + text(a, 1)).find("0xd833") == std::string::npos);
    CHECK(text(a, 2).find("stor23[t] = caller") != std::string::npos);
    CHECK(text(a, 2).find("s = s\n") == std::string::npos);
    CHECK(text(a, 3).find("stor23[s] = caller") != std::string::npos);
    CHECK(text(a, 3).find("stor23[s + 1] = caller") != std::string::npos);
    CHECK(text(a, 3).find("sha3(") == std::string::npos);
    CHECK(text(a, 4).find("stor[_1] = 5") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: an index of a loop, the next loop's hash by the same name - an index") {
    Fixture f;
    // a deposit tree (c00430's, c00451's): its branch at 51, walked by loop1;
    // the zero hashes' loop after it, `loop1 = keccak(loop1 . loop1)`
    auto fns = [](const std::string& next) {
        return std::vector<FunctionInfo>{
            fn(0x01010101, "{(while (lt loop1 8) {(store 256 0 (add 51 loop1) loop2) (continue loopid1 {(setvar loop1 (add 1 loop1))"
                           " (setvar loop2 (sha3 (sized 32 (storage 256 0 (add 51 loop1))) (sized 32 loop2)))})} loopid1 {(setvar loop1 2)"
                           " (setvar loop2 param0)})" + next + " (stop)}"),
            fn(0x02020202, "{(store 256 0 51 param0) (stop)}"),
        };
    };
    const std::string hashes = " (while (lt loop2 3) {(store 256 0 7 loop1) (continue loopid2 {(setvar loop1 (sha3 (sized 32 loop1) (sized 32"
                               " loop1))) (setvar loop2 (add 1 loop2))})} loopid2 {(setvar loop1 0) (setvar loop2 0)})";
    for (const std::string& next : {std::string(), hashes}) {
        const Analysed a = analyse(fns(next));
        INFO(storage_text(*a.layout), text(a, 0), text(a, 1));
        // (its length by the loop's test: storage/turns.cpp)
        CHECK(storage_text(*a.layout).find("stor51 is uint256[8] at storage 51\n") != std::string::npos);
        CHECK(text(a, 0).find("stor51[s] = t") != std::string::npos);
        CHECK(text(a, 0).find("stor[") == std::string::npos);
        same_runs(a);
    }
    // an index the function reads from the memory: multiplied by an element's size, no pointer (c00159); by a word's
    // elsewhere alone, where nothing else is at the slot - the variable there may be the length of what it walks
    const std::string from = "{(setmem (range 0 32) (sized 32 (calldataload 4))) (setvar tmp1 (mem (range 0 32))) ";
    const Analysed c = analyse({fn(0x01010101, from + "(return (data (sized 32 (storage 256 0 (add 23 (mul 6 tmp1)))) (sized 32 (storage 256"
                                                      " 0 (add 24 (mul 6 tmp1))))))}"),
                                fn(0x02020202, from + "(setmem (range (add 256 (mul 32 tmp1)) 32) (sized 32 (storage 256 0 (add 5 tmp1)))) (return"
                                                      " (mem (range (add 256 (mul 32 tmp1)) 32)))}"),
                                fn(0x03030303, "{(store 256 0 23 param0) (stop)}"),
                                // (a pointer, as far as the code tells: the slot)
                                fn(0x04040404, from + "(return (sized 32 (storage 256 0 (add 7 tmp1))))}"),
                                fn(0x05050505, "{(store 256 0 7 param0) (store 256 0 9 param1) (stop)}"),
                                fn(0x06060606, from + "(setmem (range (add 256 (mul 32 tmp1)) 32) (sized 32 (storage 256 0 (add 9 tmp1)))) (return"
                                                      " (mem (range (add 256 (mul 32 tmp1)) 32)))}")});
    INFO(storage_text(*c.layout), text(c, 0), text(c, 1), text(c, 3), text(c, 5));
    CHECK(text(c, 0).find("return stor23[_1].field_0, stor23[_1].field_256\n") != std::string::npos);
    CHECK(text(c, 1).find("= stor5[_1]") != std::string::npos);
    CHECK(text(c, 3).find("return stor[_1 + 7]") != std::string::npos);
    CHECK(text(c, 5).find("= stor[_1 + 9]") != std::string::npos);
    same_runs(c);
    // a hash in the loop itself: no index of an array there
    const Analysed b = analyse({fn(0x01010101, "{(while (lt loop2 3) {(store 256 0 (add 51 loop1) loop2) (continue loopid1 {(setvar loop1 (sha3"
                                               " (sized 32 loop1) (sized 32 loop1))) (setvar loop2 (add 1 loop2))})} loopid1 {(setvar loop1 0)"
                                               " (setvar loop2 0)}) (stop)}"),
                                fn(0x02020202, "{(store 256 0 51 param0) (stop)}")});
    INFO(storage_text(*b.layout), text(b, 0));
    CHECK(storage_text(*b.layout) == "def storage:\n  stor51 is uint256 at storage 51\n\n");
    same_runs(b);
}

TEST_CASE("r12 storage keys: an element hashed with two keys - one of them the variable's; its slots cleared") {
    Fixture f;
    // c00593: a signing key's slots, keccak(slot . operator . index), the last key's moved to the
    // removed one's place and cleared (`stor[_212 len 5] = 0`, `stor[_212 + 4] = ...`)
    const std::string base = "0xeb2b7ad4d8ce5610cfb46470f03b14c197c2b751077c70209c5d0139f7c79ee9";
    auto element = [&](const std::string& index) { return "(sha3 (sized 32 " + base + ") (sized 32 param0) (sized 32 " + index + "))"; };
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(if (lt param1 param2) {(setvar tmp1 " + element("param2") + ")} {(setvar tmp1 " + element("param1") +
                           ")}) (store 256 0 (add 4 tmp1) 9) (store_range tmp1 3 0) (stop)}"),
        fn(0x02020202, "{(if (lt param2 5) {(return (sized 32 (storage 256 0 (add param2 " + element("param1") + "))))} {(revert None)})}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), storage_text(*a.layout));
    CHECK(text(a, 0).find("_1 = _param3\n") != std::string::npos);
    CHECK(text(a, 0).find("storEB2B[concat(_param1, _1)][4] = 9\n") != std::string::npos);
    CHECK(text(a, 0).find("storEB2B[concat(_param1, _1)][0 len 3] = 0\n") != std::string::npos);
    CHECK(text(a, 0).find("stor[") == std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: variables set to one another - their keys together") {
    Fixture f;
    // FaultDisputeGame's walk of the claims (c00440, c00442, c00491: `_12 = s` on a path, `s =
    // _12` at each turn), and c00154's of its periods (`_33 = sha3(k, 8)`, then `s = _33`)
    const std::string at9 = "(sha3 (sized 32 9))", element = "(add (mul 2 loop2) " + at9 + ")";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(while (lt loop2 3) {(if (storage 8 0 loop1) {(setvar tmp1 loop1)} {(setvar tmp1 " + element + ")})"
                       " (store 256 0 (add 1 tmp1) loop2) (continue loopid1 {(setvar loop1 tmp1) (setvar loop2 (add 1 loop2))})}"
                       " loopid1 {(setvar loop1 (add (mul 2 param0) " + at9 + ")) (setvar loop2 0)}) (store 256 0 loop1 7) (stop)}"),
        fn(0x02020202, "{(setvar tmp1 (sha3 (sized 32 param0) (sized 32 4))) (while (lt loop2 3) {(store 256 0 (add 1 loop1) loop2)"
                       " (continue loopid1 {(setvar loop1 (sha3 (sized 32 (storage 256 0 loop1)) (sized 32 4))) (setvar loop2 (add 1"
                       " loop2))})} loopid1 {(setvar loop1 tmp1) (setvar loop2 0)}) (store 256 0 loop1 7) (stop)}"),
        // a path's value no slot of the place: they stay
        fn(0x03030303, "{(if param1 {(setvar tmp2 param2)} {(setvar tmp2 (sha3 (sized 32 param0) (sized 32 4)))}) (while (lt loop2 3)"
                       " {(store 256 0 (add 1 loop1) loop2) (continue loopid1 {(setvar loop1 (sha3 (sized 32 loop2) (sized 32 4)))"
                       " (setvar loop2 (add 1 loop2))})} loopid1 {(setvar loop1 tmp2) (setvar loop2 0)}) (stop)}"),
        // two places' variables: they stay
        fn(0x05050505, "{(if param1 {(setvar tmp2 (sha3 (sized 32 param2) (sized 32 5)))} {(setvar tmp2 (sha3 (sized 32 param0) (sized 32"
                       " 4)))}) (setvar tmp3 tmp2) (store 256 0 (add 1 tmp3) 5) (stop)}"),
        fn(0x04040404, getters),
        fn(0x06060606, "{(if (lt param0 (storage 256 0 9)) {(return (data (sized 32 (storage 256 0 (add (mul 2 param0) (sha3 (sized 32 9)))))"
                       " (sized 32 (storage 256 0 (add 1 (mul 2 param0) (sha3 (sized 32 9)))))))} {(revert None)})}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2), text(a, 3));
    CHECK(text(a, 0).find("stor[") == std::string::npos);
    CHECK(text(a, 0).find("stor9[_1].field_256 = ") != std::string::npos);
    CHECK(text(a, 0).find("sha3(") == std::string::npos);
    CHECK(text(a, 1).find("stor[") == std::string::npos);
    CHECK(text(a, 1).find("].field_0 = 7") != std::string::npos);
    CHECK(text(a, 1).find("sha3(") == std::string::npos);
    CHECK(text(a, 2).find("s = sha3(t, 4)") != std::string::npos);
    CHECK(text(a, 3).find("stor[_3].field_256 = 5") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: a key read from the memory - by its variable, read once; alone, the word it is") {
    Fixture f;
    const std::string filled = "{(setmem (range 128 64) (data (sized 32 param0) (sized 32 param1))) ";
    const std::string uses = " (store 256 0 (add 1 tmp1) 5) (store 256 0 tmp1 6) (stop)}";
    std::vector<FunctionInfo> fns{
        // an address: 12 zero bytes and the 20 of the word at 128 (c00029's `_455`: a hash the
        // code kept, its key written out at its nine uses)
        fn(0x01010101, filled + "(setvar tmp1 (sha3 (sized 12 0) (mem (range 140 20)) (sized 32 4)))" + uses),
        fn(0x02020202, filled + "(setvar tmp1 (sha3 (mem (range 160 32)) (sized 32 4)))" + uses),
        // no variable: the keys as words
        fn(0x03030303, filled + "(return (data (sized 32 (storage 256 0 (sha3 (sized 12 0) (mem (range 140 20)) (sized 32 4)))) (sized 32"
                                " (storage 256 0 (sha3 (sized 32 (mem (range 160 32))) (sized 32 4))))))}"),
        // (fewer zeroes, or more, than fill a word: bytes, read by several lines)
        fn(0x05050505, filled + "(setvar tmp1 (sha3 (sized 8 0) (mem (range 140 20)) (sized 32 4)))" + uses),
        fn(0x04040404, getters),
        // (c01044) the word as 32 bytes of its own part: a word all the same, no bytes held back
        fn(0x06060606, filled + "(setvar tmp2 (sha3 (sized 32 param2) (sized 32 4))) (setvar tmp1 (sha3 (sized 32 (mem (range 160 32)))"
                                " (sized 32 (add 6 tmp2)))) (store 256 0 tmp1 5) (store 256 0 tmp2 7) (store 256 0 tmp1 6) (stop)}"),
    };
    const Value t = carry_keys(fns[0].trace);
    CHECK(t[1] == V("(setvar tmp1 (mem (range 140 20)))"));
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2), text(a, 3), text(a, 5));
    CHECK(text(a, 5).find("stor[") == std::string::npos);
    CHECK(text(a, 5).find("_1 = mem[160]\n") != std::string::npos);
    CHECK(text(a, 5).find("stor4[_param3].field_1536[_1] = 6") != std::string::npos);
    for (const usize i : {usize(0), usize(1)}) {
        CHECK(text(a, i).find("stor4[_1].field_256 = 5") != std::string::npos);
        CHECK(text(a, i).find("sha3(") == std::string::npos);
    }
    CHECK(text(a, 1).find("_1 = mem[160]\n") != std::string::npos);
    CHECK(text(a, 2).find("stor4[address(mem[128])]") != std::string::npos);
    CHECK(text(a, 2).find("stor4[mem[160]]") != std::string::npos);
    CHECK(text(a, 2).find("concat(") == std::string::npos);
    CHECK(text(a, 3).find("stor[_1].field_256 = 5") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: what a named slot is not worth - a key of bytes at each access, a long hash in other lines") {
    Fixture f;
    // MockContract (gnosis130): `_23 = sha3(mem[p len n], 2)`, five accesses; its answers' slot,
    // sha3(sha3(0x01000.., 0)), in the bounds of a copy
    const std::string bytes = "(sha3 (mem (range 128 param1)) (sized 32 2))", filled = "{(setmem (range 128 64) (data (sized 32 param0)"
                              " (sized 32 param1))) (setvar tmp1 " + bytes + ") ";
    const std::string far = "(sha3 (sized 32 (sha3 (sized 32 0x0100000000000000000000000000000000000000000000000000000000000000)"
                            " (sized 32 3))))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, filled + "(store 256 0 tmp1 65) (return (sized 32 (storage 256 0 tmp1)))}"),
        fn(0x02020202, filled + "(return (sized 32 (storage 256 0 tmp1)))}"),
        fn(0x03030303, "{(if param1 {(setvar tmp1 " + far + ")} {(setvar tmp1 (add param2 " + far + "))}) (store 256 0 tmp1 5) (store"
                       " 256 0 (add 1 tmp1) 6) (return (sized 32 (lt param3 tmp1)))}"),
        fn(0x04040404, "{(if (lt param1 (storage 256 0 (sha3 (sized 32 param0) (sized 32 3)))) {(return (sized 32 (storage 256 0 (add"
                       " param1 (sha3 (sized 32 (sha3 (sized 32 param0) (sized 32 3)))))))) } {(revert None)})}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2));
    CHECK(text(a, 0).find("stor[_1] = 65") != std::string::npos);
    CHECK(text(a, 0).find("return stor[_1]") != std::string::npos);
    // (read once: written there)
    CHECK(text(a, 1).find("return stor2[concat(mem[128 len _param2])]") != std::string::npos);
    CHECK(text(a, 2).find("stor[_1] = 5") != std::string::npos);
    CHECK(text(a, 2).find("_param4 < _1") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: one of two members of a struct - the variable stays, the struct is one") {
    Fixture f;
    // `uint64[] storage fees = mint ? c.mintFees : c.burnFees` (c00986)
    const std::string c = "(sha3 (sized 32 param0) (sized 32 5))";
    const std::string t = "{(if param1 {(setvar tmp1 (add 2 " + c + "))} {(setvar tmp1 (add 4 " + c + "))}) (return (sized 32 (storage 256 0 tmp1)))}";
    CHECK(carry_keys(V(t)) == V(t));
    std::vector<FunctionInfo> fns{fn(0x01010101, t)};
    for (const char* m : {"2", "4"})
        fns.push_back(fn(u32(0x02020202) * u32(fns.size()),
                         "{(if (lt param1 (storage 256 0 (add " + std::string(m) + " " + c + "))) {(return (sized 32 (storage 256 0 (add param1 (sha3"
                         " (sized 32 (add " + m + " " + c + "))))))) } {(revert None)})}"));
    fns.push_back(fn(0x07070707, "{(store 8 0 " + c + " 1) (store 8 8 " + c + " param1) (stop)}"));
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2), text(a, 3));
    CHECK(storage_text(*a.layout).find("stor5 is mapping of struct of 5 slots at storage 5\n") != std::string::npos);
    CHECK(storage_text(*a.layout).find("fixed array") == std::string::npos);
    CHECK(text(a, 0).find("return stor[_1]") != std::string::npos);
    CHECK(text(a, 1).find("return stor5[_param1].field_512[_param2]") != std::string::npos);
    CHECK(text(a, 2).find("return stor5[_param1].field_1024[_param2]") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: a variable that walks an array - the index of its element") {
    Fixture f;
    auto loop = [](const std::string& start, const std::string& step, const std::string& body, const std::string& test) {
        return "{(while " + test + " {" + body + " (continue loopid1 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add " + step +
               " loop2))})} loopid1 {(setvar loop1 0) (setvar loop2 " + start + ")}) (stop)}";
    };
    std::vector<FunctionInfo> fns{
        // structs of two slots, from the first; from an index computed
        fn(0x01010101, loop("(sha3 (sized 32 9))", "2", "(store 256 0 (add 1 loop2) (storage 256 0 loop2))", "(lt loop1 3)")),
        fn(0x02020202, loop("(add 4 (mul 2 param0) (sha3 (sized 32 9)))", "2", "(store 256 0 (add 1 loop2) loop1)", "(lt loop1 3)")),
        // the words of an array declared at a slot, from the second on
        fn(0x03030303, loop("159", "1", "(store 160 0 loop2 caller)", "(lt loop1 8)")),
        fn(0x04040404, "{(if (lt param0 9) {(return (sized 32 (storage 160 0 (add 158 param0))))} {(revert None)})}"),
        // compared with a slot: the index all the same, the slot it is made there
        fn(0x05050505, loop("(sha3 (sized 32 9))", "2", "(store 256 0 (add 1 loop2) 7)", "(lt loop2 (add 4 (sha3 (sized 32 9))))")),
        fn(0x06060606, "{(if (lt param0 (storage 256 0 9)) {(return (data (sized 32 (storage 256 0 (add (mul 2 param0) (sha3 (sized 32 9)))))"
                       " (sized 32 (storage 256 0 (add 1 (mul 2 param0) (sha3 (sized 32 9)))))))} {(revert None)})}"),
        // the index of an array at a constant slot, from the second element on: no slot, it stays
        fn(0x09090909, "{(while (lt loop1 4) {(store 160 0 (add 158 loop1) caller) (store 160 0 (add 258 loop1) caller) (continue"
                       " loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 1)}) (stop)}"),
        // a step the code computes
        fn(0x07070707, loop("(sha3 (sized 32 12))", "param1", "(store 256 0 loop2 loop1)", "(lt loop1 3)")),
        fn(0x08080808, "{(if (lt param0 (storage 256 0 12)) {(return (sized 32 (storage 256 0 (add param0 (sha3 (sized 32 12))))))}"
                       " {(revert None)})}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2), text(a, 4), text(a, 6), text(a, 7), storage_text(*a.layout));
    CHECK(text(a, 0).find("stor9[t].field_256 = stor9[t].field_0") != std::string::npos);
    CHECK(text(a, 0).find("t = t + 1") != std::string::npos);
    CHECK(text(a, 1).find("t = _param1 + 2") != std::string::npos);
    CHECK(text(a, 1).find("stor9[t].field_256 = s") != std::string::npos);
    CHECK(text(a, 2).find("stor158[t + 1] = caller") != std::string::npos);
    CHECK(text(a, 4).find("while 2 * t + sha3(9) < sha3(9) + 4:") != std::string::npos);
    CHECK(text(a, 6).find("stor158[s] = caller") != std::string::npos);
    CHECK(text(a, 6).find("s = 1\n") != std::string::npos);
    CHECK(text(a, 7).find("t = t + _param2") != std::string::npos);
    CHECK(text(a, 7).find("stor12[t] = s") != std::string::npos);
    CHECK(text(a, 4).find("stor9[t].field_256 = 7") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage keys: the key 0 on a path, a param on the other, the slot in a variable - its mapping's key") {
    Fixture f;
    // `_5 = keccak(0 . _8)`, `_5 = keccak(_param2 . _8)` with `_8 = keccak(_param1 . 156)` (c00795: 160 accesses): 0 is no slot there
    const std::string at = "(sha3 (sized 32 param2) (sized 32 (sha3 (sized 32 param0) (sized 32 156))))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(setvar tmp1 (sha3 (sized 32 param0) (sized 32 156))) (if param1 {(setvar tmp2 (sha3 (sized 32 0) (sized 32 tmp1)))}"
                       " {(setvar tmp2 (sha3 (sized 32 param2) (sized 32 tmp1)))}) (store 256 0 (add 1 tmp2) 7) (return (sized 32 (storage 256 0"
                       " tmp2)))}"),
        fn(0x02020202, "{(store 256 0 " + at + " param1) (return (sized 32 (storage 256 0 (add 1 " + at + "))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), storage_text(*a.layout));
    CHECK(text(a, 0).find("sha3(") == std::string::npos);
    CHECK(text(a, 0).find("stor[") == std::string::npos);
    CHECK(text(a, 0).find("_2 = 0\n") != std::string::npos);
    CHECK(text(a, 0).find("stor156[_param1][_2].field_256 = 7") != std::string::npos);
    same_runs(a);
    // (the key a variable, the slot a long constant: the place, not the slot in the variable - c00774's _roleMembers)
    const std::string role = "0x8f8c450dae5029cd48cd91dd9db65da48fb742893edfc7941250f6721d93cbbe";
    const Analysed b = analyse({fn(0x01010101, "{(setvar tmp1 (mem (range 0 32))) (setvar tmp2 (sha3 (sized 32 tmp1) (sized 32 " + role + "))) (store"
                                               " 256 0 tmp2 (add 1 (storage 256 0 tmp2))) (return (sized 32 (storage 256 0 tmp2)))}")});
    INFO(text(b, 0));
    CHECK(text(b, 0).find("stor[") == std::string::npos);
    CHECK(text(b, 0).find("stor8F8C[_1]") != std::string::npos);
    same_runs(b);
}

TEST_CASE("r12 storage keys: one of two mappings by a flag - its element, from the slot the variable holds") {
    Fixture f;
    // `mapping storage votes = kind == 0 ? _votes : _props; votes[user]` (c00809, c01040, c01043, c00614: 340 hashes written out);
    // the element 0 of a mapping in it, 0 no slot (stor0 a mapping hashed key first)
    const std::string count = "(storage 256 0 (sha3 (sized 32 param0) (sized 32 tmp2)))", last = "(sha3 (sized 32 (add -1 " + count + ")) (sized 32 tmp2))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(if param1 {(setvar tmp1 66) (setvar tmp2 65)} {(setvar tmp1 63) (setvar tmp2 7)})"
                       " (store 160 0 (sha3 (sized 32 param0) (sized 32 tmp1)) caller) (store 128 0 " + last + " 5)"
                       " (return (data (sized 32 (storage 128 128 " + last + ")) (sized 32 (storage 256 0 (sha3 (sized 32 0) (sized 32 tmp2))))))}"),
        fn(0x02020202, "{(return (sized 32 (storage 160 0 (sha3 (sized 32 param0) (sized 32 66)))))}"),
        fn(0x03030303, "{(return (sized 32 (storage 160 0 (sha3 (sized 32 param0) (sized 32 63)))))}"),
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 param0) (sized 32 0)))))}"),
        fn(0x06060606, "{(if param1 {(setvar tmp1 65)} {(setvar tmp1 7)}) (setvar tmp2 (sha3 (sized 32 param0) (sized 32 tmp1))) (return (sized 32"
                       " (storage 256 0 (sha3 (sized 32 0) (sized 32 tmp2)))))}"),
        // a mapping that is a member of one of two structs
        fn(0x05050505, "{(if param1 {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 5)))} {(setvar tmp1 (sha3 (sized 32 param0) (sized 32 6)))})"
                       " (store 256 0 (add 2 (sha3 (sized 32 param2) (sized 32 (add 3 tmp1)))) caller) (return (sized 32 (storage 256 0 (add 1"
                       " tmp1))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 4), text(a, 5), storage_text(*a.layout));
    CHECK(text(a, 4).find("return stor[_1][_param1][0]\n") != std::string::npos);
    CHECK(text(a, 0).find("address(stor[_1][_param1]) = caller\n") != std::string::npos);
    CHECK(text(a, 0).find("uint128(stor[_2][stor[_2][_param1] - 1]) = 5\n") != std::string::npos);
    CHECK(text(a, 0).find("return stor[_2][stor[_2][_param1] - 1].field_128, stor[_2][0]\n") != std::string::npos);
    CHECK(text(a, 5).find("stor[_1 + 3][_param3].field_512 = caller\n") != std::string::npos);
    CHECK(text(a, 5).find("return stor[_1].field_256\n") != std::string::npos);
    for (const usize i : {0, 4, 5}) CHECK(text(a, i).find("stor[sha3(") == std::string::npos);
    CHECK(text(a, 1) == "  return stor66[_param1]\n");
    CHECK(text(a, 3) == "  return stor0[_param1]\n");
    same_runs(a);
}

TEST_CASE("r12 storage keys: the element of a mapping a param is the slot of, held in a variable - its members from the param") {
    Fixture f;
    // a library's `reserves[asset].liquidityIndex` (Aave's FlashLoanLogic: 118 of `stor[_352].field_N`)
    const std::string get = "{(setvar tmp1 (sha3 (sized 32 (mask_shl 160 0 0 param1)) (sized 32 param0))) (store 128 0 (add 1 tmp1) 7)"
                            " (if (storage 160 0 (add 4 tmp1)) {(store 256 0 tmp1 9)} {}) (return (sized 32 (storage 128 128 (add 1 tmp1))))}";
    const Analysed a = analyse({fn(0x01010101, get)});
    INFO(text(a, 0));
    CHECK(text(a, 0).find("uint128(stor[_param1][address(_param2)].field_256) = 7\n") != std::string::npos);
    CHECK(text(a, 0).find("if address(stor[_param1][address(_param2)].field_1024):\n") != std::string::npos);
    CHECK(text(a, 0).find("return stor[_param1][address(_param2)].field_384\n") != std::string::npos);
    CHECK(text(a, 0).find("sha3(") == std::string::npos);
    same_runs(a);
    // the key the 20 bytes of an address in the memory, after 12 zeroes, the memory written since: the variable is they
    const Analysed b = analyse({
        fn(0x01010101, "{(setmem (range 128 32) (sized 32 param1)) (setvar tmp1 (sha3 (sized 12 0) (mem (range (add 140 param2) 20)) (sized 32 param0)))"
                       " (setmem (range 128 64) (data (sized 32 7) (sized 32 8))) (store 160 0 (add 4 tmp1) 5) (return (sized 32 (storage 160 0 tmp1)))}"),
        fn(0x02020202, get),
    });
    INFO(text(b, 0));
    CHECK(text(b, 0).find("_1 = address(mem[_param3 + 128])\n") != std::string::npos);
    CHECK(text(b, 0).find("address(stor[_param1][_1].field_1024) = 5\n") != std::string::npos);
    CHECK(text(b, 0).find("return address(stor[_param1][_1])\n") != std::string::npos);
    same_runs(b);
}
