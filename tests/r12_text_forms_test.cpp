// Round 12, package 9: the forms of the text that said something else than the
// line - a conditional call target its function follows (T3: c00549's `static
// call a if c else b.balanceOf(...)`), a conditional before a word of its
// line -, and x ^ (y ^ x), a select whose condition is known (T25).
#include "r8_support.hpp"

#include <string>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "output/output.hpp"
#include "simplify/internal.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"
#include "validate/world.hpp"

#include "validate_test_util.hpp"

using namespace pan;
using namespace r8;

namespace {

std::string E(std::string_view s) { return output::print_exp(V(s)); }
std::string L(std::string_view s) { return output::print_trace(V(s)); }
bool has(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

// cd[68] where cd[4] is 1, else cd[36]: b ^ (c * (a ^ b))
const std::string chosen = "(xor (calldataload 36) (mul (eq (calldataload 4) 1) (xor (calldataload 36) (calldataload 68))))";

}  // namespace

TEST_CASE("r12 text forms: a call's target that is no atom stands in parentheses") {
    Fixture fx;
    REQUIRE(E(chosen) == "cd[68] if cd[4] == 1 else cd[36]");
    const std::string to = "(cd[68] if cd[4] == 1 else cd[36])";
    CHECK(has(L("{(staticcall 1 gas " + chosen + " (sized 4 0x70a08231) (sized 32 5))}"), "static call " + to + ".unknown70a08231(?) with:"));
    CHECK(has(L("{(call 1 gas " + chosen + " 0 (sized 4 0x70a08231) (sized 32 5))}"), "  call " + to + ".unknown70a08231(?) with:"));
    // (a call of no function too: the same target)
    CHECK(has(L("{(call 1 gas " + chosen + " 0 None None)}"), "  call " + to + " with:"));
    CHECK(has(L("{(staticcall 1 gas (mask_shl 160 96 -96 (calldataload 4)) (sized 4 0x70a08231) (sized 32 5))}"),
              "static call (cd[4] >> 96).unknown70a08231(?) with:"));
    // atoms as they were
    CHECK(has(L("{(call 1 gas (mask_shl 160 0 0 (calldataload 4)) 0 (sized 4 0x70a08231) (sized 32 5))}"),
              "  call address(cd[4]).unknown70a08231(?) with:"));
    CHECK(has(L("{(staticcall 1 gas tmp3 (sized 4 0x70a08231) (sized 32 5))}"), "static call _3.unknown70a08231(?) with:"));
}

TEST_CASE("r12 text forms: a conditional before a word of its line stands in parentheses") {
    Fixture fx;
    const std::string to = "(cd[68] if cd[4] == 1 else cd[36])";
    CHECK(has(L("{(call 1 gas 0xdead " + chosen + " None None)}"), "value " + to + " wei"));
    CHECK(has(L("{(setmem (range " + chosen + " 4) (sized 4 7))}"), "mem[" + to + " len 4] = "));
    CHECK(has(L("{(setmem (range " + chosen + " 32) (sized 32 7))}"), "mem[cd[68] if cd[4] == 1 else cd[36]] = 7"));
    CHECK(E("(mem (range 64 " + chosen + "))") == "mem[64 len " + to + "]");
    CHECK(E("(calldata_bytes " + chosen + " 64)") == "call.data[" + to + " len 64]");
    CHECK(has(L("{(log2 (sized 32 1) " + chosen + " " + chosen + ")}"), "log " + to + ": 1, indexed " + to));
}

TEST_CASE("r12 text forms: the call of a conditional target is read back as the call it is") {
    Fixture fx;
    // (as the lines print: the function after the closing parenthesis)
    const auto program = validate::text::parse(
        "def f(uint256 a, address b, address c): # not payable\n"
        "  static call (c if a == 1 else b).balanceOf(address account) with:\n"
        "          gas gas_remaining\n"
        "         args caller\n"
        "  return ext_call.success\n");
    for (const auto& e : program.errors) MESSAGE(e);
    REQUIRE(program.errors.empty());
    validate::SeededWorld world{validate::WorldConfig{.random = false}};
    validate::text::Interpreter interp(program);
    for (const u64 a : {0u, 1u}) {
        validate::State state{world, world.contract_address(), validate::Bytes{0x00}};
        validate::CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        const auto sel = validate::text::selector_of("f(uint256,address,address)");
        for (int i = 3; i >= 0; --i) c.calldata.push_back(std::uint8_t(sel >> (8 * i)));
        for (const u64 w : {a, u64(0x1111), u64(0x2222)}) validate::append_word(c.calldata, w);
        const validate::Effects e = interp.run(state, c);
        std::vector<validate::Word> targets;
        for (const auto& ev : e.events)
            if (const auto* x = std::get_if<validate::ExternalCall>(&ev)) targets.push_back(x->target);
        REQUIRE(targets.size() == 1);
        CHECK(targets[0] == (a == 1 ? 0x2222u : 0x1111u));
    }
}

TEST_CASE("r12 text forms: x ^ (y ^ x) is y") {
    Fixture fx;
    const Value x = V("(calldataload 4)"), y = V("(calldataload 36)"), z = V("(calldataload 68)");
    CHECK(alg::bxor(x, alg::bxor(y, x)) == y);
    CHECK(alg::bxor(x, alg::bxor(x, y)) == y);
    CHECK(alg::bxor(alg::bxor(y, x), x) == y);
    CHECK(alg::bxor(alg::bxor(x, y), x) == y);
    // a select whose condition is known: the arm it gives
    const Value sel = alg::bxor(x, alg::mul(alg::bxor(x, y), V("(eq (calldataload 100) 1)")));
    CHECK(sel.is(Op::XOR));
    CHECK(alg::bxor(x, alg::mul(alg::bxor(x, y), Value::small(1))) == y);
    CHECK(alg::bxor(x, alg::mul(alg::bxor(x, y), Value::small(0))) == x);
    // another word's: as it was
    const Value other = alg::bxor(z, alg::bxor(y, x));
    CHECK(other.is(Op::XOR));
    // on words: the constructor and the EVM's xor
    const Word256 ws[] = {Word256::of(0), Word256::of(1), Word256{{~u64(0), ~u64(0), ~u64(0), ~u64(0)}}, Word256{{5, 0, 7, u64(1) << 63}}};
    for (const Word256& a : ws)
        for (const Word256& b : ws) {
            const Value va = alg::value_of(a), vb = alg::value_of(b);
            CHECK(alg::bxor(va, alg::bxor(vb, va)) == vb);
        }
}
