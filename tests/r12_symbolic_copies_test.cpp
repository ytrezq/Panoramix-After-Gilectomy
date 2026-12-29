// Round 12, package 4 (T8, T13): the copies of min(N, return_data.size) bytes
// read under the tests that make them N bytes.
//
// - A join's words of equal values on every path are one variable (vm/
//   vm_rounds.cpp merge_at): the size a decoder rounds and the size it
//   checks, `if 32 > return_data.size: _1 = return_data.size; _2 =
//   return_data.size else: _1 = 32; _2 = 32`, one minimum then.
// - A minimum of a constant compared with a constant is what it says of the
//   other operand (algebra/construct.cpp cmp_minmax): the decoder's check is
//   `return_data.size >= 32`.
// - Past a test, the minimums it decides are the operand they are, in every
//   line (simplify/conds.cpp bounded_exprs).
// - An operand of a test's AND or OR is read with what the others say where
//   it decides anything (simplify/mems.cpp read_under): `mem[0] != 1 or 31 >=
//   return_data.size`.
// - A call to a precompile whose output has one size returns that many bytes
//   where it succeeds (evm/precompiles.hpp fixed_output, algebra/ranges.hpp
//   set_fixed_results).
//
// The passes are checked by running the trace before and after on worlds
// whose call answers 0 to 64 bytes.
#include "r8_support.hpp"

#include <map>

#include "algebra/compare.hpp"
#include "algebra/facts.hpp"
#include "evm/decoder.hpp"
#include "evm/precompiles.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "vm/vm.hpp"

using namespace pan;
using namespace r8;

namespace {

// a world whose call answers, by the seed, 0, 16, 31, 32 or 64 bytes - the
// word 1 or some other, right aligned in 32 - and fails every third time (a
// precompile's call: 32 bytes where it succeeds, none where it fails, as the
// EVM's SHA-256)
struct Answers final : exec::SimpleHost {
    explicit Answers(u64 seed) : seed_(seed) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
    exec::CallResult call(exec::CallKind kind, const Word256& target, const Word256& value,
                          std::span<const u8> input) override {
        (void)exec::SimpleHost::call(kind, target, value, input);  // (noted)
        const bool ok = seed_ % 3 != 2;
        static constexpr usize lens[] = {0, 16, 31, 32, 64};
        const bool fixed = target == Word256::of(2) || target == Word256::of(3);
        std::vector<u8> out(fixed ? (ok ? 32 : 0) : lens[(seed_ / 3) % 5]);
        for (usize i = 0; i < out.size(); ++i) out[i] = fixed || seed_ % 2 ? u8(mix(seed_ * 31 + i)) : i == 31 ? 1 : 0;
        return exec::CallResult{ok, out};
    }

private:
    u64 seed_;
};

bool same_answers(Value t, Value u, int n = 90) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        Answers w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

// the memory pass, and the whole simplifier, on a trace: what each made
Value mems_answers(const std::string& text) {
    const Value t = V(text);
    Vars vars(t);
    const Value u = simplify::cleanup_mems(t);
    CHECK_MESSAGE(same_answers(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
Value whole_answers(const std::string& text) {
    const Value t = V(text);
    const Value u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_answers(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

const std::string kCopy32 = " (setmem (range 0 (min 32 (returndatasize 1))) (returndata_bytes 1 0 (min 32 (returndatasize 1))))";

}  // namespace

TEST_CASE("r12 symbolic copies: a minimum or a maximum of a constant compared with a constant") {
    Fixture fx;
    const char* const words[] = {"0",
                                 "1",
                                 "31",
                                 "32",
                                 "33",
                                 "0x7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
                                 "0x8000000000000000000000000000000000000000000000000000000000000000",
                                 "0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"};
    const Op ops[] = {Op::LT, Op::GT, Op::LE, Op::GE, Op::SLT, Op::SGT, Op::SLE, Op::SGE, Op::EQ};
    const Value x = V("tmp7");
    u32 folded = 0;
    for (const char* cs : words)
        for (const char* ds : words)
            for (const bool is_min : {true, false}) {
                const Value c = V(cs), d = V(ds);
                const Value m = is_min ? alg::min({c, x}) : alg::max({c, x});
                for (const Op op : ops)
                    for (const bool left : {true, false}) {
                        const Value r = left ? alg::cmp(op, m, d) : alg::cmp(op, d, m);
                        folded += has_op(r, Op::MIN) || has_op(r, Op::MAX) ? 0 : 1;
                        for (const char* vs : words) {
                            // (with x that word: the comparison of the minimum it makes)
                            const Value v = V(vs), mv = is_min ? alg::min({c, v}) : alg::max({c, v});
                            const Value want = left ? alg::cmp(op, mv, d) : alg::cmp(op, d, mv);
                            const Value from[1] = {x}, to[1] = {v};
                            const Value got = simplify::simplify_exp(simplify::substitute(r, from, to));
                            CHECK_MESSAGE(got == want, dump(r) << " at " << vs);
                        }
                    }
                // (is it 0)
                for (const char* vs : words) {
                    const Value v = V(vs);
                    const Value from[1] = {x}, to[1] = {v};
                    const Value got = simplify::simplify_exp(simplify::substitute(alg::iszero(m), from, to));
                    CHECK(got == alg::iszero(is_min ? alg::min({c, v}) : alg::max({c, v})));
                }
            }
    // (all but the signed ones of a maximum, or of a minimum of a word of 2^255 or more)
    CHECK(folded > 1500);
    // the decoder's check, and what two operands more leave
    CHECK(alg::cmp(Op::SGE, V("(min 32 (returndatasize 1))"), V("32")) == V("(ge (returndatasize 1) 32)"));
    CHECK(alg::cmp(Op::LT, V("(min 32 tmp1 tmp2)"), V("16")) == V("(lt (min tmp1 tmp2) 16)"));
}

TEST_CASE("r12 symbolic copies: the top bit of a word alone, compared with 2^255, is the word's sign") {
    Fixture fx;
    const std::string top = "0x8000000000000000000000000000000000000000000000000000000000000000";
    const Value bit = V("(mask_shl 1 255 0 tmp7)"), sign = V("(slt tmp7 0)");
    CHECK(alg::cmp(Op::EQ, bit, V(top)) == sign);
    CHECK(alg::cmp(Op::EQ, V(top), bit) == sign);
    CHECK(alg::iszero(alg::cmp(Op::EQ, bit, V(top))) == V("(sge tmp7 0)"));
    // (another bit, another number: as they are)
    CHECK(has_op(alg::cmp(Op::EQ, V("(mask_shl 1 254 0 tmp7)"), V("0x4000000000000000000000000000000000000000000000000000000000000000")), Op::MASK_SHL));
    CHECK(alg::cmp(Op::EQ, bit, V("7")) != sign);
    for (const char* v : {"0", "1", "0x7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff", "0x8000000000000000000000000000000000000000000000000000000000000000",
                          "0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"}) {
        const Value from[1] = {V("tmp7")}, to[1] = {V(v)};
        CHECK(simplify::simplify_exp(simplify::substitute(sign, from, to)) == simplify::simplify_exp(simplify::substitute(mk(Op::EQ, bit, V(top)), from, to)));
    }
    // a word of the storage
    const Value u = whole_answers("{(if (eq (mask_shl 1 255 0 (storage 256 0 3)) " + top + ") {(revert None)} {(return (sized 32 1))})}");
    CHECK_MESSAGE(has_op(u, Op::STORAGE), dump_trace(u));
}

TEST_CASE("r12 symbolic copies: the words a join gives the same values are one variable") {
    Fixture fx;
    // x = cd[0]; y = z = x where x < 32, else 32 (two words of the stack);
    // sstore(0, z), sstore(1, y), then a jump (a block that only ends the
    // execution isn't shared)
    const std::vector<u8> code = {
        0x5f, 0x35,        //  0: x = calldataload(0)
        0x60, 0x20, 0x81,  //  2: push 32, dup x
        0x10,              //  5: x < 32
        0x60, 0x10, 0x57,  //  6: jumpi 16
        0x50,              //  9: pop x
        0x60, 0x20, 0x80,  // 10: push 32, dup
        0x60, 0x12, 0x56,  // 13: jump 18
        0x5b, 0x80,        // 16: jumpdest, dup x
        0x5b,              // 18: jumpdest: the join, two words
        0x5f, 0x55,        // 19: sstore(0, z)
        0x60, 0x01, 0x55,  // 21: sstore(1, y)
        0x60, 0x1b, 0x56,  // 24: jump 27
        0x5b, 0x00,        // 27: jumpdest, stop
    };
    ContractShared shared;
    const CodeMap map = analyse(code);
    shared.code = code;
    shared.map = &map;
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Fallback;
    f.entry_pc = 0;
    const vm::VmResult r = vm::run_function(shared, f, {});
    INFO(dump_trace(r.trace));
    REQUIRE(r.complete);
    // one variable, set once on each path, stored twice
    std::vector<Value> names;
    std::vector<Value> todo{r.trace};
    u32 sets = 0;
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (v.is(Op::SETVAR, 2)) {
            ++sets;
            if (std::find(names.begin(), names.end(), v[0]) == names.end()) names.push_back(v[0]);
        }
        if (v.is_list() || v.is_expr())
            for (Value a : v.args()) todo.push_back(a);
    }
    CHECK(sets == 2);
    CHECK(names.size() == 1);
}

TEST_CASE("r12 symbolic copies: the copy of a call's result read past the decoder's check of its size") {
    Fixture fx;
    // the result copied at the free pointer (what is there before: a word
    // written, not zeroes), the pointer moved by its rounded size, the
    // check - then its two words read, one of them through the pointer moved
    const std::string text =
        "{(setmem (range 64 32) (sized 32 (add 128 (mul 32 (iszero (calldataload 4))))))"
        " (setvar tmp1 (mem (range 64 32)))"
        " (setmem (range tmp1 32) (sized 32 0x9ca3fc51)) (setmem (range (add 32 tmp1) 32) (sized 32 7))"
        " (call 1 gas 0xdead 0 None None)"
        " (setmem (range tmp1 (min 64 (returndatasize 1))) (returndata_bytes 1 0 (min 64 (returndatasize 1))))"
        " (if (iszero (call_success 1)) {(revert None)} {})"
        " (if (lt (returndatasize 1) 64) {(setvar tmp3 (returndatasize 1))} {(setvar tmp3 64)})"
        " (setvar tmp2 (add tmp1 (mask_shl 251 5 0 (add 31 tmp3))))"
        " (setmem (range 64 32) (sized 32 tmp2))"
        " (if (slt tmp3 64) {(revert None)} {})"
        " (setmem (range tmp2 32) (sized 32 (mem (range (add 32 tmp1) 32))))"
        " (log1 (mem (range tmp2 32)) 5)"
        " (return (mem (range tmp1 32)))}";
    const Value u = whole_answers(text);
    const Value r = find_line(u, Op::RETURN), l = find_line(u, Op::LOG1);
    REQUIRE(!r.nil());
    REQUIRE(!l.nil());
    CHECK_MESSAGE(r[0] == V("(returndata_bytes 1 0 32)"), dump_trace(u));
    CHECK_MESSAGE(l[0] == V("(returndata_bytes 1 32 32)"), dump_trace(u));
    CHECK_MESSAGE(!has_op(u, Op::MIN), dump_trace(u));
    // the check a test of the size itself
    std::vector<Value> tests;
    std::vector<Value> todo{u};
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (v.is(Op::IF, 3)) tests.push_back(v[0]);
        if (v.is_list() || v.is(Op::IF, 3))
            for (Value a : v.args()) todo.push_back(a);
    }
    CHECK_MESSAGE((std::find(tests.begin(), tests.end(), V("(ge (returndatasize 1) 64)")) != tests.end() ||
                   std::find(tests.begin(), tests.end(), V("(lt (returndatasize 1) 64)")) != tests.end()),
                  dump_trace(u));
}

TEST_CASE("r12 symbolic copies: a size tested once is known past any number of other tests, and where paths meet") {
    Fixture fx;
    const std::string call = "{(call 1 gas 0xdead 0 None None) (if (iszero (call_success 1)) {(revert None)} {})";
    const std::string word = "(min 32 (returndatasize 1))";
    const auto returned = [](const std::string& text) {
        const Value t = V(text), u = simplify::cleanup_conds(t);
        CHECK_MESSAGE(same_answers(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return find_line(u, Op::RETURN);
    };
    // (a hundred tests of the calldata between the check and the read)
    std::string others;
    for (int k = 0; k < 100; ++k)
        others += " (if (eq (calldataload " + std::to_string(4 + k) + ") 7) {(revert None)} {})";
    const std::string check = " (if (lt (returndatasize 1) 32) {(revert None)} {})";
    CHECK(returned(call + check + others + " (return (sized 32 " + word + "))}")[0] == V("(sized 32 32)"));
    CHECK(has_op(returned(call + others + " (return (sized 32 " + word + "))}"), Op::MIN));
    // both paths each its test: what the two say
    const auto two = [&](const std::string& a, const std::string& b) {
        return returned(call + " (if (calldataload 4) {(if (lt (returndatasize 1) " + a + ") {(revert None)} {}) (store 256 0 1 1)}" +
                        " {(if (iszero " + b + ") {(revert None)} {}) (store 256 0 1 2)}) (return (sized 32 " + word + "))}");
    };
    CHECK(two("32", "(eq (returndatasize 1) 64)")[0] == V("(sized 32 32)"));
    CHECK(has_op(two("32", "(eq (returndatasize 1) 16)"), Op::MIN));
    CHECK(has_op(two("31", "(ge (returndatasize 1) 32)"), Op::MIN));
    // a loop that makes the call again: not what the test said of it before
    CHECK(has_op(returned(call + check + " (while (lt loop1 (and 1 (calldataload 4))) {(call 1 gas 0xdead 0 None None)"
                                         " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])" +
                          " (return (sized 32 " + word + "))}"),
                 Op::MIN));
}

TEST_CASE("r12 symbolic copies: a write past what a call returned, rounded up, misses the words the test says are there") {
    Fixture fx;
    // the result copied at a place of its own, the next buffer past it: its
    // first word written, then the second word returned read
    const auto text = [](const std::string& least) {
        return "{(setvar tmp1 (add 128 (mask_shl 8 0 5 (calldataload 4)))) (call 1 gas 0xdead 0 None None)"
               " (if (iszero (call_success 1)) {(revert None)} {})"
               " (setmem (range tmp1 (min 64 (returndatasize 1))) (returndata_bytes 1 0 (min 64 (returndatasize 1)))) (if (slt (returndatasize 1) " +
               least + ") {(revert None)} {})"
               " (setmem (range (add tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1)))) 32) (sized 32 (calldataload 36)))"
               " (return (mem (range (add 32 tmp1) 32)))}";
    };
    CHECK(find_line(mems_answers(text("64")), Op::RETURN)[0] == V("(returndata_bytes 1 32 32)"));
    // (32 bytes at least: the buffer may begin at the second word)
    CHECK(has_op(find_line(mems_answers(text("32")), Op::RETURN), Op::MEM));
}

TEST_CASE("r12 symbolic copies: an operand of a test read with what the others say") {
    Fixture fx;
    // what a token's transfer returned: nothing, or true in 32 bytes at least
    const std::string head = "{(setmem (range 0 32) (sized 32 0xa9059cbb)) (call 1 gas 0xdead 0 None None)" + kCopy32;
    const auto test_of = [](Value u) {
        std::vector<Value> todo{u};
        while (!todo.empty()) {
            const Value v = todo.back();
            todo.pop_back();
            if (v.is(Op::IF, 3)) return v[0];
            if (v.is_list())
                for (Value a : v.args()) todo.push_back(a);
        }
        return Value();
    };
    {
        // (mem[0] != 1 or 31 >= return_data.size) and return_data.size
        const Value u = mems_answers(head +
                                     " (if (and (or (iszero (eq (mem (range 0 32)) 1)) (le (returndatasize 1) 31))"
                                     " (bool (returndatasize 1))) {(revert (sized 4 0x90b8ec18))} {}) (stop)}");
        const Value c = test_of(u);
        REQUIRE(!c.nil());
        CHECK_MESSAGE(!has_op(c, Op::MEM), dump_trace(u));
        CHECK_MESSAGE(has_op(c, Op::RETURNDATA_BYTES), dump_trace(u));
    }
    {
        // its negation: mem[0] == 1 and return_data.size > 31
        const Value u = mems_answers(head +
                                     " (if (and (eq (mem (range 0 32)) 1) (gt (returndatasize 1) 31))"
                                     " {(return (sized 32 1))} {}) (stop)}");
        CHECK_MESSAGE(!has_op(test_of(u), Op::MEM), dump_trace(u));
    }
    {
        // (the other operand says too little: fewer bytes may be there)
        const Value u = mems_answers(head +
                                     " (if (or (iszero (eq (mem (range 0 32)) 1)) (le (returndatasize 1) 30))"
                                     " {(revert None)} {}) (stop)}");
        CHECK_MESSAGE(has_op(test_of(u), Op::MEM), dump_trace(u));
    }
    {
        // (asked where it is true, not where it isn't: `mem[0] == 1 or
        // return_data.size > 31` reads the word where the size is at most 31)
        const Value u = mems_answers(head +
                                     " (if (or (eq (mem (range 0 32)) 1) (gt (returndatasize 1) 31))"
                                     " {(return (sized 32 1))} {}) (stop)}");
        CHECK_MESSAGE(has_op(test_of(u), Op::MEM), dump_trace(u));
    }
    {
        // (an OR that isn't asked for its truth alone, of words: its value
        // where the other operand isn't 0 is read too)
        const Value u = mems_answers(head +
                                     " (if (eq (or (mem (range 0 32)) (le (returndatasize 1) 31)) 7)"
                                     " {(return (sized 32 1))} {}) (stop)}");
        CHECK_MESSAGE(has_op(test_of(u), Op::MEM), dump_trace(u));
    }
}

TEST_CASE("r12 symbolic copies: a precompile whose output has one size returned it where its call succeeded") {
    Fixture fx;
    CHECK(fixed_output(2) == 32);
    CHECK(fixed_output(3) == 32);
    CHECK(fixed_output(7) == 64);
    CHECK(fixed_output(1) == -1);
    CHECK(fixed_output(4) == -1);
    CHECK(fixed_output(5) == -1);
    CHECK(fixed_output(9) == -1);
    const auto hashed = [](const char* address, const char* name, const std::string& test) {
        return std::string("{(setmem (range 64 32) (sized 32 (add 128 (mul 32 (iszero (calldataload 4))))))"
                           " (setvar tmp1 (mem (range 64 32)))"
                           " (setmem (range tmp1 32) (sized 32 (calldataload 4)))"
                           " (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 36)))"
                           " (precompiled 1 ") +
               name + " " + address +
               " (mem (range tmp1 64)))"
               " (setmem (range tmp1 (min 32 (returndatasize 1))) (returndata_bytes 1 0 (min 32 (returndatasize 1))))" +
               test + " (setmem (range (add 32 tmp1) 32) (sized 32 9)) (return (mem (range tmp1 64)))}";
    };
    const std::string test = " (if (iszero (call_success 1)) {(revert (returndata_bytes 1 0 (returndatasize 1)))} {})";
    {
        const Value u = whole_answers(hashed("2", "prec_2_1", test));
        const Value r = find_line(u, Op::RETURN);
        REQUIRE(!r.nil());
        CHECK_MESSAGE(r[0] == V("(data (sized 32 prec_2_1) (sized 32 9))"), dump_trace(u));
    }
    {
        // (not tested: the call may have failed, the bytes written before it there)
        const Value u = whole_answers(hashed("2", "prec_2_1", ""));
        CHECK_MESSAGE(find_line(u, Op::RETURN)[0] != V("(data (sized 32 prec_2_1) (sized 32 9))"), dump_trace(u));
    }
    {
        // (ecrecover answers nothing for a wrong signature, its call a success)
        const Value u = whole_answers(hashed("1", "prec_1_1", test));
        CHECK_MESSAGE(find_line(u, Op::RETURN)[0] != V("(data (sized 32 prec_1_1) (sized 32 9))"), dump_trace(u));
    }
    {
        // the bounds themselves: the size where the call succeeded, nothing where it failed
        alg::set_fixed_results(std::vector<std::pair<i64, i64>>{{3, 64}});
        const alg::Facts ok = alg::Facts().with_cond(V("(call_success 3)")), no = alg::Facts().with(V("(call_success 3)"), false);
        CHECK(alg::apply_facts(V("(min 32 (returndatasize 3))"), ok) == V("32"));
        CHECK(alg::apply_facts(V("(add 1 (returndatasize 3))"), ok) == V("65"));
        CHECK(alg::apply_facts(V("(min 32 (returndatasize 3))"), no) == V("(min 32 (returndatasize 3))"));
        CHECK(alg::apply_facts(V("(min 32 (returndatasize 4))"), ok) == V("(min 32 (returndatasize 4))"));
        alg::set_fixed_results({});
        const alg::Facts again = alg::Facts().with_cond(V("(call_success 3)"));
        CHECK(alg::apply_facts(V("(min 32 (returndatasize 3))"), again) == V("(min 32 (returndatasize 3))"));
    }
}

TEST_CASE("r12 symbolic copies: what is placed past the running account's own code is known across a call") {
    Fixture fx;
    // a clone's arguments, `ext_code.size(this.address) - 45` bytes of its own
    // code, then the word of the next buffer: the account that runs keeps its
    // code as long as it does, another's may change at the call
    const auto returned = [](const std::string& account) {
        const std::string at = "(range (add 128 (mask_shl 251 5 0 (add 31 (extcodesize " + account + ")))) 32)";
        return find_line(mems_answers("{(setmem " + at + " (sized 32 (calldataload 4))) (call 1 gas 0xdead 0 None None)" +
                                      " (return (mem " + at + "))}"),
                         Op::RETURN);
    };
    CHECK(returned("address")[0] == V("(sized 32 (calldataload 4))"));
    CHECK(has_op(returned("caller"), Op::MEM));
    const auto account = [](const char* e) { return (simplify::summary(V(e)).reads & simplify::S_ACCOUNT) != 0; };
    CHECK(!account("(extcodesize address)"));
    CHECK(account("(extcodesize caller)"));
    CHECK(!account("(extcode_bytes address (range 0 32))"));
    CHECK(account("(extcode_bytes caller (range 0 32))"));
    CHECK(account("(balance address)"));
}

TEST_CASE("r12 symbolic copies: two fields compared at the top of their words") {
    Fixture fx;
    // `Mask(16, 240, x) - (y << 240)`, y two bytes: 0 where x's top bits are y
    const Value x = V("(calldataload 4)");
    const auto field = [](i64 bits) { return mk(Op::CALLDATA_BYTES, Value::small(68 - bits / 8), Value::small(bits / 8)); };
    const auto less = [&](Value a, i64 up, Value b) { return alg::sub(a, alg::mul(EvmInt::pow2(u64(up)).value(), b)); };
    const Value e = less(alg::mask(16, 240, 0, x), 240, field(16));
    const std::optional<Value> eq = simplify::fields_eq(e);
    REQUIRE(eq);
    REQUIRE(eq->is(Op::EQ, 2));
    CHECK((*eq)[0] == alg::mask(16, 240, -240, x));
    CHECK((*eq)[1] == field(16));
    // the same test, on words whose fields are equal half of the time
    struct Fields final : exec::SimpleHost {
        explicit Fields(u64 seed) {
            calldata.resize(4 + 64);
            for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
            if (seed % 2) std::copy_n(calldata.begin() + 4, 2, calldata.begin() + 66);
        }
    };
    const auto text = [](Value c) {
        const Value one = V("{(return (sized 32 1))}"), two = V("{(return (sized 32 2))}");
        return mk_trace(std::array<Value, 1>{mk(Op::IF, c, one, two)});
    };
    const Value t = text(e), u = text(alg::iszero(*eq));
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    int equal = 0;
    for (u64 seed = 0; seed < 64; ++seed) {
        Fields w1{seed}, w2{seed};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        CHECK(a.data == b.data);
        equal += a.data.back() == 2;
    }
    CHECK(equal == 32);
    // (bytes moved up on both sides: these bytes, no mask of them)
    const Value p4 = V("(mem (range (add 128 (mul 32 loop1)) 4))"), q4 = V("(mem (range 64 4))");
    const std::optional<Value> bytes = simplify::fields_eq(less(alg::mul(EvmInt::pow2(224).value(), p4), 224, q4));
    REQUIRE(bytes);
    CHECK(*bytes == alg::cmp(Op::EQ, p4, q4));
    // not where y has bits past the word's end, nor where x's lower bits stay
    CHECK(!simplify::fields_eq(less(alg::mask(16, 240, 0, x), 240, field(24))));
    CHECK(!simplify::fields_eq(less(alg::mask(32, 224, 0, x), 240, field(16))));
}
