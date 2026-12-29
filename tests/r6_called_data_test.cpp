// Round 6, package 48: uniswa410's StateLibraryTest unknownfe09bfa3 raw_args
// (and the console.log calls of the uniswa410 tests): `console.log(key,
// vm.toString(x))` - toString's return data copied at q, the string decoded
// from it (its offset o = mem[q] and length n = mem[q + o], checked: `require
// o + n + 32 <= return_data.size`, n below 2^64), copied at the free pointer
// p, then into the call's buffer. The floors leave the first copy's source
// open (it may reach past the return data) and the padding written past the
// copy may change it: the call's data read the copy at p, `Array(len=_55,
// data=mem[p len _55])`.
//
//  - mems.cpp called_data: a call's data the reads leave memory is read again
//    from the path's writes replayed with its conditions (package 42's
//    returned_word, for a call's data): the return data's bytes at o + 32.
//    The names those bytes are made of - o and n, the ABI array's length
//    word - are kept as themselves (RunFlags::kept_tmps): the copies dead,
//    cleanup_vars would put n's value, a read of memory, in the length
//    word's place - a slice of memory the printer decodes no array from.
//  - the path's writes forgotten where a line changes what one of them reads
//    (a slot stored, the state a call may change - not only a name set
//    again): replayed, the write's value would be read where the call is
//    (c00731: `beacon` written before a create2, the replay read it after).
//
// Each pass is checked by running the trace before and after in the trace
// machine.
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
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
namespace S = pan::simplify;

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
        S::run_flags() = S::RunFlags{};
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

void put_word(std::vector<u8>& d, usize at, u64 v) {
    for (int k = 0; k < 8; ++k) d[at + 31 - k] = u8(v >> (8 * k));
}

// a world whose calls answer the ABI encoding of a `bytes` of 0, 16, 32, 64
// or 96 bytes (random), an offset past the data now and then; its calldata
// small words (the lengths of the naming case)
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 4; i < calldata.size(); ++i)
            calldata[i] = (i - 4) % 32 == 31 ? u8(mix(seed * 1315423911u + i) % 200) : 0;
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        static const u64 lens[] = {0, 16, 32, 64, 96};
        const u64 n = lens[seed % 5];
        std::vector<u8> data(64 + (n + 31) / 32 * 32, 0);
        put_word(data, 0, seed % 7 == 3 ? 0x10000 : 32);
        put_word(data, 32, n);
        for (u64 i = 0; i < n; ++i) data[64 + i] = u8(mix(seed * 31 + i));
        call_answer = exec::CallResult{true, data};
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

// t and u (a function's traces) run the same on n worlds: their ends, their
// effects (the calls made, with their data); ran: how many ran to the end
bool same_runs(Value t, Value u, int n = 60, int* ran = nullptr) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
        if (ran && (a.status == exec::Status::Stop || a.status == exec::Status::Return)) ++*ran;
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

bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

bool holds(Value v, Value part) {
    if (v == part) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (holds(a, part)) return true;
    return false;
}

void lines_of(Value v, Op op, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is_expr() && v.op() == op) out.push_back(v);
    for (Value a : v.args()) lines_of(a, op, out);
}

bool kept(Value name) {
    const std::vector<u32>& k = S::run_flags().kept_tmps;
    return std::binary_search(k.begin(), k.end(), name.name_id());
}

// q = 1120 (the return data copied there), p = ceil32(return_data.size) +
// 1152 (the bytes' copy), the length word at p - 32; the call's buffer B at
// p + ceil32(n) + 32: its selector, the offset 32, the length, the bytes,
// zeroes to the word
const std::string kRds = "(returndatasize 1)";
const std::string kCeilRds = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))";
const std::string kCeilN = "(mask_shl 251 5 0 (add 31 tmp22))";
const std::string kOff = "(mem (range 1120 32))";
const std::string kLen = "(mem (range (add 1120 (mem (range 1120 32))) 32))";
const std::string kB = "(add 1184 " + kCeilRds + " " + kCeilN + ")";
std::string at_b(int k, const std::string& more = "") {
    return "(add " + std::to_string(1184 + k) + " " + kCeilRds + " " + kCeilN + (more.empty() ? "" : " " + more) + ")";
}

// the first call, its return data copied at 1120, the string decoded (BOUND:
// its length checked below 2^64; ABI: the decoder's check that it is within
// the return data), copied at p; BETWEEN: lines before the call's buffer;
// then the buffer and SEND (the call that sends it, or a log of it)
std::string decoding(const std::string& between = "", bool bound = true, bool abi = true, const std::string& send = "") {
    const std::string data = "(mem (range " + at_b(4) + " (add 64 " + kCeilN + ")))";
    return "{(call 1 (gas 1) 0xbeef 0 (sized 4 0xa322c40e) (sized 32 caller)) "
           "(setmem (range 1120 " + kRds + ") (returndata_bytes 1 0 " + kRds + ")) "
           "(if (slt " + kRds + " 32) {(revert None)} {}) "
           "(setvar tmp21 " + kOff + ") "
           "(if (gt " + kOff + " 0xffffffffffffffff) {(revert None)} {}) "
           "(if (iszero (slt (add 1151 " + kOff + ") (add 1120 " + kRds + "))) {(revert None)} {}) "
           "(setvar tmp22 " + kLen + ") " +
           (bound ? "(if (gt " + kLen + " 0xffffffffffffffff) {(revert None)} {}) " : std::string()) +
           "(setmem (range (add 1120 " + kCeilRds + ") 32) (sized 32 tmp22)) " +
           (abi ? "(if (gt (add 1152 tmp21 tmp22) (add 1120 " + kRds + ")) {(revert None)} {}) " : std::string()) +
           "(setmem (range (add 1152 " + kCeilRds + ") tmp22) (mem (range (add 1152 tmp21) tmp22))) "
           "(setmem (range (add 1152 tmp22 " + kCeilRds + ") 32) (sized 32 0)) " + between +
           "(setmem (range " + kB + " 4) (sized 4 0x41304fac)) "
           "(setmem (range " + at_b(4) + " 32) (sized 32 32)) "
           "(setmem (range " + at_b(36) + " 32) (sized 32 tmp22)) "
           "(setmem (range " + at_b(68) + " tmp22) (mem (range (add 1152 " + kCeilRds + ") tmp22))) "
           "(setmem (range " + at_b(68, "tmp22") + " 32) (sized 32 0)) " +
           (send.empty() ? "(staticcall 2 (gas 2) 0x636f6e736f6c652e6c6f67 (mem (range " + kB + " 4)) " + data + ") "
                         : send + " " + data + " 7) ") +
           "(stop)}";
}

// the memory pass on the trace, checked by execution (and some runs to the
// end: the decoding's path walked)
Value mems(const std::string& text) {
    Value t = V(text.c_str());
    Vars vars(t);
    Value u = S::cleanup_mems(t);
    int ran = 0;
    CHECK_MESSAGE(same_runs(t, u, 60, &ran), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK(ran > 0);
    return u;
}

// the static call to the console of a trace (its data: operand 4)
Value logged(Value t) {
    std::vector<Value> calls;
    lines_of(t, Op::STATICCALL, calls);
    for (Value c : calls)
        if (c[0] == Value::small(2)) return c;
    return Value();
}

}  // namespace

TEST_CASE("r6 called data: a call's data decoded from an earlier call's return data, read again with the path's conditions") {
    Fixture fx;
    Value u = mems(decoding());
    const Value c = logged(u);
    REQUIRE_MESSAGE(!c.nil(), dump_trace(u));
    // the call's data: the offset, the length's name, the return data's
    // bytes at o + 32 - no memory (the copies no read sees any more dropped)
    CHECK_MESSAGE(!has_op(c[4], Op::MEM), dump_trace(u));
    CHECK_MESSAGE(holds(c[4], V("(returndata_bytes 1 (add 32 tmp21) tmp22)")), dump_trace(u));
    CHECK_MESSAGE(holds(c[4], V("(sized 32 tmp22)")), dump_trace(u));
    // the names those bytes are made of kept as themselves
    CHECK(kept(V("tmp21")));
    CHECK(kept(V("tmp22")));
    // cleanup_vars then keeps the length word a word of the name (its value,
    // a read of memory, put there would be a slice the printer decodes no
    // array from): checked by execution too
    Value w;
    {
        Vars vars(u);
        w = S::cleanup_vars(u);
    }
    CHECK_MESSAGE(same_runs(u, w), dump_trace(u) << "\n->\n" << dump_trace(w));
    const Value c2 = logged(w);
    REQUIRE_MESSAGE(!c2.nil(), dump_trace(w));
    CHECK_MESSAGE(holds(c2[4], V("(sized 32 tmp22)")), dump_trace(w));
    CHECK_MESSAGE(!has_op(c2[4], Op::MEM), dump_trace(w));
}

TEST_CASE("r6 called data: not without the checks, nor past another call, nor a log's data") {
    Fixture fx;
    // without the decoder's check that the bytes are within the return data:
    // the copy's source may be past it - memory
    Value u = mems(decoding("", true, false));
    Value c = logged(u);
    REQUIRE(!c.nil());
    CHECK_MESSAGE(has_op(c[4], Op::MEM), dump_trace(u));
    // (the length not checked below 2^64 is read again all the same: a
    // length past 2^64 makes the copy before the call run out of memory - the
    // call is never reached with it, the memory model's sizes)
    // a write of a slot's value, then a call that may store it, before the
    // call that sends the write's bytes: the bytes are the slot's value from
    // before the first call, not what the slot holds at the second (c00731's
    // `mem[3113 len 96] = beacon, ...` past a create2) - memory
    {
        const std::string slot =
            "{(if (gt (calldataload 4) 0xffff) {(revert None)} {}) "
            "(setmem (range (add 256 (calldataload 4)) 64) (data (sized 32 (storage 256 0 5)) (sized 32 64))) "
            "(call 3 (gas 3) caller 0 None None) "
            "(staticcall 2 (gas 2) 0x636f6e736f6c652e6c6f67 (sized 4 0x41304fac) (mem (range (add 256 (calldataload 4)) "
            "64))) (stop)}";
        Value t = V(slot.c_str());
        Vars vars(t);
        u = S::cleanup_mems(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        c = logged(u);
        REQUIRE(!c.nil());
        CHECK_MESSAGE(!holds(c[4], V("(storage 256 0 5)")), dump_trace(u));
    }
    // another call between the decoding and the console's: the bytes are the
    // first call's return data (r12: known in the line that copies them, and
    // printed from a variable set before the second call -
    // r12_return_data_owner_test.cpp)
    u = mems(decoding("(call 3 (gas 3) caller 7 None None) (if (iszero (call_success 3)) {(revert None)} {}) "));
    c = logged(u);
    REQUIRE(!c.nil());
    CHECK_MESSAGE(!has_op(c[4], Op::MEM), dump_trace(u));
    CHECK_MESSAGE(holds(c[4], V("(returndata_bytes 1 (add 32 tmp21) tmp22)")), dump_trace(u));
    // a log of the same data: those bytes too (r12: the copy's)
    u = mems(decoding("", true, true, "(log1"));
    std::vector<Value> logs;
    lines_of(u, Op::LOG1, logs);
    REQUIRE(logs.size() == 1);
    CHECK_MESSAGE(!has_op(logs[0], Op::MEM), dump_trace(u));
    CHECK_MESSAGE(holds(logs[0], V("(returndata_bytes 1 (add 32 tmp21) tmp22)")), dump_trace(u));
}
