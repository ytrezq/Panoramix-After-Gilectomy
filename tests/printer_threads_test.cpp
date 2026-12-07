// Security (AGENTS.md rule 11): the printers run on worker threads that have no
// context (the printing of a contract's functions is a parallel_for, and only
// the caller's thread has the contract's ContextScope), so a printer must not
// make a node (mk(), alg::add()...: cx() is a null reference there). Round 5's
// `address(mem[p])` made one: pancxx crashed with SIGSEGV at the default
// thread count on contracts of the review corpus (and the python module
// with its threads=0).
//
// The values are made on this thread, then printed on a thread with no
// context at all: a node made there is a crash of this test (a null
// reference, undefined behaviour in the sanitized build).
#include <doctest/doctest.h>

#include <exception>
#include <string>
#include <thread>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "output/print.hpp"

using namespace pan;
using namespace pan::output;

namespace {

// the text of a trace printed on a thread of no context
std::string printed_bare(Value trace)
{
    std::string out;
    std::exception_ptr error;
    std::thread t([&] {
        try {
            out = print_trace(trace);
        } catch (...) {
            error = std::current_exception();
        }
    });
    t.join();
    if (error)
        std::rethrow_exception(error);
    return out;
}

}  // namespace

TEST_CASE("security printers: a thread with no context prints what makes no node")
{
    init();
    Budget budget{Budget::Limits{}};
    budget.attach_thread();
    auto ctx = Context::create(budget);
    {
        ContextScope scope(*ctx);
        // an address read from memory at a place that is a sum with a constant of 12 or more
        // (the zeroes of its word, then its 20 bytes): its word is at the place less 12
        CHECK(printed_bare(V("{(return (data (sized 12 0) (mem (range 140 20))))}")) == "  return address(mem[128])\n");
        CHECK(printed_bare(V("{(return (data (sized 12 0) (mem (range (add 44 tmp1) 20))))}")) ==
              "  return address(mem[_1 + 32])\n");
        // the constant gone: the place is the sum's other term
        CHECK(printed_bare(V("{(return (data (sized 12 0) (mem (range (add 12 tmp1) 20))))}")) ==
              "  return address(mem[_1])\n");
        CHECK(printed_bare(V("{(return (data 7 (sized 12 0) (mem (range 172 20)) 8))}")) ==
              "  return 7, address(mem[160]), 8\n");
        // sums of several terms, in a hash and in a log
        CHECK(printed_bare(V("{(return (sha3 (data (sized 12 0) (mem (range (add 76 tmp1 tmp2) 20)) 27)))}")) ==
              "  return sha3(address(mem[_1 + _2 + 64]), 27)\n");
    }
    ctx.reset();
    budget.detach_thread();
}
