// Round 12, package 9: what twenty texts read beside their sources didn't say,
// or said in a form of their own.
//  - The function whose selector a line writes in memory, where the call that
//    reads it takes a piece of memory for its data (output/lines.cpp): c00664's
//    `mem[_1451] = 0x97bb3ce9...`, 4,349 calls of 188 texts.
//  - One bit of a number, `_2 & 2`, not `Mask(1, 1, _2)` (output/exp.cpp).
//  - A text given to a parameter of bytes, however short: `'mat' << 232`
//    (output/exp.cpp).
//  - Two words of zeros returned: `return 0, 0`.
//  - A sum starts with what is added: `b - a`, not `-a + b`.
#include "r8_support.hpp"

#include <format>
#include <string>
#include <vector>

#include "output/output.hpp"
#include "r12_sigdb_util.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"
#include "validate/world.hpp"

#include "validate_test_util.hpp"

using namespace pan;
using namespace r8;
using r12::dump_line;
using r12::selector_of;

namespace {

const sigdb::Database* a_db() {
    static const r12::MiniDb m(dump_line("transfer", {"address", "uint256"}) + dump_line("total", {}) + dump_line("setFee", {"uint256"}) +
                               dump_line("requireRole", {"bytes32", "address"}) + dump_line("getModule", {"bytes5"}) +
                               dump_line("setId", {"bytes4"}) + dump_line("pair", {"uint256", "bytes32[2]", "bytes"}) +
                               dump_line("fill", std::vector<std::string>(16, "uint256[3]")));
    return m.db.get();
}

std::string P(const std::string& trace) { return output::print_trace(V(trace), output::TraceContext{nullptr, a_db(), false, nullptr, nullptr}); }
std::string E(const std::string& e) { return output::print_exp(V(e)); }
bool has(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

std::string hex(std::string_view signature) { return std::format("{:#010x}", selector_of(signature)); }
// the word of a selector and zeros
std::string word(std::string_view signature) { return hex(signature) + std::string(56, '0'); }
// a word of a text and zeros
std::string text_word(std::string_view t) {
    std::string r = "0x";
    for (const char c : t) r += std::format("{:02x}", static_cast<unsigned char>(c));
    return r + std::string(66 - r.size(), '0');
}
std::string line_of(const std::string& s, std::string_view part) {
    const std::size_t at = s.find(part);
    if (at == std::string::npos) return "";
    const std::size_t from = s.rfind('\n', at) == std::string::npos ? 0 : s.rfind('\n', at) + 1;
    return s.substr(from, s.find('\n', at) - from);
}

}  // namespace

TEST_CASE("r12 read beside: a selector in memory says whose it is, where the call that reads it doesn't") {
    Fixture f;
    const std::string transfer = "transfer(address,uint256)", w = word(transfer);
    const auto wrote = [&](const std::string& after) { return line_of(P("{(setmem (range tmp1 32) " + w + ") " + after + "}"), "mem[_1] = "); };
    const std::string bare = "  mem[_1] = " + w, said = bare + "  # transfer(address a, uint256 b)";
    const std::string raw = "(call 1 gas 0x1234 0 None (mem (range (mem (range 64 32)) tmp2)))";
    const std::string named = "(call 1 gas 0x1234 0 (sized 4 " + hex(transfer) + ") (data (sized 32 tmp3) (sized 32 5)))";
    const std::string other = "(call 2 gas 0x1234 0 (sized 4 " + hex("total()") + ") None)";
    CHECK(wrote(raw) == said);
    // (the call names it: the line as it was)
    CHECK(wrote(named) == bare);
    // a call in an arm, past the arms, past a check that reverts with a text
    CHECK(wrote("(if tmp5 {(revert None)} {" + raw + "}) (stop)") == said);
    CHECK(wrote("(if tmp5 {(revert None)} {" + named + "}) (stop)") == bare);
    CHECK(wrote("(if tmp5 {(store 256 0 1 5)} {(store 256 0 2 5)}) " + raw) == said);
    CHECK(wrote("(require tmp5 (sized 4 " + hex("total()") + ")) " + named) == bare);
    // the word written in an arm, the call after it
    CHECK(line_of(P("{(if tmp5 {(setmem (range tmp1 32) " + w + ") (store 256 0 1 5)} {(store 256 0 1 6)}) " + raw + "}"), "mem[_1] = ") == "    " + said);
    CHECK(line_of(P("{(if tmp5 {(setmem (range tmp1 32) " + w + ") (store 256 0 1 5)} {(store 256 0 1 6)}) " + named + "}"), "mem[_1] = ") == "    " + bare);
    // a payment before it, another function's call
    CHECK(wrote("(call 3 gas 0x5678 7 None None) " + named) == bare);
    CHECK(wrote("(call 3 gas 0x5678 7 None None) " + raw) == said);
    CHECK(wrote("(call 3 gas 0x5678 7 None None) (stop)") == bare);
    CHECK(wrote(other + " " + raw) == said);
    CHECK(wrote(other + " " + named) == bare);
    // an error's: the revert's data in memory
    CHECK(wrote("(revert (mem (range tmp1 68)))") == said);
    CHECK(wrote("(revert (data (sized 4 " + hex(transfer) + ") (sized 32 1) (sized 32 2)))") == bare);
    // no call, no revert that reads the memory
    CHECK(wrote("(return (mem (range tmp1 32)))") == bare);
    CHECK(wrote("(stop)") == bare);
    // the four bytes alone
    CHECK(line_of(P("{(setmem (range tmp1 4) (sized 4 " + hex(transfer) + ")) " + raw + "}"), "mem[_1 len 4]") ==
          "  mem[_1 len 4] = " + hex(transfer) + "  # transfer(address a, uint256 b)");
    // no selector: a word that has more, a round number, one no database knows
    for (const std::string& v : std::vector<std::string>{hex(transfer) + std::string(55, '0') + "1", "0x80" + std::string(62, '0'),
                                                         "0x12345678" + std::string(56, '0')}) {
        const std::string t = P("{(setmem (range tmp1 32) " + v + ") " + raw + "}");
        CHECK_MESSAGE(!has(t, "#"), t);
    }
    // the parameters left out where the line would be long
    const std::string fill = "fill(uint256[3],uint256[3],uint256[3],uint256[3],uint256[3],uint256[3],uint256[3],uint256[3],uint256[3],uint256[3],"
                             "uint256[3],uint256[3],uint256[3],uint256[3],uint256[3],uint256[3])";
    CHECK(has(P("{(setmem (range tmp1 32) " + word(fill) + ") " + raw + "}"), "  # fill(..)\n"));
    // the text is read back as the same lines
    const std::string def = "def f(uint256 a): # not payable\n";
    const auto with = validate::text::parse(def + P("{(setmem (range 128 32) " + w + ") (call 1 gas 0x1234 0 None (mem (range 128 68))) (stop)}"));
    for (const auto& e : with.errors) MESSAGE(e);
    CHECK(with.errors.empty());
}

TEST_CASE("r12 read beside: one bit of a number is an and with it") {
    Fixture f;
    CHECK(E("(mask_shl 1 1 0 tmp1)") == "_1 & 2");
    CHECK(E("(mask_shl 1 19 0 tmp1)") == "_1 & 524288");
    CHECK(E("(mask_shl 1 20 0 tmp1)") == "_1 & (1 << 20)");
    CHECK(E("(mask_shl 1 57 0 tmp1)") == "_1 & (1 << 57)");
    // the top bit is a sign's; two bits are a field
    CHECK(E("(mask_shl 1 255 0 tmp1)") == "Mask(1, 255, _1)");
    CHECK(E("(mask_shl 2 4 0 tmp1)") == "Mask(2, 4, _1)");
    // in a test, beside others
    CHECK(output::print_test(V("(iszero (mask_shl 1 4 0 tmp1))")) == "not _1 & 16");
    CHECK(E("(bool (mask_shl 1 4 0 (add tmp1 tmp2)))") == "bool(_1 + _2 & 16)");
    CHECK(E("(add tmp2 (mask_shl 1 4 0 tmp1))") == "_2 + (_1 & 16)");
    CHECK(E("(mul 3 (mask_shl 1 4 0 tmp1))") == "3 * (_1 & 16)");
    // the text says that bit: read back, on words
    for (const int k : {1, 7, 19, 20, 57, 254}) {
        const std::string t = E(std::format("(mask_shl 1 {} 0 (calldataload 4))", k));
        const auto program = validate::text::parse("def f(uint256 a): # not payable\n  return " + t + "\n");
        for (const auto& e : program.errors) MESSAGE(e);
        REQUIRE(program.errors.empty());
        validate::SeededWorld world{validate::WorldConfig{.random = false}};
        validate::text::Interpreter interp(program);
        const auto bit = [](int n) { return pan::shl(Word256::of(u64(n)), Word256::of(1)); };
        for (const Word256& a : {Word256{}, bit(k), bit(k + 1), bit(k - 1), pan::bnot(bit(k)), pan::bnot(Word256{})}) {
            validate::State state{world, world.contract_address(), validate::Bytes{0x00}};
            validate::CallContext c;
            c.caller = c.origin = world.actors().front();
            const auto sel = validate::text::selector_of("f(uint256)");
            for (int i = 3; i >= 0; --i) c.calldata.push_back(std::uint8_t(sel >> (8 * i)));
            u8 be[32];
            a.to_be(be);
            c.calldata.insert(c.calldata.end(), be, be + 32);
            const validate::Effects e = interp.run(state, c);
            u8 want[32];
            pan::band(a, bit(k)).to_be(want);
            CHECK(e.end.data == validate::Bytes(want, want + 32));
        }
    }
}

TEST_CASE("r12 read beside: a text given to a parameter of bytes is one, however short") {
    Fixture f;
    const auto args = [&](const std::string& to, const std::string& data) {
        return line_of(P("{(call 1 gas 0x1234 0 " + (to.starts_with("0x") ? "(sized 4 " + to + ")" : "(sized 4 " + hex(to) + ")") + " " + data + ")}"), " args ");
    };
    const std::string admin = text_word("bridge_admin"), a = "      args ";
    CHECK(args("requireRole(bytes32,address)", "(data (sized 32 " + admin + ") (sized 32 caller))") == a + "'bridge_admin' << 160, caller");
    CHECK(args("requireRole(bytes32,address)", "(data (sized 32 " + text_word("mat") + ") (sized 32 caller))") == a + "'mat' << 232, caller");
    // the call's only word; four letters, the type says they are no selector
    CHECK(args("getModule(bytes5)", "(sized 32 " + text_word("MINTR") + ")") == a + "'MINTR' << 216");
    CHECK(args("getModule(bytes5)", "(sized 32 " + text_word("WETH") + ")") == a + "'WETH' << 224");
    CHECK(args("getModule(bytes5)", text_word("WETH")) == a + "'WETH' << 224");
    // the second word of an array of them, after a number that has the same bytes
    CHECK(args("pair(uint256,bytes32[2],bytes)", "(data (sized 32 " + text_word("mat") + ") (sized 32 7) (sized 32 " + text_word("mat") + ") (sized 32 128) (sized 32 0))")
              .starts_with(a + text_word("mat") + ", 7, 'mat' << 232"));
    // a number, a selector: as they are
    CHECK(args("setFee(uint256)", "(sized 32 " + text_word("mat") + ")") == a + text_word("mat"));
    CHECK(args("setId(bytes4)", "(sized 32 " + text_word("WETH") + ")") == a + text_word("WETH"));
    CHECK(args("requireRole(bytes32,address)", "(data (sized 32 " + word("transfer(address,uint256)") + ") (sized 32 caller))") ==
          a + word("transfer(address,uint256)") + ", caller");
    // a function no database knows: four letters may be a selector
    CHECK(args("0x12345678", "(data (sized 32 " + text_word("WETH") + ") (sized 32 caller))") == a + text_word("WETH") + ", caller");
    // an error's
    CHECK(has(P("{(revert (data (sized 4 " + hex("requireRole(bytes32,address)") + ") (sized 32 " + text_word("mat") + ") (sized 32 caller)))}"), ", 'mat' << 232, caller"));
}

TEST_CASE("r12 read beside: words of zeros returned are zeros") {
    Fixture f;
    // (c00152's previewWithdraw: `return Bytes(64, 0)`)
    CHECK(P("{(return (sized 64 0))}") == "  return 0, 0\n");
    CHECK(P("{(return (data (sized 32 caller) (sized 96 0)))}") == "  return caller, 0, 0, 0\n");
    CHECK(P("{(return (data (sized 32 (calldataload 4)) (sized 64 0) (sized 32 7)))}") == "  return cd[4], 0, 0, 7\n");
    // more than a line's worth, no whole words, not at a word's start
    CHECK(has(P("{(return (sized 320 0))}"), "Bytes(320, 0)"));
    CHECK(has(P("{(return (sized 65 0))}"), "Bytes(65, 0)"));
    CHECK(has(P("{(return (data (sized 4 (calldataload 4)) (sized 64 0)))}"), "Bytes(64, 0)"));
}

TEST_CASE("r12 read beside: a sum starts with what is added") {
    Fixture f;
    CHECK(E("(add tmp2 (mul -1 tmp1))") == "_2 - _1");
    CHECK(E("(add (mul -1 tmp1) tmp2)") == "_2 - _1");
    CHECK(E("(add 1000 (mul -1 tmp1))") == "1000 - _1");
    CHECK(E("(add 5 (mul -1 tmp1) (mul -3 tmp2))").starts_with("5 - "));
    CHECK(E("(add -5 (mul -1 tmp1) tmp2)") == "_2 - _1 - 5");
    CHECK(E("(div (add tmp2 (mul -1 tmp1)) 100)") == "(_2 - _1) / 100");
    // nothing added: as it was
    CHECK(E("(add -5 (mul -1 tmp1))") == "-_1 - 5");
    // two terms that may fail run in the order they stand
    const std::string a = "(mul -1 (safemath 0 tmp1 1))", b = "(safemath 0 tmp2 1)";
    CHECK(E("(add " + a + " " + b + ")").starts_with("-"));
    CHECK_FALSE(E("(add " + a + " tmp2)").starts_with("-"));
}
