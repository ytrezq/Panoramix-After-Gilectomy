// Round 12, T28: the members of a struct that are more than words - a
// mapping, an array, a bytes at an offset of a mapping's element, of an
// array's. A place had one type, chosen by a vote of its accesses; what the
// struct holds past the winner was raw - `stor[sha3(k, sha3(id, 5) + 3)]`
// where the text said `stor5 is mapping of struct of 7 slots` (tranche 3:
// c00078's bins, shares and positions, 205 lines; c00029; the sets of
// OpenZeppelin's EnumerableSet, the roles' admins). A type has members now
// (StorageType::members): name[id].field_768[k], the member N / 256 slots
// from the element, declared under its variable. Every case run by the trace
// machine, raw and rewritten; the text's parser and interpreter read them.
#include "r12_storage_util.hpp"

#include "validate/text_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

#include "validate_test_util.hpp"

using namespace pan;
using namespace r12_storage;

TEST_CASE("r12 storage members: mappings and arrays at offsets of a mapping's struct") {
    Fixture f;
    // pools[id]: a word at 0, a mapping at 1, an array of words at 2, a
    // mapping of structs at 3 (its member 1 an address), a bytes at 4
    const std::string pool = "(sha3 (sized 32 param0) (sized 32 5))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (data (sized 32 (storage 256 0 " + pool + ")) (sized 32 (storage 256 0 (sha3 (sized 32 param1)"
                       " (sized 32 (add 1 " + pool + ")))))))}"),
        fn(0x02020202, "{(if (lt param1 (storage 256 0 (add 2 " + pool + "))) {(return (sized 32 (storage 256 0 (add param1 (sha3"
                       " (sized 32 (add 2 " + pool + "))))))) } {(revert None)})}"),
        fn(0x03030303, "{(store 160 0 (add 1 (sha3 (sized 32 param1) (sized 32 (add 3 " + pool + ")))) caller)"
                       " (store 256 0 (sha3 (sized 32 param1) (sized 32 (add 3 " + pool + "))) param2) (stop)}"),
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (length (add 4 " + pool + ")))))}"),
    };
    const Analysed a = analyse(fns);
    CHECK(text(a, 0) == "  return stor5[_param1].field_0, stor5[_param1].field_256[_param2]\n");
    CHECK(text(a, 1).find("require _param2 < stor5[_param1].field_512.length\n") != std::string::npos);
    CHECK(text(a, 1).find("return stor5[_param1].field_512[_param2]") != std::string::npos);
    CHECK(text(a, 2).find("address(stor5[_param1].field_768[_param2].field_256) = caller\n") != std::string::npos);
    CHECK(text(a, 2).find("stor5[_param1].field_768[_param2].field_0 = _param3\n") != std::string::npos);
    CHECK(text(a, 3) == "  return stor5[_param1].field_1024.length\n");
    CHECK(storage_text(*a.layout) == "def storage:\n"
                                     "  stor5 is mapping of struct of 5 slots at storage 5\n"
                                     "    stor5[key].field_256 is mapping of uint256\n"
                                     "    stor5[key].field_512 is array of uint256\n"
                                     "    stor5[key].field_768 is mapping of struct of 2 slots\n"
                                     "    stor5[key].field_1024 is bytes\n"
                                     "\n");
    for (const FunctionInfo& x : a.after) CHECK(!has_op(x.trace, Op::SR));
    same_runs(a);
}

TEST_CASE("r12 storage members: a struct that starts with an array, with a mapping - its type, and the members after it") {
    Fixture f;
    // OpenZeppelin's sets: owner => { values: bytes32[]; positions: mapping } at 222,
    // role => { members: mapping; admin: bytes32 } at 101
    const std::string set = "(sha3 (sized 32 caller) (sized 32 222))", role = "(sha3 (sized 32 param0) (sized 32 101))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(if (storage 256 0 (sha3 (sized 32 param0) (sized 32 (add 1 " + set + ")))) {(revert None)}"
                       " {(store 256 0 (add (storage 256 0 " + set + ") (sha3 (sized 32 " + set + "))) param0)"
                       " (store 256 0 " + set + " (add 1 (storage 256 0 " + set + ")))"
                       " (store 256 0 (sha3 (sized 32 param0) (sized 32 (add 1 " + set + "))) (storage 256 0 " + set + ")) (stop)})}"),
        fn(0x02020202, "{(if (storage 8 0 (sha3 (sized 32 caller) (sized 32 (sha3 (sized 32 (storage 256 0 (add 1 " + role + ")))"
                       " (sized 32 101))))) {(store 8 0 (sha3 (sized 32 param1) (sized 32 " + role + ")) 1) (stop)} {(revert None)})}"),
        fn(0x03030303, "{(return (sized 32 (storage 8 0 (sha3 (sized 32 param1) (sized 32 " + role + ")))))}"),
    };
    const Analysed a = analyse(fns);
    CHECK(text(a, 0) == "  require not stor222[caller].field_256[_param1]\n"
                        "  stor222[caller][stor222[caller].length] = _param1\n"
                        "  stor222[caller].length++\n"
                        "  stor222[caller].field_256[_param1] = stor222[caller].length\n");
    CHECK(text(a, 1).find("stor101[stor101[_param1].field_256][caller]") != std::string::npos);
    CHECK(storage_text(*a.layout) == "def storage:\n"
                                     "  stor101 is mapping of mapping of uint8 at storage 101\n"
                                     "  stor222 is mapping of array of uint256 at storage 222\n"
                                     "    stor222[key].field_256 is mapping of uint256\n"
                                     "\n");
    for (const FunctionInfo& x : a.after) CHECK(!has_op(x.trace, Op::SR));
    same_runs(a);
}

TEST_CASE("r12 storage members: a place that is an array's and a mapping's slot at once - one of them its member 0") {
    Fixture f;
    // a set whose root is keccak(slot . 4 bytes): its values at root + i,
    // their positions at keccak(value . root) (Solady's, tranche 3's c00520:
    // 322 lines of raw positions beside `storA70A[..][0]`)
    const std::string root = "(sha3 (sized 32 0xa70a07defbd4aa681e6834c0c45f48279262d903d23e46456d62b7d6ef638000) (sized 4 0x978aab92))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(if (lt param1 7) {(return (data (sized 32 (storage 256 0 (add param1 " + root + "))) (sized 32 (storage 256 0"
                       " (sha3 (sized 32 param0) (sized 32 " + root + "))))))} {(revert None)})}"),
        fn(0x02020202, "{(store 256 0 (add (storage 256 0 (sha3 (sized 32 param0) (sized 32 " + root + "))) " + root + ") param0)"
                       " (store 256 0 (sha3 (sized 32 param0) (sized 32 " + root + ")) 0) (stop)}"),
        fn(0x03030303, "{(return (sized 32 (storage 160 96 (add 3 " + root + "))))}"),
        fn(0x04040404, "{(if (lt param1 7) {(store 256 0 (add param1 " + root + ") param2) (stop)} {(revert None)})}"),
    };
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2));
    for (const FunctionInfo& x : a.after) CHECK(!has_op(x.trace, Op::SR));
    CHECK(text(a, 0) == "  require _param2 < 7\n"
                        "  return storA70A_root[_param2], storA70A_root.field_0[_param1]\n");
    CHECK(text(a, 2) == "  return storA70A_root[3].field_96\n");
    CHECK(storage_text(*a.layout).find("  storA70A_root is fixed array of 7 struct of 1 slot at storage 0x") != std::string::npos);
    CHECK(storage_text(*a.layout).find("    storA70A_root.field_0 is mapping of uint256\n") != std::string::npos);
    same_runs(a);
    // more of the code reads the positions than the values: the other way round
    fns.push_back(fn(0x05050505, "{(if (storage 256 0 (sha3 (sized 32 caller) (sized 32 " + root + "))) {(stop)} {(store 256 0"
                                 " (sha3 (sized 32 caller) (sized 32 " + root + ")) 1) (stop)})}"));
    const Analysed b = analyse(fns);
    INFO(storage_text(*b.layout), text(b, 0), text(b, 4));
    for (const FunctionInfo& x : b.after) CHECK(!has_op(x.trace, Op::SR));
    CHECK(text(b, 0) == "  require _param2 < 7\n"
                        "  return storA70A_root.field_0[_param2], storA70A_root[_param1]\n");
    CHECK(text(b, 2) == "  return storA70A_root.field_0[3].field_96\n");
    CHECK(storage_text(*b.layout).find("  storA70A_root is mapping of uint256 at storage 0x") != std::string::npos);
    CHECK(storage_text(*b.layout).find("    storA70A_root.field_0 is fixed array of struct of 1 slot\n") != std::string::npos);
    same_runs(b);
}

TEST_CASE("r12 storage members: the element 0 of the mapping at the slot 0 - 64 zero bytes hashed") {
    Fixture f;
    const Analysed a = analyse({fn(0x01010101, "{(return (sized 32 (storage 256 0 (sha3 (sized 64 0)))))}"),
                                fn(0x02020202, "{(store 256 0 (sha3 (sized 32 param0) (sized 32 0)) 5) (stop)}")});
    INFO(text(a, 0), text(a, 1), storage_text(*a.layout));
    CHECK(text(a, 0) == "  return stor0[0]\n");
    CHECK(storage_text(*a.layout) == "def storage:\n  stor0 is mapping of uint256 at storage 0\n\n");
    same_runs(a);
    // (c00128) a mapping in it
    const Analysed b = analyse({fn(0x01010101, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 (sha3 (sized 64 0)))))))}"),
                                fn(0x02020202, "{(store 256 0 (sha3 (sized 32 param1) (sized 32 (sha3 (sized 32 param0) (sized 32 0)))) 5) (stop)}")});
    INFO(text(b, 0), text(b, 1));
    CHECK(text(b, 0) == "  return stor0[0][caller]\n");
    same_runs(b);
}

TEST_CASE("r12 storage members: structs in the array of a struct, and what has no form") {
    Fixture f;
    // orders[id].parts (an array at member 2 of structs of 3 slots), each
    // part's member 1 a mapping; the array's own data written past an offset
    // the code computes from the calldata times 2 - no element of 3 slots -
    // and a hash in the other order, keccak(slot . key), of the member 4: raw
    const std::string order = "(sha3 (sized 32 param0) (sized 32 9))", data = "(sha3 (sized 32 (add 2 " + order + ")))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (data (sized 32 (storage 160 0 (add 2 (mul 3 param1) " + data + "))) (sized 32 (storage 256 0 (sha3"
                       " (sized 32 caller) (sized 32 (add 1 (mul 3 param1) " + data + ")))))))}"),
        fn(0x02020202, "{(store 256 0 (sha3 (sized 32 caller) (sized 32 (add 4 " + order + "))) param1)"
                       " (store 256 0 (sha3 (sized 32 param2) (sized 32 (add 4 " + order + "))) param1)"
                       " (store 256 0 (sha3 (sized 32 (add 4 " + order + ")) (sized 32 caller)) param2) (stop)}"),
    };
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1));
    CHECK(text(a, 0) == "  return address(stor9[_param1].field_512[_param2].field_512), "
                        "stor9[_param1].field_512[_param2].field_256[caller]\n");
    CHECK(text(a, 1).find("stor9[_param1].field_1024[caller] = _param2") != std::string::npos);
    CHECK(storage_text(*a.layout).find("    stor9[key].field_512 is array of struct of 3 slots\n"
                                       "    stor9[key].field_512[i].field_256 is mapping of uint256\n"
                                       "    stor9[key].field_1024 is mapping of uint256\n") != std::string::npos);
    // (the other order: not the member's element - the slot as it is)
    CHECK(has_op(a.after[1].trace, Op::SR));
    same_runs(a);
}

TEST_CASE("r12 storage members: the text says where a member is - parsed and run") {
    Fixture f;
    using namespace validate;
    using namespace validate::text;
    Program program = parse(
        "def storage:\n"
        "  owner is address at storage 0\n"
        "  stor5 is mapping of struct of 5 slots at storage 5\n"
        "    stor5[key].field_256 is mapping of uint256\n"
        "    stor5[key].field_512 is array of struct of 2 slots\n"
        "    stor5[key].field_512[i].field_256 is mapping (slot first) of address\n"
        "    stor5[key].field_1024 is array of uint64\n"
        "  stor6 is uint256 at storage 6\n"
        "\n"
        "def set(uint256 p, uint256 v): # not payable\n"
        "  stor5[p].field_256[v] = 1\n"
        "  stor5[p].field_512.length = 2\n"
        "  stor5[p].field_512[3].field_0 = 3\n"
        "  stor5[p].field_512[3].field_256[v] = 4\n"
        "  stor5[p].field_1024[6] = 5\n"
        "  stor5[p].field_768[v] = 6\n"
        "  stor6 = stor5[p].field_512.length\n");
    for (const auto& e : program.errors) MESSAGE(e);
    CHECK(program.errors.empty());
    REQUIRE(program.storage.size() == 3);
    Interpreter interp(program);
    SeededWorld world{WorldConfig{.random = false}};
    State state{world, world.contract_address(), Bytes{0x00}};
    CallContext cc;
    cc.caller = world.actors().front();
    cc.origin = cc.caller;
    const auto sel = selector_of("set(uint256,uint256)");
    for (int i = 3; i >= 0; --i) cc.calldata.push_back(static_cast<std::uint8_t>(sel >> (8 * i)));
    const Word p = 0x5000, v = 7;
    append_word(cc.calldata, p);
    append_word(cc.calldata, v);
    const auto set = interp.run(state, cc);
    CHECK(set.end.status == Status::stop);
    auto hash = [](std::initializer_list<Word> ws) {
        Bytes out;
        for (const auto& w : ws) append_word(out, w);
        return keccak256(out);
    };
    const Word e = hash({p, 5});
    CHECK(set.storage_diff.at(hash({v, e + 1})) == 1);
    CHECK(set.storage_diff.at(e + 2) == 2);
    const Word part = hash({e + 2}) + 6;
    CHECK(set.storage_diff.at(part) == 3);
    CHECK(set.storage_diff.at(hash({part + 1, v})) == 4);
    CHECK(set.storage_diff.at(hash({e + 4}) + 1) == Word{5} << 128);  // element 6: 4 a slot
    CHECK(set.storage_diff.at(hash({v, e + 3})) == 6);                // (of no type: a mapping's, key first)
    CHECK(set.storage_diff.at(6) == 2);
    // a member of what has none, of a variable the block doesn't declare: errors, not the wrong place
    CHECK(!parse("def storage:\n  a is uint256 at storage 0\n  b[key].field_256 is mapping of uint256\n").errors.empty());
    CHECK(!parse("def storage:\n  a is uint256 at storage 0\n    a[key].field_256 is mapping of uint256\n").errors.empty());
    CHECK(!parse("def storage:\n  a is mapping of uint256 at storage 0\n    a[key].field_8 is mapping of uint256\n").errors.empty());
}
