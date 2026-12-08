// Round 6, package 31: nothing specific to a language (AGENTS.md rule 10).
// The decompiler read the language the code's CBOR metadata names (solc's
// keys, vyper's) and decided from it: the order of the mappings' hashes the
// words of a hash leave open (a tie, keccak(3 . 2) the key 3 of the mapping
// at 2 or the key 2 of the mapping at 3), the slot of a hash a variable holds
// (its last word, or its first for Vyper), and the text's `def storage
// (vyper):` header. What the bytecode computes decides now: a tie is read in
// the order of the most of the contract's other hashes, a variable's hash at
// the slot its own hash's order says, and each mapping says its order
// (`mapping (slot first) of`). The metadata is still reported (the JSON's
// "lang"); the same code with another metadata, or none, decompiles the same.
// And the printed text names no language: the Panic codes' comments say what
// the check is (no quote of a language's documentation), the SafeMath helpers
// whose checks fail with a Panic say so (`# fails with Panic`, was `#
// solidity >= 0.8`), the decoder's report names no compiler.
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "decompile.hpp"
#include "driver/pipeline.hpp"
#include "evm/decoder.hpp"
#include "hex.hpp"
#include "storage/internal.hpp"
#include "storage/storage.hpp"

using namespace pan;

namespace {

// the log quiet for a test (the driver's INFO lines), as it was after
struct QuietLog {
    int saved = log_level();
    QuietLog() { set_log_level(log_critical); }
    ~QuietLog() { set_log_level(saved); }
};

std::vector<u8> bytes_of(std::string_view hex)
{
    auto b = hex::decode(hex);
    REQUIRE(b.has_value());
    return *b;
}

// a CBOR text or byte string's head and bytes
void cbor_str(std::vector<u8>& out, u8 major, std::string_view s)
{
    if (s.size() < 24) {
        out.push_back(u8(major | s.size()));
    } else {
        out.push_back(u8(major | 24));
        out.push_back(u8(s.size()));
    }
    out.insert(out.end(), s.begin(), s.end());
}

// The metadata tails a code may end with, all of one size: solc's (ipfs and
// solc keys), an old solc's (bzzr0), vyper's ([major, minor, patch]; an ipfs
// pad to the size), and none (zeroes: its length 0 is no tail)
enum class Tail { Solc, Bzzr0, Vyper, None };

std::vector<u8> tail(Tail kind, usize size)
{
    std::vector<u8> m;
    if (kind == Tail::None) {
        m.assign(size + 2, 0);
        return m;
    }
    m.push_back(0xa1);  // a map of 1 pair (2 with the pad)
    if (kind == Tail::Solc) {
        cbor_str(m, 0x60, "solc");
        m.insert(m.end(), {0x43, 0, 8, 30});
    } else if (kind == Tail::Bzzr0) {
        cbor_str(m, 0x60, "bzzr0");
        cbor_str(m, 0x40, std::string(32, '\x11'));
    } else {
        cbor_str(m, 0x60, "vyper");
        m.insert(m.end(), {0x83, 0, 3, 9});
    }
    if (m.size() < size) {
        // an ipfs key whose bytes pad the map to the size (their head 1 byte, or 2: 0x58 n)
        m[0] = 0xa2;
        cbor_str(m, 0x60, "ipfs");
        REQUIRE(m.size() < size);
        const usize left = size - m.size();
        if (left <= 24) {
            m.push_back(u8(0x40 | (left - 1)));
            m.insert(m.end(), left - 1, 0x22);
        } else {
            REQUIRE(left - 2 < 256);
            m.push_back(0x58);
            m.push_back(u8(left - 2));
            m.insert(m.end(), left - 2, 0x22);
        }
    }
    REQUIRE(m.size() == size);
    m.push_back(u8(size >> 8));
    m.push_back(u8(size));
    return m;
}

std::vector<u8> with_tail(std::span<const u8> code, Tail kind, usize size = 51)
{
    std::vector<u8> c(code.begin(), code.end());
    const std::vector<u8> t = tail(kind, size);
    c.insert(c.end(), t.begin(), t.end());
    return c;
}

constexpr Tail ALL[] = {Tail::Solc, Tail::Bzzr0, Tail::Vyper, Tail::None};

const char* name_of(Tail t)
{
    switch (t) {
        case Tail::Solc: return "solc";
        case Tail::Bzzr0: return "bzzr0";
        case Tail::Vyper: return "vyper";
        case Tail::None: return "none";
    }
    return "?";
}

Decompilation run(std::span<const u8> code)
{
    DecompileOptions o;
    o.color = false;
    o.json = true;
    o.threads = 1;
    return decompile(code, o);
}

// the JSON without its "lang" (the metadata's: what differs, as reported)
std::string json_but_lang(std::string j, std::string* lang = nullptr)
{
    const std::string key = "\"lang\": \"";
    const usize at = j.find(key);
    REQUIRE(at != std::string::npos);
    const usize end = j.find('"', at + key.size());
    REQUIRE(end != std::string::npos);
    if (lang) *lang = j.substr(at + key.size(), end - at - key.size());
    j.erase(at, end + 1 - at);
    return j;
}

// A: mem[0] = 5, mem[32] = cd[0], stor[keccak(mem[0 len 64])] = 1 - keccak(5 .
// cd[0]): the slot first, its words say so (a constant against the calldata);
// mem[0] = 3, mem[32] = 2, stor[keccak(mem[0 len 64])] = 2 - keccak(3 . 2), a
// number of both orders of the hash table: a tie; stop
constexpr std::string_view SLOT_FIRST = "6005600052600035602052600160406000205560036000526002602052600260406000205500";
// B: the same, the first hash keccak(cd[0] . 5) - the key first
constexpr std::string_view KEY_FIRST = "6000356000526005602052600160406000205560036000526002602052600260406000205500";

// the repository's tests/ (the corpus)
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

FunctionInfo fn(u32 selector, std::string_view trace)
{
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = selector;
    f.entry.selector = selector;
    f.trace = V(trace);
    return f;
}

bool has(Value v, Value part)
{
    if (v == part) return true;
    for (Value c : v.children())
        if (has(c, part)) return true;
    return false;
}

}  // namespace

TEST_CASE("r6 generic: the tails - each kind of metadata read as such, of one size")
{
    const auto code = bytes_of(SLOT_FIRST);
    for (const Tail t : ALL) {
        CAPTURE(name_of(t));
        const auto c = with_tail(code, t);
        CHECK(c.size() == code.size() + 53);
        const auto md = metadata(c);
        if (t == Tail::None) {
            CHECK(!md);
            continue;
        }
        REQUIRE(md);
        CHECK(md->start == code.size());
        CHECK(md->lang == (t == Tail::Vyper ? Lang::Vyper : Lang::Solidity));
    }
}

TEST_CASE("r6 generic: a tie and the mappings' orders - the code's hashes decide, not the metadata")
{
    QuietLog quiet;
    // keccak(5 . cd[0]) slot first by its words: the tie keccak(3 . 2) read in the order of the
    // contract's other hashes - the key 2 of the mapping at 3, slot first; each mapping says its
    // order (the old code: `stor2[3]` under solc's metadata, `def storage (vyper):` and
    // `stor3[2]` under vyper's or none)
    const std::string slot_first = "# Palkeoramix decompiler. \n"
                                   "\n"
                                   "def storage:\n"
                                   "  stor3 is mapping (slot first) of uint256 at storage 3\n"
                                   "  stor5 is mapping (slot first) of uint256 at storage 5\n"
                                   "\n"
                                   "def _fallback(?) payable: # default function\n"
                                   "  stor5[cd[0]] = 1\n"
                                   "  stor3[2] = 2\n";
    // keccak(cd[0] . 5) key first: the tie the key 3 of the mapping at 2 (the old code: so under
    // solc's metadata or none, `stor3[2]` and the header under vyper's)
    const std::string key_first = "# Palkeoramix decompiler. \n"
                                  "\n"
                                  "def storage:\n"
                                  "  stor2 is mapping of uint256 at storage 2\n"
                                  "  stor5 is mapping of uint256 at storage 5\n"
                                  "\n"
                                  "def _fallback(?) payable: # default function\n"
                                  "  stor5[cd[0]] = 1\n"
                                  "  stor2[3] = 2\n";
    for (const auto& [hex, want] : {std::pair{SLOT_FIRST, slot_first}, std::pair{KEY_FIRST, key_first}}) {
        const auto code = bytes_of(hex);
        std::optional<std::string> json;
        for (const Tail t : ALL) {
            CAPTURE(name_of(t));
            const Decompilation d = run(with_tail(code, t));
            CHECK(d.text.starts_with(want));
            CHECK(d.text.find("vyper") == std::string::npos);
            // the JSON: the same but for the metadata's language, which it reports
            std::string lang;
            const std::string j = json_but_lang(d.json, &lang);
            CHECK(lang == (t == Tail::None ? "unknown" : t == Tail::Vyper ? "vyper" : "solidity"));
            if (!json)
                json = j;
            else
                CHECK(j == *json);
        }
        // and without any tail
        CHECK(run(code).text.starts_with(want));
    }
}

TEST_CASE("r6 generic: a contract's bytecode with its metadata swapped or stripped - the same text")
{
    QuietLog quiet;
    // WETH9 (an old solc's: a bzzr0 tail of 41 bytes): the tail replaced by each kind of one size
    const auto code = contract("corpus/WETH.hex");
    if (!code) {
        MESSAGE("no tests/corpus/WETH.hex");
        return;
    }
    const auto md = metadata(*code);
    REQUIRE(md);
    const std::span<const u8> body(code->data(), md->start);
    const usize size = code->size() - 2 - md->start;
    const std::string text = run(*code).text;
    CHECK(text.find("def storage:") != std::string::npos);
    for (const Tail t : ALL) {
        CAPTURE(name_of(t));
        CHECK(run(with_tail(body, t, size)).text == text);
    }
}

TEST_CASE("r6 generic: a hash a variable holds, at the slot of a hash read slot first - its own order")
{
    Fixture f;
    // tmp1 = keccak(7 . caller) (slot first: the constant against the caller), then
    // keccak(tmp1 . cd[4]): the variable's hash at the slot its own order says - the first word -
    // m[caller][cd[4]] of the mapping at 7, slot first at both levels; more of the contract's
    // hashes key first (mappings at 3, 4, 6). (The old code took the last word of a hash for the
    // slot unless the contract was said Vyper - by its metadata, or by the most of its hashes:
    // raw here.)
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(setvar tmp1 (sha3 (sized 32 7) (sized 32 caller))) (return (sized 32 (storage 256 0 (sha3 (sized 32 tmp1) "
           "(sized 32 (calldataload 4))))))}"),
        fn(0x02020202,
           "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (sha3 (sized 32 7) (sized 32 caller))) (sized 32 "
           "(calldataload 4))))))}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 3)))))}"),
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 origin) (sized 32 4)))))}"),
        fn(0x05050505, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 36)) (sized 32 6)))))}"),
    };
    std::vector<FunctionInfo> after = fns, internals;
    ContractShared shared;
    const auto layout = storage::analyse(after, internals, shared);
    REQUIRE(layout->vars.size() == 4);
    REQUIRE(layout->vars[3].slot == Word256::of(7));
    for (usize i = 0; i < 3; ++i) CHECK(!layout->types[layout->vars[i].type].slot_first);
    const StorageType& m = layout->types[layout->vars[3].type];
    CHECK(m.kind == StorageType::Kind::Mapping);
    CHECK(m.slot_first);
    CHECK(layout->types[m.elem].kind == StorageType::Kind::Mapping);
    CHECK(layout->types[m.elem].slot_first);
    INFO(dump(after[0].trace));
    CHECK(has(after[0].trace, V("(st 256 (si (si (sv stor3) caller) (calldataload 4)) 256)")));
    CHECK(has(after[1].trace, V("(st 256 (si (si (sv stor3) caller) (calldataload 4)) 256)")));
}

TEST_CASE("r6 generic: the decoder's report names no compiler")
{
    // a compare of the selector and a jump (DUP1 PUSH4 s EQ PUSH1 d JUMPI): what the code computes
    const auto code = bytes_of("80630000000114600b57005b00");
    const std::string r = decode_report(code);
    CHECK(r.find("1 functions the dispatcher compares the selector with:\n  0x00000001 -> 0xb\n") != std::string::npos);
    CHECK(r.find("solc") == std::string::npos);
}
