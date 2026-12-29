// Round 12, package 8 (tranche 3's P13, 291 findings): a mapping of structs
// named after the getter of one of its members - Governor's _proposals as
// `proposalSnapshot[id].field_64`, the deadline -. The mapping is named by
// the getter of the whole struct or of an element; the getter of a member
// names the member: `stor1[id].proposalSnapshot`, `stor1[id].proposalDeadline`,
// its bits said in `def storage:`. A getter of an element that a member's own
// mapping holds (getReceipt(id, voter)) names neither.
#include "r12_sigdb_util.hpp"
#include "r12_storage_util.hpp"

#include "validate/scan.hpp"
#include "validate/text_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

using namespace pan;
using namespace r12;
using namespace r12_storage;
using r12::dump_line;
using r12::MiniDb;
using r12::selector_of;

namespace {

const sigdb::Database* db() {
    static const MiniDb m(dump_line("proposalSnapshot", {"uint256"}) + dump_line("proposalDeadline", {"uint256"}) +
                          dump_line("getReceipt", {"uint256", "address"}) + dump_line("markets", {"address"}) +
                          dump_line("isListed", {"address"}) + dump_line("balanceOf", {"address"}) + dump_line("length", {"uint256"}) +
                          dump_line("getOracles", {}) + dump_line("debtPositions", {}) + dump_line("getUserIds", {"address"}) +
                          dump_line("getMarketAssets", {"address"}) + dump_line("accountAssets", {"address", "uint256"}) +
                          dump_line("getAssetsIn", {"address"}) + dump_line("text", {"bytes32", "string"}) + dump_line("modules", {"address"}) +
                          dump_line("getUserPositions", {"address"}) + dump_line("proposalVoteTally", {"uint256"}) +
                          dump_line("voteTallyData", {"uint256", "uint256"}) + dump_line("getSigner", {"address"}) +
                          dump_line("getInstancesForAgentId", {"uint256", "uint256"}) +
                          dump_line("mapServiceAndAgentIdAgentInstances", {"uint256", "uint256"}) + dump_line("tickLower", {}) +
                          dump_line("tickUpper", {}) + dump_line("lastTickOf", {"uint256"}) + dump_line("tickBitmap", {"int16"}) +
                          dump_line("sell", {}) + dump_line("active", {}) + dump_line("oneLeft", {}) + dump_line("exists", {}) +
                          dump_line("getCases", {}) + dump_line("rewardTokens", {}) + dump_line("rain", {}) + dump_line("status", {}));
    return m.db.get();
}

FunctionInfo getter(std::string_view signature, std::string_view trace) {
    FunctionInfo f = fn(selector_of(signature), trace);
    f.getter = f.read_only = true;
    return f;
}

Analysed analysed(std::vector<FunctionInfo> fns) {
    Analysed a;
    a.before = a.after = std::move(fns);
    ContractShared shared;
    shared.db = db();
    std::vector<FunctionInfo> internals;
    a.layout = storage::analyse(a.after, internals, shared);
    return a;
}

std::string named(const Analysed& a, usize i) {
    const output::TraceContext c{&a.after[i], db(), false, a.layout.get(), nullptr};
    return output::print_trace(a.after[i].trace, c);
}

std::string declared(const Analysed& a) {
    output::detail::Out o(false);
    output::detail::storage_block(o, output::detail::contract_names(a.layout.get(), nullptr, db()));
    return o.s;
}

const std::string kProposal = "(sha3 (sized 32 param0) (sized 32 1))";

}  // namespace

TEST_CASE("r12 storage named: the getter of a struct's member names the member, not the mapping") {
    Fixture f;
    const Analysed a = analysed({
        getter("proposalSnapshot(uint256)", "{(return (sized 32 (storage 64 0 " + kProposal + ")))}"),
        getter("proposalDeadline(uint256)", "{(return (sized 32 (storage 64 64 " + kProposal + ")))}"),
        fn(0x03030303, "{(if (lt (storage 64 64 " + kProposal + ") timestamp) {(revert None)} {(store 64 0 " + kProposal + " param1)"
                       " (store 64 64 " + kProposal + " param2) (store 256 0 (add 1 " + kProposal + ") param3) (stop)})}"),
    });
    const std::string t = named(a, 2);
    INFO(t, declared(a));
    // (the getter's param as the database names it)
    CHECK(named(a, 0) == "  return stor1[a].proposalSnapshot\n");
    CHECK(t.find("stor1[_param1].proposalSnapshot = ") != std::string::npos);
    CHECK(t.find("stor1[_param1].proposalDeadline = ") != std::string::npos);
    CHECK(t.find("stor1[_param1].field_256 = _param4") != std::string::npos);
    CHECK(declared(a) == "def storage:\n"
                         "  stor1 is mapping of struct of 2 slots at storage 1\n"
                         "    stor1[key].proposalSnapshot is uint64 at field_0\n"
                         "    stor1[key].proposalDeadline is uint64 at field_64\n"
                         "\n");
    same_runs(a);
}

TEST_CASE("r12 storage named: a struct the code reads one member of, a whole one, a member's mapping") {
    Fixture f;
    // (nothing else of the struct: its getter names the mapping)
    const std::string balance = "(sha3 (sized 32 param0) (sized 32 3))";
    const Analysed one = analysed({
        getter("balanceOf(address)", "{(return (sized 32 (storage 128 64 " + balance + ")))}"),
        fn(0x03030303, "{(store 128 64 " + balance + " param1) (stop)}"),
    });
    INFO(declared(one));
    CHECK(named(one, 0).find("balanceOf[a].field_64") != std::string::npos);
    // the getter of an element the member 5's mapping holds: no name
    const std::string receipt = "(sha3 (sized 32 param1) (sized 32 (add 5 " + kProposal + ")))";
    const Analysed two = analysed({
        getter("getReceipt(uint256,address)", "{(return (data (sized 32 (storage 8 0 " + receipt + ")) (sized 32 (storage 96 16 " +
                                                  receipt + "))))}"),
        fn(0x03030303, "{(store 256 0 (add 2 " + kProposal + ") param1) (stop)}"),
    });
    INFO(declared(two));
    CHECK(declared(two).find("receipt") == std::string::npos);
    CHECK(named(two, 0).find("stor1[a].field_1280[b]") != std::string::npos);
    // (a name that is a place's suffix already names no member)
    const Analysed three = analysed({
        getter("length(uint256)", "{(return (sized 32 (storage 64 0 " + kProposal + ")))}"),
        fn(0x03030303, "{(store 256 0 (add 1 " + kProposal + ") param1) (stop)}"),
    });
    CHECK(named(three, 0).find("uint64(stor1[a].field_0)") != std::string::npos);
    for (const Analysed* a : {&one, &two, &three}) same_runs(*a);
}

TEST_CASE("r12 storage named: the function that returns the struct names the mapping (c00077's getService)") {
    Fixture f;
    // the members through an ABI tuple's encoding (its offset first), before
    // the getter of the mapping's other keys' numbers, which reads one
    const std::string market = "(sha3 (sized 32 param0) (sized 32 21))";
    const Analysed a = analysed({
        getter("isListed(address)", "{(return (sized 32 (bool (storage 8 0 " + market + "))))}"),
        getter("getReceipt(uint256,address)", "{(return (data (sized 32 (storage 256 0 (add 3 " + market + "))) (sized 32 param1)))}"),
        [&] {
            FunctionInfo g = getter("markets(address)", "{(return (data (sized 32 32) (sized 32 (mask_shl 8 0 0 (storage 8 0 " + market +
                                                            "))) (sized 32 (storage 128 128 " + market + ")) (sized 32 (storage 256 0 (add 1 " +
                                                            market + "))) (mem (range 128 64))))}");
            g.getter = false;  // (no storage read alone)
            return g;
        }(),
        fn(0x03030303, "{(store 256 0 (add 1 " + market + ") param1) (store 8 0 " + market + " 1) (stop)}"),
    });
    INFO(declared(a), named(a, 3));
    CHECK(declared(a).find("  markets is mapping of struct of ") != std::string::npos);
    CHECK(declared(a).find("    markets[key].isListed is uint8 at field_0\n") != std::string::npos);
    CHECK(named(a, 3) == "  markets[_param1].field_256 = _param2\n  markets[_param1].isListed = 1\n");
    same_runs(a);
}

TEST_CASE("r12 storage named: the function that returns an array whole names it, the mapping of one too - not a member") {
    Fixture f;
    // (c00898's oracles, c00683's debtPositions, uint32 packed by eight: the encoder's copy one line)
    auto array = [](const std::string& slot, const std::string& cast = "") {
        const std::string data = "(storage_range (sha3 (sized 32 " + slot + ")) (storage 256 0 " + slot + "))";
        return "(arr (storage 256 0 " + slot + ") " + (cast.empty() ? data : "(words " + cast + " " + data + ")") + ")";
    };
    const std::string ids = "(sha3 (sized 32 param0) (sized 32 9))", market = "(sha3 (sized 32 param0) (sized 32 21))";
    const std::string element = "(storage 32 (mask_shl 3 0 5 param0) (add (mask_shl 253 3 -3 param0) (sha3 (sized 32 11))))";
    const Analysed a = analysed({
        getter("getOracles()", "{(return (data " + array("7", "0 160") + "))}"),
        getter("debtPositions()", "{(return (data " + array("11", "5 32") + "))}"),
        getter("getUserIds(address)", "{(return (data " + array(ids) + "))}"),
        // (what the struct of a market holds: no name of the markets')
        getter("getMarketAssets(address)", "{(return (data " + array("(add 2 " + market + ")") + "))}"),
        fn(0x03030303, "{(if (lt param0 (storage 256 0 11)) {(return (sized 32 " + element + "))} {(revert None)})}"),
        fn(0x04040404, "{(store 256 0 (add 1 " + market + ") param1) (store 256 0 " + market + " 1) (stop)}"),
    });
    INFO(declared(a), named(a, 0), named(a, 1), named(a, 2), named(a, 3));
    CHECK(declared(a).find("  oracles is array of address at storage 7\n") != std::string::npos);
    CHECK(declared(a).find("  debtPositions is array of uint32 at storage 11\n") != std::string::npos);
    CHECK(declared(a).find("  userIds is mapping of array of uint256 at storage 9\n") != std::string::npos);
    CHECK(declared(a).find("arketAssets") == std::string::npos);
    CHECK(named(a, 0) == "  return Array(len=oracles.length, data=address[](oracles[0 len oracles.length]))\n");
    CHECK(named(a, 1) == "  return Array(len=debtPositions.length, data=uint32[](packed debtPositions.words[0 len debtPositions.length]))\n");
    CHECK(named(a, 2) == "  return Array(len=userIds[a].length, data=userIds[a][0 len userIds[a].length])\n");
    CHECK(named(a, 4) == "  require _param1 < debtPositions.length\n  return debtPositions[_param1]\n");
    // (the copy alone says the elements' width, the slots cleared or copied whole beside it: c00077's agentIds)
    const Analysed b = analysed({
        getter("debtPositions()", "{(return (data " + array("11", "5 32") + "))}"),
        fn(0x03030303, "{(store_range (sha3 (sized 32 11)) 3 0) (store 256 0 11 0) (stop)}"),
    });
    INFO(declared(b), named(b, 0), named(b, 1));
    CHECK(declared(b).find("  debtPositions is array of uint32 at storage 11\n") != std::string::npos);
    CHECK(named(b, 1).find("debtPositions.words[0 len 3] = 0\n") != std::string::npos);
}

TEST_CASE("r12 storage named: a list by the getter of one of its elements; a string, a struct of strings, one word of two") {
    Fixture f;
    auto at = [](const std::string& key, const std::string& slot) { return "(sha3 (sized 32 " + key + ") (sized 32 " + slot + "))"; };
    auto word = [](const std::string& slot) { return "(storage 256 0 " + slot + ")"; };
    // (encoded: its bytes, and where nothing tells what is after them in the memory, or zeroes put there, those zeroes)
    auto str = [](const std::string& slot, bool zeroes = false) {
        const std::string len = "(storage 256 0 (length " + slot + "))";
        return "(arr " + len + " (mem (range 128 " + len + "))" +
               (zeroes ? " (sized (add (mask_shl 251 5 0 (add 31 " + len + ")) (mul -1 " + len + ")) 0)" : "") + ")";
    };
    // Compound's accountAssets(user, i), getAssetsIn(user): the first one's name, whichever selector is the least
    const std::string assets = at("param0", "8"), element = "(add param1 (sha3 (sized 32 " + assets + ")))";
    // texts[node][key], the key bytes of the calldata; structs of two strings, with a word past them; a list of structs, copied by a loop
    const std::string text = "(sha3 (calldata_bytes 68 (calldataload 36)) (sized 32 " + at("param0", "9") + "))", module = at("param0", "6"),
                      positions = at("param0", "63"), tally = at("param0", "12"), signer = at("param0", "3"), instances = at("param0", "15");
    const Analysed a = analysed({
        getter("getAssetsIn(address)", "{(return (data (arr " + word(assets) + " (storage_range (sha3 (sized 32 " + assets + ")) " + word(assets) + "))))}"),
        getter("accountAssets(address,uint256)", "{(return (sized 32 " + word(element) + "))}"),
        getter("text(bytes32,string)", "{(return (data " + str(text) + "))}"),
        getter("modules(address)", "{(return (data " + str(module, true) + " " + str("(add 1 " + module + ")", true) +
                                       " (sized 32 (storage 8 0 (add 2 " + module + ")))))}"),
        getter("getUserPositions(address)", "{(return (data (arr " + word(positions) + " (mem (range 128 (mul 64 " + word(positions) + "))))))}"),
        // (c00077: a list beside its length is one part, the list: after the getter of one of its elements too)
        getter("getInstancesForAgentId(uint256,uint256)", "{(return (data (sized 32 " + word(instances) + ") (arr " + word(instances) +
                                                              " (storage_range (sha3 (sized 32 " + instances + ")) " + word(instances) + "))))}"),
        getter("mapServiceAndAgentIdAgentInstances(uint256,uint256)", "{(return (sized 32 " + word("(add param1 (sha3 (sized 32 " + instances + ")))") + "))}"),
        // a struct of two mappings and a word: the getter of the word is the whole struct's; one that returns the mappings' too
        getter("proposalVoteTally(uint256)", "{(return (sized 32 " + word("(add 2 " + tally + ")") + "))}"),
        getter("voteTallyData(uint256,uint256)", "{(return (data (sized 32 " + word(at("param1", tally)) + ") (sized 32 " +
                                                     word(at("param1", "(add 1 " + tally + ")")) + ") (sized 32 " + word("(add 2 " + tally + ")") + ")))}"),
        // (Agreement's: a word, and what it says of it)
        getter("getSigner(address)", "{(return (data (sized 32 " + word(signer) + ") (sized 32 (lt " + word(signer) + " (storage 256 0 1)))))}"),
        fn(0x03030303, "{(if (lt param1 " + word(positions) + ") {(return (sized 32 (storage 256 0 (add 1 (mul 2 param1) (sha3 (sized 32 " + positions +
                           "))))))} {(revert None)})}"),
    });
    INFO(declared(a), named(a, 6));
    const std::string d = declared(a);
    CHECK(d.find("  mapServiceAndAgentIdAgentInstances is mapping of array of uint256 at storage 15\n") != std::string::npos);
    CHECK(d.find("  accountAssets is mapping of array of uint256 at storage 8\n") != std::string::npos);
    CHECK(d.find("  text is mapping of mapping of bytes at storage 9\n") != std::string::npos);
    CHECK(d.find("  modules is mapping of ") != std::string::npos);
    CHECK(d.find("  userPositions is mapping of array of struct of 2 slots at storage 63\n") != std::string::npos);
    CHECK(d.find("  proposalVoteTally is mapping of struct of 3 slots at storage 12\n") != std::string::npos);
    CHECK(d.find("  signer is mapping of uint256 at storage 3\n") != std::string::npos);
}

TEST_CASE("r12 storage named: the getter of a signed value of fewer bits") {
    Fixture f;
    // `int24 public tickLower, tickUpper` in one slot (c00093's nine, c00987, c00603): read as its bits, or masked of the word
    const std::string at = "(sha3 (sized 32 param0) (sized 32 4))";
    const Analysed a = analysed({
        getter("tickLower()", "{(return (sized 32 (signextend 2 (storage 24 0 2))))}"),
        getter("tickUpper()", "{(return (sized 32 (signextend 2 (mask_shl 24 24 -24 (storage 256 0 2)))))}"),
        getter("lastTickOf(uint256)", "{(return (sized 32 (signextend 2 (storage 24 0 " + at + "))))}"),
        fn(0x03030303, "{(store 24 0 2 (mask_shl 24 0 0 param0)) (store 24 24 2 (mask_shl 24 0 0 param1)) (stop)}"),
    });
    INFO(declared(a), named(a, 1), named(a, 3));
    const std::string d = declared(a);
    CHECK(d.find("  tickLower is uint24 at storage 2\n") != std::string::npos);
    CHECK(d.find("  tickUpper is uint24 at storage 2 offset 24\n") != std::string::npos);
    CHECK(d.find("  lastTickOf is mapping of uint24 at storage 4\n") != std::string::npos);
    CHECK(named(a, 1) == "  return int24(tickUpper)\n");
    CHECK(named(a, 3).find("  tickUpper = uint24(_param2)\n") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage named: the getter of a truth value kept in a word; of a mapping by a signed key") {
    Fixture f;
    const std::string sell = "0x656de32df98753b07482576beb0d00a6b949ebf84c066c765f54f26725221bb6";
    const Analysed a = analysed({
        // Harvest's strategies: `getBoolean(_SELL_SLOT)`, `getUint256(slot) == 1`; the same of `!= 0`
        getter("sell()", "{(return (sized 32 (eq 1 (storage 256 0 " + sell + "))))}"),
        getter("active()", "{(return (sized 32 (bool (storage 256 0 20))))}"),
        // (of a count, of an owner: what is said of them, not they)
        getter("oneLeft()", "{(return (sized 32 (eq 1 (storage 256 0 21))))}"),
        getter("exists()", "{(return (sized 32 (bool (storage 256 0 22))))}"),
        getter("tickBitmap(int16)", "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (signextend 1 (mask_shl 16 0 0 param0))) (sized 32 6)))))}"),
        fn(0x03030303, "{(store 256 0 " + sell + " (bool param0)) (store 256 0 20 (iszero param0)) (store 256 0 21 (add -1 (storage 256 0 21)))"
                       " (store 256 0 22 param1) (stop)}"),
        fn(0x04040404, "{(store 256 0 " + sell + " 1) (store 256 0 20 0) (stop)}"),
    });
    const std::string d = declared(a);
    INFO(d, named(a, 0), named(a, 5));
    CHECK(d.find("  sell is uint256 at storage " + sell + "\n") != std::string::npos);
    CHECK(d.find("  active is uint256 at storage 20\n") != std::string::npos);
    CHECK(d.find("  stor21 is uint256 at storage 21\n") != std::string::npos);
    CHECK(d.find("  stor22 is uint256 at storage 22\n") != std::string::npos);
    CHECK(d.find("  tickBitmap is mapping of uint256 at storage 6\n") != std::string::npos);
    CHECK(named(a, 0) == "  return 1 == sell\n");
    CHECK(named(a, 5).find("  sell = bool(_param1)\n") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage named: the function that returns an array in its place whole names it") {
    Fixture f;
    auto whole = [](std::string_view signature, const std::string& trace) {
        FunctionInfo g = getter(signature, trace);
        g.getter = false;  // (no one word of the storage)
        return g;
    };
    const Analysed a = analysed({
        // (c00776's getCases, an array the code indexes; its rain, one copied only)
        whole("getCases()", "{(return (storage_range 51 4))}"),
        fn(0x02020202, "{(if (lt param0 4) {(return (sized 32 (storage 256 0 (add 51 param0))))} {(revert None)})}"),
        whole("rain()", "{(return (storage_range 60 6))}"),
        // (a list after its length)
        whole("rewardTokens()", "{(if (lt (storage 256 0 40) 8) {(return (data (sized 32 32) (arr (storage 256 0 40) (words 0 160"
                                " (storage_range 41 (storage 256 0 40))))))} {(revert None)})}"),
        // (one beside another variable's word: neither's getter; the first two of three)
        whole("status()", "{(return (data (sized 32 (storage 256 0 7)) (storage_range 70 2)))}"),
        whole("active()", "{(return (storage_range 80 2))}"),
        fn(0x07070707, "{(store_range 80 3 0) (stop)}"),
        fn(0x08080808, "{(return (storage_range 80 3))}"),
    });
    INFO(declared(a), named(a, 0), named(a, 1), named(a, 3), named(a, 4));
    CHECK(declared(a).find("  cases is uint256[4] at storage 51\n") != std::string::npos);
    CHECK(declared(a).find("  rain is uint256[6] at storage 60\n") != std::string::npos);
    CHECK(declared(a).find("  rewardTokens is fixed array of address at storage 41\n") != std::string::npos);
    CHECK(declared(a).find("  stor70 is uint256[2] at storage 70\n") != std::string::npos);
    CHECK(declared(a).find("status") == std::string::npos);
    CHECK(declared(a).find("  stor80 is uint256[3] at storage 80\n") != std::string::npos);
    CHECK(declared(a).find("active") == std::string::npos);
    CHECK(named(a, 0) == "  return cases[0 len 4]\n");
    CHECK(named(a, 1).find("return cases[_param1]\n") != std::string::npos);
    CHECK(named(a, 3).find("address[](rewardTokens[0 len stor40])") != std::string::npos);
    CHECK(named(a, 4).find("stor70[0 len 2]") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage named: a named member in a text - the bits its line says") {
    using namespace validate;
    using namespace validate::text;
    const std::string head =
        "def storage:\n"
        "  stor1 is mapping of struct of 2 slots at storage 1\n"
        "    stor1[key].start is uint64 at field_0\n"
        "    stor1[key].proposer is address at field_64\n"
        "    stor1[key].votes is uint128 at field_256\n"
        "\n";
    Program program = parse(head +
                            "def set(uint256 id): # not payable\n"
                            "  stor1[id].start = 0x1ffffffffffffffff\n"
                            "  stor1[id].proposer = caller\n"
                            "  stor1[id].votes += 5\n"
                            "  return stor1[id].start, stor1[id].proposer, stor1[id].votes, stor1[id].field_256\n");
    for (const auto& e : program.errors) MESSAGE(e);
    CHECK(program.errors.empty());
    Interpreter interp(program);
    SeededWorld world{WorldConfig{.random = false}};
    State state{world, world.contract_address(), Bytes{0x00}};
    CallContext cc;
    cc.caller = world.actors().front();
    cc.origin = cc.caller;
    const auto sel = validate::text::selector_of("set(uint256)");
    for (int i = 3; i >= 0; --i) cc.calldata.push_back(static_cast<std::uint8_t>(sel >> (8 * i)));
    append_word(cc.calldata, 9);
    const auto r = interp.run(state, cc);
    REQUIRE(r.end.status == validate::Status::return_);
    Bytes want, key;
    for (const Word w : {Word{0xffffffffffffffffull}, cc.caller, Word{5}, Word{5}}) append_word(want, w);
    CHECK(r.end.data == want);
    append_word(key, 9);
    append_word(key, 1);
    CHECK(r.storage_diff.at(keccak256(key)) == (cc.caller << 64 | Word{0xffffffffffffffffull}));
    // a member no line says, a line of no bits
    CHECK(!parse(head + "def f(): # not payable\n  return stor1[5].deadline\n").errors.empty());
    CHECK(!parse("def storage:\n  a is mapping of uint256 at storage 0\n    a[key].b is uint64 at place_3\n").errors.empty());
}
