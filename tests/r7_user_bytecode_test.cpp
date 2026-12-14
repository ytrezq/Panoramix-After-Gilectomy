// Round 7: the user's bytecode of no known source (tests/corpus/
// user_c427b7fe.hex, given 2026-12-12) - a relayer that checks two ECDSA
// signatures of copied calldata, then calls the target with the relayed data.
//
// Its text had more memory references than python's original panoramix
// prints (198 against 70; python failed both large functions, they print
// once its crash is bypassed): the error codes of the signature checks
// merged into a state machine left the free memory pointer unknown past
// each join, the words of the copied signatures were read raw in the
// branches that fix their length, ecrecover's output was read through
// memory. The forms this round made are pinned here (the execution checks
// of the corpus run it too: tests/corpus_exec/51_user_bytecode.txt).
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "core/base.hpp"
#include "decompile.hpp"
#include "hex.hpp"

using namespace pan;

namespace {

struct QuietLog {
    int saved = log_level();
    QuietLog() { set_log_level(log_critical); }
    ~QuietLog() { set_log_level(saved); }
};

std::optional<std::vector<u8>> contract(std::string_view rel)
{
    for (const std::filesystem::path& p :
         {std::filesystem::path("tests"), std::filesystem::path(__FILE__).parent_path()}) {
        std::ifstream in(p / rel, std::ios::binary);
        if (!in) continue;
        std::stringstream s;
        s << in.rdbuf();
        if (auto b = hex::decode(s.str())) return *b;
    }
    return std::nullopt;
}

// the lines of the function whose def starts with name (its def excluded)
std::vector<std::string> function_lines(const std::string& text, const std::string& name)
{
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    bool inside = false;
    while (std::getline(in, line)) {
        if (line.starts_with("def ")) {
            inside = line.starts_with("def " + name + "(");
            continue;
        }
        if (inside) out.push_back(line);
    }
    return out;
}

usize count(const std::vector<std::string>& lines, const std::string& needle)
{
    usize n = 0;
    for (const std::string& l : lines)
        for (usize at = l.find(needle); at != std::string::npos; at = l.find(needle, at + 1)) ++n;
    return n;
}

usize matching(const std::vector<std::string>& lines, const std::regex& re)
{
    usize n = 0;
    for (const std::string& l : lines) n += std::regex_search(l, re) ? 1 : 0;
    return n;
}

}  // namespace

TEST_CASE("r7 user bytecode: the signature checks print where they revert, their memory resolved")
{
    QuietLog quiet;
    const auto code = contract("corpus/user_c427b7fe.hex");
    if (!code) {
        MESSAGE("no tests/corpus/user_c427b7fe.hex");
        return;
    }
    DecompileOptions o;
    o.color = false;
    o.threads = 1;
    const std::string text = decompile(*code, o).text;
    for (const char* f : {"unknownc1db870b", "unknowna1305b17"}) {
        CAPTURE(f);
        const auto lines = function_lines(text, f);
        REQUIRE(!lines.empty());
        // no error code tested after a join (`if _45 == 2:`)
        CHECK(matching(lines, std::regex(R"(^\s*if _\d+ == \d:)")) == 0);
        // the length check reverts where it is
        bool length_revert = false;
        for (usize i = 0; i + 1 < lines.size(); ++i)
            length_revert |= std::regex_search(lines[i], std::regex(R"(if cd\[_param5 \+ 4\] != 64:$)")) &&
                             lines[i + 1].find("revert with 'ECDSA: invalid signature length'") != std::string::npos;
        CHECK(length_revert);
        // the signature's words read from the calldata where its length is
        // fixed (not from the memory it was copied to)
        CHECK(count(lines, "cd[_param5 + 68]") > 0);
        // ecrecover's result as its name, not through memory
        CHECK(count(lines, "if not address(signer):") == 1);
    }
    // the copies of the decoded bytes gone where nothing reads them (the
    // other function relays them through a copy loop the memory pass doesn't
    // see through yet: kept there)
    CHECK(matching(function_lines(text, "unknownc1db870b"),
                   std::regex(R"(mem\[ceil32\(cd\[_param3 \+ 4\]\) \+ (192|224|256))")) == 0);
    // the memory references left (198 in all before; python's original 70)
    CHECK(count(function_lines(text, "unknownc1db870b"), "mem[") <= 8);
    CHECK(count(function_lines(text, "unknowna1305b17"), "mem[") <= 110);
}

// Round 8 (the joins' names, the loops' heads verified, the copies read
// through, the floor two arms share): none left.
TEST_CASE("r8 user bytecode: no reference to raw memory left")
{
    QuietLog quiet;
    const auto code = contract("corpus/user_c427b7fe.hex");
    if (!code) {
        MESSAGE("no tests/corpus/user_c427b7fe.hex");
        return;
    }
    DecompileOptions o;
    o.color = false;
    o.threads = 1;
    const std::string text = decompile(*code, o).text;
    const auto relay = function_lines(text, "unknowna1305b17");
    REQUIRE(!relay.empty());
    usize refs = 0;
    for (usize at = text.find("mem["); at != std::string::npos; at = text.find("mem[", at + 1)) ++refs;
    CHECK_MESSAGE(refs == 0, text);
    // the relayed call: made, its failure the revert the code has for it
    CHECK(count(relay, "call _param2 with:") == 1);
    CHECK(count(relay, "revert with 'Relayed transaction call failed'") == 1);
}
