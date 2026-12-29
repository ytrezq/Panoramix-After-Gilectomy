// Round 5, package 15: forms of expressions the review of tranche 2 found
// unreadable, each printed as the exact form it is (BUILD.md, "A fix's gain
// kept": what fails when the fix is undone), a test case per form.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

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

}  // namespace

TEST_CASE("r5 forms: the bytes of a number written to fewer than 32 bytes of memory - a selector in hex")
{
    Fixture f;
    CHECK(L("{(setmem (range 64 4) (sized 4 2835717307))}") == "  mem[64 len 4] = 0xa9059cbb\n");
    CHECK(L("{(setmem (range tmp1 4) (sized 4 0x095ea7b3))}") == "  mem[_1 len 4] = 0x095ea7b3\n");
    CHECK(L("{(setmem (range 64 4) 0x23b872dd)}") == "  mem[64 len 4] = 0x23b872dd\n");
    CHECK(L("{(setmem (range 11 1) (sized 1 255))}") == "  mem[11 len 1] = 0xff\n");
    CHECK(L("{(setmem (range 64 4) (sized 4 0))}") == "  mem[64 len 4] = 0\n");
    // text, as Bytes(n, v) shows it
    CHECK(L("{(setmem (range 64 9) (sized 9 0x616374696f6e4b6579))}") == "  mem[64 len 9] = 'actionKey'\n");
    // a word, as it was
    CHECK(L("{(setmem (range 64 32) 2835717307)}") == "  mem[64] = 2835717307\n");
}

TEST_CASE("r5 forms: a branchless select b ^ (c * (a ^ b)), c 0 or 1, is a if c else b")
{
    Fixture f;
    // min and max: c orders a and b (unsigned; strict or not, the same)
    CHECK(E("(xor tmp2 (mul (lt tmp1 tmp2) (xor tmp1 tmp2)))") == "min(_1, _2)");
    CHECK(E("(xor (mul (xor tmp2 tmp1) (le tmp1 tmp2)) tmp2)") == "min(_1, _2)");
    CHECK(E("(xor tmp2 (mul (gt tmp1 tmp2) (xor tmp1 tmp2)))") == "max(_1, _2)");
    CHECK(E("(xor tmp2 (mul (iszero (lt tmp1 tmp2)) (xor tmp1 tmp2)))") == "max(_1, _2)");
    CHECK(E("(xor tmp2 (mul (lt tmp2 tmp1) (xor tmp1 tmp2)))") == "max(_1, _2)");
    // any other condition: python's conditional expression
    CHECK(E("(xor tmp2 (mul (slt tmp1 tmp2) (xor tmp1 tmp2)))") == "_1 if _1 <′ _2 else _2");
    CHECK(E("(xor tmp2 (mul (bool tmp3) (xor tmp1 tmp2)))") == "_1 if _3 else _2");
    CHECK(E("(xor tmp2 (mul (lt tmp3 tmp4) (xor tmp1 tmp2)))") == "_1 if _3 < _4 else _2");
    // a product of bools: all of them hold
    CHECK(E("(xor tmp2 (mul (bool tmp3) (iszero tmp4) (xor tmp1 tmp2)))") == "_1 if _3 and not _4 else _2");
    // a = 0: b ^ (b * c)
    CHECK(E("(xor tmp1 (mul tmp1 (sgt 0 tmp1)))") == "0 if 0 >′ _1 else _1");
    // two numbers: b ^ (k * c) is b ^ k where c holds (a panic code)
    CHECK(E("(xor 17 (mul 3 (iszero tmp1)))") == "18 if not _1 else 17");
    // a bit (x % 2) is 0 or 1 too
    CHECK(E("(xor 0x0100000000000000000000000000000000 (mul 0x01fffcb933bd6fad37aa2d162d1a594001 "
            "(mask_shl 1 0 0 tmp1)))") ==
          "0xfffcb933bd6fad37aa2d162d1a594001 if _1 % 2 else 0x0100000000000000000000000000000000");
    // in an expression: python's precedences (the lowest of all)
    CHECK(E("(add 1 (xor tmp2 (mul (slt tmp1 tmp2) (xor tmp1 tmp2))))") == "(_1 if _1 <′ _2 else _2) + 1");
    CHECK(E("(add 1 (xor tmp2 (mul (lt tmp1 tmp2) (xor tmp1 tmp2))))") == "min(_1, _2) + 1");
    // nested: the else arm goes right
    CHECK(E("(xor tmp3 (mul (bool tmp4) (xor tmp3 (xor tmp2 (mul (bool tmp5) (xor tmp1 tmp2))))))") ==
          "(_1 if _5 else _2) if _4 else _3");
    // its zero tests: b == c * (a ^ b), its truth
    CHECK(E("(eq tmp2 (mul (lt tmp1 tmp2) (xor tmp1 tmp2)))") == "min(_1, _2) == 0");
    CHECK(E("(iszero (eq tmp2 (mul (lt tmp1 tmp2) (xor tmp1 tmp2))))") == "min(_1, _2) != 0");
    CHECK(L("{(if (xor tmp2 (mul (bool tmp3) (xor tmp1 tmp2))) {(return (sized 32 1))} {(return (sized 32 2))})}")
              .starts_with("  if (_1 if _3 else _2) != 0:\n"));
    // a select of two selectors (c00974's sellBase / sellQuote), in a write and in Bytes(4, ...)
    CHECK(L("{(setmem (range 64 4) (xor 0xbd6015b4 (mul 0x60f3e02e (bool tmp1))))}") ==
          "  mem[64 len 4] = 0xdd93f59a if _1 else 0xbd6015b4\n");
    CHECK(E("(sized 4 (xor 0xbd6015b4 (mul 0x60f3e02e (bool tmp1))))") == "Bytes(4, 0xdd93f59a if _1 else 0xbd6015b4)");
    // not a select: c not 0 or 1, a constant factor, no b in the xor
    CHECK(E("(xor tmp2 (mul tmp3 (xor tmp1 tmp2)))") == "_2 ^ _3 * (_1 ^ _2)");
    CHECK(E("(xor tmp2 (mul 2 (lt tmp1 tmp2) (xor tmp1 tmp2)))").find(" if ") == std::string::npos);
    CHECK(E("(xor tmp2 (mul (lt tmp1 tmp2) (xor tmp1 tmp3)))").find(" if ") == std::string::npos);
    // an arm that may revert (a SafeMath check): python's select runs one
    // arm, the bytecode's both - left as its arithmetic
    const std::string sm = E("(xor tmp2 (mul (lt tmp1 tmp2) (xor (safemath 0 tmp1 tmp3) tmp2)))");
    CHECK(sm.find(" if ") == std::string::npos);
    CHECK(sm.find("min(") == std::string::npos);
    // min(a, b) runs both arms, as the bytecode: one of them may revert
    CHECK(E("(xor 1000 (mul (lt (safemath 0 tmp1 tmp3) 1000) (xor 1000 (safemath 0 tmp1 tmp3))))") ==
          "min(SafeMath.f0(_1, _3), 1000)");
    CHECK(E("(xor (safemath 0 tmp2 tmp3) (mul (lt (safemath 0 tmp1 tmp3) (safemath 0 tmp2 tmp3)) "
            "(xor (safemath 0 tmp2 tmp3) (safemath 0 tmp1 tmp3))))")
              .find("min(") == std::string::npos);
}

namespace {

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

TEST_CASE("r5 forms: text_check reads python's conditional expression - a if c else b")
{
    Text t(
        "def f(uint256 a, uint256 b): # not payable\n"
        "  x = a if b else 7\n"
        "  y = (a if b == 1 else 5 if b == 2 else 9) + 1\n"
        "  z = min(a if b else 3, 4)\n"
        "  if (a if b else 0) > 2:\n"
        "      return x, y, z, 1\n"
        "  return x, y, z, 0\n");
    const auto sig = "f(uint256,uint256)";
    CHECK(t.call(call_data(sig, {10, 1})).end.data == words({10, 11, 4, 1}));
    CHECK(t.call(call_data(sig, {10, 2})).end.data == words({10, 6, 4, 1}));
    CHECK(t.call(call_data(sig, {10, 0})).end.data == words({7, 10, 3, 0}));
    // the forms the printer makes: a 4-byte select written to memory, a range check
    Text u(
        "def g(uint256 a, uint256 b): # not payable\n"
        "  mem[64 len 4] = 0xdd93f59a if b else 0xbd6015b4\n"
        "  mem[96] = a\n"
        "  require mem[96] == address(mem[96])\n"
        "  return mem[64 len 4] == 0xdd93f59a, mem[64 len 4] != 0xbd6015b4, mem[64 len 4]\n");
    const auto sig2 = "g(uint256,uint256)";
    const validate::Bytes sell_quote{0xdd, 0x93, 0xf5, 0x9a}, sell_base{0xbd, 0x60, 0x15, 0xb4};
    validate::Bytes r1 = words({1, 1}), r0 = words({0, 0});
    r1.insert(r1.end(), sell_quote.begin(), sell_quote.end());
    r0.insert(r0.end(), sell_base.begin(), sell_base.end());
    CHECK(u.call(call_data(sig2, {5, 1})).end.data == r1);
    CHECK(u.call(call_data(sig2, {5, 0})).end.data == r0);
    CHECK(u.call(call_data(sig2, {validate::Word{1} << 160, 0})).end.status == validate::Status::revert);
    // an if without its else, an else without its if: the line's error
    const auto p = validate::text::parse(
        "def h(uint256 a, uint256 b): # not payable\n  x = a if b\n  y = a else b\n  z = (a if b) + 1\n  return 1\n");
    CHECK(p.errors.size() == 3);
}

TEST_CASE("r5 forms: a range check of a word read in bytes is the comparison it is")
{
    Fixture f;
    // -2^160, -2^248, -2^224 and powers of two as words
    const std::string NEG160 = "0xffffffffffffffffffffffff" + std::string(40, '0');
    const std::string NEG248 = "0xff" + std::string(62, '0');
    const std::string NEG224 = "0xffffffff" + std::string(56, '0');
    const std::string P160 = "0x1" + std::string(40, '0');
    const std::string P168 = "0x1" + std::string(42, '0');
    const std::string P224 = "0x1" + std::string(56, '0');
    // k * S == 0, S the top m bytes of the word W: W < 2^(256 - 8m)
    CHECK(L("{(require (iszero (mul " + NEG160 + " (returndata_bytes 1 0 12))))}") ==
          "  require ext_call.return_data[0] == address(ext_call.return_data[0])\n");
    CHECK(L("{(require (iszero (mul " + P160 + " (mem (range tmp1 12)))))}") ==
          "  require mem[_1] == address(mem[_1])\n");
    CHECK(L("{(require (iszero (mul 256 (mem (range (add 64 tmp1) 31)))))}") ==
          "  require mem[_1 + 64] == uint8(mem[_1 + 64])\n");
    CHECK(L("{(require (iszero (mul 4294967296 (returndata_bytes 1 32 28))))}") ==
          "  require ext_call.return_data[32] == uint32(ext_call.return_data[32])\n");
    CHECK(L("{(require (iszero (mul 0x100000000000000000000 (mem (range tmp1 22)))))}") ==
          "  require mem[_1] == uint80(mem[_1])\n");
    // its truth
    CHECK(L("{(if (mul 256 (mem (range tmp1 31))) {(return (sized 32 1))} {(return (sized 32 2))})}")
              .starts_with("  if mem[_1] != uint8(mem[_1]):\n"));
    // a word at a place that reads long (named twice): the slice's own test
    CHECK(L("{(require (iszero (mul 0x100000000000000000000 (mem (range (add 192 (mask_shl 251 5 0 (add 31 tmp2)) "
            "(mask_shl 251 5 0 (add 31 tmp3))) 22)))))}") == "  require not mem[ceil32(_2) + ceil32(_3) + 192 len 22]\n");
    // a few bytes (a bytesN, not a number's range): their own test
    CHECK(L("{(require (iszero (mul " + NEG248 + " (mem (range tmp1 1)))))}") == "  require not mem[_1 len 1]\n");
    // more factors 2 than the slice's room: k * S is 0 for other S too
    CHECK(L("{(require (iszero (mul " + P168 + " (mem (range tmp1 12)))))}").find("address(") == std::string::npos);
    // a slice at the top of a word compared with a constant: the slice and its bytes
    CHECK(E("(eq (mul " + P224 + " (mem (range tmp1 4))) 0x150b7a02" + std::string(56, '0') + ")") ==
          "mem[_1 len 4] == 0x150b7a02");
    CHECK(E("(iszero (eq (mul " + P224 + " (mem (range tmp1 4))) 0x150b7a02" + std::string(56, '0') + "))") ==
          "mem[_1 len 4] != 0x150b7a02");
    // -2^248 * S == 0xc3 << 248: S == -0xc3 mod 256
    CHECK(E("(eq (mul " + NEG248 + " (mem (range tmp1 1))) 0xc3" + std::string(62, '0') + ")") ==
          "mem[_1 len 1] == 0x3d");
    // two slices at the top of their words compared: their difference's zero test
    CHECK(L("{(require (iszero (add (mul " + NEG224 + " (mem (range tmp1 4))) (mul " + P224 +
            " (mem (range tmp2 4))))))}") == "  require mem[_2 len 4] == mem[_1 len 4]\n");
    CHECK(L("{(if (add (mul " + P224 + " (mem (range tmp1 4))) (mul " + NEG224 +
            " (mem (range tmp2 4)))) {(return (sized 32 1))} {(return (sized 32 2))})}")
              .starts_with("  if mem[_1 len 4] != mem[_2 len 4]:\n"));
    // a constant with other bits: never equal - left as it is
    CHECK(E("(eq (mul " + P224 + " (mem (range tmp1 4))) 0x150b7a02" + std::string(55, '0') + "1)")
              .starts_with("mem[_1 len 4] << 224 == "));
}

TEST_CASE("r5 forms: a zero test of a negated sum on the sum")
{
    Fixture f;
    // -a - b is nonzero exactly when a + b is (c00627: the bytecode tests 0 - x)
    CHECK(L("{(if (add (mul -1 tmp1) (mul -1 tmp2)) {(return (sized 32 1))} {(return (sized 32 2))})}")
              .starts_with("  if _1 + _2:\n"));
    CHECK(L("{(require (iszero (add (mul -1 tmp1) (mul -1 tmp2))))}") == "  require not _1 + _2\n");
    // (r12) a difference tested is a comparison
    CHECK(L("{(require (add 1 (mul -1 tmp1) tmp2))}") == "  require _1 != _2 + 1\n");
    CHECK(L("{(require (mul -1 tmp1))}") == "  require _1\n");
    // a value, not a truth: as it is; an operand of an and (a divisor's
    // test, `y / (-a - b) and -a - b`): as the divisor
    CHECK(E("(add (mul -1 tmp1) (mul -1 tmp2))") == "-_1 - _2");
    CHECK(L("{(require (land tmp3 (add (mul -1 tmp1) (mul -1 tmp2))))}") == "  require _3 and -_1 - _2\n");
    CHECK(L("{(require (add tmp1 (mul -1 tmp2)))}") == "  require _1 != _2\n");
    // (r12) products that share a factor, not all negative: as the sum prints
    // where a line computes with it, the factor taken out
    const std::string sum = "(add (mul -1 tmp1 tmp4) (mul tmp2 tmp4) (mul tmp3 tmp4))";
    CHECK(L(("{(require (iszero " + sum + "))}").c_str()) == "  require not " + E(sum) + "\n");
    CHECK(E(sum).find("_4") == E(sum).rfind("_4"));
}

TEST_CASE("r5 forms: a selector written under the word after it - the selector, then the word")
{
    Fixture f;
    // mstore(0, sel << 224) then mstore(4, account): the first word is
    // sel << 224 | account >> 32, then account's low 4 bytes (AccessControl's
    // revert, c00608) - the same 36 bytes as the selector and the account
    const std::string sel = "0xe2517d3f" + std::string(56, '0');
    CHECK(L("{(revert (data (or (mask_shl 224 32 -32 caller) " + sel + ") (sized 4 (mask_shl 32 0 0 caller)) 5))}") ==
          "  revert with 0xe2517d3f, caller, 5\n");
    CHECK(L("{(return (data (or " + sel + " (mask_shl 224 32 -32 tmp1)) (sized 4 (mask_shl 32 0 0 tmp1))))}") ==
          "  return Bytes(4, 0xe2517d3f), _1\n");
    // x an address: the top 128 bits of x >> 32 are cut, the word is address(x)
    CHECK(L("{(revert (data (or (mask_shl 128 32 -32 caller) " + sel + ") (sized 4 (mask_shl 32 0 0 caller)) 5))}") ==
          "  revert with 0xe2517d3f, caller, 5\n");
    CHECK(L("{(revert (data (or (mask_shl 128 32 -32 tmp1) " + sel + ") (sized 4 (mask_shl 32 0 0 tmp1)) 5))}") ==
          "  revert with 0xe2517d3f, address(_1), 5\n");
    // not the same x, or bits of the constant below its top: as it was
    CHECK(L("{(revert (data (or (mask_shl 224 32 -32 caller) " + sel + ") (sized 4 (mask_shl 32 0 0 tmp1)) 5))}")
              .find("revert with 0xe2517d3f, caller") == std::string::npos);
    CHECK(L("{(revert (data (or (mask_shl 224 32 -32 caller) 0xe2517d3f" + std::string(55, '0') +
            "1) (sized 4 (mask_shl 32 0 0 caller)) 5))}")
              .find("revert with 0xe2517d3f, caller") == std::string::npos);
}
