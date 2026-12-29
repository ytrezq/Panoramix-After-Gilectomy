// Round 12, package 7: what every call of an internal function has and every
// return of one leaves (simplify/internals.hpp): the free pointer's word, the
// arguments and the results that are at least what the dispatcher's lines
// leave in it, proven over the calls of a contract by induction; the classes
// of state a function may touch. Beside each what breaks it: a caller that
// lowers the word, a function that returns it lower, an argument that is no
// pointer, a loop that takes it back. Then the traces simplified with it, run
// before and after in the trace machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/call_facts.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
#include "simplify/internals.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
namespace S = pan::simplify;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    ContractShared shared;
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture() {
        init();
        budget.attach_thread();
        ctx = Context::create(budget, &shared);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

const std::string kMem64 = "(mem (range 64 32))";
const std::string kAt128 = "{(setmem (range 64 32) 128)}";
// 32 bytes allocated: the word moved up
const std::string kAlloc = "(setmem (range 64 32) (add 32 " + kMem64 + "))";

FunctionInfo outer(const std::string& trace, const std::string& entry = kAt128) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.trace = parse_sexpr(trace);
    f.entry.entry_lines = parse_sexpr(entry);
    return f;
}

FunctionInfo inner(u32 entry, u32 nargs, const std::string& trace) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Internal;
    f.entry_pc = entry;
    f.params.resize(nargs);
    f.trace = parse_sexpr(trace);
    return f;
}

using Words = std::vector<CallFacts::Word>;
using Items = std::vector<CallFacts::Item>;
const Words kPointer{{64, 128}};

// f(p): writes at the free pointer, moves it up, returns where it was
const std::string kReturnsPointer =
    "{(setvar tmp1 " + kMem64 + ") (setmem (range tmp1 32) param0) " + kAlloc + " (leave [tmp1])}";

}  // namespace

TEST_CASE("r12 internal calls: the free pointer, an argument and a result taken from it") {
    Fixture fx;
    const std::vector<FunctionInfo> in{inner(100, 1, kReturnsPointer)};
    const auto of = [&](std::vector<FunctionInfo> out) {
        const std::vector<CallFacts> r = S::prove_calls(out, in);
        REQUIRE(r.size() == 1);
        CHECK(r[0].entry == 100);
        return r[0];
    };
    // the second call given what the first one returned
    const FunctionInfo good = outer("{(setvar tmp5 " + kMem64 + ") " + kAlloc +
                                    " (internal 100 [tmp5] [tmp2]) (internal 100 [(add 32 tmp2)] [tmp3]) (return tmp3)}");
    CallFacts f = of({good});
    CHECK(f.words == kPointer);
    CHECK(f.args == Items{{0, 128}});
    CHECK(f.kept == kPointer);
    CHECK(f.results == Items{{0, 128}});
    // another function gives it a number that is no pointer: the argument's
    // alone goes
    f = of({good, outer("{(internal 100 [7] [tmp2]) (return tmp2)}")});
    CHECK(f.words == kPointer);
    CHECK(f.args.empty());
    CHECK(f.results == Items{{0, 128}});
    // a word of the calldata: nothing says it is one
    CHECK(of({good, outer("{(internal 100 [(calldataload 4)] [tmp2]) (return tmp2)}")}).args.empty());
    // one that starts with the word lower: the least of the two
    f = of({good, outer("{(internal 100 [" + kMem64 + "] [tmp2]) (return tmp2)}", "{(setmem (range 64 32) 96)}")});
    CHECK(f.words == Words{{64, 96}});
    CHECK(f.kept == Words{{64, 96}});
}

TEST_CASE("r12 internal calls: a caller that lowers the word before it calls") {
    Fixture fx;
    const std::vector<FunctionInfo> in{inner(100, 1, kReturnsPointer)};
    const std::string call = " (internal 100 [1] [tmp2]) (return tmp2)}";
    // on every path, on one path only, with a word it was given
    for (const char* lower : {"(setmem (range 64 32) 64)", "(if (calldataload 4) {(setmem (range 64 32) 0)} {})",
                              "(setmem (range 64 32) (calldataload 4))", "(setmem (range (calldataload 4) 32) 1)"}) {
        const std::vector<CallFacts> r = S::prove_calls(std::vector{outer("{" + std::string(lower) + call)}, in);
        REQUIRE(r.size() == 1);
        CHECK_MESSAGE(r[0].words.empty(), lower);
        // (what it returns is what it was given: nothing)
        CHECK(r[0].kept.empty());
        CHECK(r[0].results.empty());
    }
    // a path that ends before the call changes nothing
    const std::vector<CallFacts> r = S::prove_calls(
        std::vector{outer("{(if (calldataload 4) {(setmem (range 64 32) 0) (return 1)} {})" + call)}, in);
    REQUIRE(r.size() == 1);
    CHECK(r[0].words == kPointer);
}

TEST_CASE("r12 internal calls: a function that returns the word lower") {
    Fixture fx;
    const std::string twice = "{(internal 100 [1] []) (internal 100 [2] []) (stop)}";
    std::vector<CallFacts> r = S::prove_calls(std::vector{outer(twice)}, std::vector{inner(100, 1, "{" + kAlloc + " (leave [])}")});
    REQUIRE(r.size() == 1);
    CHECK(r[0].words == kPointer);
    CHECK(r[0].kept == kPointer);
    // it returns 96 there: the second call has that
    const std::string lowers = "{(if param0 {(setmem (range 64 32) 96)} {}) (leave [])}";
    r = S::prove_calls(std::vector{outer(twice)}, std::vector{inner(100, 1, lowers)});
    REQUIRE(r.size() == 1);
    CHECK(r[0].kept.empty());
    CHECK(r[0].words.empty());
    // one call alone: before it, all is well
    r = S::prove_calls(std::vector{outer("{(internal 100 [1] []) (stop)}")}, std::vector{inner(100, 1, lowers)});
    REQUIRE(r.size() == 1);
    CHECK(r[0].kept.empty());
    CHECK(r[0].words == kPointer);
}

TEST_CASE("r12 internal calls: a function that calls itself, two that call each other") {
    Fixture fx;
    // f(n): 0 at the end, else memory taken and f(n - 1)
    const FunctionInfo self =
        inner(100, 1, "{(if param0 {" + kAlloc + " (internal 100 [(add -1 param0)] [tmp1]) (leave [tmp1])} {(leave [" + kMem64 + "])})}");
    const FunctionInfo start = outer("{(internal 100 [(calldataload 4)] [tmp1]) (return tmp1)}");
    std::vector<CallFacts> r = S::prove_calls(std::vector{start}, std::vector{self});
    REQUIRE(r.size() == 1);
    CHECK(r[0].words == kPointer);
    CHECK(r[0].kept == kPointer);
    CHECK(r[0].args.empty());
    CHECK(r[0].results == Items{{0, 128}});
    // 100 calls 200 calls 100: 200 returns the word lower where it is done
    const FunctionInfo a = inner(100, 1, "{(internal 200 [param0] []) " + kAlloc + " (leave [])}");
    const auto b = [&](const std::string& last) {
        return inner(200, 1, "{(if param0 {(internal 100 [(add -1 param0)] [])} {" + last + "}) (leave [])}");
    };
    const FunctionInfo calls_a = outer("{(internal 100 [(calldataload 4)] []) (stop)}");
    r = S::prove_calls(std::vector{calls_a}, std::vector{a, b("")});
    REQUIRE(r.size() == 2);
    CHECK(r[0].kept == kPointer);
    CHECK(r[1].words == kPointer);
    CHECK(r[1].kept == kPointer);
    r = S::prove_calls(std::vector{calls_a}, std::vector{a, b("(setmem (range 64 32) 0)")});
    REQUIRE(r.size() == 2);
    CHECK(r[1].words == kPointer);
    CHECK(r[1].kept.empty());
    CHECK(r[0].kept.empty());
}

TEST_CASE("r12 internal calls: a call in a loop") {
    Fixture fx;
    const std::vector<FunctionInfo> in{inner(100, 1, kReturnsPointer)};
    // idx from 0, p from the free pointer: f(p) at each turn
    const auto loop = [&](const std::string& body, const std::string& next) {
        return outer("{(while (lt loop1 (calldataload 4)) {" + body +
                     " (internal 100 [loop2] [tmp2]) (continue loopid9 {(setvar loop1 (add 1 loop1)) (setvar loop2 " + next +
                     ")})} loopid9 {(setvar loop1 0) (setvar loop2 " + kMem64 + ")}) (internal 100 [loop2] [tmp3]) (stop)}");
    };
    const auto of = [&](const FunctionInfo& f) {
        const std::vector<CallFacts> r = S::prove_calls(std::vector{f}, in);
        REQUIRE(r.size() == 1);
        return r[0];
    };
    for (const std::string next : {"(add 32 loop2)", "tmp2", "loop2"}) {
        const CallFacts f = of(loop(kAlloc, next));
        CHECK_MESSAGE(f.words == kPointer, next);
        CHECK_MESSAGE((f.args == Items{{0, 128}}), next);
    }
    // the variable set to something else from the second turn on
    CallFacts f = of(loop(kAlloc, "(calldataload 36)"));
    CHECK(f.words == kPointer);
    CHECK(f.args.empty());
    // the word set back at each turn, after the first turn's call
    CHECK(of(loop("(if loop1 {(setmem (range 64 32) 0)} {})", "loop2")).words.empty());
}

TEST_CASE("r12 internal calls: what isn't known of a contract") {
    Fixture fx;
    const FunctionInfo f = inner(100, 1, kReturnsPointer);
    const FunctionInfo start = outer("{(internal 100 [1] [tmp1]) (return tmp1)}");
    CHECK(S::prove_calls(std::vector{start}, std::vector<FunctionInfo>{}).empty());
    // a path not followed, a function without a trace, a call of none known
    CHECK(S::prove_calls(std::vector{start, outer("{(if (calldataload 4) {(undefined 1 5)} {}) (stop)}")}, std::vector{f}).empty());
    FunctionInfo none = outer("{(stop)}");
    none.trace = Value();
    CHECK(S::prove_calls(std::vector{start, none}, std::vector{f}).empty());
    CHECK(S::prove_calls(std::vector{start, outer("{(internal 300 [] []) (stop)}")}, std::vector{f}).empty());
    // one no line calls: nothing said of where it starts
    const std::vector<CallFacts> r = S::prove_calls(std::vector{start}, std::vector{f, inner(200, 1, "{(leave [])}")});
    REQUIRE(r.size() == 2);
    CHECK(r[0].words == kPointer);
    CHECK(r[1].words.empty());
    CHECK(r[1].args.empty());
}

TEST_CASE("r12 internal calls: the state a function touches, its own calls' included") {
    Fixture fx;
    const std::vector<FunctionInfo> in{
        inner(100, 2, "{(leave [(mul param0 param1)])}"),
        inner(200, 1, "{(internal 100 [param0 (storage 256 0 3)] [tmp1]) (leave [tmp1])}"),
        inner(300, 1, "{(internal 200 [param0] [tmp1]) (store 256 0 4 tmp1) (setmem (range 0 32) tmp1) (leave [])}"),
    };
    const std::vector<CallFacts> r =
        S::prove_calls(std::vector{outer("{(internal 300 [1] []) (internal 100 [1 2] [tmp1]) (stop)}")}, in);
    REQUIRE(r.size() == 3);
    CHECK(r[0].reads == 0);
    CHECK(r[0].writes == 0);
    CHECK(r[1].reads == S::S_STORAGE);
    CHECK(r[1].writes == 0);
    CHECK(r[2].reads == S::S_STORAGE);
    CHECK(r[2].writes == (S::S_STORAGE | S::S_MEM));
    // and a line that calls one: what it was known to change before
    // (everything), then what its function does
    const Value line = parse_sexpr("{(internal 100 [1 2] [tmp1])}")[0];
    {
        const S::EffectSummary& s = S::summary(line);
        CHECK((s.writes_any & (S::S_MEM | S::S_STORAGE)) == (S::S_MEM | S::S_STORAGE));
    }
    Budget b{Budget::Limits{}};
    b.attach_thread();
    {
        ContractShared with;
        with.calls = &r;
        const std::unique_ptr<Context> c = Context::create(b, &with);
        ContextScope scope2(*c);
        const S::EffectSummary& s = S::summary(parse_sexpr("{(internal 100 [1 2] [tmp1])}")[0]);
        CHECK((s.writes & (S::S_MEM | S::S_STORAGE | S::S_LOG | S::S_ACCOUNT | S::S_CALLRES)) == 0);
        CHECK((s.reads & (S::S_MEM | S::S_STORAGE)) == 0);
        CHECK((s.writes & S::S_VARS) != 0);
        CHECK((s.control & S::C_CALLS_OUT) != 0);
        const S::EffectSummary& t = S::summary(parse_sexpr("{(internal 300 [1] [])}")[0]);
        CHECK((t.writes_any & (S::S_MEM | S::S_STORAGE)) == (S::S_MEM | S::S_STORAGE));
        CHECK((t.reads & S::S_MEM) == 0);
    }
    b.detach_thread();
}

TEST_CASE("r12 internal calls: a function simplified knowing what its calls have") {
    // f(p): a call's data written at the free pointer, then read back from
    // memory where the pointer's word is read again - it may be the word the
    // data was written over, unless it is known to be past it
    const std::string body =
        "{(setmem (range " + kMem64 + " 32) 0x70a0823100000000000000000000000000000000000000000000000000000000) "
        "(setmem (range (add 4 " + kMem64 + ") 32) param0) (leave [(mem (range (add 4 " + kMem64 + ") 32))])}";
    std::vector<CallFacts> known(1);
    known[0].entry = 100;
    known[0].words = known[0].kept = kPointer;
    for (const bool with : {false, true}) {
        Fixture fx;
        if (with) fx.shared.calls = &known;
        FunctionInfo f = inner(100, 1, body);
        S::simplify_function(f);
        const std::string t = dump_trace(f.trace);
        const bool param = t.find("leave [param0]") != std::string::npos;
        CHECK_MESSAGE(param == with, t);
    }
    // and its caller: a word it wrote below the pointer is there after the
    // call - of a function that writes no memory, or not
    for (const bool pure : {false, true}) {
        Fixture fx;
        known[0].writes = pure ? 0 : S::S_ALL;
        known[0].reads = pure ? 0 : S::S_ALL;
        fx.shared.calls = &known;
        FunctionInfo g = outer("{(setmem (range 0 32) (calldataload 4)) (internal 100 [1] [tmp1]) (return (sized 32 (add tmp1 (mem (range 0 32)))))}");
        S::simplify_function(g);
        const std::string t = dump_trace(g.trace);
        CHECK_MESSAGE((t.find("(mem ") == std::string::npos) == pure, t);
    }
}
