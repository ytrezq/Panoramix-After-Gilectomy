// Round 5, package 18: the names of the signature database, shown only
// where they agree with what the code does (corpus/review/t02: naming).
//  - A selector's name is a call's (or a custom error's) only when the data
//    after the selector holds the head of the ABI encoding of the name's
//    params: the database keeps one name per selector of 1.5 million, and 4
//    bytes collide - c00946 reverted with the bare selector of an error the
//    database doesn't know, and the text named it after a function of two
//    params. Longer data refutes nothing (0x Settler's calls of Ekubo's
//    withdraw(), startPayments(), pay(address), forward(address), lock()
//    pass packed data past their params; 1inch appends a suffix to
//    transferFrom; Balancer calls manageUserBalance with an array's offset
//    and no tail, on purpose): c00641's collision - 4 words to
//    updatenftgardenPercentage(uint256), estimatePaybackPerfectInOneToken
//    called - can't be told from those by the data.
//  - 0x00000000 is named by none: the zeroes of scratch memory a call's data
//    starts at (c00796, c00923: `call 0xfff5.ROOT4146650865()`), the vanity
//    selector of Ekubo's swap (c00655, c00674, c00734) - the database's
//    ROOT4146650865() is neither.
//  - A call to one of the EVM's precompiles (0x01-0x11, 0x100) has no
//    selector: what it's given is its input whole (no 4 bytes split off,
//    no function named: c00913's `static call 0xf.ROOT4146650865()`, the
//    P256VERIFY calls of OpenZeppelin's ERC7913P256Verifier).
//  - A getter returning the truth of a value wider than a byte that the
//    code writes with computed values names it not: bool() of a set's
//    positions (isReceiver, isFinalized: c00823, c00647, c00753), of a
//    supply (exists: c00755, c00989 - totalSupply names it then), of an
//    owner, of a time (isOperation). A flag set to constants keeps it.
#include <doctest/doctest.h>

#include <lzma.h>

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "output/print.hpp"
#include "sigdb.hpp"
#include "sigdb_impl.hpp"
#include "simplify/simplify.hpp"
#include "storage/storage.hpp"

using namespace pan;
using namespace pan::output;
namespace od = pan::output::detail;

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

u32 selector_of(std::string_view signature)
{
    const auto h = sigdb::keccak256(signature);
    return u32(h[0]) << 24 | u32(h[1]) << 16 | u32(h[2]) << 8 | u32(h[3]);
}

// a line of the dump: an entry at the selector of the signature (an
// event's at its topic's first 4 bytes), its inputs as JSON
std::string line(std::string_view signature, std::string_view name, std::string_view inputs,
                 std::string_view type = "function")
{
    return std::format("{{\"selector\": \"0x{:08x}\", \"abi\": {{\"name\": \"{}\", \"type\": \"{}\", \"inputs\": [{}]}}}}\n",
                       selector_of(signature), name, type, inputs);
}

// a signature database built from a dump's lines (xz'd in a directory of its own)
struct MiniDb {
    std::filesystem::path dir;
    std::unique_ptr<sigdb::Database> db;

    explicit MiniDb(std::string_view dump)
    {
        static std::atomic<int> n{0};
        static const unsigned tag = std::random_device{}();
        dir = std::filesystem::temp_directory_path() / ("r5_names_test." + std::to_string(tag) + "." + std::to_string(n++));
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

// the dump of the cases: the collisions the review found, a name that
// agrees, a dynamic param, an event's key
const MiniDb& names_db()
{
    static const MiniDb m(
        line("updatenftgardenPercentage(uint256)", "updatenftgardenPercentage", R"({"name": "_param1", "type": "uint256"})") +
        line("ROOT4146650865()", "ROOT4146650865", "") +
        line("astroOwnerToIDIndex(address,uint256)", "astroOwnerToIDIndex",
             R"({"name": "", "type": "address"}, {"name": "", "type": "uint256"})") +
        line("transfer(address,uint256)", "transfer",
             R"({"name": "to", "type": "address"}, {"name": "amount", "type": "uint256"})") +
        line("store(bytes)", "store", R"({"name": "data", "type": "bytes"})") +
        line("withdraw()", "withdraw", "") +
        line("pair(uint256[2])", "pair", R"({"name": "xy", "type": "uint256[2]"})") +
        line("Unauthorized(address)", "Unauthorized", R"({"name": "from", "type": "address", "indexed": true})", "event"));
    return m;
}

std::string P(std::string_view trace)
{
    const TraceContext c{nullptr, names_db().db.get(), false, nullptr, nullptr};
    return print_trace(V(trace), c);
}

}  // namespace

TEST_CASE("r5 names: the selectors of the cases hash as the review read them")
{
    // (keccak: both of c00641's signatures, and the vanity name of 0)
    CHECK(selector_of("updatenftgardenPercentage(uint256)") == 0x9c1b0423);
    CHECK(selector_of("estimatePaybackPerfectInOneToken(address,uint256,uint256,uint256)") == 0x9c1b0423);
    CHECK(selector_of("ROOT4146650865()") == 0);
    CHECK(selector_of("astroOwnerToIDIndex(address,uint256)") == 0xf4a986cb);
    REQUIRE(names_db().db);
    for (const u32 s : {0x9c1b0423u, 0u, 0xf4a986cbu}) {
        const auto e = names_db().db->function(s);
        REQUIRE(e);
        CHECK(e->known());
    }
}

TEST_CASE("r5 names: a call's name only when the data holds its params' head")
{
    Fixture f;
    // no data to a selector whose name takes a word: the selector
    CHECK(P("{(call 1 (gas 1) 0x1234 0 (sized 4 0x9c1b0423) None)}") ==
          "  call 0x1234.unknown9c1b0423(?) with:\n       gas gas_remaining\n");
    CHECK(P("{(call 1 (gas 1) 0x1234 0 (sized 4 0xa9059cbb) (sized 32 caller))}") ==
          "  call 0x1234.unknowna9059cbb(?) with:\n       gas gas_remaining\n      args caller\n");
    // the head: the name, its params' names as before
    CHECK(P("{(call 1 (gas 1) 0x1234 0 (sized 4 0xa9059cbb) (data (sized 32 caller) (sized 32 tmp2)))}") ==
          "  call 0x1234.transfer(address to, uint256 amount) with:\n       gas gas_remaining\n      args caller, _2\n");
    CHECK(P("{(call 1 (gas 1) 0x1234 0 (sized 4 0x9c1b0423) (sized 32 tmp1))}") ==
          "  call 0x1234.updatenftgardenPercentage(uint256) with:\n       gas gas_remaining\n      args _1\n");
    // more than the head: no refutation (a callee may read past its params:
    // c00641's four words keep the name the database gives their selector)
    CHECK(P("{(call 1 (gas 1) 0x1234 0 (sized 4 0x9c1b0423) (data (sized 32 tmp1) (sized 32 tmp2) (sized 32 tmp3) "
            "(sized 32 tmp4)))}")
              .starts_with("  call 0x1234.updatenftgardenPercentage(uint256) with:"));
    // (Ekubo's withdraw(): its token, recipient and amount packed past no params)
    CHECK(P("{(call 1 (gas 1) caller 0 (sized 4 0x3ccfd60b) (data (sized 20 tmp1) (sized 20 address) (sized 16 tmp3)))}") ==
          "  call caller.withdraw() with:\n       gas gas_remaining\n      args Bytes(20, _1), Bytes(20, this.address), "
          "Bytes(16, _3)\n");
    // a static array's words are its head's
    const std::string pair = std::format("{:#x}", selector_of("pair(uint256[2])"));
    CHECK(P("{(staticcall 1 (gas 1) 0x1234 (sized 4 " + pair + ") (data (sized 32 1) (sized 32 2)))}")
              .starts_with("  static call 0x1234.pair(uint256[2] xy) with:"));
    CHECK(P("{(staticcall 1 (gas 1) 0x1234 (sized 4 " + pair + ") (sized 32 1))}").starts_with("  static call 0x1234.unknown"));
    // a dynamic param's offset is its head (its tail may be left out: Balancer's manageUserBalance(0))
    const std::string store = std::format("{:#x}", selector_of("store(bytes)"));
    CHECK(P("{(staticcall 1 10000 0x1234 (sized 4 " + store + ") (sized 32 0))}")
              .starts_with("  static call 0x1234.store(bytes data) with:"));
    CHECK(P("{(staticcall 1 10000 0x1234 (sized 4 " + store + ") None)}").starts_with("  static call 0x1234.unknown"));
    // a width not known (a computed length): nothing refuted
    CHECK(P("{(staticcall 1 (gas 1) 0x1234 (sized 4 0xa9059cbb) (mem (range 128 tmp1)))}")
              .starts_with("  static call 0x1234.transfer(address to, uint256 amount) with:"));
}

TEST_CASE("r5 names: 0x00000000 is named by none (c00796, c00923, c00655)")
{
    Fixture f;
    // scratch memory's zeroes as a selector (c00796: the EraVM system call's data from offset 0)
    CHECK(P("{(call 1 65540 0xfff5 0 (sized 4 0) (data (sized 60 0) (sized 32 516) (mem (range 548 tmp1))))}") ==
          "  call 0xfff5.unknown00000000(?) with:\n       gas 65540\n      args Bytes(60, 0), 516, mem[548 len _1]\n");
    CHECK(P("{(staticcall 1 (gas 1) caller (sized 4 0) (mem (range 128 96)))}").starts_with(
        "  static call caller.unknown00000000(?) with:"));
    CHECK(P("{(staticcall 1 (gas 1) caller (sized 4 0) None)}").starts_with("  static call caller.unknown00000000(?) with:"));
    // (a custom error of 0 too)
    CHECK(P("{(revert (sized 4 0))}") == "  revert with 0x00000000\n");
}

TEST_CASE("r5 names: the width of the data after a selector, as its elements say")
{
    Fixture f;
    using od::data_width;
    auto w = [](std::string_view data) {
        const Value d = V(data);
        return d.is(Op::DATA) ? data_width(d.args()) : data_width(std::span<const Value>(&d, 1));
    };
    CHECK(w("(data (sized 32 1) (sized 4 2) (mem (range tmp1 12)))").known == 48);
    CHECK(w("(data (sized 32 1) (sized 4 2) (mem (range tmp1 12)))").exact);
    // a nested DATA, a copy of storage slots
    CHECK(w("(data (data (sized 32 1) (sized 32 2)) (storage_range 5 3))").known == 160);
    // a computed length: the known part, inexact
    const od::DataWidth m = w("(data (sized 32 1) (mem (range 64 tmp1)))");
    CHECK(m.known == 32);
    CHECK(!m.exact);
    CHECK(!w("(storage_range 5 tmp1)").exact);
    CHECK(w("(calldata_bytes 4 68)").known == 68);
}

TEST_CASE("r5 names: the data holds the ABI head of the params - 32 bytes a word, a dynamic param's offset one")
{
    Fixture f;
    const sigdb::Database& db = *names_db().db;
    using od::abi_data_agrees;
    using od::DataWidth;
    const auto one = db.function(0x9c1b0423);    // (uint256)
    const auto none = db.function(0);            // ()
    const auto two = db.function(0xf4a986cb);    // (address, uint256)
    const auto dyn = db.function(selector_of("store(bytes)"));
    const auto arr = db.function(selector_of("pair(uint256[2])"));
    REQUIRE(one);
    REQUIRE(none);
    REQUIRE(two);
    REQUIRE(dyn);
    REQUIRE(arr);
    CHECK(abi_data_agrees(*one, DataWidth{32, true}));
    CHECK(abi_data_agrees(*one, DataWidth{128, true}));
    CHECK(!abi_data_agrees(*one, DataWidth{0, true}));
    CHECK(!abi_data_agrees(*one, DataWidth{31, true}));
    CHECK(abi_data_agrees(*none, DataWidth{0, true}));
    CHECK(abi_data_agrees(*none, DataWidth{56, true}));
    CHECK(abi_data_agrees(*two, DataWidth{64, true}));
    CHECK(!abi_data_agrees(*two, DataWidth{63, true}));
    CHECK(!abi_data_agrees(*two, DataWidth{0, true}));
    CHECK(abi_data_agrees(*dyn, DataWidth{32, true}));
    CHECK(!abi_data_agrees(*dyn, DataWidth{0, true}));
    CHECK(abi_data_agrees(*arr, DataWidth{64, true}));
    CHECK(!abi_data_agrees(*arr, DataWidth{32, true}));
    // a width known in part: nothing refuted
    CHECK(abi_data_agrees(*two, DataWidth{0, false}));
    CHECK(abi_data_agrees(*two, DataWidth{32, false}));
}

TEST_CASE("r5 names: a custom error's name only when its params can be the data (c00946)")
{
    Fixture f;
    const u32 err = selector_of("astroOwnerToIDIndex(address,uint256)");
    // the bare selector: no params, though the name has two
    CHECK(P(std::format("{{(revert (sized 4 {:#x}))}}", err)) == "  revert with 0xf4a986cb\n");
    // with two words: the name
    CHECK(P(std::format("{{(revert (data (sized 4 {:#x}) (sized 32 caller) (sized 32 tmp1)))}}", err)) ==
          "  revert with astroOwnerToIDIndex(address, uint256), caller, _1\n");
}

TEST_CASE("r5 names: an event's entry names the selector of its signature (c00796's Unauthorized)")
{
    Fixture f;
    // (its key, its topic's first 4 bytes, is the selector of an error or a
    // function of the same signature: the database keeps one line a key)
    const u32 unauthorized = selector_of("Unauthorized(address)");
    REQUIRE(names_db().db->function(unauthorized));
    CHECK(names_db().db->function(unauthorized)->kind() == sigdb::Kind::event);
    CHECK(P(std::format("{{(revert (data (sized 4 {:#x}) (sized 32 caller)))}}", unauthorized)) ==
          "  revert with Unauthorized(address from), caller\n");
}

TEST_CASE("r5 names: a precompile's input is no call of a function - no selector apart (c00913)")
{
    Fixture f;
    namespace S = pan::simplify;
    // the VM splits a call's first 4 bytes off; at a precompile (BLS12_PAIRING_CHECK at
    // 0x0f, P256VERIFY at 0x100, 0x0a, 0x11) they're joined again: its input
    for (const char* a : {"15", "256", "10", "17"}) {
        const Value t = S::simplify_trace(V(std::string("{(staticcall 1 (gas 1) ") + a +
                                            " (mem (range 0 4)) (mem (range 4 156))) (return (sized 32 (call_success 1)))}"));
        INFO(dump_trace(t));
        REQUIRE(t[0].is(Op::STATICCALL, 5));
        CHECK(t[0][3].is_none());
        CHECK(t[0][4] == V("(mem (range 0 160))"));
    }
    // (a word the split cut: whole again; zeroes one run)
    const Value w = S::simplify_trace(V("{(staticcall 1 (gas 1) 256 (sized 4 (mask_shl 32 224 -224 tmp1)) (data (sized 28 "
                                        "(mask_shl 224 0 0 tmp1)) (sized 32 5))) (return (sized 32 (call_success 1)))}"));
    INFO(dump_trace(w));
    REQUIRE(w[0].is(Op::STATICCALL, 5));
    CHECK(w[0][3].is_none());
    REQUIRE(w[0][4].is(Op::DATA, 2));
    CHECK(w[0][4][0] == V("(sized 32 tmp1)"));
    const Value z = S::simplify_trace(V("{(staticcall 1 (gas 1) 15 None (data (sized 4 0) (sized 12 0) (sized 32 tmp1))) "
                                        "(return (sized 32 (call_success 1)))}"));
    INFO(dump_trace(z));
    REQUIRE(z[0].is(Op::STATICCALL, 5));
    CHECK(z[0][3].is_none());
    REQUIRE(z[0][4].is(Op::DATA, 2));
    CHECK(z[0][4][0] == V("(sized 16 0)"));
    // past the precompiles (0x12, 0x101, an address): the 4 bytes apart
    for (const char* a : {"18", "257", "0x1234567890123456789012345678901234567890"}) {
        const Value t = S::simplify_trace(V(std::string("{(staticcall 1 (gas 1) ") + a +
                                            " None (data (sized 4 0xa9059cbb) (sized 32 tmp1))) (return (sized 32 (call_success 1)))}"));
        INFO(dump_trace(t));
        REQUIRE(t[0].is(Op::STATICCALL, 5));
        CHECK(t[0][3] == V("(sized 4 0xa9059cbb)"));
    }
    // printed: the input whole, whether the VM split it (an address known
    // later) or its first element is 4 bytes (the printer's split of python)
    CHECK(P("{(staticcall 1 (gas 1) 15 (sized 4 0) (data (sized 12 0) (sized 32 tmp1)))}") ==
          "  static call 0xf with:\n          gas gas_remaining\n         args Bytes(4, 0), Bytes(12, 0), _1\n");
    const std::string p256 = P("{(staticcall 1 (gas 1) 256 None (data (sized 4 0xbb5a52f4) (sized 28 tmp1) (sized 32 5)))}");
    CHECK(p256.starts_with("  static call 0x100 with:\n          gas gas_remaining\n         args "));
    CHECK(p256.find("unknown") == std::string::npos);
    CHECK(p256.find("funct") == std::string::npos);
    CHECK(P("{(staticcall 1 (gas 1) 18 None (data (sized 4 0xa9059cbb) (sized 32 caller) (sized 32 5)))}")
              .starts_with("  static call 0x12.transfer(address to, uint256 amount) with:"));
}

namespace {

FunctionInfo getter(std::string_view signature, std::string_view trace)
{
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = f.entry.selector.emplace(selector_of(signature));
    f.trace = V(trace);
    f.getter = f.read_only = true;
    return f;
}

FunctionInfo writer(u32 selector, std::string_view trace)
{
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = f.entry.selector.emplace(selector);
    f.trace = V(trace);
    return f;
}

}  // namespace

TEST_CASE("r5 names: a getter of the truth of a value wider than a byte names it not (c00823, c00755)")
{
    Fixture f;
    const MiniDb m(line("isReceiver(address)", "isReceiver", R"({"name": "receiver", "type": "address"})") +
                   line("isManager(address)", "isManager", R"({"name": "manager", "type": "address"})") +
                   line("exists(uint256)", "exists", R"({"name": "id", "type": "uint256"})") +
                   line("totalSupply(uint256)", "totalSupply", R"({"name": "id", "type": "uint256"})") +
                   line("paused()", "paused", ""));
    REQUIRE(m.db);
    const std::string key11 = "(sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 11))";
    const std::string key14 = "(sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 14))";
    const std::string key3 = "(sha3 (sized 32 (calldataload 4)) (sized 32 3))";
    std::vector<FunctionInfo> fns{
        // a set's positions (EnumerableSet's contains): bool() of a word
        getter("isReceiver(address)", "{(return (sized 32 (bool (storage 256 0 " + key11 + "))))}"),
        writer(0x12345678, "{(store 256 0 " + key11 + " (calldataload 36)) (stop)}"),
        // a truth value of its own: a byte
        getter("isManager(address)", "{(return (sized 32 (bool (storage 8 0 " + key14 + "))))}"),
        writer(0x12345679, "{(store 8 0 " + key14 + " (bool (calldataload 36))) (stop)}"),
        // exists(id) = totalSupply(id) > 0: the supply named by the getter that returns it
        getter("exists(uint256)", "{(return (sized 32 (bool (storage 256 0 " + key3 + "))))}"),
        getter("totalSupply(uint256)", "{(return (sized 32 (storage 256 0 " + key3 + ")))}"),
        writer(0x1234567a, "{(store 256 0 " + key3 + " (add (calldataload 36) (storage 256 0 " + key3 + "))) (stop)}"),
        // a word the code sets to constants only: a flag, its truth's getter names it (c00788)
        getter("paused()", "{(return (sized 32 (bool (storage 256 0 1))))}"),
        writer(0x1234567b, "{(store 256 0 1 1) (stop)}"),
        writer(0x1234567c, "{(store 256 0 1 0) (stop)}"),
    };
    REQUIRE(selector_of("exists(uint256)") < selector_of("totalSupply(uint256)"));  // (exists the first getter)
    std::vector<FunctionInfo> internals;
    ContractShared shared;
    shared.lang = Lang::Solidity;
    shared.db = m.db.get();
    const auto layout = storage::analyse(fns, internals, shared);
    REQUIRE(layout);
    std::optional<std::optional<u32>> at1, at3, at11, at14;
    for (const StorageVar& v : layout->vars) {
        if (v.slot == Word256::of(1)) at1 = v.getter;
        if (v.slot == Word256::of(3)) at3 = v.getter;
        if (v.slot == Word256::of(11)) at11 = v.getter;
        if (v.slot == Word256::of(14)) at14 = v.getter;
    }
    REQUIRE(at1);
    REQUIRE(at3);
    REQUIRE(at11);
    REQUIRE(at14);
    CHECK(!*at11);
    CHECK(*at14 == std::optional<u32>(selector_of("isManager(address)")));
    CHECK(*at3 == std::optional<u32>(selector_of("totalSupply(uint256)")));
    CHECK(*at1 == std::optional<u32>(selector_of("paused()")));
}
