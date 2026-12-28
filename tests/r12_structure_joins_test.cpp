// Round 12, package 7: the arms of a test joined again in the functions the
// plain exploration finishes too - what follows an IF printed once, however
// long each arm takes to get there (vm_rounds.cpp mark_waiting, join_ripe;
// vm.hpp VmOptions::both), where the text reads no worse for it (output/
// text_forms.hpp); the arms that stay apart: each with an error of its own,
// or while the return data of the call one of them made is read; and past
// the functions that call themselves. Hand-made bytecode, assembled with
// labels.
#include "output/text_forms.hpp"
#include "r12_structure_support.hpp"

using namespace r12s;

namespace {

// n times: if cd[32 k]: skip; else `body` blocks, then sstore(k, k); the
// skip arm gets to what follows `body` steps before the other
void slow_arms(Asm& a, u32 n, u32 body) {
    for (u32 k = 1; k <= n; ++k) {
        const std::string s = "skip" + std::to_string(k);
        a.cd(32 * k).jumpi(s);
        a.chain("body" + std::to_string(k) + "_", body);
        a.store(k, k);
        a.label(s);
    }
}

// the functions f0 ... f<n>, each but the last calling the next twice: the
// last one's block under 2^n stacks of return addresses
void doubled_calls(Asm& a, u32 n) {
    for (u32 i = 0; i <= n; ++i) {
        const std::string f = "f" + std::to_string(i), next = "f" + std::to_string(i + 1);
        a.label(f);
        if (i < n) {
            a.push(f + "a").jump(next).label(f + "a");
            a.push(f + "b").jump(next).label(f + "b");
        }
        a.op(JUMP);  // to its caller
    }
}

usize lines_with(const std::string& text, const std::string& what) { return count_of(text, what); }

}  // namespace

TEST_CASE("r12 joins: what follows a slow arm printed once, in a function the plain exploration finishes") {
    Fixture fx;
    // if cd[0]: skip; else 20 blocks, stor1 = 1; then five stores of the
    // calldata's words
    Asm a;
    slow_arms(a, 1, 20);
    for (u32 k = 0; k < 5; ++k) a.cd(64 + 32 * k).push(16 + k).op(SSTORE);
    a.op(STOP);
    Code c(a);
    // plain: each arm followed by its own copy
    const auto plain = run_at(c);
    CHECK(plain.complete);
    CHECK(!plain.joined);
    CHECK(count_op(plain.trace, Op::STORE) == 11);
    // both: the joined one beside it
    vm::VmOptions o;
    o.both = true;
    const auto r = run_at(c, o);
    CHECK(count_op(r.trace, Op::STORE) == 11);
    REQUIRE(r.joined);
    CHECK(r.joined->complete);
    CHECK_MESSAGE(count_op(r.joined->trace, Op::STORE) == 6, dump_trace(r.joined->trace));
    // the text: the joined one's
    const std::string text = text_of(a);
    for (u32 k = 0; k < 5; ++k)
        CHECK_MESSAGE(lines_with(text, "stor" + std::to_string(16 + k) + " = cd[" + std::to_string(64 + 32 * k) + "]") == 1,
                      text);
}

TEST_CASE("r12 joins: a path that prints one line past the join stays where it is, one that prints two is joined") {
    Fixture fx;
    // three paths leave an error code (9, 8, 0) to the caller's test of it:
    // `if code: ...`; the last one goes on. The first two end at once -
    // `return code`, a line -: each in its own branch, no variable for the
    // code, no test of it
    const auto code = [](bool two) {
        Asm a;
        a.cd(0).jumpi("E1").cd(32).jumpi("E2");
        a.chain("m", 10).push(0).jump("R");
        a.label("E1").push(9).jump("R");
        a.label("E2").push(8).jump("R");
        a.label("R").ops({DUP1, ISZERO}).jumpi("OK");
        if (two) a.ops({DUP1}).push(1).op(SSTORE);
        a.push(0).op(MSTORE).push(32).push(0).op(RETURN);
        a.label("OK").chain("c", 10);
        for (u32 k = 0; k < 4; ++k) a.store(16 + k, 7);
        return a.op(STOP);
    };
    {
        const auto r = run_joined(Code(code(false)));
        INFO(dump_trace(r.trace));
        CHECK(r.complete);
        CHECK(count_op(r.trace, Op::RETURN) == 2);
        CHECK(count_op(r.trace, Op::SETVAR) == 0);
        CHECK(count_op(r.trace, Op::IF) == 2);
        CHECK(count_op(r.trace, Op::STORE) == 4);
    }
    {
        // `stor1 = code`, `return code`: once
        const auto r = run_joined(Code(code(true)));
        INFO(dump_trace(r.trace));
        CHECK(r.complete);
        CHECK(count_op(r.trace, Op::RETURN) == 1);
        CHECK(count_op(r.trace, Op::STORE) == 5);
        CHECK(count_op(r.trace, Op::IF) == 3);
    }
}

TEST_CASE("r12 joins: a function that calls itself found though its first return waits at a join") {
    Fixture fx;
    // f(n) = n ? n + f(n - 1) : 1, called on cd[0] (or cd[32]: the arms of a
    // test, one of them slow)
    Asm a;
    a.cd(64).jumpi("B");
    a.push("R").cd(0).jump("F");
    a.label("B").chain("b", 12).push("R").cd(32).jump("F");
    a.label("R").push(0).op(SSTORE).op(STOP);
    a.label("F").ops({DUP1, ISZERO}).jumpi("base");
    a.push("R1").push(1).ops({DUP3, SUB}).jump("F");
    a.label("R1").ops({ADD, SWAP1, JUMP});
    a.label("base").op(POP).push(1).ops({SWAP1, JUMP});
    const Code c(a);
    const auto r = run_joined(c);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    REQUIRE(r.found_internals.size() == 1);
    CHECK(r.found_internals[0].entry == a.labels.at("F"));
    CHECK(r.found_internals[0].nargs == 1);
    CHECK(r.found_internals[0].nresults == 1);
    CHECK(r.nodes < 100);
    CHECK(count_op(r.trace, Op::INTERNAL) == 1);  // (the arms joined before the call)
    CHECK(count_op(r.trace, Op::STORE) == 1);
}

TEST_CASE("r12 joins: a recursive function's start isn't in the call of a helper of its own") {
    Fixture fx;
    // F(n): check(n) - a helper: reverts when n is 0, else returns -; n is 1:
    // return; F(n - 1). Its two calls, from the arms of a test, meet one
    // block late, in the helper: the block they share there has the helper's
    // return address among its words. inside: the second call goes into F
    // past its start, the helper's return address and argument pushed there
    const auto code = [](bool inside) {
        Asm a;
        a.cd(0).jumpi("A");
        a.cd(32).jumpi("E");
        a.push("R").cd(64).jump("F");
        a.label("E").jump("E1").label("E1").push(0).ops({DUP1, REVERT});
        a.label("A").jump("A1").label("A1").push("R").cd(96);
        if (inside)
            a.push("HR").op(DUP2).jump("in").label("in").jump("H");
        else
            a.jump("F");
        a.label("R").store(0, 7).op(STOP);
        a.label("F").push("HR").op(DUP2).jump("H");
        a.label("HR").op(DUP1).push(1).op(EQ).jumpi("base");
        a.push("R1").push(1).ops({DUP3, SUB}).jump("F");
        a.label("R1").ops({POP, JUMP});
        a.label("base").ops({POP, JUMP});
        a.label("H").op(ISZERO).jumpi("fail").op(JUMP);
        a.label("fail").push(0).ops({DUP1, REVERT});
        return a;
    };
    for (const bool inside : {false, true}) {
        CAPTURE(inside);
        const Asm a = code(inside);
        const Code c(a);
        const auto r = run_at(c);
        INFO(dump_trace(r.trace));
        CHECK(r.complete);
        REQUIRE(r.found_internals.size() == 1);
        // its start, each call having run it (explored again knowing it);
        // else the first block past the helper's call
        CHECK(r.found_internals[0].entry == a.labels.at(inside ? "HR" : "F"));
        CHECK(r.found_internals[0].nargs == 1);
        // made a function: no jump to a word it doesn't know
        CHECK(text_of(a).find("aborted") == std::string::npos);
    }
}

TEST_CASE("r12 joins: arms that fail with an error each keep it, those that fail with one computed share it") {
    Fixture fx;
    // x is 1 or 2, or (own) a word of the calldata or twice it; `if x < gas:
    // revert with x`, else a revert of nothing: a tail that only fails
    const auto code = [](bool own) {
        Asm a;
        a.cd(0).jumpi("B");
        if (own) a.push(0x11).jump("J");
        else a.cd(32).jump("J");
        a.label("B");
        if (own) a.push(0x22).jump("J");
        else a.push(2).cd(32).op(0x02 /* MUL */).jump("J");
        a.label("J").ops({GAS, DUP2, LT}).jumpi("big");
        a.push(0).ops({DUP1, REVERT});
        a.label("big").push(0).op(MSTORE).push(32).push(0).op(REVERT);
        return a;
    };
    const auto shared = run_joined(Code(code(false))), each = run_joined(Code(code(true)));
    CHECK_MESSAGE(count_op(shared.trace, Op::REVERT) == 2, dump_trace(shared.trace));
    CHECK_MESSAGE(count_op(each.trace, Op::REVERT) == 4, dump_trace(each.trace));
    const std::string text = text_of(code(true));
    CHECK_MESSAGE(lines_with(text, "revert with 17") == 1, text);
    CHECK_MESSAGE(lines_with(text, "revert with 34") == 1, text);
    runs_as_evm(code(false), {{0, 5}, {1, 5}});
    runs_as_evm(code(true), {{0}, {1}});
}

namespace {

// while i < cd[0]: ok = cd[32] ? call cd[64] : 1; if not ok: revert with the
// call's return data; stor<i> = i. At the loop's head the last call is one
// iteration's or another's, or none
Asm calls_in_loop() {
    Asm a;
    a.push(0);
    a.label("head").op(DUP1).cd(0).ops({SWAP1, LT, ISZERO}).jumpi("out");
    a.cd(32).jumpi("call").push(1).jump("J");
    a.label("call");
    for (int k = 0; k < 5; ++k) a.push(0);
    a.cd(64).op(GAS).op(0xf1).jump("J");
    a.label("J").jumpi("ok");
    a.op(0x3d /* RETURNDATASIZE */).push(0).ops({DUP1, 0x3e /* RETURNDATACOPY */}).op(0x3d).push(0).op(REVERT);
    a.label("ok").ops({DUP1, DUP1, SSTORE});
    for (u32 k = 0; k < 3; ++k) a.op(DUP1).push(100 + k).op(SSTORE);
    a.push(1).op(ADD).jump("head");
    a.label("out").op(STOP);
    return a;
}

}  // namespace

TEST_CASE("r12 joins: arms kept apart while the return data of the call one of them made is read") {
    Fixture fx;
    const Asm a = calls_in_loop();
    const Code c(a);
    const auto r = run_joined(c);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    // each arm to the revert of its call's data, the stores after it once
    CHECK(count_op(r.trace, Op::UNDEFINED) == 0);
    CHECK(count_op(r.trace, Op::STORE) == 4);
    CHECK(text_of(a).find("aborted") == std::string::npos);
    runs_as_evm(a, {{}, {2, 0, 0x1234}, {2, 1, 0x1234}, {1, 1, 0x5678}});
    // the blocks something after them reads it from, before another call
    vm::Flow flow(c.map, {}, 0, mk_list({}), cx().budget.resource());
    REQUIRE(flow.ok());
    const auto at = [&](const std::string& l, u32 words) {
        SmallVec<Value, 4> st;
        for (u32 k = 0; k < words; ++k) st.push_back(Value::name(NameKind::TMP, k));
        return flow.state(a.labels.at(l), mk_list(st.span()));
    };
    REQUIRE(at("J", 2) != vm::Flow::kNone);
    CHECK(flow.reads_return(at("J", 2)));
    CHECK(!flow.reads_return(at("call", 1)));
    CHECK(flow.reads_return(at("ok", 1)));  // (round again: the arm without a call)
    CHECK(!flow.reads_return(at("out", 1)));
}

TEST_CASE("r12 joins: the lines what follows a block prints") {
    Fixture fx;
    // A: two stores, then to J; B: to J; J: a test, a return or a revert
    Asm a;
    a.cd(0).jumpi("B");
    a.label("A").store(1, 1).store(2, 2).jump("J");
    a.label("B").jump("J");
    a.label("J").cd(32).jumpi("fail");
    a.label("ok").push(32).push(0).op(RETURN);
    a.label("fail").push(0).ops({DUP1, REVERT});
    const Code c(a);
    vm::Flow flow(c.map, {}, 0, mk_list({}), cx().budget.resource());
    REQUIRE(flow.ok());
    const auto at = [&](const std::string& l) { return flow.state(a.labels.at(l), mk_list({})); };
    CHECK(flow.lines(at("A")) == 2);
    CHECK(flow.lines(at("B")) == 0);
    CHECK(flow.lines(at("J")) == 1);
    CHECK(flow.lines(at("ok")) == 1);
    // (every path, each apart: a test and what each branch prints)
    CHECK(flow.tail_lines(at("fail")) == 1);
    CHECK(flow.tail_lines(at("J")) == 3);
    CHECK(flow.tail_lines(at("A")) == 5);
    CHECK(flow.only_fails(at("fail")));
    CHECK(!flow.only_fails(at("J")));
    CHECK(!flow.only_fails(at("ok")));
}

TEST_CASE("r12 joins: past a jump the flow doesn't follow, once the exploration did") {
    Fixture fx;
    // the address in memory, as Vyper keeps where a private function returns
    Asm a;
    a.push("A").push(0).op(MSTORE).push(0).ops({MLOAD, JUMP});
    a.label("A");
    slow_arms(a, 4, 20);
    a.op(STOP);
    const Code c(a);
    const auto r = run_joined(c);
    INFO(dump_trace(r.trace));
    CHECK(r.complete);
    CHECK(count_op(r.trace, Op::STORE) == 4);
    // told the flow, a block it hadn't, then what follows it
    vm::Flow flow(c.map, {}, 0, mk_list({}), cx().budget.resource());
    REQUIRE(flow.ok());
    const auto at = [&](const std::string& l) { return flow.state(a.labels.at(l), mk_list({})); };
    CHECK(at("A") == vm::Flow::kNone);
    CHECK(flow.tail_lines(0) > vm::Flow::kMostLines);  // (what follows isn't known)
    CHECK(flow.learn(0, a.labels.at("A"), mk_list({})));
    CHECK(!flow.learn(0, a.labels.at("A"), mk_list({})));
    flow.relink({});
    REQUIRE(at("A") != vm::Flow::kNone);
    REQUIRE(at("skip1") != vm::Flow::kNone);
    CHECK(flow.join(at("skip1")));
    // and two more it goes on to
    CHECK(flow.learn(0, a.labels.at("skip2"), mk_list({Value::name(NameKind::TMP, 1)})));
    CHECK(flow.learn(0, a.labels.at("skip3"), mk_list({Value::name(NameKind::TMP, 1)})));
    flow.relink({});
    const u32 last = flow.state(a.labels.at("skip3"), mk_list({Value::name(NameKind::TMP, 1)}));
    REQUIRE(last != vm::Flow::kNone);
    const u64* above = flow.ancestors(last);
    REQUIRE(above);
    CHECK((above[0] & 1) == 1);
}

TEST_CASE("r12 joins: more calls than the flow holds: none") {
    Fixture fx;
    // code no path runs whose calls double seventeen times
    Asm a;
    a.push(0).jumpi("deep").op(STOP);
    a.label("deep").push("end").jump("f0").label("end").op(STOP);
    doubled_calls(a, 17);
    const Code c(a);
    vm::Flow flow(c.map, {}, 0, mk_list({}), cx().budget.resource());
    CHECK(!flow.ok());
    CHECK(flow.state(a.labels.at("deep"), mk_list({})) == vm::Flow::kNone);
}

TEST_CASE("r12 joins: the text a reader follows better is the one taken") {
    Fixture fx;
    // the arms of a test choose the error the function ends with, five
    // stores before it: `revert with 0x11111111`, `revert with 0x22222222`
    // told apart in the copies, one unnamed error in what is joined
    Asm a;
    a.cd(0).jumpi("B");
    a.push(0x11111111).jump("J");
    a.label("B").chain("b", 20).push(0x22222222).jump("J");
    a.label("J");
    for (u32 k = 0; k < 5; ++k) a.cd(64 + 32 * k).push(16 + k).op(SSTORE);
    a.push(0xe0).op(0x1b /* SHL */).push(0).op(MSTORE).push(4).push(0).op(REVERT);
    const Code c(a);
    vm::VmOptions o;
    o.both = true;
    CHECK(run_at(c, o).joined);
    const std::string text = text_of(a);
    CHECK_MESSAGE(lines_with(text, "0x11111111") == 1, text);
    CHECK_MESSAGE(lines_with(text, "0x22222222") == 1, text);
}

TEST_CASE("r12 joins: what a function's text shows, compared") {
    Fixture fx;
    using output::TextForms;
    const auto forms = [](const std::string& t) {
        FunctionInfo f;
        f.trace = parse_sexpr(t);
        return output::text_forms(f);
    };
    const std::string call = "(call 1 gas (calldataload 4) 0 (sized 4 0xa9059cbb) (sized 32 (calldataload 36)))";
    const std::string raw = "(call 1 gas (calldataload 4) 0 (sized 4 0xa9059cbb) (mem (range 128 32)))";
    const std::string other = "(call 2 gas (calldataload 4) 0 (sized 4 0x23b872dd) (sized 32 (calldataload 36)))";
    const TextForms named = forms("{" + call + " (stop)}"), twice = forms("{" + call + call + " (stop)}"),
                    memory = forms("{" + raw + " (stop)}"), two = forms("{" + call + other + " (stop)}");
    CHECK(named.raw_args == 0);
    CHECK(memory.raw_args == 1);
    CHECK(memory.mem_refs == 1);
    CHECK(TextForms::no_worse(named, twice));
    CHECK(!TextForms::no_worse(twice, named));   // longer
    CHECK(!TextForms::no_worse(memory, twice));  // shorter, but reads the memory as it is
    CHECK(!TextForms::no_worse(named, two));     // a function called isn't there
    // writes of memory: two more, or a tenth
    const auto lines = [](u32 stores, u32 writes) {
        std::string t = "{";
        for (u32 i = 0; i < stores; ++i) t += "(store 256 0 3 " + std::to_string(3 + i) + ")";
        for (u32 i = 0; i < writes; ++i) t += "(setmem (range (calldataload 4) 32) " + std::to_string(3 + i) + ")";
        return t + "(stop)}";
    };
    CHECK(TextForms::no_worse(forms(lines(3, 2)), forms(lines(9, 0))));
    CHECK(!TextForms::no_worse(forms(lines(3, 3)), forms(lines(9, 0))));
    CHECK(TextForms::no_worse(forms(lines(3, 44)), forms(lines(9, 40))));
    CHECK(!TextForms::no_worse(forms(lines(3, 45)), forms(lines(9, 40))));
}

TEST_CASE("r12 joins: how deep a function's text nests, as it is printed") {
    Fixture fx;
    using output::TextForms;
    const auto forms = [](const std::string& t) {
        FunctionInfo f;
        f.trace = parse_sexpr(t);
        return output::text_forms(f);
    };
    std::string five;
    for (u32 i = 0; i < 5; ++i) five += "(store 256 0 3 " + std::to_string(3 + i) + ")";
    // an arm that ends is a guard: what follows the if is no deeper
    const TextForms guard = forms("{(if (calldataload 4) {(return 1)} {" + five + "(stop)})}");
    CHECK(guard.depth == 1);
    CHECK(guard.depth_sum == 1);
    // both go on: an if and its else
    const TextForms arms =
        forms("{(if (calldataload 4) {" + five + "} {(store 256 0 4 1)}) (store 256 0 5 1) (stop)}");
    CHECK(arms.depth == 1);
    CHECK(arms.depth_sum == 6);
    // the mean: half a level more where the text has thirty lines or more
    std::string flat, deep;
    for (u32 i = 0; i < 40; ++i) flat += "(store 256 0 3 " + std::to_string(3 + i) + ")";
    for (u32 i = 0; i < 36; ++i) deep += "(store 256 0 3 " + std::to_string(3 + i) + ")";
    const TextForms f = forms("{" + flat + "(stop)}");
    CHECK(!TextForms::no_worse(forms("{(if (calldataload 4) {" + deep + "} {}) (stop)}"), f));
    CHECK(TextForms::no_worse(forms("{(if (calldataload 4) {(store 256 0 4 1)} {}) " + deep + "(stop)}"), f));
}
