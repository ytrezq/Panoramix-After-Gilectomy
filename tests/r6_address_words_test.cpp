// Round 6 (package 46, package 44's item 2): the raw_args count regression of
// c00794's unknown7b6ca3d9 (27 -> 32 on the strict list).
//
// The function copies a struct's fields from another struct through a
// pointer word, `mem[_155 + 864] = address(mem[mem[_62 + 64] + 96])`, then
// hashes the field into a key - `_1726 = sha3(_394, address(_1618),
// address(mem[_155 + 864]))` -, writes it into a call's buffer
// (`mem[_242 + 2432] = address(mem[_155 + 864])`) and passes it to calls
// (`args _param2, address(_1618), address(mem[_155 + 864]), ...`). The old
// texts named it - `address(_1619)`, a variable of the VM's join of a branch
// round 5's join facts decided dead (r5-19, 6249507cc; bisected by package
// 44: 1d40c6f7e gives 27, 4155d5e4c 32) -; with the branch gone the rounds put
// the code's read of the word wherever the floors showed it unchanged, and it
// printed raw. Package 43's naming of the words of buffers (name_values' last
// pass) named a word read inside a place or hashed - not a word's low bytes
// (an address cast: zeroes, then the 20 low bytes of the word) -, and no name
// stood in the bytes the printer decodes. Now a word whose low bytes a hash
// reads, or that a write's value holds cast whole (`Bytes(12, 0), mem[_155 +
// 876 len 20]`), is named too (put back where read once), and where its name
// holds the low bytes of the word are the name's in a call's, a log's, a
// return's, a revert's data and in a write's value: `address(_N)`.
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/order.hpp"
#include "exec/machine.hpp"
#include "simplify/simplify.hpp"

using namespace pan;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture() {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

u64 mix(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

// t and u run the same on n worlds: their ends, their effects
bool same_runs(Value t, Value u, int n = 32) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

// the trace's variables installed in the algebra, as simplify_trace does
struct Vars {
    explicit Vars(Value trace) {
        std::vector<std::pair<Value, Value>> pairs;
        std::vector<Value> todo{trace};
        while (!todo.empty()) {
            Value v = todo.back();
            todo.pop_back();
            if (!(v.is_list() || v.is_expr())) continue;
            if (v.is(Op::SETVAR, 2)) {
                std::pair<Value, Value> p{v[0], v[1]};
                if (std::find(pairs.begin(), pairs.end(), p) == pairs.end()) pairs.push_back(p);
                continue;
            }
            if (v.is_expr() && !has(v.op(), LINE)) continue;
            for (Value x : v.children()) todo.push_back(x);
        }
        std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) {
            int c = compare(a.first, b.first);
            return c != 0 ? c < 0 : compare(a.second, b.second) < 0;
        });
        alg::set_variables(pairs, {});
    }
    ~Vars() { alg::clear_variables(); }
    Vars(const Vars&) = delete;
    Vars& operator=(const Vars&) = delete;
};

// name_values on the trace, checked by execution
Value named(const std::string& text) {
    Value t = V(text.c_str());
    Vars vars(t);
    Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// v reads the node n
bool reads(Value v, Value n) {
    if (v == n) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (reads(a, n)) return true;
    return false;
}
// v reads memory
bool has_mem(Value v) {
    if (v.is(Op::MEM, 1)) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (has_mem(a)) return true;
    return false;
}
// the name the trace sets to v (NIL: none)
Value name_of(Value t, Value v) {
    for (Value l : t.args())
        if (l.is(Op::SETVAR, 2) && l[1] == v) return l[0];
    return Value();
}

// a place that isn't a constant: 512 past a byte of the calldata; the word
// there written with an address, its low 20 bytes (the address cast whole:
// zeroes, then those bytes)
const std::string P = "(add 512 (mask_shl 8 0 0 (calldataload 4)))";
const std::string W = "(mem (range " + P + " 32))";
const std::string SETW = "(setmem (range " + P + " 32) (sized 32 (mask_shl 160 0 0 (calldataload 36))))";
const std::string A = "(sized 12 0) (mem (range (add 524 (mask_shl 8 0 0 (calldataload 4))) 20))";
// a call whose data is the address cast whole
const std::string CALL = "(call 1 (gas 1) 0xbeef 0 (sized 4 0x12345678) (data " + A + "))";

// the calls of t
std::vector<Value> calls(Value t) {
    std::vector<Value> out;
    for (Value l : t.args())
        if (l.is(Op::CALL)) out.push_back(l);
    return out;
}

}  // namespace

TEST_CASE("r6 address words: a word whose low bytes a hash reads is named, the call's data the name's (c00794)") {
    Fixture fx;
    // hashed into a mapping's key, then passed to a call
    Value u = named("{" + SETW + " (store 256 0 (sha3 " + A + " (sized 32 8)) 1) " + CALL + " (stop)}");
    const Value k = name_of(u, V(W.c_str()));
    REQUIRE_MESSAGE(!k.nil(), dump_trace(u));
    bool stored = false;
    for (Value l : u.args())
        if (l.is(Op::STORE, 4)) {
            stored = true;
            CHECK_MESSAGE(reads(l[2], k), dump_trace(u));
            CHECK_MESSAGE(!has_mem(l[2]), dump_trace(u));
        }
    CHECK(stored);
    const std::vector<Value> cs = calls(u);
    REQUIRE(cs.size() == 1);
    CHECK_MESSAGE(reads(cs[0], V("(sized 32 (mask_shl 160 0 0 " + dump(k) + "))")), dump_trace(u));
    CHECK_MESSAGE(!has_mem(cs[0]), dump_trace(u));
}

TEST_CASE("r6 address words: a word written whole into a call's buffer, then passed: named") {
    Fixture fx;
    Value u = named("{" + SETW + " (setmem (range 2048 32) (data " + A + ")) " + CALL + " (stop)}");
    const Value k = name_of(u, V(W.c_str()));
    REQUIRE_MESSAGE(!k.nil(), dump_trace(u));
    const Value cast = V("(sized 32 (mask_shl 160 0 0 " + dump(k) + "))");
    bool written = false;
    for (Value l : u.args())
        if (l.is(Op::SETMEM, 2) && l[0] == V("(range 2048 32)")) {
            written = true;
            CHECK_MESSAGE(l[1] == cast, dump_trace(u));
        }
    CHECK(written);
    const std::vector<Value> cs = calls(u);
    REQUIRE(cs.size() == 1);
    CHECK_MESSAGE(reads(cs[0], cast), dump_trace(u));
    CHECK_MESSAGE(!has_mem(cs[0]), dump_trace(u));
}

TEST_CASE("r6 address words: not read once, not past a write of the word") {
    Fixture fx;
    // written once, read by no other line: the name put back - the write's
    // value the address cast of the word (as the text printed it)
    Value u = named("{" + SETW + " (setmem (range 2048 32) (data " + A + ")) (stop)}");
    CHECK_MESSAGE(name_of(u, V(W.c_str())).nil(), dump_trace(u));
    // the word written again between the hash and the call: the call's data
    // reads the memory as it is there
    u = named("{" + SETW + " (store 256 0 (sha3 " + A + " (sized 32 8)) 1) (store 256 0 (sha3 " + A +
              " (sized 32 9)) 1) (setmem (range " + P + " 32) (sized 32 5)) " + CALL + " (stop)}");
    const std::vector<Value> cs = calls(u);
    REQUIRE(cs.size() == 1);
    CHECK_MESSAGE(has_mem(cs[0]), dump_trace(u));
}

TEST_CASE("r12 address words: an event's topic, the low bytes of a word a name holds (c00170)") {
    Fixture fx;
    const std::string topic = "(mem (range (add 524 (mask_shl 8 0 0 (calldataload 4))) 20))";
    const std::string log = " (log2 (sized 32 1) 0xddf2 " + topic + ")";
    const auto last_topic = [](Value u) {
        for (Value l : u.args())
            if (l.is(Op::LOG2, 3)) return l[2];
        return Value();
    };
    {
        Value u = named("{" + SETW + " (store 256 0 (sha3 " + A + " (sized 32 8)) 1)" + log + " (stop)}");
        const Value k = name_of(u, V(W.c_str()));
        REQUIRE_MESSAGE(!k.nil(), dump_trace(u));
        CHECK_MESSAGE(last_topic(u) == V("(mask_shl 160 0 0 " + dump(k) + ")"), dump_trace(u));
    }
    {
        // (the word written again before the event: memory's as it is there)
        Value u = named("{" + SETW + " (store 256 0 (sha3 " + A + " (sized 32 8)) 1) (store 256 0 (sha3 " + A +
                        " (sized 32 9)) 1) (setmem (range " + P + " 32) (sized 32 5))" + log + " (stop)}");
        CHECK_MESSAGE(last_topic(u) == V(topic), dump_trace(u));
    }
}
