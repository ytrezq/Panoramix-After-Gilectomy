// Round 6, package 39: a word of text written right after the word of its
// length - a string's encoding built in memory, `mem[p] = 14`, `mem[p + 32] =
// 0x5245534f4c5620434c45414e5550000000...` - prints as the text and the zeros
// that pad it, `mem[p + 32] = 'RESOLV CLEANUP', Bytes(18, 0)` (package 22's
// form for the words of a data, round 5, now for the writes of memory too):
// the same 32 bytes. 5,194 such writes in 336 texts of the corpora printed the
// text as hex; where a call's data is decoded (an Array of the buffer the
// string isn't in), or a revert's string is built in memory, the text showed
// nowhere else (c00746's 'RESOLV CLEANUP', c00673's MIG-SASR-10...). The
// printer (output/lines.cpp setmem_line, Printer::text_word) and the text
// interpreter that reads it back (the printed write is the same bytes).
#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "output/print.hpp"
#include "validate/scan.hpp"
#include "validate/text_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

#include "validate_test_util.hpp"

namespace {

struct Fixture {
    pan::Budget budget{pan::Budget::Limits{}};
    std::unique_ptr<pan::Context> ctx;
    std::optional<pan::ContextScope> scope;
    Fixture() {
        pan::init();
        budget.attach_thread();
        ctx = pan::Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

// a trace's lines, as a function's body prints them
std::string L(std::string_view s) { return pan::output::print_trace(pan::V(s)); }

// 'RESOLV CLEANUP' (14 bytes) as the word that holds it, a text of 32 bytes
constexpr const char* kResolv = "0x5245534f4c5620434c45414e5550000000000000000000000000000000000000";
constexpr const char* kSafe = "0x5361666545524332303a206c6f772d6c6576656c2063616c6c206661696c6564";

std::string writes(const std::string& len_range, const std::string& len, const std::string& range, const char* word) {
    return "{(setmem " + len_range + " (sized 32 " + len + ")) (setmem " + range + " (sized 32 " + word +
           ")) (return (mem (range 128 64)))}";
}

}  // namespace

TEST_CASE("r6 text word writes: a word of text after its length's write prints as the text") {
    Fixture f;
    // at constant places, and at a buffer's (fails without the rule: the hex word)
    CHECK(L(writes("(range 128 32)", "14", "(range 160 32)", kResolv)).find("  mem[160] = 'RESOLV CLEANUP', Bytes(18, 0)\n") !=
          std::string::npos);
    CHECK(L(writes("(range (add 736 tmp1) 32)", "14", "(range (add 768 tmp1) 32)", kResolv))
              .find("  mem[_1 + 768] = 'RESOLV CLEANUP', Bytes(18, 0)\n") != std::string::npos);
    // a text of a whole word: no padding
    CHECK(L(writes("(range 128 32)", "32", "(range 160 32)", kSafe)).find("  mem[160] = 'SafeERC20: low-level call failed'\n") !=
          std::string::npos);
}

TEST_CASE("r6 text word writes: not where the word isn't that text after its length") {
    Fixture f;
    // the write before isn't the word just before it, or isn't the text's length
    // (r12: a text of a few characters, which may as well be a number)
    constexpr const char* kFew = "0x5245534f4c560000000000000000000000000000000000000000000000000000";
    CHECK(L(writes("(range 128 32)", "6", "(range 160 32)", kFew)).find("  mem[160] = 'RESOLV', Bytes(26, 0)\n") != std::string::npos);
    CHECK(L(writes("(range 96 32)", "6", "(range 160 32)", kFew)).find('\'') == std::string::npos);
    CHECK(L(writes("(range 128 32)", "5", "(range 160 32)", kFew)).find('\'') == std::string::npos);
    CHECK(L(writes("(range 128 32)", "7", "(range 160 32)", kFew)).find('\'') == std::string::npos);
    CHECK(L(writes("(range 128 32)", "0", "(range 160 32)", kFew)).find('\'') == std::string::npos);
    // (r12) eight characters or more, then nothing but zeroes: the text,
    // whatever the line before writes - the length may be a variable two paths
    // set, or a write that nothing reads any more (c00154)
    for (const char* len : {"13", "14", "0", "tmp1"})
        CHECK(L(writes("(range 96 32)", len, "(range 160 32)", kResolv)).find("  mem[160] = 'RESOLV CLEANUP', Bytes(18, 0)\n") !=
              std::string::npos);
    CHECK(L(writes("(range 96 32)", "0", "(range 160 32)", kSafe)).find("  mem[160] = 'SafeERC20: low-level call failed'\n") !=
          std::string::npos);
    // (r12) fewer, beside the variable that holds their number - each path's
    // own text, the length what the paths leave (c00428)
    const auto named = [&](const char* n, const char* word) {
        return L(std::string("{(setmem (range 160 32) (sized 32 ") + word + ")) (setvar tmp1 " + n + ") (return (mem (range 160 32)))}");
    };
    CHECK(named("6", kFew).find("  mem[160] = 'RESOLV', Bytes(26, 0)\n") != std::string::npos);
    CHECK(named("7", kFew).find('\'') == std::string::npos);
    CHECK(named("4", "0x5553444300000000000000000000000000000000000000000000000000000000").find('\'') == std::string::npos);
    // bytes past the text that aren't zeros
    CHECK(L(writes("(range 128 32)", "14", "(range 160 32)",
                   "0x5245534f4c5620434c45414e5550000000000000000000000000000000000001"))
              .find('\'') == std::string::npos);
    // control characters are no text
    CHECK(L(writes("(range 128 32)", "3", "(range 160 32)",
                   "0x0102030000000000000000000000000000000000000000000000000000000000"))
              .find('\'') == std::string::npos);
}

TEST_CASE("r6 text word writes: the text interpreter writes the same bytes") {
    using namespace validate;
    using namespace validate::text;
    const Program program = parse(
        "def s(uint256 x): # not payable\n"
        "  mem[128] = 14\n"
        "  if x == 1:\n"
        "      mem[160] = 'RESOLV CLEANUP', Bytes(18, 0)\n"
        "  else:\n"
        "      mem[160] = 'SafeERC20: low-level call failed'\n"
        "  return mem[128 len 64]\n");
    for (const auto& e : program.errors) MESSAGE(e);
    CHECK(program.errors.empty());
    SeededWorld world{WorldConfig{.random = false}};
    State state{world, world.contract_address(), Bytes{0x00}};
    Interpreter interp(program);
    auto run = [&](std::uint64_t x) {
        CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        Bytes data;
        const auto sel = selector_of("s(uint256)");
        for (int i = 3; i >= 0; --i) data.push_back(static_cast<std::uint8_t>(sel >> (8 * i)));
        append_word(data, Word{x});
        c.calldata = std::move(data);
        return interp.run(state, c).end.data;
    };
    Bytes one, two;
    append_word(one, Word{14});
    append_word(one, *parse_number(kResolv));
    append_word(two, Word{14});
    append_word(two, *parse_number(kSafe));
    CHECK(run(1) == one);
    CHECK(run(2) == two);
}
