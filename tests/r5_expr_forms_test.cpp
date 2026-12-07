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

TEST_CASE("r5 expr forms: bytes of memory read one by one and or'ed are the slice mem[a len n]")
{
    Fixture f;
    const std::string b0 = "(mask_shl 8 0 24 (mem (range 160 1)))", b1 = "(mask_shl 8 0 16 (mem (range 161 1)))",
                      b2 = "(mask_shl 8 0 8 (mem (range 162 1)))", b3 = "(mask_shl 8 0 0 (mem (range 163 1)))";
    CHECK(E("(or " + b0 + " " + b1 + " " + b2 + " " + b3 + ")") == "mem[160 len 4]");
    CHECK(E("(or " + b3 + " " + b1 + " " + b0 + " " + b2 + ")") == "mem[160 len 4]");
    CHECK(E("(or " + b2 + " " + b3 + ")") == "mem[162 len 2]");
    // the last byte as it is read
    CHECK(E("(or (mask_shl 8 0 8 (mem (range 162 1))) (mem (range 163 1)))") == "mem[162 len 2]");
    // at a place of the contract's making
    CHECK(E("(or (mask_shl 8 0 8 (mem (range tmp1 1))) (mem (range (add 1 tmp1) 1)))") == "mem[_1 len 2]");
    CHECK(E("(or (mask_shl 8 0 8 (mem (range (add 31 tmp1) 1))) (mem (range (add 32 tmp1) 1)))") == "mem[_1 + 31 len 2]");
    // a test of them
    CHECK(L("{(if (iszero (eq (or " + b0 + " " + b1 + " " + b2 + " " + b3 + ") 1)) {(return (sized 32 1))} {(return (sized 32 2))})}")
              .starts_with("  if mem[160 len 4] != 1:\n"));
    // what they aren't: a gap, the wrong order, bytes of two places, a wider read, a shift that isn't a byte's
    CHECK(E("(or " + b0 + " " + b2 + ")").find("len 4") == std::string::npos);
    CHECK(E("(or (mask_shl 8 0 24 (mem (range 163 1))) " + b1 + ")").find("len 2") == std::string::npos);
    CHECK(E("(or (mask_shl 8 0 8 (mem (range tmp1 1))) (mem (range (add 1 tmp2) 1)))").find("len 2") == std::string::npos);
    CHECK(E("(or (mask_shl 8 0 8 (mem (range 162 2))) (mem (range 163 1)))") != "mem[162 len 2]");
    CHECK(E("(or (mask_shl 8 0 12 (mem (range 162 1))) (mem (range 163 1)))").find("len 2") == std::string::npos);
}

TEST_CASE("r5 expr forms: text_check runs the bytes or'ed and the slice as the same number")
{
    Fixture f;
    Text t(
        "def f(uint256 a): # not payable\n"
        "  mem[96] = a\n"
        "  x = uint8(mem[96 len 1]) << 24 | uint8(mem[97 len 1]) << 16 | uint8(mem[98 len 1]) << 8 | uint8(mem[99 len 1])\n"
        "  return x, x == mem[96 len 4], mem[96 len 4] + 1\n");
    const auto sig = "f(uint256)";
    const validate::Word v = validate::Word{0x11223344} << 224;
    CHECK(t.call(call_data(sig, {v})).end.data == words({0x11223344, 1, 0x11223345}));
}

TEST_CASE("r5 expr forms: a call's long arguments go on in the lines after, aligned, and text_check reads them")
{
    Fixture f;
    auto call = [](int n) {
        std::string items;
        for (int i = 1; i <= n; ++i)
            items += " (sized 32 tmp" + std::to_string(i) + ")";
        return L("{(call 1 (gas 1) 0x1234 0 (sized 4 0x9c1b0423) (data" + items + "))}");
    };
    // under a long line: one line, as before
    const std::string few = call(8);
    CHECK(few.find("args _1, _2, _3, _4, _5, _6, _7, _8\n") != std::string::npos);
    CHECK(std::count(few.begin(), few.end(), '\n') == 3);
    // past it: lines of about 120 columns, each but the last ending with a comma, aligned under the first
    const std::string many = call(120);
    std::vector<std::string> lines;
    for (size_t at = 0, nl; (nl = many.find('\n', at)) != std::string::npos; at = nl + 1)
        lines.push_back(many.substr(at, nl - at));
    REQUIRE(lines.size() > 5);
    CHECK(lines[2].starts_with("      args _1, _2,"));
    for (size_t i = 2; i < lines.size(); ++i) {
        CHECK(lines[i].size() <= 120 + 2);
        CHECK((i + 1 == lines.size()) == !lines[i].ends_with(','));
        if (i > 2)
            CHECK(lines[i].starts_with(std::string(11, ' ') + "_"));
    }
    // the text lexer joins them: the same call
    Text t(
        "def f(uint256 a): # not payable\n"
        "  call a.unknown9c1b0423(?) with:\n"
        "       gas gas_remaining\n"
        "      args a, 1, 2,\n"
        "           3, 4,\n"
        "           a + 5\n"
        "  return return_data.size\n");
    CHECK(t.program.errors.empty());
}
