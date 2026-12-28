// Round 12, package 5 B: a loop's pointers said by its index
// (src/output/pointers.cpp): `s = _5 + 32` before the loop, `mem[s]` and `s =
// s + 32` in it read `_5[idx]` - where every way round the loop adds the same
// number to both, and the pointer is read nowhere else.
//
// Each ast is run by the trace machine as it is, once the pass is through,
// and as its text, by the text's interpreter: the same effects.
#include "validate/stage_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

#include "core/context.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "validate_test_util.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace validate;

namespace
{
struct Fixture
{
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

const SeededWorld world{WorldConfig{.seed = 11}};

CallContext context(std::uint64_t word)
{
    CallContext c;
    c.caller = 0x1234;
    c.origin = c.caller;
    for (unsigned i = 0; i < 8; ++i)
        append_word(c.calldata, i == 0 ? Word{word} : world.word(0xf0, to_bytes(Word{i})));
    return c;
}

Effects machine(pan::Value ast, std::uint64_t word)
{
    std::vector<pan::FunctionInfo> fns(1);
    fns[0].kind = pan::FunctionInfo::Kind::Fallback;
    fns[0].trace = ast;
    pan::exec::Program p;
    p.functions = fns;
    pan::exec::Machine m{p};
    State state{world, 0x5678, Bytes{0x00}};
    Session session{state, context(word)};
    return run_machine(m, session);
}

Effects read_back(const std::string& text, std::uint64_t word)
{
    const auto program = text::parse(text);
    for (const auto& e : program.errors)
        MESSAGE(e, "\n", text);
    CHECK(program.errors.empty());
    text::Interpreter interp{program};
    State state{world, 0x5678, Bytes{0x00}};
    return interp.run(state, context(word));
}

/// the text of an ast after the pass; the ast, what the pass makes of it and
/// that text do the same
std::string said(std::string_view trace)
{
    const pan::Value ast = pan::V(trace), r = pan::output::index_pointers(ast);
    pan::output::TraceContext ctx;
    ctx.objects = true;
    const std::string text = "def _fallback(?) payable: # default function\n" + pan::output::print_trace(r, ctx);
    for (std::uint64_t w = 0; w < 6; ++w)
    {
        const auto before = machine(ast, w), after = machine(r, w), read = read_back(text, w);
        INFO("word ", w, "\n", text, "the ast:\n", to_string(before), "after the pass:\n", to_string(after), "its text:\n", to_string(read));
        CHECK(!before.end.inconclusive());
        CHECK(compare(before, after).verdict == Verdict::same);
        CHECK(compare(before, read).verdict == Verdict::same);
    }
    return text;
}

/// the pass leaves it as it is
void kept(std::string_view trace)
{
    const pan::Value ast = pan::V(trace);
    CHECK_MESSAGE(pan::output::index_pointers(ast) == ast, trace);
}

bool has(const std::string& text, std::string_view line) { return text.find(line) != std::string::npos; }

// tmp5: an array of up to 3 words of the calldata at 128
const std::string array =
    "(setvar tmp5 128) (setmem (range tmp5 32) (mask_shl 2 0 0 (calldataload 0))) "
    "(setmem (range (add 32 tmp5) 160) (calldata_bytes 32 160)) ";
const std::string end = "(return (data (mem (range 128 32))))}";
std::string loop(const std::string& body, const std::string& steps, const std::string& starts,
                 const std::string& test = "(lt loop0 (mem (range tmp5 32)))")
{
    return "(while " + test + " {" + body + " (continue loopid1 [" + steps + "])} loopid1 [" + starts + "]) ";
}
const std::string count = "(setvar loop0 (add 1 loop0)) ";
}  // namespace

TEST_CASE("r12 loop pointers: the words of an array, of the calldata, by the loop's index")
{
    Fixture fx;
    const auto text = said("{" + array + loop("(tstore loop0 (add (mem (range loop1 32)) (calldataload loop2)))",
                                               count + "(setvar loop1 (add 32 loop1)) (setvar loop2 (add 32 loop2))",
                                               "(setvar loop0 0) (setvar loop1 (add 32 tmp5)) (setvar loop2 64)") + end);
    INFO(text);
    CHECK(has(text, "_5[idx]"));
    CHECK(has(text, "cd[32 * idx + 64]"));
    CHECK(!has(text, " + 32\n"));
}

TEST_CASE("r12 loop pointers: an index that starts past 0, a pointer that moves two words, two ways round")
{
    Fixture fx;
    // idx from 1; both CONTINUEs move the pointer alike
    const auto text = said("{" + array + "(while (lt loop0 (mem (range tmp5 32))) {(if (eq 5 (mem (range loop1 32))) "
                           "{(continue loopid1 [(setvar loop0 (add 1 loop0)) (setvar loop1 (add 64 loop1))])} {}) "
                           "(tstore loop0 (mem (range loop1 32))) "
                           "(continue loopid1 [(setvar loop0 (add 1 loop0)) (setvar loop1 (add 64 loop1))])} loopid1 "
                           "[(setvar loop0 1) (setvar loop1 (add 32 tmp5))]) " + end);
    INFO(text);
    CHECK(has(text, "if 5 == mem[_5 + 64 * idx - 32]:\n"));
    CHECK(has(text, "transient[idx] = mem[_5 + 64 * idx - 32]\n"));
}

TEST_CASE("r12 loop pointers: a loop in a loop, its pointer started at the other's")
{
    Fixture fx;
    const auto text = said("{" + array +
                           "(while (lt loop0 2) {(while (lt loop2 2) {(tstore (add loop2 (mul 8 loop0)) (mem (range loop3 32))) "
                           "(continue loopid2 [(setvar loop2 (add 1 loop2)) (setvar loop3 (add 32 loop3))])} loopid2 "
                           "[(setvar loop2 0) (setvar loop3 loop1)]) "
                           "(continue loopid1 [(setvar loop0 (add 1 loop0)) (setvar loop1 (add 64 loop1))])} loopid1 "
                           "[(setvar loop0 0) (setvar loop1 (add 32 tmp5))]) " + end);
    INFO(text);
    CHECK(has(text, "transient[t + 8 * idx] = _5[2 * idx + t]\n"));
    CHECK(!has(text, " + 32\n"));
    CHECK(!has(text, " + 64\n"));
}

TEST_CASE("r12 loop pointers: kept where the index doesn't say them")
{
    Fixture fx;
    const std::string read = "(tstore loop0 (mem (range loop1 32)))", on = count + "(setvar loop1 (add 32 loop1))",
                      from = "(setvar loop0 0) (setvar loop1 (add 32 tmp5))";
    // (what the others are compared with)
    CHECK(pan::output::index_pointers(pan::V("{" + array + loop(read, on, from) + end)) != pan::V("{" + array + loop(read, on, from) + end));
    // read past the loop; by the loop's test
    kept("{" + array + loop(read, on, from) + "(tstore 9 loop1) " + end);
    kept("{" + array + loop(read, on, from, "(lt loop1 200)") + end);
    // ... past the loop in, by a loop around that has it too
    kept("{" + array + "(while (lt loop2 2) {" + loop(read, on, from) + "(tstore 9 loop1) (continue loopid2 [(setvar loop2 (add 1 loop2)) "
         "(setvar loop1 0)])} loopid2 [(setvar loop2 0) (setvar loop1 0)]) " + end);
    // moved by one way round only, or by another number; set on the way
    kept("{" + array + "(while (lt loop0 3) {(if (calldataload 32) {(continue loopid1 [(setvar loop0 (add 1 loop0))])} {}) " + read +
         " (continue loopid1 [" + on + "])} loopid1 [" + from + "]) " + end);
    kept("{" + array + loop(read, count + "(setvar loop1 (add (mem (range loop1 32)) loop1))", from) + end);
    kept("{" + array + loop(read + " (setvar loop1 (add 64 loop1)) " + read, on, from) + end);
    // no index: the pointer alone, another one that counts down
    kept("{" + array + loop("(tstore loop1 (mem (range loop1 32)))", "(setvar loop1 (add 32 loop1))", "(setvar loop1 160)", "(lt loop1 224)") + end);
    kept("{" + array + loop(read, "(setvar loop0 (add -1 loop0)) (setvar loop1 (add 32 loop1))", "(setvar loop0 3) (setvar loop1 (add 32 tmp5))", "loop0") + end);
    // its start changes in the loop: a word of memory it writes, a variable it sets
    kept("{" + array + loop(read + " (setmem (range 64 32) 7)", on, "(setvar loop0 0) (setvar loop1 (add 32 (mem (range 64 32))))") + end);
    kept("{" + array + loop(read + " (setvar tmp5 0)", on, from, "(lt loop0 3)") + end);
    // ... among more variables than a summary lists; or not among them
    std::string many;
    for (int i = 0; i < 40; ++i)
        many += "(setvar tmp" + std::to_string(20 + i) + " " + std::to_string(i) + ") ";
    kept("{" + array + loop(read + many + "(setvar tmp5 0)", on, from, "(lt loop0 3)") + end);
    CHECK(has(said("{" + array + loop(read + many, on, from) + end), " = _5[idx]\n"));
}

TEST_CASE("r12 loop pointers: loops one after the other share their variables' names")
{
    Fixture fx;
    const std::string read = "(tstore loop0 (mem (range loop1 32)))", on = count + "(setvar loop1 (add 32 loop1))",
                      from = "(setvar loop0 0) (setvar loop1 (add 32 tmp5))", past = "(tstore 9 loop1) ";
    const auto second = [&](const std::string& steps) {
        return "(while (lt loop0 2) {(tstore (add 16 loop0) (mem (range loop1 32))) (continue loopid2 [" + steps + "])} loopid2 [" + from + "]) ";
    };
    // what is read past the second loop is its own pointer: the first one's goes
    const auto text = said("{" + array + loop(read, on, from) + second(on) + past + end);
    INFO(text);
    CHECK(has(text, "transient[idx] = _5[idx]\n"));
    CHECK(has(text, "transient[idx + 16] = mem[s]\n"));
    CHECK(has(text, "transient[9] = s\n"));
    // ... in the second one's start, in one branch, where the other has a loop
    // of that name: the first one's
    kept("{" + array + loop(read, on, from) + "(while (lt loop0 2) {(tstore (add 16 loop0) (calldataload loop1)) (continue loopid2 [" + count +
         "(setvar loop1 (add 1 loop1))])} loopid2 [(setvar loop0 0) (setvar loop1 (add -160 loop1))]) " + end);
    kept("{" + array + loop(read, on, from) + "(if (calldataload 32) {" + second(count + "(setvar loop1 (add 1 loop1))") + "} {}) " + past + end);
    // ... at the next round of a loop around, before the loop
    kept("{" + array + "(while (lt loop3 1) {(continue loopid3 [(setvar loop3 (add 1 loop3)) (setvar loop1 (add 1 loop1))])} loopid3 "
         "[(setvar loop3 0) (setvar loop1 5)]) (while (lt loop2 2) {(tstore (add 40 loop2) loop1) " + loop(read, on, from) +
         "(continue loopid2 [(setvar loop2 (add 1 loop2))])} loopid2 [(setvar loop2 0)]) " + end);
    // (not where the round before leaves another loop's)
    const auto rounds = said("{" + array + "(while (lt loop2 2) {" + loop(read, on, from) + second(count + "(setvar loop1 (add 1 loop1))") + past +
                             "(continue loopid3 [(setvar loop2 (add 1 loop2))])} loopid3 [(setvar loop2 0)]) " + end);
    INFO(rounds);
    CHECK(has(rounds, " = _5[idx]\n"));
    CHECK(has(rounds, "transient[idx + 16] = mem["));
    CHECK(has(rounds, "transient[9] = "));
}

TEST_CASE("r12 loop pointers: every order of a few lines that share a name does the same")
{
    Fixture fx;
    // loop1 is the pointer of some loops, a count of others, read past them, in
    // a branch, at the next round of a loop around: each order of three of these
    unsigned n = 0;
    const auto id = [&] { return "loopid" + std::to_string(++n); };
    const auto on = [&](const std::string& read, const std::string& start, const std::string& step) {
        const std::string i = id();
        return "(while (lt loop0 2) {" + read + " (continue " + i + " [(setvar loop0 (add 1 loop0)) (setvar loop1 (add " + step +
               " loop1))])} " + i + " [(setvar loop0 0) (setvar loop1 " + start + ")]) ";
    };
    const auto at = [&] { return std::to_string(100 * ++n); };
    const auto pointer = [&] { return on("(tstore (add " + at() + " loop0) (mem (range loop1 32)))", "(add 32 tmp5)", "32"); };
    const auto counts = [&] { return on("(tstore (add " + at() + " loop0) loop1)", "7", "1"); };
    const auto goes_on = [&] { return on("(tstore (add " + at() + " loop0) (mem (range loop1 32)))", "(mask_shl 7 0 0 loop1)", "32"); };
    const auto read = [&] { return "(tstore " + at() + " loop1) "; };
    const auto sometimes = [&](const std::string& lines) { return "(if (mask_shl 1 0 0 (calldataload 0)) {" + lines + "} {}) "; };
    const auto twice = [&](const std::string& lines) {
        const std::string i = id();
        return "(while (lt loop2 2) {" + lines + "(continue " + i + " [(setvar loop2 (add 1 loop2))])} " + i + " [(setvar loop2 0)]) ";
    };
    const auto line = [&](unsigned k) -> std::string {
        switch (k)
        {
        case 0: return pointer();
        case 1: return counts();
        case 2: return goes_on();
        case 3: return read();
        case 4: return sometimes(pointer());
        case 5: return sometimes(counts());
        case 6: return sometimes(read());
        case 7: return twice(read() + pointer());
        case 8: return twice(pointer() + sometimes(counts()));
        default: return twice(sometimes(read()) + counts() + pointer());
        }
    };
    constexpr unsigned kinds = 10;
    unsigned said_by_index = 0, same = 0;
    for (unsigned k = 0; k < kinds * kinds * kinds; ++k)
    {
        n = 0;
        const std::string trace = "{" + array + counts() + line(k / (kinds * kinds)) + line(k / kinds % kinds) + line(k % kinds) + "(stop)}";
        const pan::Value ast = pan::V(trace), r = pan::output::index_pointers(ast);
        said_by_index += r != ast;
        for (std::uint64_t w = 0; w < 2; ++w)
        {
            const auto before = machine(ast, w), after = machine(r, w);
            if (!before.end.inconclusive() && compare(before, after).verdict == Verdict::same)
                ++same;
            else
                FAIL_CHECK(trace, "\nword ", w, "\n", to_string(before), "after the pass:\n", to_string(after), pan::dump_trace(r));
        }
    }
    CHECK(same == 2 * kinds * kinds * kinds);
    CHECK(said_by_index > 350);  // (what the pass is for)
}

TEST_CASE("r12 loop pointers: a line that says it over and over keeps the name")
{
    Fixture fx;
    // a place of the calldata read three times in a line: `cd[32 * idx + 64]` three times
    const std::string on = count + "(setvar loop1 (add 32 loop1))";
    kept("{" + array + loop("(tstore loop0 (add (calldataload loop1) (mul (calldataload loop1) (not (calldataload loop1)))))", on,
                            "(setvar loop0 0) (setvar loop1 64)", "(lt loop0 3)") + end);
    // an array's word is as short said by the index
    const auto text = said("{" + array + loop("(tstore loop0 (add (mem (range loop1 32)) (mul (mem (range loop1 32)) (not (mem (range loop1 32))))))", on,
                                               "(setvar loop0 0) (setvar loop1 (add 32 tmp5))", "(lt loop0 3)") + end);
    INFO(text);
    CHECK(has(text, "_5[idx]"));
    CHECK(!has(text, "mem[s]"));
    CHECK(!has(text, "s = s + 32\n"));
}

TEST_CASE("r12 loop pointers: a place of a longer sum, read once or twice")
{
    Fixture fx;
    // an encoding's: a buffer's place past an array of tmp8 words
    const std::string size = "(setvar tmp8 (mask_shl 2 0 0 (calldataload 32))) ", on = count + "(setvar loop1 (add 32 loop1))",
                      from = "(setvar loop0 0) (setvar loop1 (add 260 tmp5 (mul 32 tmp8)))", write = "(setmem (range loop1 32) (add 7 loop0))";
    const auto text = said("{" + array + size + loop(write, on, from, "(lt loop0 3)") + "(return (data (mem (range 256 320))))}");
    INFO(text);
    CHECK(has(text, "mem[_5 + 32 * _8 + 32 * idx + 260] = idx + 7\n"));
    CHECK(!has(text, " + 32\n"));
    // ... three times: its name is shorter
    kept("{" + array + size + loop(write + " (tstore loop0 (mem (range loop1 32))) (tstore (add 9 loop0) (mem (range loop1 32)))", on, from,
                            "(lt loop0 3)") + end);
}
