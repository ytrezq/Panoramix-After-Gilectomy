// Round 12: the slots the code computes of constants alone - a namespace's
// base, the hash of a text, the complement of one -, as the numbers they are
// (storage/computed.cpp): c00774 and c00985 hash `lido.StakingRouter
// .routerStorage`, `ondo.rate.limit.storage` at each access (740 raw accesses:
// no mapping was at a mask of a hash), c00123 `matic.network.proxy.owner`.
// Each case run by the trace machine, raw and rewritten, on 16 storage worlds.
#include "r12_storage_util.hpp"

#include "validate/text_parser.hpp"

#include "storage/computed.hpp"

using namespace pan;
using namespace r12_storage;

namespace {

// ERC-7201's own example, and its value there
const std::string kHash = "(sha3 (sized 32 (add -1 (sha3 b\"example.main\"))))", kBase = "(mask_shl 248 8 0 " + kHash + ")";
const std::string kNumber = "0x183a6125c38840424c4a85fa12bab2ab606c4b6d0e7cc73c0c06ba5300eab500";
const std::string kFrom = "# Mask(248, 8, sha3(sha3('example.main') - 1))";

std::string all(const Analysed& a) {
    std::string s = storage_text(*a.layout);
    for (usize i = 0; i < a.after.size(); ++i) s += text(a, i);
    return s;
}

}  // namespace

TEST_CASE("r12 storage computed: a namespace's base hashed at each access - its variables, what it is computed from said") {
    Fixture f;
    const std::string at = "(sha3 (sized 32 param0) (sized 32 (add 1 " + kBase + ")))";
    const Analysed a = analyse({
        fn(0x01010101, "{(return (data (sized 32 (storage 256 0 " + kBase + ")) (sized 32 (storage 64 0 (add 3 " + kBase + "))))) }"),
        fn(0x02020202, "{(store 64 0 (add 3 " + kBase + ") (mask_shl 64 0 0 param0)) (store 160 0 " + at + " (mask_shl 160 0 0 param1))"
                       " (store 256 0 (add 1 " + at + ") param2) (stop)}"),
        // the hash in a variable, its mask in the slots
        fn(0x03030303, "{(setvar tmp1 " + kHash + ") (setvar tmp2 (sha3 (sized 32 param0) (sized 32 (add 1 (mask_shl 248 8 0 tmp1)))))"
                       " (return (data (sized 32 (storage 160 0 tmp2)) (sized 32 (storage 256 0 (add 1 tmp2)))))}"),
    });
    INFO(all(a));
    CHECK(a.layout->vars.at(0).slot == Word256::from_value(V(kNumber)));
    CHECK(storage_text(*a.layout).find("  stor183A is uint256 at storage " + kNumber + "  " + kFrom + "\n") != std::string::npos);
    // (once: the others are those a number past it)
    CHECK(storage_text(*a.layout).find("#", storage_text(*a.layout).find(kFrom) + 1) == std::string::npos);
    CHECK(storage_text(*a.layout).find(kNumber.substr(0, kNumber.size() - 1) + "3\n") != std::string::npos);
    for (usize i = 0; i < 3; ++i) {
        CHECK(text(a, i).find("sha3(") == std::string::npos);
        CHECK(text(a, i).find("stor[") == std::string::npos);
    }
    CHECK(text(a, 2).find("_1 = ") == std::string::npos);
    CHECK(text(a, 2).find("[_param1].field_256") != std::string::npos);
    same_runs(a);
    // no variable at the base: the first says how far past it it is
    const Analysed b = analyse({fn(0x01010101, "{(return (sized 32 (storage 256 0 (add 2 " + kBase + "))))}")});
    CHECK(storage_text(*b.layout).find("  " + kFrom + " + 2\n") != std::string::npos);
    // the declaration parses, the comment nothing of it
    const auto program = validate::text::parse(storage_text(*a.layout) + "def f(): # not payable\n  return stor183A\n");
    for (const auto& e : program.errors) MESSAGE(e);
    CHECK(program.errors.empty());
}

TEST_CASE("r12 storage computed: the hash of a text, minus one or not, the complement of a hash - a slot") {
    Fixture f;
    const Analysed a = analyse({
        fn(0x01010101, "{(return (sized 32 (storage 160 0 (sha3 b\"matic.network.proxy.owner\"))))}"),
        fn(0x02020202, "{(store 160 0 (sha3 b\"matic.network.proxy.owner\") (mask_shl 160 0 0 param0)) (stop)}"),
        fn(0x03030303, "{(return (sized 32 (storage 160 0 (add -1 (sha3 b\"eip1967.proxy.implementation\")))))}"),
        fn(0x04040404, "{(return (sized 32 (storage 160 0 (not (sha3 (sized 32"
                       " 0x79b068f9b079c00932ab348c89f00dce3855a0360decf75df1474e5e0fccf902) (sized 4 0x18fb5864))))))}"),
    });
    INFO(all(a));
    CHECK(all(a).find("stor[") == std::string::npos);
    const std::string s = storage_text(*a.layout);
    CHECK(s.find("  # sha3('matic.network.proxy.owner')\n") != std::string::npos);
    CHECK(s.find("  stor3608 is address at storage 0x360894a13ba1a3210667c828492db98dca3e2076cc3735a920a3ca505d382bbc"
                 "  # sha3('eip1967.proxy.implementation') - 1\n") != std::string::npos);
    CHECK(s.find("  # ~sha3(0x79b068f9b079c00932ab348c89f00dce3855a0360decf75df1474e5e0fccf902, ") != std::string::npos);
    for (usize i = 0; i < 4; ++i) CHECK(text(a, i).find("sha3(") == std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage computed: a mapping's keys, a variable of two hashes - as the code writes them") {
    Fixture f;
    auto of = [](const std::string& key) { return "{(return (sized 32 (storage 256 0 (sha3 (sized 32 " + key + ") (sized 32 5)))))}"; };
    const Analysed a = analyse({
        fn(0x01010101, of("(sha3 b\"MINTER_ROLE\")")),
        fn(0x02020202, of("(mask_shl 32 224 0 (sha3 b\"onERC1155Received(address,address,uint256,uint256,bytes)\"))")),
        fn(0x03030303, of("param0")),
        // one of two by a flag: no number
        fn(0x04040404, "{(if param1 {(setvar tmp1 (sha3 b\"a\"))} {(setvar tmp1 (sha3 b\"b\"))}) (return (sized 32 (storage 256 0 tmp1)))}"),
    });
    INFO(all(a));
    CHECK(text(a, 0) == "  return stor5[sha3('MINTER_ROLE')]\n");
    CHECK(text(a, 1).find("sha3('onERC1155Received") != std::string::npos);
    CHECK(text(a, 3).find("_1 = sha3('a')") != std::string::npos);
    CHECK(text(a, 3).find("return stor[_1]\n") != std::string::npos);
    same_runs(a);
}
