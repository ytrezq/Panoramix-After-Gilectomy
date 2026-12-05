// Round 5, package 03: an event's parameter names go only beside the values
// that are those parameters (corpus/review/t02/summary.md, bug 3). A log's
// data is the ABI encoding of the inputs that aren't topics: an input of
// one word is the word at its place - the pieces the data is cut in are
// regrouped into words (zeroes and the low bytes of a value are that value),
// or no name is printed; the topics are the indexed inputs, in order -
// which ones they are is known from the topics' count when the log has as
// many as the event has inputs, or none, else from the database's entry
// when it indexes as many: else no name.
#include <doctest/doctest.h>

#include <lzma.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "sigdb.hpp"
#include "sigdb_impl.hpp"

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

// an event's input: its type, its name, indexed
using In = std::tuple<std::string, std::string, bool>;

std::string hex(std::span<const u8> b)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string s = "0x";
    for (const u8 c : b) {
        s += digits[c >> 4];
        s += digits[c & 15];
    }
    return s;
}

std::string signature(std::string_view name, const std::vector<In>& ins)
{
    std::string s(name);
    s += '(';
    for (usize i = 0; i < ins.size(); ++i)
        s += (i ? "," : "") + std::get<0>(ins[i]);
    return s + ')';
}

// the event's topic0, as a number of the trace
std::string topic(std::string_view name, const std::vector<In>& ins)
{
    const auto h = sigdb::keccak256(signature(name, ins));
    return hex(h);
}

// a line of the dump: the event, its inputs named and indexed so
std::string event_line(std::string_view name, const std::vector<In>& ins)
{
    const auto h = sigdb::keccak256(signature(name, ins));
    std::string s = "{\"selector\": \"" + hex(std::span<const u8>(h.data(), 4)) + "\", \"abi\": {\"name\": \"" +
                    std::string(name) + "\", \"type\": \"event\", \"inputs\": [";
    for (usize i = 0; i < ins.size(); ++i) {
        const auto& [t, n, indexed] = ins[i];
        s += std::string(i ? ", " : "") + "{\"name\": \"" + n + "\", \"type\": \"" + t +
             "\", \"indexed\": " + (indexed ? "true" : "false") + "}";
    }
    return s + "], \"anonymous\": false}}\n";
}

// a signature database built from a dump's lines (xz'd in a directory of its own)
struct MiniDb {
    std::filesystem::path dir;
    std::unique_ptr<sigdb::Database> db;

    explicit MiniDb(std::string_view dump)
    {
        static std::atomic<int> n{0};
        static const unsigned tag = std::random_device{}();
        dir = std::filesystem::temp_directory_path() /
              ("r5_events_test." + std::to_string(tag) + "." + std::to_string(n++));
        std::filesystem::create_directories(dir);
        std::string xz(dump.size() + dump.size() / 2 + 4096, '\0');
        usize pos = 0;
        REQUIRE(lzma_easy_buffer_encode(6, LZMA_CHECK_CRC64, nullptr, reinterpret_cast<const u8*>(dump.data()),
                                        dump.size(), reinterpret_cast<u8*>(xz.data()), &pos, xz.size()) == LZMA_OK);
        xz.resize(pos);
        {
            std::ofstream f(dir / "abi_dump.xz", std::ios::binary | std::ios::trunc);
            f.write(xz.data(), std::streamsize(xz.size()));
            REQUIRE(f.good());
        }
        sigdb::build(dir / "abi_dump.xz", dir / "sigdb2.bin");
        db = sigdb::Database::open(dir / "sigdb2.bin");
    }
    ~MiniDb()
    {
        db.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

// Uniswap V3's Swap, as the database has it (and as c00699's code logs it)
const std::vector<In> kSwap = {{"address", "sender", true},   {"address", "recipient", true},
                               {"int256", "amount0", false},  {"int256", "amount1", false},
                               {"uint160", "sqrtPriceX96", false}, {"uint128", "liquidity", false},
                               {"int24", "tick", false}};
// ERC-20's Transfer (ERC-721's indexes its third input too)
const std::vector<In> kTransfer = {{"address", "from", true}, {"address", "to", true}, {"uint256", "value", false}};
// the database's Deposit indexes none of its inputs
const std::vector<In> kDeposit = {{"address", "token", false},
                                  {"address", "user", false},
                                  {"uint256", "amount", false},
                                  {"uint256", "balance", false}};
const std::vector<In> kFailure = {{"uint256", "error", false}, {"uint256", "info", false}, {"uint256", "detail", false}};
const std::vector<In> kNote = {{"uint256", "id", false}, {"string", "text", false}};
const std::vector<In> kIndex = {{"address", "asset", true}, {"uint256", "index", false}};

const MiniDb& db()
{
    static const MiniDb m(event_line("Swap", kSwap) + event_line("Transfer", kTransfer) +
                          event_line("Deposit", kDeposit) + event_line("Failure", kFailure) +
                          event_line("Note", kNote) + event_line("IndexUpdated", kIndex));
    return m;
}

// the lines of a trace of one log, printed with the database
std::string L(const std::string& sexpr)
{
    TraceContext c;
    c.db = db().db.get();
    return print_trace(V(sexpr), c);
}

}  // namespace

TEST_CASE("r5 events: Swap's data regrouped into its words, each name on its word (c00699)")
{
    Fixture f;
    REQUIRE(db().db);
    // 160 bytes: 76 zeroes, 20 bytes of memory, 16 zeroes, 16 bytes of
    // memory, a word - amount0 and amount1 are the first two words (zeroes),
    // sqrtPriceX96 the third (12 zeroes and the 20 bytes), liquidity the
    // fourth, tick the fifth; never amount1=mem[620 len 20]
    const std::string t = L("{(log3 (data (sized 76 0) (mem (range 620 20)) (sized 16 0) (mem (range 752 16)) "
                            "(sized 32 (signextend 2 (mem (range 640 32))))) " +
                            topic("Swap", kSwap) + " caller (mask_shl 160 0 0 (calldataload 4)))}");
    CHECK(t == "  log Swap(\n"
               "        address indexed sender=caller,\n"
               "        address indexed recipient=address(cd[4]),\n"
               "        int256 amount0=0,\n"
               "        int256 amount1=0,\n"
               "        uint160 sqrtPriceX96=address(mem[620 len 20]),\n"
               "        uint128 liquidity=uint128(mem[752 len 16]),\n"
               "        int24 tick=int24(mem[640]))\n");
}

TEST_CASE("r5 events: a word that isn't one value gets no name")
{
    Fixture f;
    REQUIRE(db().db);
    // the first word holds two values: no name is on a piece of a word -
    // the signature's types, then the data's pieces
    const std::string t = L("{(log1 (data (mem (range 0 16)) (mem (range 64 16)) (sized 32 caller) (sized 32 1)) " +
                            topic("Failure", kFailure) + ")}");
    CHECK(t.find('=') == std::string::npos);
    CHECK(t == "  log Failure(uint256, uint256, uint256): mem[0 len 16], mem[64 len 16], caller, 1\n");
    // data longer than the inputs' words: no name either
    const std::string t2 = L("{(log1 (data (sized 32 1) (sized 32 2) (sized 32 3) (sized 32 4)) " +
                             topic("Failure", kFailure) + ")}");
    CHECK(t2.find('=') == std::string::npos);
}

TEST_CASE("r5 events: zeroes merged across words are split into the words (c00728, c00881)")
{
    Fixture f;
    REQUIRE(db().db);
    CHECK(L("{(log1 (data (sized 32 1) (sized 64 0)) " + topic("Failure", kFailure) + ")}") ==
          "  log Failure(\n"
          "        uint256 error=1,\n"
          "        uint256 info=0,\n"
          "        uint256 detail=0)\n");
    // a value's low bytes after zeroes: the value (c00640, c00921), cast
    // when it may have more bytes (a word, read as 12 bytes)
    CHECK(L("{(log1 (data (sized 20 0) (mem (range 212 12)) (sized 12 0) (sized 20 tmp3) (sized 32 tmp4)) " +
            topic("Failure", kFailure) + ")}") ==
          "  log Failure(\n"
          "        uint256 error=uint96(mem[212 len 12]),\n"
          "        uint256 info=address(_3),\n"
          "        uint256 detail=_4)\n");
    // a value of no more bytes than it is written in: itself (c00785)
    CHECK(L("{(log1 (data (sized 62 0) (sized 2 (mask_shl 16 16 -16 tmp1)) (sized 32 tmp2)) " +
            topic("Failure", kFailure) + ")}") ==
          "  log Failure(\n"
          "        uint256 error=0,\n"
          "        uint256 info=uint16(_1 >> 16),\n"
          "        uint256 detail=_2)\n");
}

TEST_CASE("r5 events: a piece of memory of several words is its words")
{
    Fixture f;
    REQUIRE(db().db);
    // its place moved by 32 each word, as the sum prints
    CHECK(L("{(log1 (data (mem (range (add 96 tmp28) 96))) " + topic("Failure", kFailure) + ")}") ==
          "  log Failure(\n"
          "        uint256 error=mem[_28 + 96],\n"
          "        uint256 info=mem[_28 + 128],\n"
          "        uint256 detail=mem[_28 + 160])\n");
    CHECK(L("{(log1 (data (mem (range 1440 96))) " + topic("Failure", kFailure) + ")}") ==
          "  log Failure(\n"
          "        uint256 error=mem[1440],\n"
          "        uint256 info=mem[1472],\n"
          "        uint256 detail=mem[1504])\n");
}

TEST_CASE("r5 events: which inputs are topics, from the topics' count (c00645, c00737, c00829)")
{
    Fixture f;
    REQUIRE(db().db);
    // ERC-721's Transfer: three topics for three inputs - all indexed,
    // whatever the database's ERC-20 entry says
    CHECK(L("{(log4 None " + topic("Transfer", kTransfer) + " tmp1 tmp2 tmp3)}") ==
          "  log Transfer(\n"
          "        address indexed from=_1,\n"
          "        address indexed to=_2,\n"
          "        uint256 indexed value=_3)\n");
    // no topic but the event's: none indexed
    CHECK(L("{(log1 (data (sized 32 tmp1) (sized 32 tmp2) (sized 32 tmp3)) " + topic("Transfer", kTransfer) + ")}") ==
          "  log Transfer(\n"
          "        address from=_1,\n"
          "        address to=_2,\n"
          "        uint256 value=_3)\n");
    // two topics for four inputs, the database indexing none: which two
    // isn't known - no name (python's, in the declaration's order beside
    // the data then the topics, paired token with an amount)
    const std::string t = L("{(log3 (data (sized 32 tmp1) (sized 32 tmp2)) " + topic("Deposit", kDeposit) +
                            " caller tmp3)}");
    CHECK(t == "  log Deposit(address, address, uint256, uint256): _1, _2, indexed caller, indexed _3\n");
    // as many as the database indexes: its layout
    CHECK(L("{(log2 (data (sized 32 tmp1)) " + topic("IndexUpdated", kIndex) + " tmp2)}") ==
          "  log IndexUpdated(\n"
          "        address indexed asset=_2,\n"
          "        uint256 index=_1)\n");
}

TEST_CASE("r5 events: a dynamic input is the ARR at its offset's place")
{
    Fixture f;
    REQUIRE(db().db);
    CHECK(L("{(log1 (data (sized 32 tmp1) (arr 3 (sized 3 0x616263))) " + topic("Note", kNote) + ")}") ==
          "  log Note(\n"
          "        uint256 id=_1,\n"
          "        string text=Array(len=3, data='abc'))\n");
    // an ARR where a static input is: no name
    CHECK(L("{(log1 (data (arr 3 (sized 3 0x616263)) (sized 32 tmp1)) " + topic("Note", kNote) + ")}") ==
          "  log Note(uint256, string): Array(len=3, data='abc'), _1\n");
}

TEST_CASE("r5 events: a lone input is all of the data, unless the data is known to be of another width")
{
    Fixture f;
    REQUIRE(db().db);
    // a length not known: the data is the input's (as before)
    CHECK(L("{(log2 (mem (range tmp5 (add 32 tmp6))) " + topic("IndexUpdated", kIndex) + " tmp2)}") ==
          "  log IndexUpdated(\n"
          "        address indexed asset=_2,\n"
          "        uint256 index=mem[_5 len _6 + 32])\n");
    // 64 bytes for an input of one word: not its value
    CHECK(L("{(log2 (mem (range 128 64)) " + topic("IndexUpdated", kIndex) + " tmp2)}").find('=') == std::string::npos);
}

TEST_CASE("r5 events: an unknown event's data in words, up to a tail of unknown length (c00661, c00921)")
{
    Fixture f;
    REQUIRE(db().db);
    // no entry for the topic: no names, the words its pieces make - zeroes
    // and 12 bytes of memory are one value - then the tail as it printed
    CHECK(L("{(log1 (data (sized 32 tmp1) (sized 20 0) (mem (range 212 12)) (sized 32 tmp2) (mem (range tmp5 tmp6))) "
            "0x1234)}") ==
          "  log 0x0000000000000000000000000000000000000000000000000000000000001234: _1, uint96(mem[212 len 12]), _2, "
          "mem[_5 len _6]\n");
    // zeroes across words (c00605): words of zeroes
    CHECK(L("{(log1 (data (sized 44 0) (mem (range 140 20))) 0x1234)}") ==
          "  log 0x0000000000000000000000000000000000000000000000000000000000001234: 0, address(mem[140 len 20])\n");
    // pieces at words already: as they were
    CHECK(L("{(log1 (data (sized 64 0) (sized 32 tmp1)) 0x1234)}") ==
          "  log 0x0000000000000000000000000000000000000000000000000000000000001234: Bytes(64, 0), _1\n");
}

TEST_CASE("r5 events: text is never made a number")
{
    Fixture f;
    REQUIRE(db().db);
    // 'USDC' and zeroes: the word the input is starts with text, which
    // the data's items print as text - no name rather than the number
    CHECK(L("{(log2 (data (sized 4 0x55534443) (sized 28 0)) " + topic("IndexUpdated", kIndex) + " tmp2)}") ==
          "  log IndexUpdated(address, uint256): 'USDC', Bytes(28, 0), indexed _2\n");
}

TEST_CASE("r5 events: packed data is no words (c00612's log0 of 48 bytes)")
{
    Fixture f;
    REQUIRE(db().db);
    // three values of 16 bytes: a log of no topic needn't be an ABI
    // encoding - its pieces, not a word made of the first two
    CHECK(L("{(log0 (data (sized 16 0) (mem (range 208 16)) (sized 16 tmp1)))}") ==
          "  log Bytes(16, 0), mem[208 len 16], Bytes(16, _1)\n");
    // nor are 48 bytes an event's words
    CHECK(L("{(log1 (data (sized 16 0) (mem (range 208 16)) (sized 16 tmp1)) 0x1234)}") ==
          "  log 0x0000000000000000000000000000000000000000000000000000000000001234: Bytes(16, 0), mem[208 len 16], "
          "Bytes(16, _1)\n");
}
