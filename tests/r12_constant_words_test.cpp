// Round 12: a word at a constant place that two paths leave different, or that
// a loop changes, is a variable (simplify/mems.cpp join_const_names,
// loop_words).
//
// The free pointer one arm moved, a local the code keeps at a fixed address:
// past the join - at the loop's head - the memory pass knew nothing of the
// word, and what is placed through it could be a write of the word itself:
// the pointer, and everything written at it, stayed raw memory to the end of
// the function. Each arm ends setting one variable to what the word holds
// there, each iteration sets it for the next; the word is that variable.
//
// Every trace is run before and after in the trace machine on random worlds
// (r8_support.hpp mems, whole).
#include "r8_support.hpp"

#include "algebra/compare.hpp"
#include "algebra/facts.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

// the names a trace sets (each once)
std::vector<Value> names_set(Value v) {
    std::vector<Value> out;
    std::vector<Value> todo{v};
    while (!todo.empty()) {
        const Value x = todo.back();
        todo.pop_back();
        if (!(x.is_expr() || x.is_list())) continue;
        if (x.is(Op::SETVAR, 2)) {
            if (std::find(out.begin(), out.end(), x[0]) == out.end()) out.push_back(x[0]);
            continue;
        }
        for (Value a : x.args()) todo.push_back(a);
    }
    return out;
}

// memory zeroes where nothing wrote, as at a function's start (simplify_trace's
// fresh_memory)
struct Fresh {
    Fresh() { simplify::run_flags().fresh = true; }
    ~Fresh() { simplify::run_flags().fresh = false; }
    Fresh(const Fresh&) = delete;
    Fresh& operator=(const Fresh&) = delete;
};

// v reads the word at 64
bool reads_pointer(Value v) {
    if (v == V("(mem (range 64 32))")) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (reads_pointer(a)) return true;
    return false;
}

}  // namespace

TEST_CASE("r12 words: the free pointer moved in each arm is a variable past the join") {
    Fixture fx;
    // a buffer written through it after the join: what it holds, not raw
    // memory - and what was written before at a place below it stays known
    const char* text =
        "{(setmem (range 128 32) (sized 32 (calldataload 36))) (setmem (range 64 32) (sized 32 160))"
        " (if (calldataload 4)"
        " {(setmem (range 160 32) (sized 32 (calldataload 68))) (setmem (range 64 32) (sized 32 192))}"
        " {(setmem (range 64 32) (sized 32 (add 160 (mask_shl 251 5 0 (add 31 (and 1023 (calldataload 100)))))))})"
        " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 7))"
        " (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 132)))"
        " (setvar tmp2 (mem (range 64 32)))"
        " (return (data (mem (range 128 32)) (mem (range tmp2 (add 64 tmp1 (mul -1 tmp2))))))}";
    Value u = mems(text);
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    u = whole(text);
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETMEM) == 0, dump_trace(u));
}

TEST_CASE("r12 words: a local kept at a constant place, set in each arm") {
    Fixture fx;
    Value u = whole("{(if (calldataload 4) {(setmem (range 288 32) (sized 32 (calldataload 36)))}"
                    " {(setmem (range 288 32) (sized 32 (add 1 (calldataload 68))))})"
                    " (log1 (mem (range 288 32)) 5) (return (mem (range 288 32)))}");
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETMEM) == 0, dump_trace(u));
    CHECK_MESSAGE(names_set(u).size() == 1, dump_trace(u));
    // an arm that leaves it as it was: the word before the if there
    u = whole("{(setmem (range 288 32) (sized 32 3))"
              " (if (calldataload 4) {(setmem (range 288 32) (sized 32 (calldataload 36)))} {})"
              " (return (mem (range 288 32)))}");
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: nested ifs share one name, a word nothing reads gets none") {
    Fixture fx;
    Value u = mems("{(if (calldataload 4)"
                   " {(if (calldataload 36) {(setmem (range 64 32) (sized 32 128))} {(setmem (range 64 32) (sized 32 160))})}"
                   " {(setmem (range 64 32) (sized 32 192))})"
                   " (setmem (range (mem (range 64 32)) 32) (sized 32 7))"
                   " (return (mem (range (mem (range 64 32)) 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 7))"), dump_trace(u));
    // (three sets of one name - no `_2 = _1` at the outer level)
    CHECK_MESSAGE(names_set(u).size() <= 1, dump_trace(u));
    u = mems("{(if (calldataload 4) {(setmem (range 64 32) (sized 32 128))} {(setmem (range 64 32) (sized 32 160))})"
             " (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    // an arm that ends: the other's word, no name
    u = mems("{(setmem (range 64 32) (sized 32 128))"
             " (if (calldataload 4) {(setmem (range 64 32) (sized 32 160)) (revert None)}"
             " {(setmem (range 64 32) (sized 32 192))})"
             " (setmem (range (mem (range 64 32)) 32) (sized 32 7))"
             " (return (mem (range 192 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 7))"), dump_trace(u));
    CHECK(count_op(u, Op::SETVAR) == 0);
}

TEST_CASE("r12 words: the trace's own variable set to the word in both arms is the name") {
    Fixture fx;
    // (two variables with one value in the first arm: the one the second
    // arm sets to its word too)
    Value u = mems("{(if (calldataload 4) {(setmem (range 64 32) (sized 32 192)) (setvar tmp6 192) (setvar tmp7 192)}"
                   " {(setmem (range 64 32) (sized 32 160)) (setvar tmp6 160) (setvar tmp7 5)})"
                   " (setmem (range tmp6 32) (sized 32 tmp7))"
                   " (return (mem (range (mem (range 64 32)) (add 32 tmp6 (mul -1 (mem (range 64 32)))))))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 tmp7))"), dump_trace(u));
    CHECK_MESSAGE(names_set(u).size() == 2, dump_trace(u));
}

TEST_CASE("r12 words: an arm that doesn't know the pointer reads it into the variable") {
    Fixture fx;
    // (the write at a place of the calldata may be of the word itself: at
    // run time it is, on some of the worlds)
    Value u = mems("{(setmem (range 64 32) (sized 32 160))"
                   " (if (calldataload 4) {(setmem (range (and 96 (calldataload 36)) 32) (sized 32 224))}"
                   " {(setmem (range 64 32) (sized 32 192))})"
                   " (setvar tmp1 (mem (range 64 32))) (setmem (range (add 64 (and 2047 tmp1)) 32) (sized 32 7))"
                   " (return (data (sized 32 tmp1) (mem (range (add 64 (and 2047 tmp1)) 32))))}");
    CHECK_MESSAGE(!reads_pointer(last(u)), dump_trace(u));
    // ... and a word that isn't a pointer stays what it is read as
    u = mems("{(setmem (range 288 32) (sized 32 1))"
             " (if (calldataload 4) {(setmem (range (and 992 (calldataload 36)) 32) (sized 32 224))}"
             " {(setmem (range 288 32) (sized 32 192))})"
             " (return (mem (range 288 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (mem (range 288 32)))"), dump_trace(u));
}

TEST_CASE("r12 words: what both arms wrote at the pointer is at the variable") {
    Fixture fx;
    // (a call's selector and argument written at each arm's own pointer)
    Value u = mems("{(if (calldataload 4)"
                   " {(setmem (range 64 32) (sized 32 192)) (setmem (range 192 4) (sized 4 0x70a08231))"
                   " (setmem (range 196 32) (sized 32 (calldataload 36)))}"
                   " {(setmem (range 64 32) (sized 32 160)) (setmem (range 160 4) (sized 4 0x70a08231))"
                   " (setmem (range 164 32) (sized 32 (calldataload 36)))})"
                   " (return (mem (range (mem (range 64 32)) 36)))}");
    CHECK_MESSAGE(last(u) == V("(return (data (sized 4 0x70a08231) (sized 32 (calldataload 36))))"), dump_trace(u));
}

TEST_CASE("r12 words: a loop that allocates: the pointer is a variable of it, a buffer after it known") {
    Fixture fx;
    // two words allocated at every iteration, their place kept in an array;
    // then a buffer at the pointer the loop left
    const char* text =
        "{(setmem (range 128 32) (sized 32 (calldataload 36))) (setmem (range 64 32) (sized 32 1024))"
        " (while (lt loop0 (and 3 (calldataload 4)))"
        " {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp1)))"
        " (setmem (range tmp1 32) (sized 32 loop0)) (setmem (range (add 32 tmp1) 32) (sized 32 7))"
        " (log1 (mem (range tmp1 64)) 5)"
        " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
        " (setvar tmp2 (mem (range 64 32))) (setmem (range tmp2 32) (sized 32 (calldataload 68)))"
        " (setvar tmp3 (mem (range 64 32)))"
        " (return (data (mem (range 128 32)) (mem (range tmp3 (add 32 tmp2 (mul -1 tmp3)))) (sized 32 tmp3)))}";
    Value u = mems(text);
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    const Value w = find_line(u, Op::WHILE);
    REQUIRE(!w.nil());
    const Value log = find_line(w, Op::LOG1);
    REQUIRE(!log.nil());
    CHECK_MESSAGE(!has_op(log, Op::MEM), dump_trace(u));
    u = whole(text);
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: a loop left in its body: the variable is the word there") {
    Fixture fx;
    const char* text =
        "{(setmem (range 64 32) (sized 32 1024)) (setmem (range 288 32) (sized 32 0))"
        " (while 1"
        " {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 tmp1)))"
        " (setmem (range tmp1 32) (sized 32 loop0))"
        " (if (lt loop0 (and 3 (calldataload 4)))"
        " {(setmem (range 288 32) (sized 32 (add (mem (range 288 32)) (mem (range tmp1 32)) 5)))"
        " (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
        " {(setmem (range 288 32) (sized 32 (add 1 (mem (range 288 32)))))})}"
        " loopid1 {(setvar loop0 0)})"
        " (return (mem (range 64 256)))}";
    (void)mems(text);
    const Value u = whole("{(setmem (range 64 32) (sized 32 1024)) (setmem (range 288 32) (sized 32 0))"
                          " (while 1"
                          " {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 tmp1)))"
                          " (setmem (range tmp1 32) (sized 32 loop0))"
                          " (if (lt loop0 (and 3 (calldataload 4)))"
                          " {(setmem (range 288 32) (sized 32 (add (mem (range 288 32)) (mem (range tmp1 32)) 5)))"
                          " (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
                          " {(setmem (range 288 32) (sized 32 (add 1 (mem (range 288 32)))))})}"
                          " loopid1 {(setvar loop0 0)})"
                          " (return (data (mem (range 64 32)) (mem (range 288 32))))}");
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: a local in a loop, set in both arms of an if inside, and one the loop swaps with another") {
    Fixture fx;
    Value u = whole("{(setmem (range 288 32) (sized 32 (calldataload 36)))"
                    " (while (lt loop0 (and 7 (calldataload 4)))"
                    " {(if (and 1 loop0) {(setmem (range 288 32) (sized 32 (add 3 (mem (range 288 32)))))}"
                    " {(setmem (range 288 32) (sized 32 (add 5 (mul 2 (mem (range 288 32))))))})"
                    " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                    " (return (mem (range 288 32)))}");
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETMEM) == 0, dump_trace(u));
    // (the setvars are simultaneous; at the end of a body they are lines,
    // one after the other: a copy where each reads the other)
    u = whole("{(setmem (range 288 32) (sized 32 1)) (setmem (range 320 32) (sized 32 2))"
              " (while 1 {(setvar tmp1 (mem (range 288 32))) (setmem (range 288 32) (mem (range 320 32)))"
              " (setmem (range 320 32) (sized 32 tmp1))"
              " (if (lt loop0 (and 7 (calldataload 4))) {(continue loopid1 {(setvar loop0 (add 1 loop0))})} {})}"
              " loopid1 {(setvar loop0 0)})"
              " (return (mem (range 288 64)))}");
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: no variable for a word the loop may write anywhere over") {
    Fixture fx;
    // (at a place of the calldata, the word itself on some worlds): each
    // iteration, and what follows the loop, reads the word
    Value u = mems("{(setmem (range 64 32) (sized 32 192))"
                   " (while (lt loop0 (and 3 (calldataload 4)))"
                   " {(setmem (range (add 32 (and 64 (calldataload 36))) 32) (sized 32 loop0))"
                   " (log1 (mem (range 64 32)) 5)"
                   " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                   " (setmem (range (add 128 (and 2047 (mem (range 64 32)))) 32) (sized 32 7))"
                   " (return (mem (range 64 32)))}");
    CHECK_MESSAGE(reads_pointer(find_line(u, Op::LOG1)), dump_trace(u));
}

TEST_CASE("r12 words: a word the loop leaves, whose value reads what it changes, is named before it") {
    Fixture fx;
    // (a slot the loop stores; the word was read raw past it)
    Value u = whole("{(setmem (range 64 32) (sized 32 (add 160 (and 1023 (storage 256 0 7)))))"
                    " (while (lt loop0 (and 3 (calldataload 4)))"
                    " {(store 256 0 7 (add 9 loop0 (storage 256 0 7)))"
                    " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                    " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 7))"
                    " (return (data (mem (range (mem (range 64 32)) 32)) (sized 32 tmp1)))}");
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: a call that reads the range the word is in reads the word's bytes") {
    Fixture fx;
    // (data at a constant place, one of its words set in each arm; the call's
    // output written over it)
    Value u = mems("{(setmem (range 128 4) (sized 4 0x70a08231))"
                   " (if (calldataload 4) {(setmem (range 132 32) (sized 32 (calldataload 36)))}"
                   " {(setmem (range 132 32) (sized 32 (add 1 (calldataload 68))))})"
                   " (call 1 (gas) 0x1111 0 (mem (range 128 4)) (mem (range 132 32)))"
                   " (setmem (range 128 32) (returndata_bytes 1 0 32))"
                   " (return (mem (range 128 36)))}");
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("R12X-TEMP probe") {
    Fixture fx;
    const Value n = V("(mask_shl 32 0 0 (calldataload 100))");
    const Value a = V("(add 1044 tmp5 (mul 32 (mask_shl 32 0 0 (calldataload 100))))");
    const Value b = V("(add 1176 tmp5 (mask_shl 32 0 7 (calldataload 100)))");
    MESSAGE("mul 128 n: " << dump(alg::mul(Value::small(128), n)) << " mul 32 n: " << dump(alg::mul(Value::small(32), n)));
    MESSAGE("le(32n+1044, 128n+1176): " << int(alg::le(a, b, alg::Top::Memory, nullptr) == Tri::True));
    MESSAGE("le(32n, 128n): " << int(alg::le(V("(mul 32 (mask_shl 32 0 0 (calldataload 100)))"),
                                             V("(mask_shl 32 0 7 (calldataload 100))"), alg::Top::Memory, nullptr) == Tri::True));
}

TEST_CASE("r12 floors: a cursor moved on by a long chain of ifs is past where it starts") {
    Fixture fx;
    // (an array's words written one by one, a check each: the end is at
    // least the start, 256, whatever the checks say - the length written at
    // 160, below it, stays through a write past the end)
    for (const int n : {4, 20, 31}) {
        std::string t = "{(setvar tmp100 256)";
        for (int k = 0; k < n; ++k) {
            const std::string a = "tmp" + std::to_string(100 + k), b = "tmp" + std::to_string(101 + k);
            t += " (if (lt " + std::to_string(k) + " (and 63 (calldataload 4))) {(setmem (range " + a + " 32) (sized 32 " +
                 std::to_string(k) + ")) (setvar " + b + " (add 32 " + a + "))} {(setvar " + b + " " + a + ")})";
        }
        const std::string end = "tmp" + std::to_string(100 + n);
        t += " (setmem (range 160 32) (sized 32 (add -192 " + end + ")))"
             " (setmem (range (add 160 (mask_shl 251 5 0 (add -129 " + end + "))) 32) (sized 32 5))"
             " (return (mem (range 160 32)))}";
        const Value u = mems(t.c_str());
        CHECK_MESSAGE(!has_op(last(u), Op::MEM), n << ": " << dump(last(u)));
    }
}

TEST_CASE("r12 floors: a pointer an inner loop moves is past where it starts, for the loop around it") {
    Fixture fx;
    // (the outer loop's pointer, the inner loop's from there: the word
    // written before both loops stays known in them and past them)
    const char* text =
        "{(setmem (range 128 32) (sized 32 (calldataload 4))) (setmem (range 64 32) (sized 32 160))"
        " (while (lt loop1 2) {(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 loop1))"
        " (setmem (range 64 32) (sized 32 (add 32 tmp1)))"
        " (while (lt loop2 2) {(setvar tmp2 (mem (range 64 32))) (setmem (range tmp2 32) (sized 32 (mem (range 128 32))))"
        " (setmem (range 64 32) (sized 32 (add 64 tmp2))) (continue 8 {(setvar loop2 (add 1 loop2))})} 8 {(setvar loop2 0)})"
        " (continue 9 {(setvar loop1 (add 1 loop1))})} 9 {(setvar loop1 0)})"
        " (return (data (mem (range 128 32)) (mem (range 64 32))))}";
    const Value u = mems(text);
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: two variables both arms leave with one value are one past the join") {
    Fixture fx;
    // (tmp7 the code's own merge variable of the pointer, tmp8 another one
    // of the same: what is written through both is read through either)
    const Value u = mems("{(if (calldataload 4)"
                         " {(setmem (range 64 32) (sized 32 192)) (setvar tmp7 192) (setvar tmp8 192)}"
                         " {(setvar tmp1 (add 160 (mask_shl 251 5 0 (add 31 (and 1023 (calldataload 36))))))"
                         " (setmem (range 64 32) (sized 32 tmp1)) (setvar tmp7 tmp1) (setvar tmp8 tmp1)})"
                         " (setmem (range tmp7 32) (sized 32 5)) (setmem (range (add 32 tmp8) 32) (sized 32 6))"
                         " (return (mem (range (mem (range 64 32)) 64)))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: a join two constants decide stays one beside the pointer's name") {
    Fixture fx;
    Fresh fresh;
    // (the bytes a call returned: at 96 where there are none, at 192 where
    // there are, the free pointer past them - then a check only the second
    // path gets past, and the returned word)
    const Value u = mems("{(setmem (range 64 32) (sized 32 192)) (call 1 gas 0xdead 0 None None)"
                         " (if (iszero (returndatasize 1)) {(setvar tmp3 96)}"
                         " {(setvar tmp2 (mem (range 64 32)))"
                         " (setmem (range 64 32) (sized 32 (add 32 tmp2 (mask_shl 251 5 0 (add 31 (returndatasize 1))))))"
                         " (setmem (range tmp2 32) (sized 32 (returndatasize 1)))"
                         " (setmem (range (add 32 tmp2) (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1))) (setvar tmp3 tmp2)})"
                         " (require (le 32 (mem (range tmp3 32))))"
                         " (setmem (range (mem (range 64 32)) 32) (mem (range (add 32 tmp3) 32)))"
                         " (return (mem (range (mem (range 64 32)) 32)))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}
