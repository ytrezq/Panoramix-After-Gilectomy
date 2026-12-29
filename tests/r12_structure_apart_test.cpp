// Round 12, package 7: the internal functions a code calls from too many
// places to follow each call at each - internal functions calling one
// another, inlined nowhere: c01115's library, 25 lines of source whose paths
// went past the exploration's limits, 21,460 lines of text and paths still
// cut - printed as functions of their own, a call of one a line
// (vm.cpp run_function's calls_apart, Vm::most_called), as the recursive
// ones are. Hand-made bytecode, its text run against evmone.
#include "r12_structure_support.hpp"

using namespace r12s;

namespace {

// f<i>(x) = x + f<i+1>(f<i+1>(x)), the last one x + 1: main returns f0(cd[0]).
// The last function's code is run at 2^n places. leaf: the last one's body,
// from [ret, x] to [ret, result]
template <class F>
Asm doubled(u32 n, F&& leaf) {
    Asm a;
    a.push("end").cd(0).jump("f0");
    a.label("end").push(0).op(MSTORE).push(32).push(0).op(RETURN);
    for (u32 i = 0; i < n; ++i) {
        const std::string f = "f" + std::to_string(i), next = "f" + std::to_string(i + 1);
        a.label(f).push(f + "a").op(DUP2).jump(next);
        a.label(f + "a").push(f + "b").op(SWAP1).jump(next);
        a.label(f + "b").op(ADD).ops({SWAP1, JUMP});
    }
    a.label("f" + std::to_string(n));
    leaf(a);
    a.ops({SWAP1, JUMP});
    return a;
}

}  // namespace

TEST_CASE("r12 apart: the functions called at too many places are functions of their own") {
    Fixture fx;
    // (forty blocks a call: 2^11 of them are past what the flow holds)
    const auto leaf = [](Asm& c) { c.chain("c", 40).push(1).op(ADD); };
    const Asm a = doubled(11, leaf);
    const Code c(a);
    const auto r = run_at(c);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    REQUIRE(!r.found_internals.empty());
    CHECK(count_op(r.trace, Op::INTERNAL) > 0);
    CHECK(count_op(r.trace, Op::UNDEFINED) == 0);
    for (const vm::InternalEntry& e : r.found_internals) {
        // x and f(x); none calls itself
        CHECK(e.nargs == 1);
        CHECK(e.nresults == 1);
        CHECK(e.frame == 0);
    }
    CHECK(r.nodes < 5000);
    // a few calls less: the flow holds them all, each inlined
    CHECK(run_at(Code(doubled(9, leaf))).found_internals.empty());
    // the whole contract: their own calls lines too, whole, each as the code
    // runs it
    const std::string text = text_of(a);
    CHECK_MESSAGE(text.find("aborted") == std::string::npos, text);
    CHECK(text.find("recursive") == std::string::npos);
    CHECK(count_of(text, "\ndef internal_0x") > 0);
    runs_as_evm(a, {{}, {5}, {~u64{0}}});
}

TEST_CASE("r12 apart: not a function whose result says where its caller goes on") {
    Fixture fx;
    // the last function calls `where` - forty blocks, then a code address for
    // its result - and jumps to what it gets: a line of that call would leave
    // the jump's place unknown
    const Asm a = doubled(11, [](Asm& c) {
        c.push("w").jump("where").label("w").op(JUMP);
        c.label("where").chain("c", 40).push("M").ops({SWAP1, JUMP});
        c.label("M").push(1).op(ADD);
    });
    const std::string text = text_of(a);
    CHECK_MESSAGE(text.find("aborted") == std::string::npos, text);
    CHECK(count_of(text, "\ndef internal_0x") > 0);
    runs_as_evm(a, {{}, {5}});
}

TEST_CASE("r12 apart: an argument that is a jump destination's number by chance") {
    Fixture fx;
    // the last function calls g(x, k) at two places, k the number of a
    // JUMPDEST of the code at one of them (a length, a constant), not at the
    // other: one function of two arguments
    const Asm a = doubled(11, [](Asm& c) {
        c.push("g1").op(DUP2).push("end").jump("g").label("g1");       // g(x, pc of end)
        c.push("g2").op(SWAP1).push(0x1234567).jump("g").label("g2");  // g(that, 0x1234567)
        c.ops({SWAP1, POP}).jump("out");                               // (x's place)
        c.label("g").chain("g_", 40).op(ADD).ops({SWAP1, JUMP});       // [ret, x, k] -> x + k
        c.label("out");
    });
    const std::string text = text_of(a);
    CHECK_MESSAGE(text.find("aborted") == std::string::npos, text);
    CHECK_MESSAGE(text.find("(_param1, _param2):") != std::string::npos, text);
    runs_as_evm(a, {{}, {5}});
}

TEST_CASE("r12 apart: an internal function's text knows what every call of it has") {
    Fixture fx;
    // solidity's first write, mem[64] = 128; the last function hashes x at
    // the free pointer and moves it on: past the word at 64 only where every
    // call finds the pointer past it (simplify/internals.hpp). `low`: the
    // dispatcher leaves 32 there: the write may be over the word itself
    const auto code = [](u32 pointer) {
        Asm a;
        a.push(pointer).push(64).op(MSTORE);
        const Asm rest = doubled(11, [](Asm& c) {
            c.chain("c", 40);
            c.push(64).op(MLOAD);                     // [ret, x, p]
            c.ops({SWAP1, DUP2, MSTORE});             // mem[p] = x: [ret, p]
            c.push(32).ops({DUP2, ADD}).push(64).op(MSTORE);  // mem[64] = p + 32
            c.push(64).op(MLOAD).op(ADD);             // [ret, p + mem[64]]
        });
        // (doubled's own labels: shifted past the first write)
        const u32 at = u32(a.code.size());
        a.code.insert(a.code.end(), rest.code.begin(), rest.code.end());
        for (const auto& [l, pc] : rest.labels) a.labels[l] = pc + at;
        for (const auto& [pc, l] : rest.fixups) a.fixups.push_back({pc + at, l});
        return a;
    };
    for (const u32 pointer : {128u, 32u}) {
        const Asm a = code(pointer);
        const std::string text = text_of(a);
        CHECK_MESSAGE(text.find("aborted") == std::string::npos, text);
        CHECK(count_of(text, "\ndef internal_0x") > 0);
        runs_as_evm(a, {{}, {5}, {1, 2}});
    }
}
