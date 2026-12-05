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
