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
using namespace r12_storage;
using r12::dump_line;
using r12::MiniDb;
using r12::selector_of;

namespace {

const sigdb::Database* db() {
    static const MiniDb m(dump_line("proposalSnapshot", {"uint256"}) + dump_line("proposalDeadline", {"uint256"}) +
                          dump_line("getReceipt", {"uint256", "address"}) + dump_line("markets", {"address"}) +
                          dump_line("isListed", {"address"}) + dump_line("balanceOf", {"address"}) + dump_line("length", {"uint256"}));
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
