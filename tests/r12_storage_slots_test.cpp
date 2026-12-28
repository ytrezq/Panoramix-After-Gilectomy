// Round 12: what a variable that the accesses take for a slot is set to - a
// storage pointer of the source, an element of one of two mappings by a flag
// (c00413: 2,200 reads of `stor[_24].field_N`, `_24 = sha3(_param1, 3)` on a
// path, `sha3(_param1, 4)` on the other) - as the slot of the place it is,
// `_24 = stor3[_param1].slot` (storage/analyse.cpp, slots_named). Each case
// run by the trace machine, raw and rewritten, and its text by the
// interpreter.
#include "r12_storage_util.hpp"

#include "validate/scan.hpp"
#include "validate/text_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

using namespace pan;
using namespace r12_storage;

namespace {

std::string at(const std::string& key, int slot) { return "(sha3 (sized 32 " + key + ") (sized 32 " + std::to_string(slot) + "))"; }
// the mappings at 3 and 4 of structs of two slots, the array at 9 of three
std::vector<FunctionInfo> places() {
    std::vector<FunctionInfo> fns;
    for (const int s : {3, 4})
        fns.push_back(fn(u32(0x01000000 + s), "{(store 256 0 " + at("param0", s) + " caller) (return (sized 32 (storage 256 0 (add 1 " + at("param0", s) + "))))}"));
    fns.push_back(fn(0x01000009, "{(if (lt param0 (storage 256 0 9)) {(return (data (sized 32 (storage 256 0 (add (mul 3 param0) (sha3 (sized 32 9)))))"
                                 " (sized 32 (storage 256 0 (add 2 (mul 3 param0) (sha3 (sized 32 9)))))))} {(revert None)})}"));
    return fns;
}
Analysed with(const std::string& trace) {
    std::vector<FunctionInfo> fns = places();
    fns.insert(fns.begin(), fn(0x0f0f0f0f, trace));
    return analyse(fns);
}

}  // namespace

TEST_CASE("r12 storage slots: an element of one of two mappings - the slot of each, by its name") {
    Fixture f;
    const Analysed a = with("{(if param1 {(setvar tmp1 " + at("param0", 3) + ")} {(setvar tmp1 " + at("caller", 4) +
                            ")}) (store 256 0 (add 1 tmp1) (storage 256 0 tmp1)) (stop)}");
    INFO(text(a, 0), storage_text(*a.layout));
    CHECK(text(a, 0) == "  if _param2:\n"
                        "      _1 = stor3[_param1].slot\n"
                        "  else:\n"
                        "      _1 = stor4[caller].slot\n"
                        "  stor[_1].field_256 = stor[_1]\n");
    same_runs(a);
    // a member of one, an array's element
    const Analysed b = with("{(if param1 {(setvar tmp1 (add 1 " + at("param0", 3) + "))} {(setvar tmp1 (add (mul 3 param0) (sha3 (sized 32 9))))})"
                            " (store 256 0 tmp1 caller) (stop)}");
    INFO(text(b, 0));
    CHECK(text(b, 0).find("_1 = stor3[_param1].field_256.slot\n") != std::string::npos);
    CHECK(text(b, 0).find("_1 = stor9[_param1].slot\n") != std::string::npos);
    same_runs(b);
    // the mapping of one of two members: the element from there
    const Analysed c = with("{(if param1 {(setvar tmp1 3)} {(setvar tmp1 4)}) (return (sized 32 (storage 256 0 (sha3 (sized 32 param0) (sized 32 tmp1)))))}");
    INFO(text(c, 0));
    CHECK(text(c, 0).find("_1 = stor3.slot\n") != std::string::npos);
    CHECK(text(c, 0).find("_1 = stor4.slot\n") != std::string::npos);
    CHECK(text(c, 0).find("return stor[_1][_param1]\n") != std::string::npos);
    same_runs(c);
}

TEST_CASE("r12 storage slots: a number that may be an index, a hash of no place - as they are") {
    Fixture f;
    // (3 and 4 from 100 on: no variable's slots)
    const Analysed a = with("{(if param1 {(setvar tmp1 3)} {(setvar tmp1 4)}) (return (sized 32 (storage 256 0 (add 100 tmp1))))}");
    INFO(text(a, 0));
    CHECK(text(a, 0).find(".slot") == std::string::npos);
    same_runs(a);
    // (7: no variable there; the other number stays one too)
    const Analysed b = with("{(if param1 {(setvar tmp1 3)} {(setvar tmp1 7)}) (return (sized 32 (storage 256 0 (sha3 (sized 32 param0) (sized 32 tmp1)))))}");
    INFO(text(b, 0));
    CHECK(text(b, 0).find("_1 = 3\n") != std::string::npos);
    CHECK(text(b, 0).find("_1 = 7\n") != std::string::npos);
    same_runs(b);
    // (one of two values the code computes: one a place)
    const Analysed c = with("{(if param1 {(setvar tmp1 param2)} {(setvar tmp1 " + at("param0", 3) + ")}) (return (sized 32 (storage 256 0 tmp1)))}");
    INFO(text(c, 0));
    CHECK(text(c, 0).find("_1 = _param3\n") != std::string::npos);
    CHECK(text(c, 0).find("_1 = stor3[_param1].slot\n") != std::string::npos);
    same_runs(c);
}

TEST_CASE("r12 storage slots: the text's name.slot - the number of the slot") {
    using namespace validate;
    using namespace validate::text;
    const std::string head =
        "def storage:\n"
        "  stor3 is mapping of struct of 2 slots at storage 3\n"
        "  stor5 is uint8 at storage 5\n"
        "  stor5_8 is uint8 at storage 5 offset 8\n"
        "\n";
    Program program = parse(head +
                            "def set(uint256 id): # not payable\n"
                            "  _1 = stor3[id].slot\n"
                            "  stor[_1].field_256 = 7\n"
                            "  return stor5.slot, stor3[id].field_256.slot - _1, stor3[id].field_256\n");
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
    Bytes want;
    for (const Word w : {Word{5}, Word{1}, Word{7}}) append_word(want, w);
    CHECK(r.end.data == want);
    // (inside a slot: no slot of its own)
    Program inner = parse(head + "def set(uint256 id): # not payable\n  return stor5_8.slot\n");
    CHECK(inner.errors.empty());
    Interpreter other(inner);
    State fresh{world, world.contract_address(), Bytes{0x00}};
    CHECK(other.run(fresh, cc).end.status != validate::Status::return_);
}
