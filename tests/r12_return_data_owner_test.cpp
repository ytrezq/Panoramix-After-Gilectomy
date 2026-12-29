// Round 12, T1 and T35: a call's results printed as that call's
// (src/output/returned.cpp: name_results, misread_results).
//
// The IR numbers its calls, the text's ext_call.* are the last call's. A
// string decoded from what call 1 returned (its offset and its length read
// from those bytes, checked, copied by a loop) and used after call 2 was
// printed `ext_call.return_data[_33 + 32 len _34]`: call 2's bytes, in the
// text's words (tranche 3's c01108, c00012, c01017, c00441, c00042, c00484,
// c01054).
//
// Each ast is run by the trace machine, before and after the pass, and its
// text parsed back and run by the text's interpreter, in worlds where every
// call answers bytes of its own: the three must agree. The texts without the
// pass must not, where a read is another call's: what the pass is for.
#include "validate/stage_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

#include "core/context.hpp"
#include "core/dump.hpp"
#include "output/fold.hpp"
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

/// A world where a call to the account a answers the string of a: its offset,
/// its length (a's low 6 bits), a's bytes (a creation: no data)
class Strings final : public World
{
public:
    explicit Strings(bool fails = false) : fails_{fails} {}
    Word storage(const Word& account, const Word& slot) const override { return seeded_.storage(account, slot); }
    Word balance(const Word& account) const override { return seeded_.balance(account); }
    std::uint64_t nonce(const Word& account) const override { return seeded_.nonce(account); }
    Bytes code(const Word&) const override { return Bytes{0x00}; }
    Word block_hash(const Word& number) const override { return seeded_.block_hash(number); }
    BlockContext block() const override { return seeded_.block(); }
    CallResult call(CallKind, const Word& target, const Word&, BytesView) const override
    {
        CallResult r;
        r.success = !fails_;
        const auto n = static_cast<std::size_t>(target % 64);
        append_word(r.output, 32);
        append_word(r.output, n);
        for (std::size_t i = 0; i < (n + 31) / 32 * 32; ++i)
            r.output.push_back(i < n ? static_cast<std::uint8_t>(static_cast<unsigned>(target % 251) + i) : 0);
        return r;
    }
    CallResult create(CreateKind, const Word&, const Word&, BytesView) const override { return {true, {}}; }

private:
    SeededWorld seeded_{WorldConfig{.seed = 7}};
    bool fails_;
};

CallContext context(std::uint64_t word)
{
    CallContext c;
    c.caller = 0x1234;
    c.origin = c.caller;
    append_word(c.calldata, word);
    append_word(c.calldata, word / 2);
    return c;
}

/// the ast run by the trace machine
Effects machine(pan::Value ast, const World& world, std::uint64_t word)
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
    return "def _fallback(?) payable: # default function\n" + pan::output::print_trace(ast);
}

/// the text of the ast parsed back, run by the text's interpreter
Effects read_back(const std::string& text, const World& world, std::uint64_t word)
{
    const auto program = text::parse(text);
    for (const auto& e : program.errors)
        MESSAGE(e);
    CHECK(program.errors.empty());
    text::Interpreter interp{program};
    State state{world, 0x5678, Bytes{0x00}};
    return interp.run(state, context(word));
}

/// the ast after the pass: nothing left misread, the same to the trace
/// machine, and its text the same as both in every world
pan::Value named(std::string_view trace)
{
    const pan::Value ast = pan::V(trace), r = pan::output::name_results(ast);
    CHECK_MESSAGE(pan::output::misread_results(r).empty(), pan::dump_trace(r));
    const std::string text = text_of(r);
    for (const bool fails : {false, true})
    {
        const Strings world{fails};
        for (std::uint64_t w = 0; w < 4; ++w)
        {
            const auto before = machine(ast, world, w), after = machine(r, world, w), read = read_back(text, world, w);
            INFO("word ", w, fails ? ", the calls fail\n" : "\n", text);
            INFO("the ast:\n", to_string(before), "named:\n", to_string(after), "its text:\n", to_string(read));
            CHECK(!before.end.inconclusive());
            CHECK(compare(before, after).verdict == Verdict::same);
            CHECK(compare(before, read).verdict == Verdict::same);
        }
    }
    return r;
}

/// the text of the ast without the pass says something else in some world
bool misprinted(std::string_view trace)
{
    const pan::Value ast = pan::V(trace);
    const Strings world;
    for (std::uint64_t w = 0; w < 4; ++w)
        if (compare(machine(ast, world, w), read_back(text_of(ast), world, w)).verdict == Verdict::different)
            return true;
    return false;
}

unsigned count(const std::string& text, std::string_view part)
{
    unsigned n = 0;
    for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1))
        ++n;
    return n;
}

// the string call k (to an account) returned, decoded: its offset and its length names
std::string decoded(int k, const char* account, const char* off, const char* len)
{
    const std::string id = std::to_string(k);
    return "(staticcall " + id + " 1 " + account + " (sized 4 0x54fd4d50) None) "
           "(setvar " + off + " (returndata_bytes " + id + " 0 32)) "
           "(setvar " + len + " (returndata_bytes " + id + " " + off + " 32)) ";
}
std::string bytes_of(int k, const char* off, const char* len)
{
    return "(returndata_bytes " + std::to_string(k) + " (add 32 " + off + ") " + len + ")";
}

// (of one length, and of other bytes)
const std::string two_strings = decoded(1, "0x1023", "tmp33", "tmp34") + decoded(2, "0x2023", "tmp36", "tmp37");
}  // namespace

TEST_CASE("r12 return data owner: bytes an earlier call returned, read past another call")
{
    Fixture fx;
    // c00012's SYSCON-10: the hash of the proxy's version against its implementation's
    const std::string t = "{" + two_strings +
                          "(return (sized 32 (eq (sha3 " + bytes_of(1, "tmp33", "tmp34") + ") (sha3 " +
                          bytes_of(2, "tmp36", "tmp37") + "))))}";
    CHECK(misprinted(t));
    CHECK(pan::output::misread_results(pan::V(t)).size() == 1);
    const std::string text = text_of(named(t));
    INFO(text);
    // all the bytes call 1 returned, in a variable set right after it; the
    // last call's are ext_call.return_data
    CHECK(count(text, "  _1 = ext_call.return_data[all]\n") == 1);
    CHECK(count(text, "sha3(_1[_33 + 32 len _34])") == 1);
    CHECK(count(text, "sha3(ext_call.return_data[_36 + 32 len _37])") == 1);
}

TEST_CASE("r12 return data owner: past a creation, in a write of memory, in a call's data, twice")
{
    Fixture fx;
    // (c00042: a create between; c01108: the bytes written to a buffer, then
    // passed) - a second call's bytes read past a third too
    const std::string t = "{" + decoded(1, "0x1023", "tmp33", "tmp34") +
                          "(create 2 0 (sized 1 0)) "
                          "(setmem (range 128 tmp34) " + bytes_of(1, "tmp33", "tmp34") + ") " +
                          decoded(3, "0x2031", "tmp36", "tmp37") +
                          "(call 4 1 0x3000 0 (sized 4 0x12345678) (data " + bytes_of(1, "tmp33", "tmp34") + " " +
                          bytes_of(3, "tmp36", "tmp37") + ")) "
                          "(log1 (data (mem (range 128 tmp34)) " + bytes_of(3, "tmp36", "tmp37") + ") 7) (stop)}";
    CHECK(misprinted(t));
    const std::string text = text_of(named(t));
    INFO(text);
    CHECK(count(text, " = ext_call.return_data[all]\n") == 2);
    // (the third call's bytes are the last call's in the fourth's data, no more in the event)
    CHECK(count(text, "ext_call.return_data[_36 + 32 len _37]") == 1);
    CHECK(count(text, "ext_call.return_data[_33 +") == 0);
}

TEST_CASE("r12 return data owner: nothing named where the last call is the read's own")
{
    Fixture fx;
    // right after its call; past another in a branch that ends; a branch's
    // own call; past a loop that makes none
    for (const std::string& t : {
             "{" + decoded(1, "0x1023", "tmp33", "tmp34") + "(return " + bytes_of(1, "tmp33", "tmp34") + ")}",
             "{" + decoded(1, "0x1023", "tmp33", "tmp34") +
                 "(if (calldataload 0) {(tstore 0 1)} "
                 "{(staticcall 2 1 0x2031 None None) (revert (returndata_bytes 2 0 64))}) (return " + bytes_of(1, "tmp33", "tmp34") + ")}",
             "{(if (calldataload 0) {" + decoded(1, "0x1023", "tmp33", "tmp34") + "(return " +
                 bytes_of(1, "tmp33", "tmp34") + ")} {" + decoded(2, "0x2031", "tmp33", "tmp34") + "(return " +
                 bytes_of(2, "tmp33", "tmp34") + ")})}",
             "{" + decoded(1, "0x1023", "tmp33", "tmp34") +
                 "(while (lt loop0 3) {(tstore loop0 1) (continue loopid1 [(setvar loop0 (add 1 loop0))])} "
                 "loopid1 [(setvar loop0 0)]) (return " + bytes_of(1, "tmp33", "tmp34") + ")}",
         })
    {
        const pan::Value ast = pan::V(t);
        CHECK_MESSAGE(pan::output::misread_results(ast).empty(), t);
        CHECK(named(t) == ast);
    }
}

TEST_CASE("r12 return data owner: at a join, in a loop")
{
    Fixture fx;
    // the other call made on one path only: named (set after call 1's line)
    const std::string join = "{" + decoded(1, "0x1023", "tmp33", "tmp34") +
                             "(if (calldataload 0) {(staticcall 2 1 0x2031 None None)} {}) (return " +
                             bytes_of(1, "tmp33", "tmp34") + ")}";
    CHECK(misprinted(join));
    CHECK(count(text_of(named(join)), " = ext_call.return_data[all]\n") == 1);
    // a loop that calls another account at its end: the last call at its head
    // is the one before it, then its own
    const std::string round = "{" + decoded(1, "0x1023", "tmp33", "tmp34") +
                              "(while (lt loop0 3) {(log0 " + bytes_of(1, "tmp33", "tmp34") +
                              ") (staticcall 2 1 0x2031 None None) "
                              "(continue loopid1 [(setvar loop0 (add 1 loop0))])} "
                              "loopid1 [(setvar loop0 0)]) (stop)}";
    CHECK(misprinted(round));
    CHECK(count(text_of(named(round)), "log _1[_33 + 32 len _34]\n") == 1);
    // ... whose call every path of ends (a revert): the head's is the one before it
    const std::string ends = "{" + decoded(1, "0x1023", "tmp33", "tmp34") +
                             "(while (lt loop0 3) {(log0 " + bytes_of(1, "tmp33", "tmp34") +
                             ") (if (calldataload 0) {(staticcall 2 1 0x2031 None None) (revert (returndata_bytes 2 0 64))} {}) "
                             "(continue loopid1 [(setvar loop0 (add 1 loop0))])} "
                             "loopid1 [(setvar loop0 0)]) (stop)}";
    CHECK(named(ends) == pan::V(ends));
    // the bytes of a call of the loop, read in its next round before the call
    // is made again: the variable holds the round's before
    const std::string next = "{(setvar tmp33 0) (setvar tmp34 0) (while (lt loop0 3) {"
                             "(if loop0 {(log0 " + bytes_of(1, "tmp33", "tmp34") + ")} {}) (setvar tmp40 (add 0x1023 loop0)) " +
                             decoded(1, "tmp40", "tmp33", "tmp34") +
                             "(staticcall 2 1 0x2031 None None) "
                             "(continue loopid1 [(setvar loop0 (add 1 loop0))])} "
                             "loopid1 [(setvar loop0 0)]) (stop)}";
    CHECK(misprinted(next));
    CHECK(count(text_of(named(next)), " = ext_call.return_data[all]\n") == 1);
}

TEST_CASE("r12 return data owner: the words of an earlier call's results")
{
    Fixture fx;
    // a size, a success, a created address past another call: a variable each
    const std::string t = "{(create 1 0 (sized 1 0)) (staticcall 2 1 0x1003 None None) (staticcall 3 1 0x2031 None None) "
                          "(return (data (sized 32 (create_address 1)) (sized 32 (returndatasize 2)) "
                          "(sized 32 (call_success 2)) (sized 32 (returndatasize 3))))}";
    CHECK(misprinted(t));
    const std::string text = text_of(named(t));
    INFO(text);
    CHECK(count(text, " = return_data.size\n") == 1);
    CHECK(count(text, " = create.new_address\n") == 1);
}

TEST_CASE("r12 return data owner: a size read rounded up alone past another call is a variable of that")
{
    Fixture fx;
    // (where the buffer after two answers begins: `_1 + ceil32(return_data.size) +
    // 128`, `_1 = ceil32(return_data.size)` - no name for the size)
    const auto up = [](int k) { return "(mask_shl 251 5 0 (add 31 (returndatasize " + std::to_string(k) + ")))"; };
    const auto trace = [&](const std::string& more) {
        return "{(staticcall 1 1 0x1003 None None) (staticcall 2 1 0x2031 None None) (return (data (sized 32 (add 128 " + up(1) + " " + up(2) +
               "))" + more + "))}";
    };
    const auto text = [](const std::string& t) {
        const pan::Value ast = pan::V(t), r = pan::output::detail::snapshot_call_results(ast);
        const Strings world;
        for (std::uint64_t w = 0; w < 4; ++w)
            CHECK(compare(machine(ast, world, w), read_back(text_of(r), world, w)).verdict == Verdict::same);
        return text_of(r);
    };
    const std::string alone = text(trace(""));
    INFO(alone);
    CHECK(count(alone, " = ceil32(return_data.size)\n") == 1);
    CHECK(count(alone, " = return_data.size\n") == 0);
    // the size too: one variable, the size
    const std::string both = text(trace(" (sized 32 (returndatasize 1))"));
    INFO(both);
    CHECK(count(both, " = return_data.size\n") == 1);
    CHECK(count(both, " = ceil32(return_data.size)\n") == 0);
}

TEST_CASE("r12 return data owner: the copy of the last call's bytes, whichever it was (the VM's test of its id)")
{
    Fixture fx;
    // two paths whose last calls differ meet; the copy tests the id each set:
    // each side's bytes are the last call's there - one line in the text
    const std::string id = "{(if (calldataload 0) {(staticcall 1 1 0x1023 None None) (setvar tmp20 1)} "
                           "{(staticcall 2 1 0x2031 None None) (setvar tmp20 2)}) (setvar tmp5 (calldataload 32)) ";
    const std::string t = id + "(if (eq tmp20 1) {(return (returndata_bytes 1 (mul 32 tmp5) 64))} "
                               "{(return (returndata_bytes 2 (mul 32 tmp5) 64))})}";
    CHECK(named(t) == pan::V(t));
    // not once another call was made
    const std::string later = id + "(staticcall 3 1 0x3005 None None) "
                                   "(if (eq tmp20 1) {(return (returndata_bytes 1 (mul 32 tmp5) 64))} "
                                   "{(return (returndata_bytes 2 (mul 32 tmp5) 64))})}";
    CHECK(misprinted(later));
    CHECK(count(text_of(named(later)), " = ext_call.return_data[all]\n") == 2);
    // nor by a variable that isn't the id
    const std::string other = "{(if (calldataload 0) {(staticcall 1 1 0x1023 None None) (setvar tmp20 1)} "
                              "{(staticcall 2 1 0x2031 None None) (setvar tmp20 1)}) (setvar tmp5 0) "
                              "(if (calldataload 0) {(return (returndata_bytes 1 (mul 32 tmp5) 64))} "
                              "{(return (returndata_bytes 2 (mul 32 tmp5) 64))})}";
    CHECK(pan::output::misread_results(pan::V(other)).size() == 2);
    named(other);
}

TEST_CASE("r12 return data owner: too many paths to tell apart, every result from its variable")
{
    Fixture fx;
    // 2^22 paths of one tail: the walk gives up, each read is named - the same runs
    std::string t = "{(return " + bytes_of(1, "tmp33", "tmp34") + ")}";
    pan::Value ast = pan::V(t);
    for (int i = 0; i < 22; ++i)
    {
        const pan::Value skip = pan::V("{(staticcall 2 1 0x2031 None None)}");
        ast = pan::mk_trace({pan::mk(pan::Op::IF, pan::V("(calldataload 0)"), skip, pan::V("{}")),
            pan::mk(pan::Op::IF, pan::V("(calldataload 32)"), ast, ast)});
    }
    const pan::Value first = pan::V("{" + decoded(1, "0x1023", "tmp33", "tmp34") + "}");
    std::vector<pan::Value> lines(first.begin(), first.end());
    lines.insert(lines.end(), ast.begin(), ast.end());
    ast = pan::mk_trace(std::span<const pan::Value>(lines));
    const pan::Value r = pan::output::name_results(ast);
    CHECK(r != ast);
    CHECK(r[1].is(pan::Op::SETBYTES, 2));
    const Strings world;
    for (std::uint64_t w = 0; w < 4; ++w)
        CHECK(compare(machine(ast, world, w), machine(r, world, w)).verdict == Verdict::same);
}

TEST_CASE("r12 return data owner: a variable of bytes - the machine, the text")
{
    Fixture fx;
    // zeroes past its end; set again, its last bytes; read before it is set: a bug, unsupported
    const Strings world;
    const auto run = [&](std::string_view t) { return machine(pan::V(t), world, 0); };
    const auto a = run("{(staticcall 1 1 0x1003 None None) (setbytes tmp1 1) (staticcall 2 1 0x2031 None None) "
                       "(return (returndata_bytes tmp1 64 64))}");
    REQUIRE(a.end.data.size() == 64);
    CHECK(a.end.data[0] == 0x1003 % 251);
    CHECK(a.end.data[2] != 0);
    CHECK(Bytes(a.end.data.begin() + 3, a.end.data.end()) == Bytes(61, 0));
    CHECK(run("{(staticcall 1 1 0x1003 None None) (return (returndata_bytes tmp1 0 32))}").end.status == Status::error);
    const auto text = [&](const std::string& body) {
        return read_back("def _fallback(?) payable: # default function\n" + body, world, 0);
    };
    const auto b = text("  static call 0x1003 with:\n     gas 1\n  _1 = ext_call.return_data[all]\n"
                        "  static call 0x2031 with:\n     gas 1\n  return _1[64 len 64]\n");
    CHECK(b.end.data == a.end.data);
    CHECK(text("  static call 0x1003 with:\n     gas 1\n  return _1[0 len 32]\n").end.status == Status::unsupported);
    // a word's name isn't bytes - it says where an array of memory is: its
    // words -, nor the bytes a word
    const auto words = text("  static call 0x1003 with:\n     gas 1\n  _1 = 5\n  mem[37] = 77\n  return _1[0 len 1]\n");
    CHECK(words.end.status == Status::return_);
    Bytes want;
    append_word(want, 77);
    CHECK(words.end.data == want);
    CHECK(text("  static call 0x1003 with:\n     gas 1\n  _1 = ext_call.return_data[all]\n  return _1 + 1\n").end.status
          == Status::unsupported);
}
