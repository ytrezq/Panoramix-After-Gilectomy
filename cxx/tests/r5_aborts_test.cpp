// Round 5, package 04: the paths the decompiler didn't finish. A cut path
// ends with the abort line where it is cut, never by leaving its block for
// an abort the folder shared with other paths far below (c00940).
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "evm/decoder.hpp"
#include "exec/machine.hpp"
#include "output/fold.hpp"
#include "output/output.hpp"
#include "output/print.hpp"
#include "vm/vm.hpp"

using namespace pan;
using namespace pan::output;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture()
    {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture()
    {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

// a world of four bits: the low bit of each of the calldata words 4, 36,
// 68, 100 (the traces' conditions)
struct BitsWorld final : exec::SimpleHost {
    explicit BitsWorld(u64 bits)
    {
        calldata.resize(4 + 32 * 4);
        for (u32 k = 0; k < 4; ++k)
            calldata[4 + 32 * k + 31] = u8((bits >> k) & 1);
    }
};

// t and u run the same on every world: the same status (an abort
// inconclusive in both), data and effects
bool same_runs(Value t, Value u)
{
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Fallback;
    exec::Program p;
    exec::Machine m(p);
    for (u64 bits = 0; bits < 16; ++bits) {
        BitsWorld w1{bits}, w2{bits};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug)
            return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects)
            return false;
    }
    return true;
}

Value ast_of(Value trace)
{
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Fallback;
    fn.trace = trace;
    fn.entry.entry_lines = V("{}");
    return make_ast(fn);
}

usize count(const std::string& s, std::string_view what)
{
    usize n = 0;
    for (usize at = s.find(what); at != std::string::npos; at = s.find(what, at + 1))
        ++n;
    return n;
}

constexpr std::string_view kAbort = "...  # Decompilation aborted, sorry: (\"decompilation didn't finish\",)";

}  // namespace

TEST_CASE("r5 04: a path cut ends where it is cut, not in the abort the folder shares (c00940)")
{
    Fixture f;
    // c00940's getLiteImplementationModules, small: a copy's first element
    // (stor[1] = 1), then its loop's test - the VM cut the path that loops
    // (cd[36] clear: the abort at 200) and followed the one that leaves to
    // the next copy, cut in turn (cd[68]) - every path ends cut. The folder
    // takes the abort all the paths end with off them: once, at the end of
    // the function, the tests of the paths cut at 200 and 300 if-without-
    // else that leave their blocks for it, thousands of lines below in
    // c00940, read as paths that go on. Each is that abort's guard.
    const Value t = V("{(setmem (range 64 32) (sized 32 128))"
                      " (if (calldataload 4)"
                      "  {(store 256 0 1 1)"
                      "   (if (calldataload 36)"
                      "    {(store 256 0 2 2)"
                      "     (if (calldataload 68) {(store 256 0 3 3) (undefined 1 500)} {(undefined 1 300)})}"
                      "    {(undefined 1 200)})}"
                      "  {(store 256 0 5 5) (undefined 1 400)})}");
    const Value u = ast_of(t);
    const std::string s = print_trace(u);
    INFO(s);
    CHECK(s.find("      if not cd[36]:\n          " + std::string(kAbort) + "\n      stor[2] = 2\n") != std::string::npos);
    CHECK(s.find("      if not cd[68]:\n          " + std::string(kAbort) + "\n      stor[3] = 3\n") != std::string::npos);
    CHECK(s.find("if cd[36]:") == std::string::npos);
    CHECK(s.find("if cd[68]:") == std::string::npos);
    CHECK(count(s, kAbort) == 3);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
}

TEST_CASE("r5 04: an abort the run reaches right after its test, or a test that ends its path, stays as it is")
{
    Fixture f;
    {
        // the abort is the next line: the path visibly goes on to it
        const Value t = V("{(if (calldataload 4) {(store 256 0 1 1) (undefined 1 300)} {(undefined 1 300)})}");
        const Value u = ast_of(t);
        const std::string s = print_trace(u);
        INFO(s);
        CHECK(s == "  if cd[4]:\n      stor[1] = 1\n  " + std::string(kAbort) + "\n");
        CHECK(same_runs(t, u));
    }
    // (the pass alone, on folded asts)
    const char* same[] = {
        // a test whose body ends its path (a return): a guard already
        "{(if (calldataload 4) {(store 256 0 1 1) (if (calldataload 36) {(store 256 0 2 2) (return (sized 32 1))} {})}"
        " {(store 256 0 5 5)}) (undefined 1 300)}",
        // a loop's last test: its other side leaves the loop (a break printed)
        "{(while (lt loop0 (calldataload 4)) {(store 256 0 0 loop0) (if (calldataload 36) {(store 256 0 1 1)} {})}"
        " loopid1 {(setvar loop0 0)}) (undefined 1 300)}",
        // the function's last test: its other side ends the run
        "{(store 256 0 0 1) (if (calldataload 36) {(store 256 0 1 1) (undefined 1 300)} {})}",
        // a test the abort doesn't follow: its other side goes on to a line
        "{(if (calldataload 4) {(if (calldataload 36) {(store 256 0 1 1)} {})} {(store 256 0 5 5)})"
        " (store 256 0 6 6) (undefined 1 300)}",
    };
    for (const char* text : same) {
        const Value t = V(text);
        CHECK_MESSAGE(output::detail::abort_guards(t) == t, text);
    }
    {
        // the block's last test whose other side leaves it for the abort, its
        // body going on: the abort's guard, the body one level up
        const Value t = V("{(if (calldataload 4) {(store 256 0 1 1) (if (calldataload 36) {(store 256 0 2 2)} {})}"
                          " {(store 256 0 5 5)}) (undefined 1 300)}");
        const Value u = output::detail::abort_guards(t);
        CHECK(dump_trace(u) == dump_trace(V("{(if (calldataload 4) {(store 256 0 1 1)"
                                            " (if (iszero (calldataload 36)) {(undefined 1 300)} {}) (store 256 0 2 2)}"
                                            " {(store 256 0 5 5)}) (undefined 1 300)}")));
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    }
}

TEST_CASE("r5 04: a long path explored one block after the other is followed to its end (c00978, c00904)")
{
    Fixture f;
    // 25,000 blocks, each a jump to the next, then a stop: one path, a node
    // a step. The VM's 4,000 steps stopped it with 4,001 nodes, its 20,000
    // nodes would have: a frontier of one node, a sliver of the nodes - it
    // is explored again with twice the nodes and as many steps, and that
    // run finishes
    constexpr u32 kBlocks = 25000;
    // (each block: JUMPDEST PUSH3 next JUMP, 6 bytes)
    std::vector<u8> code;
    for (u32 k = 0; k < kBlocks; ++k) {
        const u32 next = 6 * (k + 1);
        code.insert(code.end(), {u8(0x5b), u8(0x62), u8(next >> 16), u8(next >> 8), u8(next), u8(0x56)});
    }
    code.insert(code.end(), {u8(0x5b), u8(0x00)});
    const CodeMap map = analyse(code);
    ContractShared shared;
    shared.code = code;
    shared.map = &map;
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Fallback;
    const vm::VmResult r = vm::run_function(shared, fn, {});
    CHECK(r.complete);
    CHECK(r.nodes > limits::MAX_NODE_COUNT);
    REQUIRE(r.trace.is_trace());
    REQUIRE(r.trace.size() >= 1);
    CHECK(r.trace[r.trace.size() - 1].is(Op::STOP));
    // a limit of the caller's own (VmOptions::max_nodes): no second try
    vm::VmOptions o;
    o.max_nodes = limits::MAX_NODE_COUNT;
    CHECK(!vm::run_function(shared, fn, o).complete);
}
