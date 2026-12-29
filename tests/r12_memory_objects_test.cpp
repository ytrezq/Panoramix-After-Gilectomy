// Round 12, package 5 B: the objects a function keeps in memory printed as
// the variables' that hold their places (src/output/objects.hpp) - `_5[idx]`,
// `_5.length`, `_7.field_256`, `address(_7.field_512)`, `mem128[idx]` - a
// notation for the same bytes, which the text's parser and its interpreter
// read back (validate/text_*).
//
// Each ast is run by the trace machine and its text, parsed back, by the
// text's interpreter: the same effects. What it prints is compared with what
// is written here - the objects as such, and memory as memory where the
// accesses don't say an object.
#include "validate/stage_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

#include "analysis/safemath.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "output/print.hpp"
#include "validate_test_util.hpp"

#include <memory>
#include <optional>
#include <string>
#include <tuple>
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

const SeededWorld world{WorldConfig{.seed = 7}};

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

std::string text_of(pan::Value ast)
{
    pan::output::TraceContext ctx;
    ctx.objects = true;
    return "def _fallback(?) payable: # default function\n" + pan::output::print_trace(ast, ctx);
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

/// the text of an ast, run back: the same effects as the ast's
std::string printed(std::string_view trace)
{
    const pan::Value ast = pan::V(trace);
    const std::string text = text_of(ast);
    for (std::uint64_t w = 0; w < 5; ++w)
    {
        const auto before = machine(ast, w), read = read_back(text, w);
        INFO("word ", w, "\n", text, "the ast:\n", to_string(before), "its text:\n", to_string(read));
        CHECK(!before.end.inconclusive());
        CHECK(compare(before, read).verdict == Verdict::same);
    }
    return text;
}

bool has(const std::string& text, std::string_view line) { return text.find(line) != std::string::npos; }

// tmp5: an array of 3 words of the calldata at 128; tmp7: a struct of 3 words at 320
const std::string objects =
    "(setvar tmp5 128) (setvar tmp7 320) "
    "(setmem (range tmp5 32) 3) "
    "(setmem (range (add 32 tmp5) 96) (calldata_bytes 32 96)) "
    "(setmem (range tmp7 32) (calldataload 128)) (setmem (range (add 32 tmp7) 32) (calldataload 160)) "
    "(setmem (range (add 64 tmp7) 32) (calldataload 192)) ";
const std::string next = "(continue loopid1 [(setvar loop0 (add 1 loop0))])} loopid1 [(setvar loop0 0)]) ";
}  // namespace

TEST_CASE("r12 memory objects: an array's elements and its length")
{
    Fixture fx;
    // the index of a loop, compared with the word at the variable; an element
    // at an offset of the index, at a number; its low bytes
    const auto text = printed("{" + objects +
                              "(while (lt loop0 (mem (range tmp5 32))) {"
                              "(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 32))) "
                              "(tstore (add 16 loop0) (mem (range (add 44 tmp5 (mul 32 loop0)) 20))) "
                              "(setmem (range (add 32 tmp5 (mul 32 loop0)) 32) (add 7 loop0)) " + next +
                              "(return (data (mem (range (add 64 tmp5) 32)) (mem (range (add 32 tmp5) 64))))}");
    INFO(text);
    CHECK(has(text, "_5.length = 3\n"));
    CHECK(has(text, "while idx < _5.length:\n"));
    CHECK(has(text, "transient[idx] = _5[idx]\n"));
    CHECK(has(text, "transient[idx + 16] = address(_5[idx])\n"));
    CHECK(has(text, "_5[idx] = idx + 7\n"));
    // (the bytes of several elements stay the range they are)
    CHECK(has(text, "return _5[1], _5[0 len 2]\n"));
    // (a loop from 0 on that reads the length first: no element before the first)
    const auto whole = printed("{" + objects + "(while (lt loop0 (mem (range tmp5 32))) {(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 32))) "
                               "(tstore (add 10 loop0) (mem (range (add tmp5 (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(whole);
    CHECK(has(whole, "transient[idx] = _5[idx]\n"));
    CHECK(has(whole, "transient[idx + 10] = mem[_5 + 32 * idx]\n"));
}

TEST_CASE("r12 memory objects: the first bytes of an array's word - a bytes4")
{
    Fixture fx;
    // the number they are; where they are in the word: its other bits cleared
    const auto text = printed("{" + objects + "(while (lt loop0 (mem (range tmp5 32))) {"
                              "(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 4))) "
                              "(tstore (add 8 loop0) (add 1 (mem (range (add 32 tmp5 (mul 32 loop0)) 16)))) "
                              "(tstore (add 16 loop0) (mask_shl 32 0 224 (mem (range (add 32 tmp5 (mul 32 loop0)) 4)))) "
                              "(tstore (add 24 loop0) (mul 0x100000000000000000000000000000000000000000000000000000000 (mem (range (add 32 tmp5 (mul 32 loop0)) 4)))) " + next +
                              "(return (data (mem (range (add 32 tmp5) 4)) (mem (range (add 40 tmp5) 8))))}");
    INFO(text);
    CHECK(has(text, "transient[idx] = _5[idx] >> 224\n"));
    CHECK(has(text, "transient[idx + 8] = (_5[idx] >> 128) + 1\n"));
    CHECK(has(text, "transient[idx + 16] = Mask(32, 224, _5[idx])\n"));
    CHECK(has(text, "transient[idx + 24] = Mask(32, 224, _5[idx])\n"));
    // (bytes of a list, bytes inside the word: what they are)
    CHECK(has(text, "return mem[_5 + 32 len 4], mem[_5 + 40 len 8]\n"));
}

TEST_CASE("r12 memory objects: an index that is some bits of a value; one that was the length before")
{
    Fixture fx;
    // (a table read by a byte of the calldata: 32 times it, a mask and one shift)
    const auto table = printed("{" + objects +
                               "(if (lt 2 (mask_shl 2 0 0 (calldataload 0))) {(stop)} {}) "
                               "(return (data (mem (range (add 32 tmp5 (mask_shl 1 0 5 (calldataload 0))) 32)) "
                               "(mem (range (add 32 tmp5 (mask_shl 1 1 4 (calldataload 0))) 32))))}");
    INFO(table);
    CHECK(has(table, "return _5["));
    CHECK(table.find("mem[_5 +") == table.find("mem[_5 + 32 len 96]"));
    // the counter of a loop that counted down from the length indexes the next
    const auto text = printed("{" + objects +
                              "(setvar tmp8 (calldataload 32)) (setmem (range tmp5 32) (mask_shl 2 0 0 tmp8)) "
                              "(while loop0 {(tstore loop0 1) (continue loopid1 [(setvar loop0 (add -1 loop0))])} "
                              "loopid1 [(setvar loop0 (mask_shl 2 0 0 tmp8))]) "
                              "(while (lt loop0 (mem (range tmp5 32))) {"
                              "(setmem (range (add 32 tmp5 (mul 32 loop0)) 32) loop0) "
                              "(continue loopid2 [(setvar loop0 (add 1 loop0))])} loopid2 [(setvar loop0 0)]) "
                              "(return (mem (range tmp5 128)))}");
    INFO(text);
    CHECK(has(text, "] = idx\n"));
    CHECK(text.find("mem[_5 + 32 * ") == std::string::npos);
}

TEST_CASE("r12 memory objects: an array a pointer walks, one word after another")
{
    Fixture fx;
    // no index to compare: a pointer from the word after its first on, 32
    // bytes at a time, as many times as that first word says
    const auto walk = [](const std::string& condition, const std::string& starts, const std::string& steps) {
        return printed("{" + objects + "(setvar tmp8 (mem (range tmp5 32))) (while " + condition +
                       " {(tstore loop1 (mem (range loop1 32))) (continue loopid1 [" + steps + "])} loopid1 [" + starts +
                       "]) (return (data (mem (range (add 32 tmp7) 32))))}");
    };
    const std::string from = "(setvar loop1 (add 32 tmp5))", on = "(setvar loop1 (add 32 loop1))";
    const auto array = [](const std::string& text) {
        INFO(text);
        CHECK(has(text, "_5.length = 3\n"));
        CHECK(has(text, "_8 = _5.length\n"));
        CHECK(text.find("mem[_5]") == std::string::npos);
    };
    // counted up to it, down from it; until the pointer is where the words end
    array(walk("(lt loop0 tmp8)", "(setvar loop0 0) " + from, "(setvar loop0 (add 1 loop0)) " + on));
    array(walk("loop0", "(setvar loop0 tmp8) " + from, "(setvar loop0 (add -1 loop0)) " + on));
    array(walk("(lt loop1 (add 32 tmp5 (mul 32 tmp8)))", from, on));
    const auto raw = [](const std::string& text) {
        INFO(text);
        CHECK(has(text, "mem[_5] = 3\n"));
        CHECK(has(text, "_8 = mem[_5]\n"));
    };
    // every other word of it; as many times as something else says; bytes,
    // counted 32 at a time
    raw(walk("(lt loop0 tmp8)", "(setvar loop0 0) " + from, "(setvar loop0 (add 1 loop0)) (setvar loop1 (add 64 loop1))"));
    raw(walk("(lt loop0 2)", "(setvar loop0 0) " + from, "(setvar loop0 (add 1 loop0)) " + on));
    raw(walk("(lt loop0 tmp8)", "(setvar loop0 0) " + from, "(setvar loop0 (add 32 loop0)) " + on));
}

TEST_CASE("r12 memory objects: an array made - a word for each its first one says")
{
    Fixture fx;
    // a new array: its length, its words zeroed as one range
    const auto filled = printed("{(setvar tmp5 128) (setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) "
                                "(setmem (range tmp5 32) tmp8) (setmem (range (add 32 tmp5) (mul 32 tmp8)) (calldata_bytes 64 (mul 32 tmp8))) "
                                "(return (data (mem (range tmp5 32)) (mem (range 160 96))))}");
    INFO(filled);
    CHECK(has(filled, "_5.length = _8\n"));
    CHECK(has(filled, "_5[0 len _8] = call.data[64 len 32 * _8]\n"));
    CHECK(has(filled, "return _5.length, mem[160 len 96]\n"));
    // ... the free memory's place past them
    const auto placed = printed("{(setmem (range 64 32) 128) (setvar tmp5 (mem (range 64 32))) (setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) "
                                "(setmem (range tmp5 32) tmp8) (setmem (range 64 32) (add 32 tmp5 (mul 32 tmp8))) "
                                "(return (data (mem (range tmp5 32)) (mem (range 64 32))))}");
    INFO(placed);
    CHECK(has(placed, "_5.length = _8\n"));
    CHECK(has(placed, "return _5.length, mem[64]\n"));
    // (as many bytes as its first word says: bytes)
    const auto bytes = printed("{(setvar tmp5 128) (setvar tmp8 (mul 32 (mask_shl 2 0 0 (calldataload 0)))) "
                               "(setmem (range tmp5 32) tmp8) (setmem (range (add 32 tmp5) tmp8) (calldata_bytes 64 tmp8)) "
                               "(return (data (mem (range (add 32 tmp5) 32)) (mem (range tmp5 32))))}");
    INFO(bytes);
    CHECK(has(bytes, "return _5.data[0], _5.length\n"));
}

TEST_CASE("r12 memory objects: a struct's members, as the storage's")
{
    Fixture fx;
    const auto text = printed("{" + objects +
                              // a word, its low bytes, bytes inside it, its top ones
                              "(tstore 1 (mem (range (add 32 tmp7) 32))) "
                              "(tstore 2 (mem (range (add 44 tmp7) 20))) "
                              "(tstore 3 (mem (range (add 40 tmp7) 4))) "
                              "(tstore 4 (mem (range (add 32 tmp7) 12))) "
                              // (a mask of as many bits: no second cast)
                              "(tstore 5 (mask_shl 160 0 0 (mem (range (add 44 tmp7) 20)))) "
                              // its first bytes where they are in it: a bytes4, a bytes20
                              "(tstore 6 (mask_shl 32 0 224 (mem (range (add 32 tmp7) 4)))) "
                              "(tstore 7 (mul 0x1000000000000000000000000 (mem (range (add 32 tmp7) 20)))) "
                              // set: the word, more of itself
                              "(setmem (range tmp7 32) (add 1 (mem (range tmp7 32)))) "
                              "(setmem (range (add 64 tmp7) 32) (add (calldataload 64) (mem (range (add 64 tmp7) 32)))) "
                              "(return (data (mem (range tmp7 32)) (mem (range (add 32 tmp7) 32)) (mem (range (add 64 tmp7) 32)) "
                              "(mem (range (add 44 tmp7) 20))))}");
    INFO(text);
    CHECK(has(text, "_7.field_0 = cd[128]\n"));
    CHECK(has(text, "transient[1] = _7.field_256\n"));
    CHECK(has(text, "transient[2] = address(_7.field_256)\n"));
    CHECK(has(text, "transient[3] = uint32(_7.field_416)\n"));
    CHECK(has(text, "transient[5] = address(_7.field_256)\n"));
    CHECK(has(text, "transient[4] = _7.field_416\n"));
    CHECK(has(text, "transient[6] = Mask(32, 224, _7.field_256)\n"));
    CHECK(has(text, "transient[7] = Mask(160, 96, _7.field_256)\n"));
    CHECK(has(text, "_7.field_0++\n"));
    CHECK(has(text, "_7.field_512 += cd[64]\n"));
    // (20 bytes of a list of bytes are no word: the bytes they are)
    CHECK(has(text, "return _7.field_0, _7.field_256, _7.field_512, mem[_7 + 44 len 20]\n"));
}

TEST_CASE("r12 memory objects: members read together, words written together")
{
    Fixture fx;
    // two arguments next to each other are one range of bytes: of words that
    // are each written by themselves, members
    const auto together = [](const std::string& second) {
        return printed("{(setvar tmp7 320) (setmem (range tmp7 32) (calldataload 0)) (setmem (range (add 32 tmp7) 32) (calldataload 32)) " + second +
                       " (tstore 1 (mem (range (add 32 tmp7) 32))) (return (data (mem (range tmp7 32)) (mem (range (add 32 tmp7) 64))))}");
    };
    const auto members = together("(setmem (range (add 64 tmp7) 32) (calldataload 64))");
    INFO(members);
    CHECK(has(members, "transient[1] = _7.field_256\n"));
    CHECK(has(members, "_7.field_512 = cd[64]\n"));
    CHECK(has(members, "return _7.field_0, mem[_7 + 32 len 64]\n"));
    // ... of bytes nothing writes as words, a buffer
    for (const std::string second : {"", "(setmem (range (add 64 tmp7) 64) (calldata_bytes 64 64))"})
    {
        const auto buffer = together(second);
        INFO(buffer);
        CHECK(has(buffer, "transient[1] = mem[_7 + 32]\n"));
        CHECK(buffer.find(".field_") == std::string::npos);
    }
}

TEST_CASE("r12 memory objects: an object another one points to")
{
    Fixture fx;
    // tmp7's third word is the place of tmp5's array; the array's elements
    // are places of structs
    const auto text = printed("{" + objects +
                              "(setmem (range (add 64 tmp7) 32) tmp5) "
                              "(setmem (range (add 32 tmp5) 32) tmp7) "
                              "(while (lt loop0 (mem (range (mem (range (add 64 tmp7) 32)) 32))) {"
                              "(tstore loop0 (mem (range (add 32 (mem (range (add 64 tmp7) 32)) (mul 32 loop0)) 32))) " + next +
                              "(setvar tmp9 (mem (range (add 32 tmp5) 32))) "
                              "(return (data (mem (range (add 32 tmp9) 32)) (mem (range tmp9 32))))}");
    INFO(text);
    CHECK(has(text, "_7.field_512 = _5\n"));
    CHECK(has(text, "while idx < _7.field_512.length:\n"));
    CHECK(has(text, "transient[idx] = _7.field_512[idx]\n"));
    CHECK(has(text, "return _9.field_256, _9.field_0\n"));
}

TEST_CASE("r12 memory objects: an element at a number - its index in bounds, not a value in its range")
{
    Fixture fx;
    // `if 0 >= length: revert`, then the first element
    const auto array = printed("{" + objects +
                               "(if (iszero (lt 0 (mem (range tmp5 32)))) {(revert None)} {}) "
                               "(return (data (mem (range (add 32 tmp5) 32))))}");
    INFO(array);
    CHECK(has(array, "return _5[0]\n"));
    // `if kind > 1: revert`: a struct's first member, an enum, and its others
    const auto record = printed("{" + objects +
                                "(setmem (range tmp7 32) (mask_shl 1 0 0 (calldataload 0))) "
                                "(if (lt 1 (mem (range tmp7 32))) {(revert None)} {}) "
                                "(return (data (mem (range (add 32 tmp7) 32)) (mem (range (add 64 tmp7) 32))))}");
    INFO(record);
    CHECK(has(record, "return _7.field_256, _7.field_512\n"));
    CHECK(record.find("_7[") == std::string::npos);
    CHECK(record.find("_7.length") == std::string::npos);
    // `if amount == 0: revert` where the amount is read for more: no length
    const auto amount = printed("{" + objects +
                                "(if (iszero (lt 0 (mem (range tmp7 32)))) {(revert None)} {}) (tstore 1 (mem (range tmp7 32))) "
                                "(return (data (mem (range (add 32 tmp7) 32))))}");
    INFO(amount);
    CHECK(has(amount, "transient[1] = _7.field_0\n"));
    CHECK(has(amount, "return _7.field_256\n"));
}

TEST_CASE("r12 memory objects: what one name of an object shows, its others have")
{
    Fixture fx;
    // tmp5 is written to tmp7's third word, tmp9 read from it: one array,
    // whose index only tmp9's accesses show
    const auto text = printed("{" + objects +
                              "(setmem (range (add 64 tmp7) 32) tmp5) (setmem (range (add 32 tmp5) 32) (calldataload 64)) "
                              "(setvar tmp9 (mem (range (add 64 tmp7) 32))) "
                              "(while (lt loop0 (mem (range tmp9 32))) {"
                              "(tstore loop0 (mem (range (add 32 tmp9 (mul 32 loop0)) 32))) " + next +
                              "(return (data (mem (range (add 32 tmp7) 32))))}");
    INFO(text);
    CHECK(has(text, "transient[idx] = _9[idx]\n"));
    CHECK(has(text, "_5.length = 3\n"));
    CHECK(has(text, "_5[0] = cd[64]\n"));
    CHECK(has(text, "_7.field_512 = _5\n"));
}

TEST_CASE("r12 memory objects: an array at a constant place")
{
    Fixture fx;
    const auto text = printed("{(setmem (range 128 32) 3) (setmem (range 160 96) (calldata_bytes 32 96)) "
                              "(while (lt loop0 (mem (range 128 32))) {"
                              "(tstore loop0 (mem (range (add 160 (mul 32 loop0)) 32))) " + next +
                              "(tstore 9 (mem (range 172 20))) (return (data (mem (range 192 32)) (mem (range 256 32))))}");
    INFO(text);
    CHECK(has(text, "mem128.length = 3\n"));
    CHECK(has(text, "while idx < mem128.length:\n"));
    CHECK(has(text, "transient[idx] = mem128[idx]\n"));
    // (at a number: its three words, no other)
    CHECK(has(text, "transient[9] = address(mem128[0])\n"));
    CHECK(has(text, "return mem128[1], mem[256]\n"));
    // two of them, the second one after the first's 32 * 3 bytes: up to it
    const auto two = printed("{(setmem (range 128 32) 7) (setmem (range 160 96) (calldata_bytes 32 96)) (setmem (range 256 32) 2) "
                             "(while (lt loop0 (mem (range 128 32))) {(tstore loop0 (mem (range (add 160 (mul 32 loop0)) 32))) " + next +
                             "(while (lt loop0 (mem (range 256 32))) {(setmem (range (add 288 (mul 32 loop0)) 32) loop0) "
                             "(continue loopid2 [(setvar loop0 (add 1 loop0))])} loopid2 [(setvar loop0 0)]) "
                             "(return (data (mem (range 224 32)) (mem (range 256 32)) (mem (range 320 32))))}");
    INFO(two);
    CHECK(has(two, "return mem128[2], mem256.length, mem256[1]\n"));
    // a length that is no number: whose a word at one is, the accesses don't
    // say; past the end, the next object's word (what it returns, encoded)
    const auto past = printed("{(setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) (setmem (range 128 32) tmp8) (setmem (range 160 96) (calldata_bytes 32 96)) "
                              "(while (lt loop0 tmp8) {(tstore loop0 (mem (range (add 160 (mul 32 loop0)) 32))) " + next +
                              "(tstore 9 (mem (range 192 32))) (setmem (range (add 160 (mul 32 tmp8)) 32) 32) (setmem (range (add 192 (mul 32 tmp8)) 32) tmp8) "
                              "(return (data (mem (range (add 160 (mul 32 tmp8)) 32)) (mem (range (add 192 (mul 32 tmp8)) 32)))) }");
    INFO(past);
    CHECK(has(past, "transient[idx] = mem128[idx]\n"));
    CHECK(has(past, "transient[9] = mem[192]\n"));
    CHECK(has(past, "mem[32 * _8 + 160] = 32\n"));
    CHECK(has(past, "mem[32 * _8 + 192] = _8\n"));
    // (from the last one down, the one before the index)
    const auto down = printed("{(setvar tmp8 (add 1 (mask_shl 1 0 0 (calldataload 0)))) (setmem (range 128 32) tmp8) (setmem (range 160 (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8))) "
                              "(while loop0 {(tstore loop0 (mem (range (add 128 (mul 32 loop0)) 32))) (continue loopid1 [(setvar loop0 (add -1 loop0))])} loopid1 [(setvar loop0 tmp8)]) "
                              "(return (data (mem (range 128 32))))}");
    INFO(down);
    CHECK(has(down, "transient[idx] = mem128[idx - 1]\n"));
    // (a variable of the storage has that name: memory as memory)
    const pan::Value same = pan::V("{(setmem (range 128 32) 3) (while (lt loop0 (mem (range 128 32))) {"
                                   "(tstore loop0 (mem (range (add 160 (mul 32 loop0)) 32))) " + next + "(stop)}");
    for (const std::string name : {"mem128", "mem160"})
    {
        pan::output::detail::ContractNames names;
        names.storage_names = {name};
        pan::output::detail::FnEnv env(nullptr, nullptr, same, &names);
        env.set_memory(pan::output::detail::MemoryObjects(same, nullptr));
        pan::output::detail::Out o(false);
        pan::output::detail::Printer(o, env).lines(same, 2);
        INFO(o.s);
        CHECK(has(o.s, name == "mem128" ? "= mem[32 * idx + 160]\n" : "= mem128[idx]\n"));
    }
    // the index compared with something else: 32 * i past a word is no array then
    const auto raw = printed("{(setmem (range 128 32) 3) (setmem (range 160 96) (calldata_bytes 32 96)) "
                             "(while (lt loop0 2) {(tstore loop0 (mem (range (add 160 (mul 32 loop0)) 32))) " + next +
                             "(return (data (mem (range 128 32))))}");
    INFO(raw);
    CHECK(has(raw, "transient[idx] = mem[32 * idx + 160]\n"));
    CHECK(has(raw, "return mem[128]\n"));
}

TEST_CASE("r12 memory objects: an array whose length no line shows")
{
    Fixture fx;
    // the write of its length is read by nothing, so the text has none: as many
    // words as its index is tested against, set together
    const std::string n = "(setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) ", set = "(setmem (range 160 (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8))) ";
    const auto text = printed("{" + n + set + "(while (lt loop0 tmp8) {(tstore loop0 (mem (range (add 160 (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(text);
    CHECK(has(text, "mem128[0 len _8] = call.data[32 len 32 * _8]\n"));
    CHECK(has(text, "transient[idx] = mem128[idx]\n"));
    // (an index one more: the words set together say where the first one is)
    const auto more = printed("{" + n + set + "(while (lt (add 1 loop0) tmp8) {(tstore loop0 (mem (range (add 192 (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(more);
    CHECK(has(more, "mem128[0 len _8] = call.data[32 len 32 * _8]\n"));
    CHECK(has(more, "transient[idx] = mem128[idx + 1]\n"));
    // ... or its words by the index alone: a range of them stays memory, and the
    // next element is the same array's
    const auto index = printed("{" + n + "(while (lt loop0 tmp8) {(setmem (range (add 160 (mul 32 loop0)) 32) loop0) " + next +
                               "(tstore 9 (sha3 (mem (range 160 (mul 32 (mask_shl 1 0 0 (calldataload 32))))))) "
                               "(while (lt (add 1 loop0) tmp8) {(tstore loop0 (mem (range (add 192 (mul 32 loop0)) 32))) "
                               "(continue loopid2 [(setvar loop0 (add 1 loop0))])} loopid2 [(setvar loop0 0)]) (stop)}");
    INFO(index);
    CHECK(has(index, "mem128[idx] = idx\n"));
    CHECK(has(index, "transient[idx] = mem128[idx + 1]\n"));
    CHECK(has(index, "transient[9] = sha3(mem[160 len "));
    // (tested against a number: of a fixed size, or no array; where the word
    // before is one of scratch, or the text has it, a part of it, or a buffer
    // it is in: no length)
    for (const auto& [test, start, word, end] :
         {std::tuple("2", "160", "", "(stop)}"), std::tuple("tmp8", "128", "", "(stop)}"),
          std::tuple("tmp8", "160", "(setmem (range 128 32) caller) ", "(return (data (mem (range 128 32))))}"),
          std::tuple("tmp8", "160", "(setmem (range 132 20) 7) ", "(return (data (mem (range 132 20))))}"),
          std::tuple("tmp8", "192", "(setmem (range 128 (mul 32 tmp8)) 0) ", "(return (data (mem (range 128 (mul 32 tmp8)))))}")})
    {
        const auto raw = printed("{" + n + set + word + "(while (lt loop0 " + test + ") {(tstore loop0 (mem (range (add " + start + " (mul 32 loop0)) 32))) " + next + end);
        INFO(raw);
        CHECK(has(raw, "transient[idx] = mem[32 * idx + " + std::string(start) + "]\n"));
    }
}

TEST_CASE("r12 memory objects: the index of one loop says nothing of another's, of the same name")
{
    Fixture fx;
    // tmp6: an encoding - 3 words from the calldata at its 7th -, its length
    // written after; the loop that copies its bytes counts to that length by
    // the first loop's variable
    const auto text = printed("{(setvar tmp6 512) (setvar tmp8 (calldataload 32)) "
                              "(while (lt loop0 3) {(setmem (range (add 224 tmp6 (mul 32 loop0)) 32) (calldataload (mul 32 loop0))) "
                              "(continue loopid1 [(setvar loop0 (add 1 loop0))])} loopid1 [(setvar loop0 0)]) "
                              "(setmem (range tmp6 32) (add 1000 (mul -1 tmp6))) "
                              "(while (lt loop0 (mem (range tmp6 32))) {(setmem (range (add 1024 loop0) 32) (mem (range (add 32 tmp6 loop0) 32))) "
                              "(continue loopid2 [(setvar loop0 (add 32 loop0))])} loopid2 [(setvar loop0 0)]) "
                              "(return (mem (range 1024 480)))}");
    INFO(text);
    CHECK(has(text, "mem[_6 + 32 * idx + 224] = cd[32 * idx]\n"));
    CHECK(has(text, "while idx < _6.length:\n"));
    CHECK(text.find("_6[") == std::string::npos);
}

TEST_CASE("r12 memory objects: a name two loops have is an object of each one's")
{
    Fixture fx;
    // loop1: the place of an array in the first loop, a pointer that moves in
    // the second, a struct's place in the third - and past it
    const auto text = printed("{" + objects +
                              "(while (lt loop0 (mem (range loop1 32))) {(tstore loop0 (mem (range (add 32 loop1 (mul 32 loop0)) 32))) "
                              "(continue loopid1 [(setvar loop0 (add 1 loop0)) (setvar loop1 tmp5)])} loopid1 [(setvar loop0 0) (setvar loop1 tmp5)]) "
                              "(tstore 30 (mem (range (add 64 loop1) 32))) "
                              "(while (lt loop0 3) {(setmem (range loop1 32) (calldataload (mul 32 loop0))) "
                              "(continue loopid2 [(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1))])} loopid2 [(setvar loop0 0) (setvar loop1 640)]) "
                              "(while (lt loop0 2) {(tstore (add 10 loop0) (mem (range (add 64 loop1) 32))) (setmem (range (add 32 loop1) 32) loop0) "
                              "(continue loopid3 [(setvar loop0 (add 1 loop0)) (setvar loop1 tmp7)])} loopid3 [(setvar loop0 0) (setvar loop1 tmp7)]) "
                              "(tstore 31 (mem (range (add 32 loop1) 32))) (return (mem (range 640 96)))}");
    INFO(text);
    CHECK(has(text, "while idx < s.length:\n"));
    CHECK(has(text, "transient[idx] = s[idx]\n"));
    CHECK(has(text, "transient[30] = s[1]\n"));
    CHECK(has(text, "mem[s] = cd[32 * idx]\n"));
    CHECK(!has(text, "s.length = "));
    CHECK(has(text, "transient[idx + 10] = s.field_512\n"));
    CHECK(has(text, "s.field_256 = idx\n"));
    CHECK(has(text, "transient[31] = s.field_256\n"));
    // past the loop its pointer stays where it moved to: the place of the next
    // array
    const auto past = printed("{(while (lt loop0 3) {(setmem (range loop1 32) (calldataload (mul 32 loop0))) "
                              "(continue loopid1 [(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1))])} loopid1 [(setvar loop0 0) (setvar loop1 640)]) "
                              "(setmem (range loop1 32) 2) (while (lt loop0 (mem (range loop1 32))) {(setmem (range (add 32 loop1 (mul 32 loop0)) 32) loop0) "
                              "(continue loopid2 [(setvar loop0 (add 1 loop0))])} loopid2 [(setvar loop0 0)]) (return (mem (range 640 192)))}");
    INFO(past);
    CHECK(has(past, "mem[s] = cd[32 * idx]\n"));
    CHECK(has(past, "s.length = 2\n"));
    CHECK(has(past, "s[idx] = idx\n"));
    // a loop in one: the name is the outer one's again past it
    const auto inner = printed("{" + objects +
                               "(while (lt loop0 2) {(while (lt loop2 3) {(setmem (range loop3 32) (calldataload (mul 32 loop2))) "
                               "(continue loopid2 [(setvar loop2 (add 1 loop2)) (setvar loop3 (add 32 loop3))])} loopid2 [(setvar loop2 0) (setvar loop3 640)]) "
                               "(tstore loop0 (mem (range (add 64 loop1) 32))) (setmem (range (add 32 loop1) 32) loop0) "
                               "(continue loopid1 [(setvar loop0 (add 1 loop0)) (setvar loop1 tmp7)])} loopid1 [(setvar loop0 0) (setvar loop1 tmp7)]) "
                               "(return (mem (range 640 96)))}");
    INFO(inner);
    CHECK(has(inner, "transient[idx] = s.field_512\n"));
    CHECK(has(inner, "s.field_256 = idx\n"));
}

TEST_CASE("r12 memory objects: a word at a constant place holds one thing after another")
{
    Fixture fx;
    // mem[64]: where bytes are, then - set to a place no sum tells from the
    // one before - where a call's words are
    const auto read_twice = [](const std::string& between, const std::string& first) {
        return printed("{(setmem (range 64 32) 512) (setvar tmp8 (mem (range 64 32))) (setmem (range tmp8 32) (mask_shl 5 0 0 (calldataload 0))) "
                       "(setmem (range (add 32 tmp8) 32) (calldataload 32)) "
                       "(tstore 1 (sha3 (mem (range (add 32 tmp8) (mem (range tmp8 32)))))) " + between +
                       "(setvar tmp9 (mem (range 64 32))) (setmem (range tmp9 32) " + first + ") (return (mem (range tmp9 32)))}");
    };
    const auto two = read_twice("(setmem (range 64 32) 1024) ", "(calldataload 64)");
    INFO(two);
    CHECK(has(two, "transient[1] = sha3(_8[all])\n"));
    CHECK(has(two, "mem[_9] = cd[64]\n"));
    // nothing written between: the same bytes, their length
    const auto one = read_twice("(setmem (range 96 32) 1024) ", "31");
    INFO(one);
    CHECK(has(one, "transient[1] = sha3(_8[all])\n"));
    CHECK(has(one, "_9.length = 31\n"));
}

TEST_CASE("r12 memory objects: one place, a buffer in one arm, an array in the other")
{
    Fixture fx;
    const std::string buffer = "(setmem (range tmp5 32) (calldataload 32)) (setmem (range (add 32 tmp5) 32) 64) (tstore 1 (sha3 (mem (range tmp5 64)))) ";
    const auto array = [](const std::string& n, const std::string& from) {
        return "(setmem (range tmp5 32) " + n + ") (setmem (range (add 32 tmp5) 96) (calldata_bytes " + from + " 96)) ";
    };
    const auto each = [](const std::string& to) {
        return "(while (lt loop0 (mem (range tmp5 32))) {(tstore (add " + to + " loop0) (mem (range (add 32 tmp5 (mul 32 loop0)) 32))) " + next;
    };
    // each arm is what it is; past them the place may hold either: memory
    const auto mixed = printed("{(setvar tmp5 128) (if (calldataload 0) {" + buffer + "} {" + array("3", "32") + each("10") + "}) (tstore 40 (mem (range tmp5 32))) (stop)}");
    INFO(mixed);
    CHECK(has(mixed, "mem[_5] = cd[32]\n"));
    CHECK(has(mixed, "mem[_5 + 32] = 64\n"));
    CHECK(has(mixed, "_5.length = 3\n"));
    CHECK(has(mixed, "while idx < _5.length:\n"));
    CHECK(has(mixed, "= _5[idx]\n"));
    CHECK(has(mixed, "transient[40] = mem[_5]\n"));
    // the array's words read past the arms: the buffer is read as one there
    const auto read = printed("{(setvar tmp5 128) (if (calldataload 0) {" + buffer + "} {" + array("3", "32") + each("10") + "}) "
                              "(tstore 40 (mem (range (add 64 tmp5) 32))) (stop)}");
    INFO(read);
    CHECK(has(read, "transient[40] = mem[_5 + 64]\n"));
    // ... as an array, whatever the arm left: the buffer's lines say what it is
    const auto as_array = printed("{(setvar tmp5 128) (if (calldataload 0) {(setmem (range tmp5 32) 2) (setmem (range (add 32 tmp5) 32) 64) "
                                  "(tstore 1 (sha3 (mem (range tmp5 64))))} {" + array("3", "32") + "}) " + each("50") + "(stop)}");
    INFO(as_array);
    CHECK(has(as_array, "mem[_5] = 2\n"));
    CHECK(has(as_array, "while idx < mem[_5]:\n"));
    // an array in both: one past them too
    const auto both = printed("{(setvar tmp5 128) (if (calldataload 0) {" + array("2", "64") + "} {" + array("3", "32") + "}) " + each("20") +
                              "(tstore 40 (mem (range tmp5 32))) (stop)}");
    INFO(both);
    CHECK(has(both, "_5.length = 2\n"));
    CHECK(has(both, "_5.length = 3\n"));
    CHECK(has(both, "= _5[idx]\n"));
    CHECK(has(both, "transient[40] = _5.length\n"));
    // the arm that leaves the buffer ends: what comes past it is the array's
    const auto ended = printed("{(setvar tmp5 128) (if (calldataload 0) {" + buffer + "(tstore 40 (mem (range tmp5 32))) (stop)} {" + array("3", "32") + "}) " + each("30") + "(stop)}");
    INFO(ended);
    CHECK(has(ended, "transient[40] = mem[_5]\n"));
    CHECK(has(ended, "_5.length = 3\n"));
    CHECK(has(ended, "= _5[idx]\n"));
}

TEST_CASE("r12 memory objects: one place, one thing after another - a call's data, a struct, a string")
{
    Fixture fx;
    // (a contract's `_4088`: the struct in one arm, the string past it. A
    // string's length is no length of the struct's first member)
    const auto text = printed("{(setvar tmp5 128) (setmem (range tmp5 32) 0xa9059cbb00000000000000000000000000000000000000000000000000000000) "
                              "(setmem (range (add 4 tmp5) 32) 7) (tstore 1 (sha3 (mem (range tmp5 36)))) "
                              "(if (calldataload 0) {(setmem (range tmp5 32) (calldataload 32)) (setmem (range (add 32 tmp5) 32) (calldataload 64)) "
                              "(setmem (range (add 64 tmp5) 32) 9) (tstore 2 (mem (range (add 12 tmp5) 20))) (tstore 3 (mem (range (add 64 tmp5) 32)))} {}) "
                              "(setmem (range tmp5 32) (calldataload 0)) "
                              "(setmem (range (add 32 tmp5) (mem (range tmp5 32))) (calldata_bytes 96 (mem (range tmp5 32)))) "
                              "(return (data (mem (range (add 32 tmp5) (mem (range tmp5 32))))))}");
    INFO(text);
    CHECK(has(text, "mem[_5] = 0xa9059cbb00000000000000000000000000000000000000000000000000000000\n"));
    CHECK(has(text, "mem[_5 + 4] = 7\n"));
    CHECK(has(text, "_5.field_0 = cd[32]\n"));
    CHECK(has(text, "_5.field_256 = cd[64]\n"));
    CHECK(has(text, "transient[2] = address(_5.field_0)\n"));
    CHECK(has(text, "transient[3] = _5.field_512\n"));
    CHECK(has(text, "_5.length = cd[0]\n"));
    CHECK(has(text, "return _5[all]\n"));
}

TEST_CASE("r12 memory objects: one place, its other words written before the first")
{
    Fixture fx;
    // each struct from its last word up; the second time, over a hash's data
    const auto made = [](const std::string& last, const std::string& first) {
        return "(setmem (range (add 64 tmp5) 32) " + last + ") (setmem (range (add 32 tmp5) 32) 7) (setmem (range tmp5 32) " + first + ") ";
    };
    const std::string reads = "(tstore 1 (mem (range (add 32 tmp5) 32))) (tstore 2 (mem (range tmp5 32))) (tstore 3 (mem (range (add 64 tmp5) 32))) ";
    const auto text = printed("{(setvar tmp5 128) (if (calldataload 0) {" + made("(calldataload 32)", "(calldataload 64)") + reads + "} {" +
                              made("(calldataload 96)", "(calldataload 128)") + reads + "}) (stop)}");
    INFO(text);
    CHECK(has(text, "_5.field_512 = cd[32]\n"));
    CHECK(has(text, "_5.field_512 = cd[96]\n"));
    CHECK(has(text, "_5.field_0 = cd[64]\n"));
    CHECK(text.find("mem[_5") == std::string::npos);
    // (read before the first word is written: another's bytes)
    const auto hashed = printed("{(setvar tmp5 128) (setmem (range (add 32 tmp5) 64) (calldata_bytes 0 64)) (tstore 4 (sha3 (mem (range (add 32 tmp5) 64)))) "
                                "(if (calldataload 0) {" + made("(calldataload 32)", "(calldataload 64)") + reads + "} {" + made("(calldataload 96)", "(calldataload 128)") +
                                reads + "}) (stop)}");
    INFO(hashed);
    CHECK(has(hashed, "mem[_5 + 32 len 64] = call.data[0 len 64]\n"));
    CHECK(has(hashed, "mem[_5 + 64] = cd[32]\n"));
}

TEST_CASE("r12 memory objects: one place, a constant one or where a loop's pointer stopped")
{
    Fixture fx;
    const auto arms = [](const std::string& before, const std::string& at, const std::string& first, const std::string& element) {
        return printed("{" + before + "(if (calldataload 0) {(setmem (range " + at + " 32) 32) (setmem (range " + first + " 32) 7) (tstore 1 (sha3 (mem (range " + at +
                       " 64))))} {(setmem (range " + at + " 32) 2) (setmem (range " + first + " 64) (calldata_bytes 32 64)) (while (lt loop0 (mem (range " + at +
                       " 32))) {(tstore (add 10 loop0) (mem (range " + element + " 32))) (continue loopid2 [(setvar loop0 (add 1 loop0))])} loopid2 "
                       "[(setvar loop0 0)])}) (stop)}");
    };
    // an empty array encoded in one arm (its offset, 32), an array in the other
    const auto constant = arms("", "128", "160", "(add 160 (mul 32 loop0))");
    INFO(constant);
    CHECK(has(constant, "mem[128] = 32\n"));
    CHECK(has(constant, "mem128.length = 2\n"));
    CHECK(has(constant, "while idx < mem128.length:\n"));
    CHECK(has(constant, "transient[idx + 10] = mem128[idx]\n"));
    const auto pointer = arms("(while (lt loop0 3) {(setmem (range loop1 32) (calldataload (mul 32 loop0))) "
                              "(continue loopid1 [(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1))])} loopid1 [(setvar loop0 0) (setvar loop1 640)]) ",
                              "loop1", "(add 32 loop1)", "(add 32 loop1 (mul 32 loop0))");
    INFO(pointer);
    CHECK(has(pointer, "mem[s] = cd[32 * idx]\n"));
    CHECK(has(pointer, "mem[s] = 32\n"));
    CHECK(has(pointer, "s.length = 2\n"));
    CHECK(has(pointer, "transient[idx + 10] = s[idx]\n"));
}

TEST_CASE("r12 memory objects: one place, what a loop's lines leave there is there at its head")
{
    Fixture fx;
    // the array before the loop; the second time round, the buffer it wrote
    const auto text = printed("{(setvar tmp5 128) (setmem (range tmp5 32) 3) (setmem (range (add 32 tmp5) 96) (calldata_bytes 32 96)) "
                              "(while (lt loop0 2) {(if (lt loop0 (mem (range tmp5 32))) {(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 32)))} {}) "
                              "(setmem (range tmp5 32) (calldataload 64)) (setmem (range (add 32 tmp5) 32) loop0) "
                              "(tstore (add 8 loop0) (sha3 (mem (range tmp5 64)))) " + next + "(tstore 40 (mem (range tmp5 32))) (stop)}");
    INFO(text);
    CHECK(has(text, "transient[idx] = mem[_5 + 32 * idx + 32]\n"));
    CHECK(has(text, "mem[_5] = cd[64]\n"));
    CHECK(has(text, "transient[40] = mem[_5]\n"));
    CHECK(text.find("_5[idx") == std::string::npos);
    // a variable set twice, each time to an array's place: an array's
    const auto merged = printed("{" + objects + "(setmem (range 640 32) 1) (setmem (range 672 32) (calldataload 64)) "
                                "(if (calldataload 0) {(setvar tmp6 tmp5)} {(setvar tmp6 640)}) (setmem (range tmp6 32) (mem (range tmp6 32))) "
                                "(while (lt loop0 (mem (range tmp6 32))) {(tstore loop0 (mem (range (add 32 tmp6 (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(merged);
    CHECK(has(merged, "while idx < _6.length:\n"));
    CHECK(has(merged, "transient[idx] = _6[idx]\n"));
}

TEST_CASE("r12 memory objects: past an array's end, by another of its names; from its end down")
{
    Fixture fx;
    // tmp5 has the length, tmp6 the next array's place; tmp4 is tmp5
    const auto text = printed("{" + objects + "(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (setmem (range tmp5 32) tmp8) "
                              "(setvar tmp6 (add 32 tmp5 (mul 32 tmp8))) (setmem (range tmp6 32) 9) (setvar tmp4 tmp5) "
                              "(while (lt loop0 tmp8) {(tstore loop0 (mem (range (add 32 tmp4 (mul 32 loop0)) 32))) "
                              "(tstore (add 8 loop0) (mem (range (add tmp4 (mul 32 tmp8) (mul -32 loop0)) 32))) " + next +
                              "(return (data (mem (range (add 32 tmp4 (mul 32 tmp8)) 32)) (mem (range (add tmp4 (mul 32 tmp8)) 32))))}");
    INFO(text);
    CHECK(has(text, "transient[idx] = _4[idx]\n"));
    CHECK(has(text, "transient[idx + 8] = _4["));
    CHECK(has(text, "return mem[_4 + 32 * _8 + 32], _4[_8 - 1]\n"));
    // two arrays by one variable, the second's place 32 * tmp8 + 32 past it:
    // its length bounds the index, its words are none of the first's
    const auto two = printed("{" + objects + "(setvar tmp8 (add 1 (mask_shl 1 0 0 (calldataload 0)))) (while (lt loop0 (mem (range tmp5 32))) {"
                             "(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 32))) "
                             "(if (iszero (lt loop0 (mem (range (add 32 tmp5 (mul 32 tmp8)) 32)))) {(stop)} {}) "
                             "(tstore (add 8 loop0) (mem (range (add 64 tmp5 (mul 32 tmp8) (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(two);
    CHECK(has(two, "transient[idx] = _5[idx]\n"));
    CHECK(has(two, " mem[_5 + 32 * _8 + 32]"));
    CHECK(two.find("transient[idx + 8] = mem[_5 + ") != std::string::npos);
    // (one the code compares with the length is in it, though it is the
    // length a later line sets: the array made shorter)
    const auto shorter = printed("{" + objects + "(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (if (iszero (lt tmp8 (mem (range tmp5 32)))) {(revert None)} {}) "
                                 "(setmem (range (add 32 tmp5 (mul 32 tmp8)) 32) 9) (setmem (range tmp5 32) tmp8) "
                                 "(return (data (mem (range (add 32 tmp5) 32)) (mem (range tmp5 32))))}");
    INFO(shorter);
    CHECK(has(shorter, "_5[_8] = 9\n"));
    CHECK(has(shorter, "_5.length = _8\n"));
    // (an element that bounds something else is an element)
    const auto value = printed("{" + objects + "(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (setvar tmp9 (calldataload 32)) "
                               "(if (iszero (lt tmp8 (mem (range tmp5 32)))) {(revert None)} {}) "
                               "(if (lt tmp9 (mem (range (add 32 tmp5 (mul 32 tmp8)) 32))) {(tstore 1 (mem (range (add 32 tmp5 (mul 32 tmp8)) 32)))} {}) (stop)}");
    INFO(value);
    CHECK(has(value, "if _9 < _5[_8]:\n"));
    // the bytes a call returned put after the array: a word of theirs
    const auto returned = printed("{(setmem (range 64 32) 128) (setvar tmp8 (add 1 (mask_shl 1 0 0 (calldataload 0)))) (setvar tmp5 128) "
                                  "(while (lt loop0 tmp8) {(setmem (range (add 32 tmp5 (mul 32 loop0)) 32) (calldataload (mul 32 loop0))) " + next +
                                  "(staticcall 1 1 0x2031 None None) (setmem (range (add 32 tmp5 (mul 32 tmp8)) (returndatasize 1)) "
                                  "(returndata_bytes 1 0 (returndatasize 1))) (return (data (mem (range (add 32 tmp5 (mul 32 tmp8)) 32)) (mem (range (add 32 tmp5) 32))))}");
    INFO(returned);
    CHECK(has(returned, "_5[idx] = cd[32 * idx]\n"));
    CHECK(has(returned, "return mem[_5 + 32 * _8 + 32], _5[0]\n"));
    // a word past two sizes no index is: of a buffer
    const auto sizes = printed("{(setvar tmp5 128) (setmem (range 128 200) (calldata_bytes 0 200)) (setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) "
                               "(setvar tmp9 (mask_shl 1 0 0 (calldataload 32))) (if (lt 5 tmp8) {(revert None)} {}) "
                               "(return (data (mem (range (add 32 tmp5 (mul 32 tmp8) (mul 32 tmp9)) 32))))}");
    INFO(sizes);
    CHECK(has(sizes, "return mem[_5 + 32 * _8 + 32 * _9 + 32]\n"));
    // the length a checked difference: its two terms, with nothing between
    pan::SafeMathTable table;
    table.fns.resize(1);
    table.fns[0].op = pan::SafeMathTable::Arith::Sub;
    pan::output::TraceContext ctx;
    ctx.objects = true;
    ctx.safemath = &table;
    const auto checked = pan::output::print_trace(
        pan::V("{(setmem (range 128 32) (safemath 0 tmp2 tmp3)) (while (lt loop0 (safemath 0 tmp2 tmp3)) {"
               "(setmem (range (add 160 (mul 32 loop0)) 32) loop0) " + next +
               "(setmem (range (add 160 (mul 32 tmp2) (mul -32 tmp3)) 32) 32) (stop)}"), ctx);
    INFO(checked);
    CHECK(has(checked, "mem128[idx] = idx\n"));
    CHECK(has(checked, "] = 32\n"));
    CHECK(checked.find("mem128[_2") == std::string::npos);
}

TEST_CASE("r12 memory objects: no element where the free memory was put, nor in a pointer that moves on")
{
    Fixture fx;
    // tmp5's array has tmp8 + tmp9 words, by a sum the text doesn't show as
    // its length (a checked one's result); the next array's length is past it
    const auto text = printed("{(setmem (range 64 32) 128) (setvar tmp5 (mem (range 64 32))) (setmem (range 64 32) (add 32 tmp5)) "
                              "(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (setvar tmp9 (mask_shl 1 1 -1 (calldataload 0))) "
                              "(setmem (range tmp5 32) (max (add tmp8 tmp9) (calldataload 256))) "
                              "(setmem (range 64 32) (add 32 tmp5 (mul 32 tmp8) (mul 32 tmp9))) "
                              "(setmem (range (add 32 tmp5 (mul 32 tmp8) (mul 32 tmp9)) 32) 7) "
                              "(while (lt loop0 (mem (range tmp5 32))) {(setmem (range (add 32 tmp5 (mul 32 loop0)) 32) loop0) " + next +
                              "(return (mem (range tmp5 128)))}");
    INFO(text);
    CHECK(has(text, "_5[idx] = idx\n"));
    CHECK(has(text, "mem[_5 + 32 * _8 + 32 * _9 + 32] = 7\n"));
    // a loop's pointer: what it is after the loop, with an index past it
    const auto moved = printed("{(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (while (lt loop0 2) {(setmem (range loop1 32) loop0) "
                               "(continue loopid1 [(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1))])} loopid1 "
                               "[(setvar loop0 0) (setvar loop1 256)]) (setmem (range (add 32 loop1 (mul 32 tmp8)) 32) 5) "
                               "(return (mem (range 256 192)))}");
    INFO(moved);
    CHECK(has(moved, "+ 32] = 5\n"));
    CHECK(moved.find(".length") == std::string::npos);
}

TEST_CASE("r12 memory objects: bytes and strings - the length, the bytes where they are")
{
    Fixture fx;
    const auto text = printed("{(setvar tmp5 128) (setmem (range tmp5 32) (calldataload 0)) "
                              "(setmem (range (add 32 tmp5) (mem (range tmp5 32))) (calldata_bytes 32 (mem (range tmp5 32)))) "
                              "(setvar tmp6 512) (setmem (range tmp6 32) 14) "
                              "(setmem (range (add 32 tmp6) 32) 0x5245534f4c5620434c45414e5550000000000000000000000000000000000000) "
                              "(return (data (mem (range (add 32 tmp5) (mem (range tmp5 32)))) (mem (range tmp6 64))))}");
    INFO(text);
    CHECK(has(text, "_5.length = cd[0]\n"));
    CHECK(has(text, "_5.data[0 len _5.length] = call.data[32 len _5.length]\n"));
    CHECK(has(text, "return _5[all], mem[_6 len 64]\n"));
    CHECK(has(text, "_6.length = 14\n"));
    CHECK(has(text, "_6.data[0] = 'RESOLV CLEANUP', Bytes(18, 0)\n"));
}

TEST_CASE("r12 memory objects: the bytes of an object copied word by word")
{
    Fixture fx;
    // to 8 bytes past their start: each word read holds bytes the copy wrote
    // before it; from the last one down; each read as an address
    const auto copy = [](const std::string& bytes, const std::string& way) {
        return printed("{(setvar tmp5 128) (setmem (range tmp5 32) (mul 32 (calldataload 0))) "
                       "(setmem (range (add 32 tmp5) (mem (range tmp5 32))) (calldata_bytes 32 (mem (range tmp5 32)))) "
                       "(setmem (range 168 (mem (range tmp5 32))) (wordwise " + bytes + " 168 " + way + ")) "
                       "(return (mem (range 160 200)))}");
    };
    const std::string all = "(mem (range (add 32 tmp5) (mem (range tmp5 32))))";
    CHECK(has(copy(all, "1"), "mem[168 len _5.length] = _5[all]  # word by word\n"));
    CHECK(has(copy(all, "-1"), "mem[168 len _5.length] = _5[all]  # word by word, the last first\n"));
    CHECK(has(copy("(words 0 160 " + all + ")", "1"), "mem[168 len _5.length] = address[](_5[all])  # word by word\n"));
}

TEST_CASE("r12 memory objects: some of the bytes after a length")
{
    Fixture fx;
    // a call's data made in place: 68 bytes, the next place right after them
    const auto made = printed("{(setvar tmp5 512) (setmem (range (add 36 tmp5) 32) (calldataload 32)) (setmem (range (add 68 tmp5) 32) (calldataload 64)) "
                              "(setmem (range tmp5 32) 68) (setmem (range 64 32) (add 100 tmp5)) (setmem (range (add 32 tmp5) 4) 2835717307) "
                              "(setmem (range (add 100 tmp5) 32) 9) "
                              "(return (data (mem (range (add 32 tmp5) 68)) (mem (range (add 36 tmp5) 32)) (mem (range (add 68 tmp5) 32)) (mem (range (add 100 tmp5) 32))))}");
    INFO(made);
    CHECK(has(made, "_5.length = 68\n"));
    CHECK(has(made, "_5.data[0 len 4] = 0xa9059cbb\n"));
    CHECK(has(made, "_5.data[4] = cd[32]\n"));
    CHECK(has(made, "_5.data[36] = cd[64]\n"));
    CHECK(has(made, "mem[_5 + 100] = 9\n"));
    CHECK(has(made, "return _5.data[0 len 68], _5.data[4], _5.data[36], mem[_5 + 100]\n"));
    // as many as a variable says that was set to the length; one of them, by a loop's variable
    const auto read = printed("{(setvar tmp5 128) (setmem (range tmp5 32) (add 4 (mask_shl 2 0 0 (calldataload 0)))) (setmem (range (add 32 tmp5) 64) (calldata_bytes 32 64)) "
                              "(setvar tmp3 (mem (range tmp5 32))) (setmem (range 1024 tmp3) (mem (range (add 32 tmp5) tmp3))) "
                              "(while (lt loop0 tmp3) {(tstore loop0 (mem (range (add 32 tmp5 loop0) 1))) " + next +
                              "(return (data (mem (range 1024 64)) (mem (range (add 36 tmp5) 20))))}");
    INFO(read);
    CHECK(has(read, "mem[1024 len _3] = _5.data[0 len _3]\n"));
    CHECK(has(read, "transient[idx] = _5.data[idx len 1]\n"));
    CHECK(has(read, "return mem[1024 len 64], _5.data[4 len 20]\n"));
}

TEST_CASE("r12 memory objects: data the code decodes - its length checked to be as many bytes as it reads")
{
    Fixture fx;
    // (word by word, as a struct is made; the first one `first` to 16 more, by the call's first word)
    const auto words = [](const std::string& first) {
        return "(setvar tmp5 (add 128 (mask_shl 6 0 5 (calldataload 0)))) (setmem (range tmp5 32) (add " + first + " (mul 4 (calldataload 0)))) "
               "(setmem (range (add 32 tmp5) 32) (calldataload 32)) (setmem (range (add 64 tmp5) 32) (calldataload 64)) "
               "(setmem (range (add 96 tmp5) 32) (calldataload 96)) ";
    };
    const std::string three = "(tstore 0 (mem (range (add 32 tmp5) 32))) (tstore 1 (mem (range (add 76 tmp5) 20))) (tstore 2 (mem (range (add 96 tmp5) 32))) (stop)}";
    // three values after `require _5.length >= 64`, `... >= 96`: by a variable that holds it, by the word itself, a
    // signed test or not
    for (const std::string test : {"(setvar tmp1 (mem (range tmp5 32))) (if (slt tmp1 64) {(revert 0)} {}) (if (slt tmp1 96) {(revert 0)} {}) ",
                                   "(if (lt (mem (range tmp5 32)) 96) {(revert 0)} {}) ", "(if (gt 96 (mem (range tmp5 32))) {(revert 0)} {}) ",
                                   "(if (iszero (gt (mem (range tmp5 32)) 95)) {(revert 0)} {}) "})
    {
        const auto text = printed("{" + words("92") + test + three);
        INFO(text);
        CHECK(has(text, "_5.length = "));
        CHECK(has(text, "transient[0] = _5.data[0]\n"));
        CHECK(has(text, "transient[1] = address(_5.data[32])\n"));
        CHECK(has(text, "transient[2] = _5.data[64]\n"));
    }
    // a signature: 65 bytes, the last of them read alone
    const auto signature = printed("{" + words("61") + "(if (iszero (eq (mem (range tmp5 32)) 65)) {(revert 0)} {}) (tstore 0 (mem (range (add 32 tmp5) 32))) "
                                   "(tstore 1 (mem (range (add 64 tmp5) 32))) (tstore 2 (mem (range (add 96 tmp5) 1))) (stop)}");
    INFO(signature);
    CHECK(has(signature, "if _5.length != 65:\n"));
    CHECK(has(signature, "transient[1] = _5.data[32]\n"));
    CHECK(has(signature, "transient[2] = _5.data[64 len 1]\n"));
    // a member: more of them than such a number's bytes; a number of no words
    for (const std::string test : {"(if (lt (mem (range tmp5 32)) 64) {(revert 0)} {}) ", "(if (lt (mem (range tmp5 32)) 100) {(revert 0)} {}) ",
                                   "(if (iszero (eq (mem (range tmp5 32)) 100)) {(revert 0)} {}) "})
    {
        const auto text = printed("{" + words("92") + test + three);
        INFO(text);
        CHECK(has(text, "_5.field_0 = "));
        CHECK(has(text, "transient[1] = address(_5.field_512)\n"));
    }
    // what a call returned, or a copy of what was sent: no length is its first word, whatever that is compared with
    const auto returned = printed("{(setvar tmp5 (add 128 (mask_shl 6 0 5 (calldataload 0)))) (setmem (range tmp5 128) (calldata_bytes 0 128)) "
                                  "(if (lt (mem (range tmp5 32)) 96) {(stop)} {}) " + three);
    INFO(returned);
    CHECK(has(returned, "if mem[_5] < 96:\n"));
    CHECK(has(returned, "transient[0] = mem[_5 + 32]\n"));
    // another name of the place, which shows words at numbers alone: the same data
    const auto names = printed("{" + words("92") + "(setmem (range 64 32) (add 160 tmp5)) (setmem (range (mem (range 64 32)) 32) tmp5) (setvar tmp6 (mem (range (mem (range 64 32)) 32))) "
                               "(if (lt (mem (range tmp5 32)) 96) {(revert 0)} {}) (tstore 0 (mem (range (add 32 tmp5) 32))) (tstore 1 (mem (range (add 64 tmp6) 32))) (stop)}");
    INFO(names);
    CHECK(has(names, "transient[0] = _5.data[0]\n"));
    CHECK(has(names, "transient[1] = _6.data[32]\n"));
}

TEST_CASE("r12 memory objects: bytes at a constant place")
{
    Fixture fx;
    // as many as the word at 128 says, set together, and read; a word of theirs
    // at a number, where the length is one: up to it
    const auto text = printed("{(setvar tmp8 (mask_shl 5 0 0 (calldataload 0))) (setmem (range 128 32) tmp8) (setmem (range 160 tmp8) (calldata_bytes 32 tmp8)) "
                              "(tstore 1 (sha3 (mem (range 160 (mem (range 128 32)))))) (tstore 2 (mem (range 160 4))) (tstore 3 (mem (range 192 32))) "
                              "(return (data (mem (range 128 32))))}");
    INFO(text);
    CHECK(has(text, "mem128.length = _8\n"));
    CHECK(has(text, "mem128.data[0 len _8] = call.data[32 len _8]\n"));
    CHECK(has(text, "transient[1] = sha3(mem128[all])\n"));
    CHECK(has(text, "transient[2] = mem128.data[0 len 4]\n"));
    CHECK(has(text, "transient[3] = mem[192]\n"));
    CHECK(has(text, "return mem128.length\n"));
    const auto number = printed("{(setmem (range 128 32) 68) (setmem (range 160 (mem (range 128 32))) (calldata_bytes 32 (mem (range 128 32)))) "
                                "(return (data (mem (range 164 32)) (mem (range 196 32)) (mem (range 228 32))))}");
    INFO(number);
    CHECK(has(number, "return mem128.data[4], mem128.data[36], mem[228]\n"));
}

TEST_CASE("r12 memory objects: bytes at a constant place, their length in no line - a number's digits")
{
    Fixture fx;
    // `new bytes(42)`, the hex of an address from its last digit on, `buffer[i]` with i below 42: the length's write is
    // gone, nothing reads it
    const auto digits = [](const std::string& before, const std::string& bound, const std::string& after) {
        return printed("{" + before + "(setmem (range 160 42) (sized 42 0)) (while (gt loop0 1) {(if (iszero (lt loop0 " + bound + ")) {(revert 0)} {}) "
                       "(setmem (range (add 160 loop0) 1) (sized 1 (add 48 (mask_shl 3 0 0 loop1)))) "
                       "(continue loopid1 [(setvar loop0 (add -1 loop0)) (setvar loop1 (div loop1 16))])} loopid1 [(setvar loop0 41) (setvar loop1 (calldataload 32))]) " +
                       after + "}");
    };
    const auto text = digits("", "42", "(return (data (sized 32 7) (mem (range 162 40)) (sized 24 0) (mem (range 160 32))))");
    INFO(text);
    CHECK(has(text, "mem128.data[0 len 42] = "));
    CHECK(has(text, "mem128.data[idx len 1] = "));
    CHECK(has(text, "mem128.data[2 len 40]"));
    // (a word of it may be another thing's, on another path)
    CHECK(has(text, "mem[160]\n"));
    // the word before them is something's; an index tested against another number
    for (const auto& other : {digits("(setmem (range 128 32) (calldataload 0)) ", "42", "(return (data (mem (range 128 32)) (mem (range 162 40))))"),
                              digits("", "43", "(return (data (sized 32 7) (mem (range 162 40))))")})
    {
        INFO(other);
        CHECK(has(other, "mem[160 len 42] = "));
        CHECK(has(other, "mem[idx + 160 len 1] = "));
        CHECK(has(other, "mem[162 len 40]"));
    }
}

TEST_CASE("r12 memory objects: an array's words read or set together")
{
    Fixture fx;
    // tmp5: an array of tmp8 words of the calldata at 128, told by nothing but
    // as many words set, or read, as its first one says
    const std::string n = "(setvar tmp5 128) (setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) (setmem (range tmp5 32) tmp8) ";
    const std::string filled = n + "(setmem (range (add 32 tmp5) (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8))) ";
    const auto text = printed("{" + filled +
                              "(setmem (range 1024 (mul 32 (mem (range tmp5 32)))) (mem (range (add 32 tmp5) (mul 32 (mem (range tmp5 32)))))) "
                              "(setmem (range 1536 (mul 32 tmp8)) (words 0 160 (mem (range (add 32 tmp5) (mul 32 tmp8))))) "
                              "(tstore 1 (sha3 (data (sized 32 7) (mem (range (add 32 tmp5) (mul 32 tmp8)))))) "
                              "(return (data (mem (range 1024 96)) (mem (range 1536 96)) (mem (range (add 64 tmp5) 32))))}");
    INFO(text);
    CHECK(has(text, "_5.length = _8\n"));
    CHECK(has(text, "_5[0 len _8] = call.data[32 len 32 * _8]\n"));
    CHECK(has(text, "mem[1024 len 32 * _5.length] = _5[0 len _5.length]\n"));
    CHECK(has(text, "mem[1536 len 32 * _8] = address[](_5[0 len _8])\n"));
    CHECK(has(text, "transient[1] = sha3(7, _5[0 len _8])\n"));
    CHECK(has(text, "return mem[1024 len 96], mem[1536 len 96], _5[1]\n"));
    // from an index on, two of them, the rest; copied word by word where the
    // two places may meet
    const auto part = printed("{" + objects + "(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (setvar tmp6 (add 200 (mul 8 (calldataload 0)))) "
                              "(while (lt loop0 (mem (range tmp5 32))) {(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 32))) " + next +
                              "(setmem (range 1024 64) (mem (range (add 64 tmp5) 64))) "
                              "(setmem (range 1536 (add 96 (mul -32 tmp8))) (mem (range (add 32 tmp5 (mul 32 tmp8)) (add 96 (mul -32 tmp8))))) "
                              "(setmem (range tmp6 (mul 32 tmp8)) (wordwise (mem (range (add 32 tmp5) (mul 32 tmp8))) tmp6 1)) "
                              "(return (data (mem (range 1024 64)) (mem (range 1536 96)) (mem (range 192 128))))}");
    INFO(part);
    CHECK(has(part, "mem[1024 len 64] = _5[1 len 2]\n"));
    CHECK(has(part, "] = _5[_8 len -_8 + 3]\n"));
    CHECK(has(part, "mem[_6 len 32 * _8] = _5[0 len _8]  # word by word\n"));
    // at a constant place
    const auto constant = printed("{(setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) (setmem (range 128 32) tmp8) "
                                  "(setmem (range 160 (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8))) (tstore 2 (mem (range 128 32))) "
                                  "(tstore 1 (sha3 (mem (range 160 (mul 32 tmp8))))) (stop)}");
    INFO(constant);
    CHECK(has(constant, "mem128.length = _8\n"));
    CHECK(has(constant, "mem128[0 len _8] = call.data[32 len 32 * _8]\n"));
    CHECK(has(constant, "transient[1] = sha3(mem128[0 len _8])\n"));
}

TEST_CASE("r12 memory objects: the values written out again are named as they print - no part of an object's address")
{
    Fixture fx;
    // `path[i]` and `path[i + 1]`, five times each: the text has no `_5 + 32 *
    // idx` to name (two members of a struct at it, else). A long index does
    // print, each time
    const std::string at = "(mem (range (add 32 tmp5 (mul 32 loop0)) 32))", after = "(mem (range (add 64 tmp5 (mul 32 loop0)) 32))";
    std::string body, far;
    for (int i = 0; i < 5; ++i)
    {
        body += "(tstore (add " + std::to_string(10 * i) + " loop0) (add " + at + " (mul " + std::to_string(i + 2) + " " + after + "))) ";
        far += "(tstore " + std::to_string(100 + i) + " (add " + std::to_string(i + 1) +
               " (mem (range (add 32 tmp5 (mul 32 (mask_shl 1 0 0 (add 7 (mul (calldataload 32) (calldataload 64) (calldataload 96)))))) 32)))) ";
    }
    const pan::Value ast = pan::V("{" + objects + "(while (lt (add 1 loop0) (mem (range tmp5 32))) {" + body + next + far + "(stop)}");
    pan::output::TraceContext ctx;
    ctx.objects = true;
    const pan::Value named = pan::output::name_repeats(ast, ctx);
    const std::string text = text_of(named);
    INFO(text);
    CHECK(has(text, "_1 = _5[idx]\n"));
    CHECK(has(text, "_2 = _5[idx + 1]\n"));
    CHECK(has(text, "transient[idx + 40] = _1 + 6 * _2\n"));
    CHECK(text.find("_5 + 32") == std::string::npos);
    CHECK(text.find(".field_") == std::string::npos);
    for (std::uint64_t w = 0; w < 3; ++w)
    {
        const auto before = machine(ast, w), then = machine(named, w), read = read_back(text, w);
        CHECK(compare(before, then).verdict == Verdict::same);
        CHECK(compare(before, read).verdict == Verdict::same);
    }
    // an array zeroed, as many bytes as other lines say again: its range has
    // their number, the zeroes none of their own (`_5[0 len _8] = Bytes(_3, 0)`)
    const std::string n = "(mask_shl 2 0 0 (add 7 (calldataload 32) (mul (calldataload 64) (calldataload 96)))) ", wide = "(mul 32 " + n + ")";
    const pan::Value zeroed = pan::V("{(setvar tmp5 128) (setmem (range tmp5 32) " + n + ") (setmem (range (add 32 tmp5) " + wide + ") (sized " + wide + " 0)) "
                                     "(tstore 1 (add 5 " + wide + ")) (tstore 2 (add 9 " + wide + ")) (tstore 3 (add 11 " + wide + ")) (return (data (mem (range 128 160))))}");
    const std::string zeroes = text_of(pan::output::name_repeats(zeroed, ctx));
    INFO(zeroes);
    CHECK(has(zeroes, "] = 0\n"));
    CHECK(zeroes.find("Bytes(") == std::string::npos);
}

TEST_CASE("r12 memory objects: words together that are no array's stay memory")
{
    Fixture fx;
    // past its end: the next object's; bytes: no words; a buffer: no length
    const auto text = printed("{" + objects + "(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (setmem (range tmp5 32) tmp8) "
                              "(setmem (range (add 32 tmp5) (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8))) "
                              "(setmem (range 1024 64) (mem (range (add 32 tmp5 (mul 32 tmp8)) 64))) "
                              "(setvar tmp6 512) (setmem (range tmp6 32) (mask_shl 5 0 0 (calldataload 0))) "
                              "(setmem (range (add 32 tmp6) (mem (range tmp6 32))) (calldata_bytes 32 (mem (range tmp6 32)))) "
                              "(setmem (range 1088 64) (mem (range (add 32 tmp6) 64))) "
                              "(setvar tmp4 768) (setmem (range (add 32 tmp4) 64) (calldata_bytes 64 64)) "
                              "(setmem (range 1152 (mul 32 tmp8)) (mem (range (add 32 tmp4) (mul 32 tmp8)))) (return (mem (range 1024 192)))}");
    INFO(text);
    CHECK(has(text, "mem[1024 len 64] = mem[_5 + 32 * _8 + 32 len 64]\n"));
    CHECK(has(text, "mem[1088 len 64] = _6.data[0 len 64]\n"));
    CHECK(has(text, "mem[1152 len 32 * _8] = mem[_4 + 32 len 32 * _8]\n"));
    // an array its index alone tells: no word says how many
    const auto indexed = printed("{(setvar tmp5 128) (setmem (range tmp5 128) (calldata_bytes 0 128)) (while (lt loop0 3) {"
                                 "(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 32))) " + next +
                                 "(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (tstore 9 (sha3 (mem (range (add 32 tmp5) (mul 32 tmp8))))) (stop)}");
    INFO(indexed);
    CHECK(has(indexed, "transient[idx] = _5[idx]\n"));
    CHECK(has(indexed, "transient[9] = sha3(mem[_5 + 32 len 32 * _8])\n"));
    // the buffer one arm leaves: no range of it past the join
    const auto joined = printed("{(setvar tmp5 128) (setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (if (calldataload 0) "
                                "{(setmem (range tmp5 32) (calldataload 32)) (setmem (range (add 32 tmp5) 32) 64) (tstore 1 (sha3 (mem (range tmp5 64))))} "
                                "{(setmem (range tmp5 32) tmp8) (setmem (range (add 32 tmp5) (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8)))}) "
                                "(tstore 9 (sha3 (mem (range (add 32 tmp5) (mul 32 tmp8))))) (stop)}");
    INFO(joined);
    CHECK(has(joined, "_5[0 len _8] = call.data[32 len 32 * _8]\n"));
    CHECK(has(joined, "transient[9] = sha3(mem[_5 + 32 len 32 * _8])\n"));
}

TEST_CASE("r12 memory objects: a struct ends where the code keeps the next object's place")
{
    Fixture fx;
    // tmp7's first word points to an array 64 bytes on; the free memory after both
    const auto text = printed("{(setmem (range 64 32) 320) (setvar tmp7 (mem (range 64 32))) "
                              "(setmem (range 64 32) (add 160 tmp7)) "
                              "(setmem (range tmp7 32) (add 64 tmp7)) (setmem (range (add 32 tmp7) 32) (calldataload 32)) "
                              "(setmem (range (add 64 tmp7) 32) 1) (setmem (range (add 96 tmp7) 32) (calldataload 64)) "
                              "(return (data (mem (range (add 32 tmp7) 32)) (mem (range (add 96 tmp7) 32))))}");
    INFO(text);
    CHECK(has(text, "_7.field_0 = _7 + 64\n"));
    CHECK(has(text, "_7.field_256 = cd[32]\n"));
    CHECK(has(text, "mem[_7 + 64] = 1\n"));
    CHECK(has(text, "return _7.field_256, mem[_7 + 96]\n"));
}

TEST_CASE("r12 memory objects: a struct ends where the memory taken for it was checked to")
{
    Fixture fx;
    // two members at tmp7: the word after them is another object's, and nothing
    // keeps its place but the check of it
    const std::string at = "(setvar tmp7 (add 128 (mask_shl 1 0 5 (calldataload 0)))) ";
    const std::string words = "(setmem (range tmp7 32) (calldataload 32)) (setmem (range (add 32 tmp7) 32) (calldataload 64)) "
                              "(setmem (range (add 64 tmp7) 32) (calldataload 96)) ";
    const std::string end = "(return (data (mem (range tmp7 32)) (mem (range (add 32 tmp7) 32)) (mem (range (add 64 tmp7) 32))))}";
    const auto all = printed("{" + at + words + end), two = printed("{" + at + "(if (gt (add 64 tmp7) 18446744073709551615) {(revert None)} {}) " + words + end);
    INFO(all, two);
    CHECK(has(all, "return _7.field_0, _7.field_256, _7.field_512\n"));
    CHECK(has(two, "return _7.field_0, _7.field_256, mem[_7 + 64]\n"));
}

TEST_CASE("r12 memory objects: an object ends where the next one starts, whatever says that place")
{
    Fixture fx;
    // tmp8 is 64 past tmp7, the free memory 128 past it: 64 past tmp8
    const auto text = printed("{(setmem (range 64 32) 320) (setvar tmp7 (mem (range 64 32))) (setvar tmp8 (add 64 tmp7)) "
                              "(setmem (range 64 32) (add 128 tmp7)) (setmem (range tmp7 32) (calldataload 96)) "
                              "(setmem (range (add 32 tmp7) 32) tmp8) (setmem (range tmp8 32) (calldataload 32)) "
                              "(setmem (range (add 32 tmp8) 32) (calldataload 64)) "
                              "(setmem (range (add 64 tmp8) 32) 0xa9059cbb00000000000000000000000000000000000000000000000000000000) "
                              "(return (data (mem (range (add 32 tmp7) 32)) (mem (range (add 32 tmp8) 32)) (mem (range (add 64 tmp8) 32))))}");
    INFO(text);
    CHECK(has(text, "_8.field_256 = cd[64]\n"));
    CHECK(has(text, "mem[_8 + 64] = 0xa9059cbb"));
    CHECK(has(text, "return _7.field_256, _8.field_256, mem[_8 + 64]\n"));
    // an array of one word: what is after it is no element
    const auto one = printed("{(setvar tmp5 128) (setvar tmp9 (mask_shl 1 0 0 (calldataload 0))) (setmem (range tmp5 32) 1) "
                             "(setmem (range (add 32 tmp5) 32) (calldataload 32)) (if (iszero (lt tmp9 (mem (range tmp5 32)))) {(revert None)} {}) "
                             "(tstore 1 (mem (range (add 32 tmp5 (mul 32 tmp9)) 32))) (setmem (range (add 64 tmp5) 32) 7) "
                             "(return (data (mem (range (add 64 tmp5) 32)) (mem (range (add 32 tmp5) 32))))}");
    INFO(one);
    CHECK(has(one, "_5.length = 1\n"));
    CHECK(has(one, "_5[0] = cd[32]\n"));
    CHECK(has(one, "transient[1] = _5[_9]\n"));
    CHECK(has(one, "mem[_5 + 64] = 7\n"));
    CHECK(has(one, "return mem[_5 + 64], _5[0]\n"));
}

TEST_CASE("r12 memory objects: bytes built in place - a length that is a distance, a selector first")
{
    Fixture fx;
    // the encoding of a call kept as bytes: another variable holds it
    const auto text = printed("{(setvar tmp5 128) (setmem (range tmp5 32) (add 164 (mul -1 tmp5))) "
                              "(setmem (range (add 32 tmp5) 4) 0xa9059cbb) (setmem (range (add 36 tmp5) 32) (calldataload 32)) "
                              "(setvar tmp6 tmp5) (return (data (mem (range tmp6 32)) (mem (range (add 32 tmp5) 36))))}");
    INFO(text);
    CHECK(has(text, "_5.length = "));
    CHECK(has(text, "_5.data[0 len 4] = 0xa9059cbb\n"));
    CHECK(text.find(".field_") == std::string::npos);
    // a call's data at the place the bytes it returned are at next: the list of
    // a selector and an argument is no length
    const auto again = printed("{(setvar tmp5 128) (setmem (range tmp5 32) (data (sized 4 0x70a08231) (sized 28 (mask_shl 224 32 -32 (calldataload 32))))) "
                               "(tstore 1 (sha3 (mem (range tmp5 32)))) (setmem (range tmp5 32) (mask_shl 5 0 0 (calldataload 0))) "
                               "(setmem (range (add 32 tmp5) 32) (calldataload 64)) "
                               "(return (data (sized 32 (sha3 (mem (range (add 32 tmp5) (mem (range tmp5 32))))))))}");
    INFO(again);
    CHECK(has(again, "mem[_5] = Bytes(4, 0x70a08231), "));
    CHECK(has(again, "_5.length = "));
    CHECK(has(again, "sha3(_5[all])"));
    // ... nor its selector alone: the array copied there next is one
    const auto copied = printed("{(setvar tmp5 128) (setmem (range tmp5 32) 0x70a0823100000000000000000000000000000000000000000000000000000000) "
                                "(setmem (range (add 4 tmp5) 32) (calldataload 0)) (tstore 9 (sha3 (mem (range tmp5 36)))) "
                                "(setmem (range tmp5 32) 3) (setmem (range (add 32 tmp5) 96) (calldata_bytes 32 96)) "
                                "(while (lt loop0 (mem (range tmp5 32))) {(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(copied);
    CHECK(has(copied, "mem[_5] = 0x70a08231"));
    CHECK(has(copied, "_5.length = 3\n"));
    CHECK(has(copied, "transient[idx] = _5[idx]\n"));
    // ... nor an event's words: an address, a hash, a truth
    for (const auto& [value, said] : {std::pair{"caller", "caller"}, {"(mask_shl 160 0 0 (calldataload 32))", "address("}, {"(sha3 (calldataload 32))", "sha3("},
                                      {"(iszero (calldataload 32))", "not cd["}})
    {
        const auto event = printed("{(setvar tmp5 128) (setmem (range tmp5 32) " + std::string{value} + ") (setmem (range (add 32 tmp5) 32) (calldataload 0)) "
                                   "(log0 (mem (range tmp5 64))) (setmem (range tmp5 32) 3) (setmem (range (add 32 tmp5) 3) 0x616263) "
                                   "(return (data (sized 32 (sha3 (mem (range (add 32 tmp5) (mem (range tmp5 32))))))))}");
        INFO(event);
        CHECK(has(event, "mem[_5] = " + std::string{said}));
        CHECK(has(event, "_5.length = 3\n"));
        CHECK(has(event, "sha3(_5[all])"));
    }
}

TEST_CASE("r12 memory objects: bytes built in place - the free memory put where they end, by other variables")
{
    Fixture fx;
    // (an encoding kept: words, then its length - tmp3 + 64 bytes 64 past
    // tmp4 -, the free memory 32 and as many past it, rounded up or not)
    for (const std::string end : {"(add 160 tmp8)", "(add 96 tmp4 (mask_shl 251 5 0 (add 95 tmp3)))"})
    {
        const auto text = printed("{(setmem (range 64 32) 128) (setvar tmp4 (mem (range 64 32))) (setmem (range 64 32) (add 64 tmp4)) "
                                  "(setvar tmp3 (mask_shl 2 0 0 (calldataload 0))) (setvar tmp7 (add 64 tmp4)) (setvar tmp8 (add tmp3 tmp4)) "
                                  "(setmem (range (add 32 tmp7) 32) (calldataload 32)) (setmem (range (add 64 tmp7) 32) (calldataload 64)) "
                                  "(setmem (range tmp7 32) (add 64 tmp3)) (setmem (range 64 32) " + end + ") (setvar tmp9 tmp7) (tstore 1 tmp9) "
                                  "(return (data (mem (range tmp7 32)) (mem (range (add 32 tmp7) 32))))}");
        INFO(text);
        CHECK(has(text, "_7.length = _3 + 64\n"));
        CHECK(has(text, "_7.data[0] = cd[32]\n"));
        CHECK(has(text, "return _7.length, _7.data[0]\n"));
    }
    // ... somewhere else: a struct, its first word a number of something
    const auto other = printed("{(setmem (range 64 32) 128) (setvar tmp4 (mem (range 64 32))) (setmem (range 64 32) (add 64 tmp4)) "
                               "(setvar tmp3 (mask_shl 2 0 0 (calldataload 0))) (setvar tmp7 (add 64 tmp4)) "
                               "(setmem (range (add 32 tmp7) 32) (calldataload 32)) (setmem (range (add 64 tmp7) 32) (calldataload 64)) "
                               "(setmem (range tmp7 32) (add 64 tmp3)) (setmem (range 64 32) (add 160 tmp4)) (setvar tmp9 tmp7) (tstore 1 tmp9) "
                               "(return (data (mem (range tmp7 32)) (mem (range (add 32 tmp7) 32))))}");
    INFO(other);
    CHECK(has(other, "_7.field_0 = _3 + 64\n"));
    CHECK(has(other, "return _7.field_0, _7.field_256\n"));
}

TEST_CASE("r12 memory objects: words only written - a struct where they are all its room, a buffer else")
{
    Fixture fx;
    // the place where the free memory is put once, no sum of what it was: a
    // return's encoding, that no word anything reads keeps
    const auto last = [](const std::string& then) {
        return printed("{(setmem (range 64 32) 128) (setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) (setvar tmp5 (add 160 (mul 32 tmp8))) "
                       "(setmem (range 64 32) tmp5) (setmem (range tmp5 32) 32) (setmem (range (add 32 tmp5) 32) tmp8) " + then +
                       "(return (mem (range (add 64 tmp5) 64)))}");
    };
    const auto encoding = last("");
    INFO(encoding);
    CHECK(has(encoding, "mem[_5] = 32\n"));
    CHECK(has(encoding, "mem[_5 + 32] = _8\n"));
    const auto kept = last("(tstore 1 (mem (range 64 32))) ");
    INFO(kept);
    CHECK(has(kept, "_5.field_0 = 32\n"));
    // the free memory is put right after its three words
    const auto text = printed("{(setmem (range 64 32) 128) (setvar tmp5 (mem (range 64 32))) (setmem (range 64 32) (add 96 tmp5)) "
                              "(setmem (range tmp5 32) (calldataload 0)) (setmem (range (add 32 tmp5) 32) (calldataload 32)) "
                              "(setmem (range (add 64 tmp5) 32) (calldataload 64)) (return (mem (range 128 96)))}");
    INFO(text);
    CHECK(has(text, "_5.field_512 = cd[64]\n"));
    // ... they are written where it is, and it stays: what a return or a log is
    // encoded in
    const auto raw = printed("{(setmem (range 64 32) 128) (setvar tmp4 (mem (range 64 32))) (setmem (range 64 32) (add 64 tmp4)) "
                             "(setvar tmp5 (add 64 tmp4)) (setmem (range 64 32) tmp5) (setmem (range tmp5 32) 64) "
                             "(setmem (range (add 32 tmp5) 32) (calldataload 32)) (return (mem (range 192 64)))}");
    INFO(raw);
    CHECK(has(raw, "mem[_5 + 32] = cd[32]\n"));
    CHECK(raw.find(".field_") == std::string::npos);
    // (... by a variable set to another's sum: `mem[64] = _5` keeps none either)
    const auto named = printed("{(setmem (range 64 32) 128) (setvar tmp4 (mem (range 64 32))) (setvar tmp3 (mask_shl 1 0 0 (calldataload 0))) "
                               "(setvar tmp5 (add 32 tmp4 (mul 32 tmp3))) (setmem (range 64 32) tmp5) (setmem (range tmp5 32) 64) "
                               "(setmem (range (add 32 tmp5) 32) (calldataload 32)) (return (mem (range 128 128)))}");
    INFO(named);
    CHECK(has(named, "mem[_5 + 32] = cd[32]\n"));
    CHECK(named.find(".field_") == std::string::npos);
    // one word past the first: a member of what a word of memory points to, a
    // word of a buffer where the variable is a sum
    const auto one = printed("{(setmem (range 128 160) (calldata_bytes 0 160)) (setmem (range 512 32) 128) (setvar tmp6 (mem (range 512 32))) "
                             "(setvar tmp3 (mask_shl 1 0 0 (calldataload 0))) (setvar tmp4 (add 128 (mul 32 tmp3))) "
                             "(return (data (mem (range (add 32 tmp6) 32)) (mem (range (add 32 tmp4) 32))))}");
    INFO(one);
    CHECK(has(one, "return _6.field_256, mem[_4 + 32]\n"));
    // ... checked to be in a range, it is a distance in data another contract
    // encoded: what is there is none of its members
    const auto decoded = [](const std::string& check) {
        return printed("{(setmem (range 128 160) (calldata_bytes 0 160)) (setmem (range 128 32) 64) (setvar tmp6 (mem (range 128 32))) " + check +
                       "(tstore 1 (mem (range (add 128 tmp6) 32))) (return (data (mem (range (add 160 tmp6) 32))))}");
    };
    const auto offset = decoded("(if (gt tmp6 0xffffffffffffffff) {(revert None)} {}) ");
    INFO(offset);
    CHECK(has(offset, "transient[1] = mem[_6 + 128]\n"));
    const auto pointer = decoded("");
    INFO(pointer);
    CHECK(has(pointer, "transient[1] = _6.field_1024\n"));
}

TEST_CASE("r12 memory objects: bytes - a literal of its length, a number's room, words written by an index")
{
    Fixture fx;
    const auto literal = printed("{(setvar tmp5 128) (setmem (range tmp5 32) 2) "
                                 "(setmem (range (add 32 tmp5) 32) 0x80b9000000000000000000000000000000000000000000000000000000000000) "
                                 "(return (data (mem (range tmp5 32)) (mem (range (add 32 tmp5) 2))))}");
    INFO(literal);
    CHECK(has(literal, "_5.length = 2\n"));
    CHECK(has(literal, "return _5.length, _5.data[0 len 2]\n"));
    // 100 bytes, the next place 132 on
    const auto room = printed("{(setmem (range 64 32) 128) (setvar tmp5 (mem (range 64 32))) (setmem (range tmp5 32) 100) "
                              "(setmem (range (add 32 tmp5) 32) (calldataload 0)) (setmem (range (add 64 tmp5) 32) (calldataload 32)) "
                              "(setmem (range 64 32) (add 132 tmp5)) (return (data (mem (range tmp5 32)) (mem (range (add 32 tmp5) 32))))}");
    INFO(room);
    CHECK(has(room, "_5.length = 100\n"));
    CHECK(has(room, "_5.data[32] = cd[32]\n"));
    // two values encoded, for a hash: 64, then as many bytes up to the next
    // place; one of them read, or all of them numbers: a struct's
    const auto encoded = [](const std::string& first, const std::string& second, const std::string& read) {
        return printed("{(setmem (range 64 32) 128) (setvar tmp5 (mem (range 64 32))) (setmem (range (add 32 tmp5) 32) " + first +
                       ") (setmem (range (add 64 tmp5) 32) " + second + ") (setmem (range tmp5 32) 64) (setmem (range 64 32) (add 96 tmp5)) "
                       "(return (data (mem (range " + read + " 32))))}");
    };
    const auto values = encoded("(calldataload 0)", "(calldataload 32)", "tmp5");
    INFO(values);
    CHECK(has(values, "_5.length = 64\n"));
    CHECK(has(values, "_5.data[32] = cd[32]\n"));
    for (const auto& text : {encoded("(calldataload 0)", "(calldataload 32)", "(add 32 tmp5)"), encoded("96", "0", "tmp5")})
    {
        INFO(text);
        CHECK(has(text, "_5.field_0 = 64\n"));
        CHECK(has(text, "_5.field_512 = "));
    }
    // words by an index, then their bytes' number: no array of that many words
    const auto words = printed("{(setvar tmp5 128) (while (lt loop0 3) {"
                               "(setmem (range (add 32 tmp5 (mul 32 loop0)) 32) (calldataload (mul 32 loop0))) " + next +
                               "(setmem (range tmp5 32) (add 224 (mul -1 tmp5))) (return (data (mem (range (add 32 tmp5) (mem (range tmp5 32))))))}");
    INFO(words);
    CHECK(has(words, "mem[_5 + 32 * idx + 32] = cd[32 * idx]\n"));
    CHECK(has(words, "_5.length = "));
    CHECK(has(words, "return _5[all]\n"));
}

TEST_CASE("r12 memory objects: some bytes that end a word, the number they are")
{
    Fixture fx;
    // (one word past tmp1, one at tmp2: no struct)
    const std::string words =
        "(setmem (range 128 32) (calldataload 0)) (setmem (range 160 32) (calldataload 32)) (setvar tmp1 (add 192 (mask_shl 6 0 5 (calldataload 0)))) "
        "(setvar tmp2 (add 4096 (mask_shl 6 0 5 (calldataload 0)))) (setmem (range (add 32 tmp1) 32) (calldataload 64)) (setmem (range tmp2 32) (calldataload 96)) ";
    // read as a value: the word's low bytes, under the cast that says how many
    const auto values = printed("{" + words +
                                "(tstore 0 (mem (range 172 20))) (tstore 1 (mem (range 156 4))) (tstore 2 (mem (range (add 44 tmp1) 20))) "
                                "(tstore 3 (mem (range (add 31 tmp2) 1))) (tstore 4 (mem (range (add 4 tmp2) 28))) "
                                "(tstore 5 (mask_shl 160 0 0 (mem (range 172 20)))) (tstore 6 (add 1 (mem (range 148 12)))) (stop)}");
    INFO(values);
    CHECK(has(values, "transient[0] = address(mem[160])\n"));
    CHECK(has(values, "transient[1] = uint32(mem[128])\n"));
    CHECK(has(values, "transient[2] = address(mem[_1 + 32])\n"));
    CHECK(has(values, "transient[3] = uint8(mem[_2])\n"));
    CHECK(has(values, "transient[4] = uint224(mem[_2])\n"));
    CHECK(has(values, "transient[5] = address(mem[160])\n"));
    CHECK(has(values, "transient[6] = uint96(mem[128]) + 1\n"));
    // compared, tested: the number; four bytes at the start of a word are those they are; whether a bytes4's other
    // bytes are zero is a question about them
    const auto tests = printed("{" + words +
                               "(tstore 0 (eq (mem (range 156 4)) 5)) (tstore 1 (eq (mem (range 160 4)) 3299233047)) "
                               "(tstore 2 (iszero (mem (range 140 20)))) (tstore 3 (iszero (mem (range 132 28)))) (stop)}");
    INFO(tests);
    CHECK(has(tests, "transient[0] = uint32(mem[128]) == 5\n"));
    CHECK(has(tests, "transient[1] = mem[160 len 4] == 0xc4a64d17\n"));
    CHECK(has(tests, "transient[2] = not address(mem[128])\n"));
    CHECK(has(tests, "transient[3] = not mem[132 len 28]\n"));
    // bytes that end no word, at its start or inside it; those a copy is of
    const auto ranges = printed("{" + words +
                                "(tstore 0 (mem (range 160 20))) (tstore 1 (mem (range (add 16 tmp2) 12))) (tstore 2 (mem (range tmp2 4))) "
                                "(setmem (range 224 28) (mem (range 132 28))) (setmem (range 256 20) (mem (range 140 20))) (return (mem (range 128 160)))}");
    INFO(ranges);
    CHECK(has(ranges, "transient[0] = mem[160 len 20]\n"));
    CHECK(has(ranges, "transient[1] = mem[_2 + 16 len 12]\n"));
    CHECK(has(ranges, "transient[2] = mem[_2 len 4]\n"));
    CHECK(has(ranges, "mem[224 len 28] = mem[132 len 28]\n"));
    CHECK(has(ranges, "mem[256 len 20] = mem[140 len 20]\n"));
    // in a data: after the zeroes that make the word with them, where it is in words; the bytes else
    const auto data = printed("{" + words +
                              "(if (calldataload 0) {(revert (data (sized 4 0x8020d124) (sized 32 1) (sized 16 0) (mem (range (add 16 tmp2) 16)) "
                              "(sized 48 0) (mem (range 144 16)) (sized 76 0) (mem (range 172 20))))} {}) "
                              "(setmem (range 256 32) (data (sized 28 0) (mem (range (add 28 tmp2) 4)))) "
                              "(return (data (sized 16 0) (mem (range 144 16)) (sized 16 tmp1) (mem (range 172 20))))}");
    INFO(data);
    CHECK(has(data, "0x8020d124, 1, uint128(mem[_2]), 0, uint128(mem[128]), Bytes(64, 0), address(mem[160])\n"));
    CHECK(has(data, "mem[256] = uint32(mem[_2])\n"));
    CHECK(has(data, "return Bytes(16, 0), mem[144 len 16], Bytes(16, _1), mem[172 len 20]\n"));
    // the bytes after a length: the word there
    const auto bytes = printed("{(setmem (range 128 32) 64) (setvar tmp2 128) (setmem (range (add 32 tmp2) (mem (range tmp2 32))) (calldata_bytes 4 (mem (range tmp2 32)))) "
                               "(tstore 0 (mem (range (add 44 tmp2) 20))) (tstore 1 (mem (range (add 32 tmp2) 4))) (stop)}");
    INFO(bytes);
    CHECK(has(bytes, "transient[0] = address(_2.data[0])\n"));
    CHECK(has(bytes, "transient[1] = _2.data[0 len 4]\n"));
}

TEST_CASE("r12 memory objects: memory where the accesses say no object")
{
    Fixture fx;
    const auto raw = [](const std::string& trace, std::string_view line) {
        const auto text = printed(trace);
        INFO(text);
        CHECK(has(text, line));
        CHECK(text.find("].") == std::string::npos);
        CHECK(text.find(".field_") == std::string::npos);
        CHECK(text.find(".length") == std::string::npos);
        CHECK(text.find("_5[") == std::string::npos);
    };
    // a call's data being built: a selector's 4 bytes, then words across words
    raw("{(setvar tmp5 128) (setmem (range tmp5 4) 0xa9059cbb) (setmem (range (add 4 tmp5) 32) (calldataload 32)) "
        "(setmem (range (add 36 tmp5) 32) (calldataload 64)) (return (mem (range tmp5 68)))}",
        "mem[_5 + 36] = cd[64]\n");
    // ... in the variable that held an array on another path: a selector is no length
    raw("{(setvar tmp5 128) (setmem (range (add 32 tmp5) 96) (calldata_bytes 0 96)) (if (calldataload 0) {"
        "(setmem (range tmp5 32) 3) (tstore 1 (mem (range (add 32 tmp5 (mul 32 (mask_shl 1 0 0 (calldataload 0)))) 32)))} "
        "{(setmem (range tmp5 32) 0xa9059cbb00000000000000000000000000000000000000000000000000000000) "
        "(setmem (range (add 4 tmp5) 32) (calldataload 32))}) (return (data (mem (range tmp5 32))))}",
        "return mem[_5]\n");
    // an encoding: words, then all of them as one range
    raw("{(setvar tmp5 128) (setmem (range tmp5 32) (calldataload 32)) (setmem (range (add 32 tmp5) 32) (calldataload 64)) "
        "(log0 (mem (range tmp5 64))) (return (data (mem (range (add 32 tmp5) 32))))}",
        "return mem[_5 + 32]\n");
    // a place that moves
    raw("{(setmem (range 128 128) (calldata_bytes 0 128)) (while (lt loop0 3) {"
        "(tstore loop0 (mem (range (add 32 tmp5) 32))) (tstore (add 8 loop0) (mem (range tmp5 32))) "
        "(continue loopid1 [(setvar tmp5 (add 32 tmp5)) (setvar loop0 (add 1 loop0))])} "
        "loopid1 [(setvar tmp5 128) (setvar loop0 0)]) (stop)}",
        "transient[idx] = mem[_5 + 32]\n");
    // pairs of words from the variable on: no length before them
    raw("{(setvar tmp5 128) (while (lt loop0 3) {(setmem (range (add tmp5 (mul 64 loop0)) 32) (calldataload (mul 32 loop0))) "
        "(setmem (range (add 32 tmp5 (mul 64 loop0)) 32) loop0) " + next + "(return (mem (range tmp5 192)))}",
        "mem[_5 + 64 * idx + 32] = idx\n");
    // the free memory's place, a word of memory that moves on
    raw("{(setmem (range 64 32) 128) (setvar tmp6 (mem (range 64 32))) (setmem (range 64 32) (add 96 tmp6)) "
        "(setmem (range (mem (range 64 32)) 32) (calldataload 0)) "
        "(setmem (range (add 32 (mem (range 64 32))) 32) (calldataload 32)) "
        "(return (data (mem (range (add 32 (mem (range 64 32))) 32))))}",
        "return mem[mem[64] + 32]\n");
    // one word only, at the variable itself
    raw("{(setvar tmp5 128) (setmem (range tmp5 32) (calldataload 0)) (return (data (mem (range tmp5 32))))}",
        "return mem[_5]\n");
}

TEST_CASE("r12 memory objects: past an array's end, the next object's word")
{
    Fixture fx;
    // the free memory after 3 elements: the word there is no element
    const auto text = printed("{" + objects +
                              "(setvar tmp8 (mem (range tmp5 32))) "
                              "(while (lt loop0 tmp8) {(tstore loop0 (mem (range (add 32 tmp5 (mul 32 loop0)) 32))) " + next +
                              "(setmem (range (add 32 tmp5 (mul 32 tmp8)) 32) (calldataload 96)) "
                              "(return (data (mem (range (add 32 tmp5 (mul 32 tmp8)) 32)) (mem (range (add tmp5 (mul 32 tmp8)) 32))))}");
    INFO(text);
    CHECK(has(text, "_8 = _5.length\n"));
    CHECK(has(text, "mem[_5 + 32 * _8 + 32] = cd[96]\n"));
    // (its last element's)
    CHECK(has(text, "return mem[_5 + 32 * _8 + 32], _5[_8 - 1]\n"));
}

TEST_CASE("r12 memory objects: the forms read by the text's parser and interpreter")
{
    Fixture fx;
    // the notation beside the memory it is, in a text of its own
    const auto run = [](const std::string& body) {
        return read_back("def _fallback(?) payable: # default function\n  _5 = 128\n  _7 = 320\n"
                         "  mem[128 len 256] = call.data[0 len 256]\n  mem[320] = 128\n" + body, 3);
    };
    const auto same = [&](const std::string& object, const std::string& memory) {
        const auto a = run("  return " + object + "\n"), b = run("  return " + memory + "\n");
        INFO(object, " / ", memory);
        CHECK(a.end.status == Status::return_);
        CHECK(a.end.data == b.end.data);
    };
    same("_5.length", "mem[128]");
    same("_5[0]", "mem[160]");
    same("_5[cd[0] - 1]", "mem[224]");
    same("_5.field_0", "mem[128]");
    same("_5.field_512", "mem[192]");
    same("uint64(_5.field_512)", "uint64(mem[192])");
    same("_5.field_576", "mem[192] >> 64");
    same("mem128[2]", "mem[224]");
    same("mem128.length", "mem[128]");
    same("_7.field_0[1]", "mem[192]");
    same("_7.field_0.field_256", "mem[160]");
    same("mem[320][1]", "mem[192]");
    same("mem[320].length", "mem[128]");
    same("_7.field_0[all]", "mem[160 len 3]");
    same("_5[0 len 2]", "mem[160 len 64]");
    same("_5[1 len cd[0] - 1]", "mem[192 len 64]");
    same("_7.field_0[1 len 2]", "mem[192 len 64]");
    same("mem[320][0 len _5.length]", "mem[160 len 96]");
    same("mem128[2 len 1]", "mem[224]");
    same("address[](_5[0 len 2])", "address[](mem[160 len 64])");
    same("_5.data[0]", "mem[160]");
    same("_5.data[cd[0] + 1]", "mem[164]");
    same("_5.data[4 len cd[0]]", "mem[164 len 3]");
    same("_7.field_0.data[1 len 40]", "mem[161 len 40]");
    same("mem[320].data[1 len 40]", "mem[161 len 40]");
    same("address(_5.data[4])", "address(mem[164])");
    same("mem128.data[4 len 33]", "mem[164 len 33]");
    same("mem128[all]", "mem[160 len 3]");
    // set
    const auto sets = [&](const std::string& object, const std::string& memory) {
        const auto a = run("  " + object + "\n  return mem[128 len 256]\n"), b = run("  " + memory + "\n  return mem[128 len 256]\n");
        INFO(object, " / ", memory);
        CHECK(a.end.status == Status::return_);
        CHECK(a.end.data == b.end.data);
    };
    sets("_5[1] = 5", "mem[192] = 5");
    sets("_5.length++", "mem[128] = mem[128] + 1");
    sets("_7.field_0[1] += 9", "mem[192] = mem[192] + 9");
    sets("uint64(_5.field_512) = 7", "mem[216 len 8] = 7");
    sets("_5.field_704 = 7", "mem[192 len 8] = 7");
    sets("address(mem128[1]) = 7", "mem[204 len 20] = 7");
    sets("_5[1] = 'RESOLV CLEANUP', Bytes(18, 0)", "mem[192] = 'RESOLV CLEANUP', Bytes(18, 0)");
    sets("_5[0 len 2] = 7, 8", "mem[160 len 64] = 7, 8");
    sets("_7.field_0[1 len 2] = _5[0 len 2]", "mem[192 len 64] = mem[160 len 64]");
    sets("mem128[1 len 2] = _5[0 len 2]  # word by word", "mem[192 len 64] = mem[160 len 64]  # word by word");
    sets("_5.data[0 len 4] = 0xa9059cbb", "mem[160 len 4] = 0xa9059cbb");
    sets("_7.field_0.data[4] = 5", "mem[164] = 5");
    sets("_5.data[4 len 40] = _5.data[0 len 40]  # word by word", "mem[164 len 40] = mem[160 len 40]  # word by word");
    // no place: the bits of one word in two, a length set in part, bytes of another size
    CHECK(run("  _5[1] = Bytes(5, 1)\n  stop\n").end.status == Status::unsupported);
    CHECK(run("  address(_5) = 1\n  stop\n").end.status == Status::unsupported);
    // (of the calldata: no such form)
    CHECK(!text::parse("def _fallback(?) payable: # default function\n  return cd[0].data[0]\n").errors.empty());
}

TEST_CASE("r12 memory objects: a param of an internal function is a word, a function's is calldata")
{
    // the same form, by what the name is: an internal function's param holds
    // a place of memory, an array param's `_param1[k]` is calldata
    const auto program = text::parse("def f(uint256[] _param1): # not payable\n"
                                     "  mem[128] = 2\n  mem[160 len 64] = 7, 8\n"
                                     "  _1 = internal_0x40(128)\n"
                                     "  return _1, _param1[1], _param1.length\n\n"
                                     "def internal_0x40(_param1): # recursive, a call takes 3 of the 1024 words of the stack\n"
                                     "  return _param1[1] + _param1.length\n");
    for (const auto& e : program.errors)
        MESSAGE(e);
    REQUIRE(program.errors.empty());
    text::Interpreter interp{program};
    State state{world, 0x5678, Bytes{0x00}};
    CallContext c;
    c.caller = 0x1234;
    c.origin = c.caller;
    const auto sel = text::selector_of("f(uint256[])");
    for (int i = 3; i >= 0; --i)
        c.calldata.push_back(static_cast<std::uint8_t>(sel >> (8 * i)));
    for (const auto w : {32, 2, 11, 12})
        append_word(c.calldata, w);
    const auto e = interp.run(state, c);
    INFO(to_string(e));
    REQUIRE(e.end.data.size() == 96);
    CHECK(load_word(e.end.data, 0) == 10);
    CHECK(load_word(e.end.data, 32) == 12);
    CHECK(load_word(e.end.data, 64) == 2);
}

namespace
{
/// the text of an ast once its objects' places are named, run back; the ast
/// with the names does what it did
std::string with_names(std::string_view trace)
{
    const pan::Value ast = pan::V(trace), r = pan::output::name_bases(ast, nullptr);
    for (std::uint64_t w = 0; w < 5; ++w)
    {
        const auto before = machine(ast, w), after = machine(r, w);
        INFO("word ", w, "\nthe ast:\n", to_string(before), "with names:\n", to_string(after), pan::dump_trace(r));
        CHECK(compare(before, after).verdict == Verdict::same);
    }
    return printed(pan::dump(r));
}
}  // namespace

TEST_CASE("r12 memory objects: a place the code writes out at each access gets a name")
{
    Fixture fx;
    // an object after another of a length the calldata gives: the free
    // memory's place, kept; its members, then an array one of them points to
    const std::string base = "(mul 32 (mask_shl 2 0 0 (calldataload 0)))";
    const std::string t =
        "{(setmem (range 64 32) (add 160 " + base + ")) "
        "(setmem (range (add 160 " + base + ") 32) (calldataload 32)) "
        "(setmem (range (add 192 " + base + ") 32) (add 224 " + base + ")) "
        "(setmem (range (add 224 " + base + ") 32) 2) "
        "(setmem (range (add 256 " + base + ") 64) (calldata_bytes 64 64)) "
        "(while (lt loop0 (mem (range (add 224 " + base + ") 32))) {"
        "(tstore loop0 (mem (range (add 256 " + base + " (mul 32 loop0)) 32))) " + next +
        "(return (data (mem (range (add 160 " + base + ") 32)) (mem (range (add 192 " + base + ") 32))))}";
    const auto text = with_names(t);
    INFO(text);
    CHECK(has(text, ".length = 2\n"));
    CHECK(has(text, "[idx]\n"));
    CHECK(text.find("mem[32 * ") == std::string::npos);
    // two addresses, their low 20 bytes read, at the end of the words they
    // are in; or first in them, where a whole word says where those start
    const auto low = with_names("{(setvar tmp3 " + base + ") (setmem (range (add 480 tmp3) 64) (calldata_bytes 32 64)) "
                                "(tstore 1 (mem (range (add 492 " + base + ") 20))) (tstore 2 (mem (range (add 524 " + base + ") 20))) "
                                "(tstore 3 (add (mem (range (add 492 " + base + ") 20)) (mem (range (add 524 " + base + ") 20)))) (stop)}");
    INFO(low);
    CHECK(has(low, " + 480\n"));
    CHECK(has(low, "transient[1] = address("));
    CHECK(has(low, ".field_256)\n"));
    const auto first = with_names("{(setvar tmp3 " + base + ") (setmem (range (add 480 tmp3) 64) (calldata_bytes 32 64)) "
                                  "(tstore 1 (mem (range (add 480 " + base + ") 20))) (tstore 2 (mem (range (add 512 " + base + ") 32))) "
                                  "(tstore 3 (add (mem (range (add 480 " + base + ") 20)) (mem (range (add 512 " + base + ") 32)))) (stop)}");
    INFO(first);
    CHECK(has(first, " + 480\n"));
    CHECK(has(first, ".field_96\n"));
    CHECK(has(first, ".field_256\n"));
}

TEST_CASE("r12 memory objects: a place no line accesses, a word before an array's first element, gets a name")
{
    Fixture fx;
    // (the write of its length is read by nothing: the text has none)
    const std::string n = "(setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) ";
    const std::string base = "(mul 32 (mask_shl 2 0 0 (calldataload 32)))";
    const auto named = with_names("{" + n + "(setmem (range (add 192 " + base + ") (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8))) "
                                  "(while (lt loop0 tmp8) {(tstore loop0 (mem (range (add 192 " + base + " (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(named);
    CHECK(has(named, " + 160\n"));
    CHECK(has(named, "[0 len _8] = call.data[32 len 32 * _8]\n"));
    CHECK(has(named, "[idx]\n"));
    CHECK(named.find("mem[") == std::string::npos);
    const auto more = with_names("{" + n + "(setmem (range (add 192 " + base + ") (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8))) "
                                 "(while (lt (add 1 loop0) tmp8) {(tstore loop0 (mem (range (add 224 " + base + " (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(more);
    CHECK(has(more, " + 160\n"));
    CHECK(has(more, "[0 len _8] = call.data[32 len 32 * _8]\n"));
    CHECK(has(more, "[idx + 1]\n"));
    // (a range of the words and an index: two accesses, one of them alone gets none)
    const auto once = with_names("{" + n + "(while (lt loop0 tmp8) {(tstore loop0 (mem (range (add 192 " + base + " (mul 32 loop0)) 32))) " + next + "(stop)}");
    INFO(once);
    CHECK(has(once, "= mem[32 * "));
}

TEST_CASE("r12 memory objects: an array at a variable and a number, where the variable is no object's place")
{
    Fixture fx;
    // tmp4: what was allocated before, a sum with a name; tmp8 words after it, at
    // tmp4 + 480, their length's write gone
    const std::string sum = "(setvar tmp8 (mask_shl 2 0 0 (calldataload 0))) (setvar tmp4 (mul 32 (mask_shl 1 0 0 (calldataload 32)))) ";
    const std::string words = "(setmem (range (add 512 tmp4) (mul 32 tmp8)) (calldata_bytes 32 (mul 32 tmp8))) ";
    const std::string read = "(while (lt loop0 tmp8) {(tstore loop0 (mem (range (add 512 tmp4 (mul 32 loop0)) 32))) " + next + "(stop)}";
    const auto text = with_names("{" + sum + words + read);
    INFO(text);
    CHECK(has(text, " = _4 + 480\n"));
    CHECK(has(text, "[0 len _8] = call.data[32 len 32 * _8]\n"));
    CHECK(has(text, "[idx]\n"));
    CHECK(text.find("mem[") == std::string::npos);
    // (a struct's place: the words after it are told from it; an encoding's words
    // are written alone)
    const std::string members = "(setmem (range tmp4 32) 1) (setmem (range (add 32 tmp4) 32) (calldataload 32)) (tstore 90 (mem (range tmp4 32))) (tstore 91 (mem (range (add 32 tmp4) 32))) ";
    const auto of = with_names("{" + sum + members + words + read);
    INFO(of);
    CHECK(has(of, "_4.field_256 = cd[32]\n"));
    CHECK(of.find(" = _4 + 480\n") == std::string::npos);
    const auto written = with_names("{" + sum + words + "(while (lt loop0 tmp8) {(setmem (range (add 512 tmp4 (mul 32 loop0)) 32) loop0) " + next + "(return (mem (range (add 512 tmp4) (mul 32 tmp8))))}");
    INFO(written);
    CHECK(written.find(" = _4 + 480\n") == std::string::npos);
}

TEST_CASE("r12 memory objects: a loop that goes down doesn't say where its array starts")
{
    Fixture fx;
    // n words at a sum after their length, amounts[n - 1] = a, then from i = n - 1
    // down to 1 amounts[i - 1] = f(amounts[i]): the words by the index start at
    // the length's, no element of an array a word before it
    const auto text = with_names("{(setvar tmp8 (add 2 (mask_shl 1 0 0 (calldataload 0)))) (setmem (range (add 160 (mul 32 tmp8)) 32) tmp8) "
                                 "(setmem (range (add 192 (mul 32 tmp8)) (mul 32 tmp8)) 0) (setmem (range (add 160 (mul 64 tmp8)) 32) (calldataload 32)) "
                                 "(while loop0 {(if (iszero (lt loop0 tmp8)) {(revert None)} {}) "
                                 "(setmem (range (add 160 (mul 32 tmp8) (mul 32 loop0)) 32) (add 5 (mem (range (add 192 (mul 32 tmp8) (mul 32 loop0)) 32)))) "
                                 "(continue loopid1 [(setvar loop0 (add -1 loop0))])} loopid1 [(setvar loop0 (add -1 tmp8))]) "
                                 "(return (data (mem (range (add 192 (mul 32 tmp8)) 64))))}");
    INFO(text);
    CHECK(has(text, " = 32 * _8 + 160\n"));
    CHECK(has(text, ".length = _8\n"));
    CHECK(has(text, "[0 len _8] = 0\n"));
    CHECK(has(text, "[_8 - 1] = cd[32]\n"));
    CHECK(has(text, "[idx - 1] = "));
}

TEST_CASE("r12 memory objects: an array made after another, told from the first one's variable")
{
    Fixture fx;
    // tmp8 words at tmp5, tmp9 words after them: past the first one's end
    const std::string second = "tmp5 (mul 32 tmp8)";
    const std::string t =
        "{(setvar tmp5 128) (setvar tmp8 (add 1 (mask_shl 1 0 0 (calldataload 0)))) (setvar tmp9 (add 1 (mask_shl 1 0 0 (calldataload 32)))) "
        "(setmem (range tmp5 32) tmp8) (while (lt loop0 tmp8) {(setmem (range (add 32 tmp5 (mul 32 loop0)) 32) loop0) " + next +
        "(setmem (range (add 32 " + second + ") 32) tmp9) "
        "(while (lt loop0 tmp9) {(setmem (range (add 64 " + second + " (mul 32 loop0)) 32) (add 7 loop0)) "
        "(continue loopid2 [(setvar loop0 (add 1 loop0))])} loopid2 [(setvar loop0 0)]) "
        "(return (data (mem (range (add 32 tmp5) 32)) (mem (range (add 32 " + second + ") 32)) (mem (range (add 64 " + second + ") 32))))}";
    const auto raw = printed(t);
    INFO(raw);
    CHECK(has(raw, "_5[idx] = idx\n"));
    CHECK(has(raw, "mem[_5 + 32 * _8 + 32] = _9\n"));
    const auto text = with_names(t);
    INFO(text);
    CHECK(has(text, " = _5 + 32 * _8 + 32\n"));
    CHECK(has(text, ".length = _9\n"));
    CHECK(has(text, "[idx] = idx + 7\n"));
    CHECK(text.find("mem[") == std::string::npos);
    // an element that is not past its array's end gets no name of its own
    const auto element = with_names("{" + objects + "(setvar tmp8 (mask_shl 1 0 0 (calldataload 0))) (if (iszero (lt tmp8 (mem (range tmp5 32)))) {(revert None)} {}) "
                                    "(tstore 1 (mem (range (add 32 tmp5 (mul 32 tmp8)) 32))) (tstore 2 (mem (range (add 32 tmp5 (mul 32 tmp8)) 32))) "
                                    "(return (data (mem (range (add 32 tmp5 (mul 32 tmp8)) 32))))}");
    INFO(element);
    CHECK(has(element, "return _5[_8]\n"));
    CHECK(!has(element, " = _5 + 32 * _8 + 32\n"));
}

TEST_CASE("r12 memory objects: an array made after what a call returned")
{
    Fixture fx;
    // its place is the buffer's and the answer's size rounded up to words: no
    // index of the buffer's words (`_5[(return_data.size + 31) / 32 - 1]`)
    const std::string place = "tmp5 (mask_shl 251 5 0 (add 31 (returndatasize 1)))";
    const std::string t =
        "{(setmem (range 64 32) 128) (setvar tmp8 (add 2 (mask_shl 1 0 0 (calldataload 0)))) (setvar tmp9 (mask_shl 1 0 0 (calldataload 32))) "
        "(staticcall 1 1 0x2031 None None) (setvar tmp5 (mem (range 64 32))) (setmem (range 64 32) (add " + place + ")) "
        "(tstore 1 (mem (range tmp5 32))) (setmem (range (add " + place + ") 32) tmp8) "
        "(setmem (range 64 32) (add 32 " + place + " (mul 32 tmp8))) "
        "(if (iszero (lt tmp9 (mem (range (add " + place + ") 32)))) {(revert None)} {}) "
        "(setmem (range (add 32 " + place + " (mul 32 tmp9)) 32) 7) "
        "(return (data (mem (range (add 32 " + place + ") 64)) (mem (range (add 64 " + place + ") 32))))}";
    const auto raw = printed(t);
    INFO(raw);
    CHECK(has(raw, "mem[_5 + ceil32(return_data.size)] = _8\n"));
    CHECK(has(raw, "transient[1] = mem[_5]\n"));
    const auto text = with_names(t);
    INFO(text);
    CHECK(has(text, ".length = _8\n"));
    CHECK(has(text, "[_9] = 7\n"));
    CHECK(has(text, "[1]\n"));
    CHECK(text.find("+ 31) / 32") == std::string::npos);
}

TEST_CASE("r12 memory objects: no name where the sum changes, may fail, or isn't set yet")
{
    Fixture fx;
    // three words of an object at 160 + 32 * tmp4, a place no variable has: named
    const std::string more = " (mul 32 tmp4))";
    const auto at = [](int c, const std::string& rest) { return "(add " + std::to_string(160 + c) + rest; };
    const auto words = [&](const std::string& rest) {
        return "(setmem (range " + at(0, rest) + " 32) 1) (tstore 1 (mem (range " + at(32, rest) + " 32))) (tstore 2 (mem (range " +
               at(64, rest) + " 32))) ";
    };
    const auto again = [&](const std::string& rest) { return "(tstore 3 (mem (range " + at(32, rest) + " 32))) "; };
    const std::string set = "(setvar tmp4 1) ";
    const auto named = [](const std::string& t) {
        const auto text = with_names(t);
        INFO(text);
        CHECK(text.find(".field_256") != std::string::npos);
    };
    const auto same = [](const std::string& t) {
        const pan::Value ast = pan::V(t);
        CHECK_MESSAGE(pan::output::name_bases(ast, nullptr) == ast, t);
    };
    named("{" + set + words(more) + again(more) + "(stop)}");
    // a variable it reads is set between two reads: the name wouldn't be it
    same("{" + set + words(more) + "(setvar tmp4 2) " + again(more) + "(stop)}");
    // ... storage it reads, written between; named where nothing writes it: a
    // storage variable's name is no variable to be set first
    const std::string stored = " (mul 32 (storage 2 0 5)))";
    named("{" + set + words(stored) + again(stored) + "(stop)}");
    same("{" + set + words(stored) + "(store 256 0 5 1) " + again(stored) + "(stop)}");
    // a sum that may fail is evaluated where the code does
    const std::string checked = " (mul 32 (safemath 0 tmp4 1)))";
    same("{" + set + words(checked) + again(checked) + "(stop)}");
    // an if that sets more variables than its summary lists (effects.hpp:
    // kMaxPlaces): looked into, line by line - the sum's among them or not
    std::string many;
    for (int i = 0; i < 40; ++i)
        many += "(setvar tmp" + std::to_string(20 + i) + " " + std::to_string(i) + ") ";
    const auto branch = [&](const std::string& last) { return "(if (calldataload 0) {" + many + last + "} {(tstore 9 1)}) "; };
    named("{" + set + words(more) + branch("") + again(more) + "(stop)}");
    same("{" + set + words(more) + branch("(setvar tmp4 2) ") + again(more) + "(stop)}");
    // a variable set in one branch only, the sum said past it
    same("{(if (calldataload 0) {(setvar tmp4 1)} {}) (if (calldataload 0) {" + words(more) + "} {(tstore 9 1)}) (stop)}");
    // ... and where a variable has the place already: `_3[_4 + 4]` may be its word
    const std::string own = " tmp3 (mul 32 tmp4))";
    same("{(setvar tmp3 128) " + set + words(own) + again(own) + "(stop)}");
}
