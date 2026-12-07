// Round 5, package 26: forms of expressions printed as what they are (BUILD.md,
// "A fix's gain kept"): the signed absolute value, the bytes of memory read
// one by one. Each form is printed, then its text is run by the text
// interpreter against the arithmetic it replaces.
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"
#include "validate/world.hpp"

#include "validate_test_util.hpp"

namespace {

struct Fixture {
    pan::Budget budget{pan::Budget::Limits{}};
    std::unique_ptr<pan::Context> ctx;
    std::optional<pan::ContextScope> scope;
    Fixture()
    {
        pan::init();
        budget.attach_thread();
        ctx = pan::Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture()
    {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

std::string E(std::string_view s) { return pan::output::print_exp(pan::V(s)); }
std::string L(std::string_view s) { return pan::output::print_trace(pan::V(s)); }

validate::Bytes call_data(std::string_view signature, std::initializer_list<validate::Word> args)
{
    validate::Bytes out;
    const auto sel = validate::text::selector_of(signature);
    for (int i = 3; i >= 0; --i)
        out.push_back(static_cast<std::uint8_t>(sel >> (8 * i)));
    for (const auto& a : args)
        validate::append_word(out, a);
    return out;
}

validate::Bytes words(std::initializer_list<validate::Word> ws)
{
    validate::Bytes out;
    for (const auto& w : ws)
        validate::append_word(out, w);
    return out;
}

// a text, run in the empty world
struct Text {
    explicit Text(const std::string& text) : program(validate::text::parse(text)), interp(program)
    {
        for (const auto& e : program.errors)
            MESSAGE(e);
        CHECK(program.errors.empty());
    }
    validate::Effects call(validate::Bytes data)
    {
        validate::CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        c.calldata = std::move(data);
        return interp.run(state, c);
    }
    validate::SeededWorld world{validate::WorldConfig{.random = false}};
    validate::State state{world, world.contract_address(), validate::Bytes{0x00}};
    validate::text::Program program;
    validate::text::Interpreter interp;
};

}  // namespace

TEST_CASE("r5 expr forms: x + (x >>' 255) ^ x >>' 255 is abs(x)")
{
    Fixture f;
    CHECK(E("(xor (add tmp1 (sar 255 tmp1)) (sar 255 tmp1))") == "abs(_1)");
    CHECK(E("(xor (sar 255 tmp1) (add tmp1 (sar 255 tmp1)))") == "abs(_1)");
    // a sum is its own terms, then the sign
    CHECK(E("(xor (add tmp1 tmp2 (sar 255 (add tmp1 tmp2))) (sar 255 (add tmp1 tmp2)))") == "abs(_1 + _2)");
    // a product, a cast: whatever the word is
    CHECK(E("(xor (add (mul tmp1 tmp2) (sar 255 (mul tmp1 tmp2))) (sar 255 (mul tmp1 tmp2)))") == "abs(_1 * _2)");
    CHECK(E("(lt 10 (xor (add tmp1 (sar 255 tmp1)) (sar 255 tmp1)))") == "10 < abs(_1)");
    // what it isn't: another word's sign, another shift, other terms
    CHECK(E("(xor (add tmp1 (sar 255 tmp2)) (sar 255 tmp2))").find("abs(") == std::string::npos);
    CHECK(E("(xor (add tmp1 (sar 254 tmp1)) (sar 254 tmp1))").find("abs(") == std::string::npos);
    CHECK(E("(xor (add tmp1 tmp3 (sar 255 tmp1)) (sar 255 tmp1))").find("abs(") == std::string::npos);
    CHECK(E("(xor (add tmp1 (sar 255 tmp1)) (sar 255 tmp2))").find("abs(") == std::string::npos);
}

TEST_CASE("r5 expr forms: text_check reads abs(x) as that arithmetic")
{
    Fixture f;
    Text t(
        "def f(uint256 a): # not payable\n"
        "  return abs(a), a + (a >>′ 255) ^ a >>′ 255, abs(a - 7) + 1\n");
    const auto sig = "f(uint256)";
    const validate::Word two255 = validate::Word{1} << 255;
    auto neg = [](validate::Word x) { return validate::Word{0} - x; };
    CHECK(t.call(call_data(sig, {5})).end.data == words({5, 5, 3}));
    CHECK(t.call(call_data(sig, {neg(5)})).end.data == words({5, 5, 13}));
    CHECK(t.call(call_data(sig, {0})).end.data == words({0, 0, 8}));
    // -2^255 stays 2^255, the words' own arithmetic
    CHECK(t.call(call_data(sig, {two255})).end.data == words({two255, two255, two255 - 6}));
}

