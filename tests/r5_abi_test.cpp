// Round 5, package 02: an event's data read by its ABI types - a word is an
// offset only where the type is dynamic (tranche 2's c00669, c00708, c00766:
// Compound's Failure(9, 64, 0) printed as `9, Array(len=0, data='')`).
#include <doctest/doctest.h>

#include <lzma.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <variant>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "output/output.hpp"
#include "sigdb.hpp"
#include "sigdb_impl.hpp"

using namespace pan;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture()
    {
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

// a signature database built from a dump of python's format (xz'd, in a
// directory of its own)
struct Db {
    std::filesystem::path dir;
    std::unique_ptr<sigdb::Database> db;

    // the dump's line of an event: its topic's first 4 bytes, its abi
    static std::string event(std::string_view signature, std::string_view abi)
    {
        const auto h = sigdb::keccak256(signature);
        static constexpr char digits[] = "0123456789abcdef";
        std::string sel = "0x";
        for (usize i = 0; i < 4; ++i) {
            sel += digits[h[i] >> 4];
            sel += digits[h[i] & 15];
        }
        return "{\"selector\": \"" + sel + "\", \"abi\": " + std::string(abi) + "}\n";
    }

    explicit Db(std::string_view dump)
    {
        static std::atomic<int> n{0};
        static const unsigned tag = std::random_device{}();
        dir = std::filesystem::temp_directory_path() / ("r5_abi_test." + std::to_string(tag) + "." + std::to_string(n++));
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
    ~Db()
    {
        db.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

// the hex of a signature's keccak (an event's topic0)
std::string topic(std::string_view signature)
{
    const auto h = sigdb::keccak256(signature);
    static constexpr char digits[] = "0123456789abcdef";
    std::string t = "0x";
    for (const u8 b : h) {
        t += digits[b >> 4];
        t += digits[b & 15];
    }
    return t;
}

// the data of the logs a trace makes (one run, nothing else read)
std::vector<std::vector<u8>> logged(Value trace)
{
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Fallback;
    exec::Program p;
    exec::Machine m(p);
    exec::SimpleHost w;
    const exec::Outcome o = m.run(w, fn, trace);
    REQUIRE(o.status == exec::Status::Stop);
    std::vector<std::vector<u8>> out;
    for (const auto& e : w.effects)
        if (const auto* l = std::get_if<exec::SimpleHost::Log>(&e))
            out.push_back(l->data);
    return out;
}

const std::string kFailure = "Failure(uint256,uint256,uint256)";

}  // namespace

TEST_CASE("r5 02: an ABI data as the words of static inputs - its arrays' encoding put back")
{
    Fixture f;
    // Failure(9, 64, 0): 64 is the place after a head of two words, 0 there
    // an empty array's length - simplify's reading; three words by the types
    CHECK(output::abi_static_words(V("(data (sized 32 9) (arr 0))"), 3) ==
          V("(data (sized 32 9) (sized 32 64) (sized 32 0))"));
    // an array of content: its length, its bytes and their padding, words
    const auto w = output::abi_static_words(V("(data (sized 32 1) (arr 3 (sized 3 0x616263)))"), 4);
    REQUIRE(w);
    REQUIRE(w->size() == 4);
    CHECK((*w)[1] == V("(sized 32 64)"));
    CHECK((*w)[2] == V("(sized 32 3)"));
    CHECK((*w)[3] == V("(sized 32 0x6162630000000000000000000000000000000000000000000000000000000000)"));
    // two arrays: the second's offset past the first's tail
    const auto two = output::abi_static_words(V("(data (arr 1 (sized 32 7)) (arr 0))"), 5);
    REQUIRE(two);
    CHECK(*two == V("(data (sized 32 64) (sized 32 128) (sized 32 1) (sized 32 7) (sized 32 0))"));
    // the same bytes as the machine makes of the reading (a log of each)
    for (const char* d : {"(data (sized 32 9) (arr 0))", "(data (sized 32 1) (arr 3 (sized 3 0x616263)))",
                          "(data (arr 1 (sized 32 7)) (arr 0))"}) {
        const Value data = V(d);
        const usize n = (logged(mk_trace({mk(Op::LOG1, data, Value::small(1))}))[0].size()) / 32;
        const auto words = output::abi_static_words(data, n);
        REQUIRE(words);
        CHECK(logged(mk_trace({mk(Op::LOG1, *words, Value::small(1))})) ==
              logged(mk_trace({mk(Op::LOG1, data, Value::small(1))})));
    }
    // (r12) the slots of an array from an element on, `stor5[tmp1 len 2]`: its elements, each by its place
    CHECK(output::abi_static_words(V("(data (sized 32 9) (arr 2 (storage_range (si (sv stor0) tmp1) 2)))"), 5) ==
          V("(data (sized 32 9) (sized 32 64) (sized 32 2) (sized 32 (st 256 (si (sv stor0) tmp1) 256))"
            " (sized 32 (st 256 (si (sv stor0) (add 1 tmp1)) 256)))"));
    CHECK(output::abi_static_words(V("(data (arr 1 (storage_range (sw (sv stor0) 3) 1)))"), 3) ==
          V("(data (sized 32 32) (sized 32 1) (sized 32 (st 256 (sw (sv stor0) 3) 256)))"));
    // nothing to put back: no array; another count of words; a width not known
    CHECK_FALSE(output::abi_static_words(V("(data (sized 32 9) (sized 32 64) (sized 32 0))"), 3));
    CHECK_FALSE(output::abi_static_words(V("(data (sized 32 9) (arr 0))"), 2));
    CHECK_FALSE(output::abi_static_words(V("(data (sized 32 9) (arr tmp1 (calldata_bytes 36 tmp1)))"), 3));
}

TEST_CASE("r5 02: an event's data read by its types (c00669's Failure(9, 64, 0))")
{
    Fixture f;
    Db db(Db::event(kFailure, R"({"name": "Failure", "type": "event", "inputs": [)"
                              R"({"name": "error", "type": "uint256", "indexed": false}, )"
                              R"({"name": "info", "type": "uint256", "indexed": false}, )"
                              R"({"name": "detail", "type": "uint256", "indexed": false}]})") +
          Db::event("Message(uint256,bytes)", R"({"name": "Message", "type": "event", "inputs": [)"
                                              R"({"name": "code", "type": "uint256", "indexed": false}, )"
                                              R"({"name": "data", "type": "bytes", "indexed": false}]})") +
          Db::event("Moved(address,uint256)", R"({"name": "Moved", "type": "event", "inputs": [)"
                                              R"({"name": "from", "type": "address", "indexed": true}, )"
                                              R"({"name": "value", "type": "uint256", "indexed": false}]})"));
    REQUIRE(db.db);
    const Value t = V("{(log1 (data (sized 32 9) (arr 0)) " + topic(kFailure) + ")}");
    const Value r = output::typed_log_data(t, db.db.get());
    CHECK(r == V("{(log1 (data (sized 32 9) (sized 32 64) (sized 32 0)) " + topic(kFailure) + ")}"));
    CHECK(logged(r) == logged(t));
    output::TraceContext c;
    c.db = db.db.get();
    const std::string text = output::print_trace(r, c);
    CHECK(text.find("uint256 info=64") != std::string::npos);
    CHECK(text.find("Array(") == std::string::npos);
    // the same in an if's branch, a loop's body
    const Value nested = V("{(if (eq tmp1 0) {(log1 (data (sized 32 tmp2) (arr 0)) " + topic(kFailure) + ")} {})}");
    CHECK(output::typed_log_data(nested, db.db.get()) ==
          V("{(if (eq tmp1 0) {(log1 (data (sized 32 tmp2) (sized 32 64) (sized 32 0)) " + topic(kFailure) + ")} {})}"));
    // a dynamic input where the reading has its array: as it is
    const Value m = V("{(log1 (data (sized 32 5) (arr 0)) " + topic("Message(uint256,bytes)") + ")}");
    CHECK(output::typed_log_data(m, db.db.get()) == m);
    // an event the database doesn't know, no database: as it is
    const Value u = V("{(log1 (data (sized 32 9) (arr 0)) 0x1234)}");
    CHECK(output::typed_log_data(u, db.db.get()) == u);
    CHECK(output::typed_log_data(t, nullptr) == t);
    // its indexed inputs not as many as the topics after the first (another
    // layout of the same signature): its types aren't the data's - as it is
    const Value moved = V("{(log1 (data (sized 32 caller) (arr 0)) " + topic("Moved(address,uint256)") + ")}");
    CHECK(output::typed_log_data(moved, db.db.get()) == moved);
    const Value moved2 = V("{(log2 (data (sized 32 64) (sized 32 0)) " + topic("Moved(address,uint256)") + " caller)}");
    CHECK(output::typed_log_data(moved2, db.db.get()) == moved2);
}
