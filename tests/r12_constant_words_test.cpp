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

TEST_CASE("r12 words: a loop a break leaves: the variable is the word there too") {
    Fixture fx;
    // two ways out, the loop's test and a break past an allocation: the
    // variable set right before the break, as it is for the next iteration
    // (r12_dead_writes' trace 171: the word read past the loop as it was at
    // the last head)
    Value u = whole("{(setmem (range 64 32) (sized 32 1024)) (setmem (range 288 32) (sized 32 0))"
                    " (while (lt loop0 (and 7 (calldataload 4)))"
                    " {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 tmp1)))"
                    " (setmem (range tmp1 32) (sized 32 loop0))"
                    " (if (lt 5 (add loop0 (and 3 (calldataload 36))))"
                    " {(setmem (range 288 32) (sized 32 (add 1 loop0))) (break loopid1)} {})"
                    " (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
                    " loopid1 {(setvar loop0 0)})"
                    " (return (data (mem (range 64 32)) (mem (range 288 32))))}");
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    // two loops left at once: the variables of the one around
    u = whole("{(setmem (range 64 32) (sized 32 1024)) (setmem (range 288 32) (sized 32 0))"
              " (while (lt loop0 (and 3 (calldataload 4)))"
              " {(setmem (range 288 32) (sized 32 (add 3 (mem (range 288 32)))))"
              " (while (lt loop1 (and 3 (calldataload 36)))"
              " {(setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32)))))"
              " (if (lt 4 (add loop0 loop1 (and 3 (calldataload 68)))) {(break loopid1)} {})"
              " (continue loopid2 {(setvar loop1 (add 1 loop1))})}"
              " loopid2 {(setvar loop1 0)})"
              " (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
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
                   " (call 1 gas 0x1111 0 (mem (range 128 4)) (mem (range 132 32)))"
                   " (setmem (range 128 32) (returndata_bytes 1 0 32))"
                   " (return (mem (range 128 36)))}");
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 floors: a small number times 32 and times 128 compare") {
    Fixture fx;
    // (32 * n is `(mul 32 n)` or `n << 5`, 128 * n `n << 7`: each field of n
    // whole in the word, the one is four times the other)
    const Value n = V("(mask_shl 32 0 0 (calldataload 100))");
    const Value low = alg::add(V("(add 1044 tmp5)"), alg::mul(Value::small(32), n));
    const Value high = alg::add(V("(add 1176 tmp5)"), alg::mul(Value::small(128), n));
    CHECK(alg::le(low, high, alg::Top::Memory, nullptr) == Tri::True);
    CHECK(alg::le(high, low, alg::Top::Memory, nullptr) == Tri::False);
    // a field that a shift cuts is no multiple of the uncut one
    const Value wide = V("(mask_shl 251 0 5 (calldataload 100))"), cut = V("(mask_shl 249 0 7 (calldataload 100))");
    CHECK(alg::le(alg::add(V("(add 1044 tmp5)"), wide), alg::add(V("(add 1176 tmp5)"), cut), alg::Top::Memory, nullptr) ==
          Tri::None);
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
             // (the end read twice in one place)
             " (setmem (range (add 36 " + end + " (mask_shl 251 5 0 (add -129 " + end + "))) 32) (sized 32 0))"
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
    // (one of the arms ends in an if of its own, both set on each of its
    // paths: Uniswap's position descriptor, three joins deep - a call's selector
    // written through the one, read through the other)
    const auto nested = [](const char* other) {
        return std::string("{(if (calldataload 4)"
                           " {(setmem (range 64 32) (sized 32 192)) (setvar tmp7 192) (setvar tmp8 192)}"
                           " {(setvar tmp1 (add 160 (mask_shl 251 5 0 (add 31 (and 1023 (calldataload 36))))))"
                           " (if (calldataload 68) {(setmem (range 64 32) (sized 32 tmp1)) (setvar tmp7 tmp1) (setvar tmp8 ") +
               other +
               ")} {(setmem (range 64 32) (sized 32 (add 64 tmp1))) (setvar tmp7 (add 64 tmp1)) (setvar tmp8 (add 64 tmp1))})})"
               " (setmem (range tmp7 32) (sized 32 5)) (setmem (range (add 32 tmp8) 32) (sized 32 6))"
               " (return (mem (range (mem (range 64 32)) 64)))}";
    };
    const Value v = mems(nested("tmp1").c_str());
    CHECK_MESSAGE(!has_op(last(v), Op::MEM), dump_trace(v));
    // (apart on one of the paths: two)
    const Value w = mems(nested("(add 32 tmp1)").c_str());
    CHECK_MESSAGE(has_op(last(w), Op::MEM), dump_trace(w));
}

TEST_CASE("r12 words: a join two constants decide stays one beside the pointer's name") {
    Fixture fx;
    // (the bytes a call returned: at 96 where there are none, at 192 where
    // there are, the free pointer past them - then a check only the second
    // path gets past: the word read past it is the one that path copied; the
    // free pointer's name is at least 192 there too - what is written at it
    // misses the word kept at 160)
    const Value u = mems("{(setmem (range 64 32) (sized 32 192)) (setmem (range 96 32) (sized 32 0))"
                         " (setmem (range 160 32) (sized 32 (calldataload 4))) (call 1 gas 0xdead 0 None None)"
                         " (if (iszero (returndatasize 1)) {(setvar tmp3 96)}"
                         " {(setmem (range 64 32) (sized 32 (add 224 (mask_shl 251 5 0 (add 31 (returndatasize 1))))))"
                         " (setmem (range 192 32) (sized 32 (returndatasize 1)))"
                         " (setmem (range 224 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1))) (setvar tmp3 192)})"
                         " (require (le 32 (mem (range tmp3 32)))) (setvar tmp4 (mem (range (add 32 tmp3) 32)))"
                         " (setmem (range (mem (range 64 32)) 32) (sized 32 tmp4))"
                         " (return (data (mem (range (mem (range 64 32)) 32)) (mem (range 160 32))))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    for (Value l : u.args())
        if (l.is(Op::SETVAR, 2) && l[0] == V("tmp4")) CHECK_MESSAGE(l[1] == V("(mem (range 224 32))"), dump_trace(u));
}

TEST_CASE("r12 words: the variable an arm sets in its last if's one way on is the name") {
    Fixture fx;
    // (tmp7 set to the pointer past a check of the first arm: what follows
    // the join runs after that alone)
    Value u = mems("{(if (calldataload 4)"
                   " {(setmem (range 64 32) (sized 32 192)) (if (calldataload 36) {(setvar tmp7 192)} {(revert None)})}"
                   " {(setmem (range 64 32) (sized 32 160)) (setvar tmp7 160)})"
                   " (setmem (range tmp7 32) (sized 32 5))"
                   " (return (mem (range (mem (range 64 32)) 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 5))"), dump_trace(u));
    CHECK_MESSAGE(names_set(u).size() == 1, dump_trace(u));
    // both ways of the if go on: tmp7 the word on one of them alone - a name
    // of its own for the word
    u = mems("{(if (calldataload 4)"
             " {(setmem (range 64 32) (sized 32 192)) (if (calldataload 36) {(setvar tmp7 192)} {(setvar tmp7 7)})}"
             " {(setmem (range 64 32) (sized 32 160)) (setvar tmp7 160)})"
             " (setmem (range (mem (range 64 32)) 32) (sized 32 tmp7))"
             " (return (mem (range (mem (range 64 32)) 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 tmp7))"), dump_trace(u));
    CHECK_MESSAGE(names_set(u).size() == 2, dump_trace(u));
}

TEST_CASE("r12 words: the variable an arm sets to another that holds the word is the name") {
    Fixture fx;
    // (tmp7 set to tmp5, tmp5 to what the word holds: the walk knows the word
    // as that value, not as tmp5 - a name of its own each round would take
    // tmp7's place in the next, and so on for ever)
    const std::string word = "(add 160 (mask_shl 5 0 5 (calldataload 36)))";
    auto arms = [&](const std::string& t, const std::string& e) {
        return "{(if (calldataload 4) {(setmem (range 64 32) (sized 32 192)) (setvar tmp7 192)" + t +
               "} {(setmem (range 64 32) (sized 32 " + word + ")) (setvar tmp5 " + word + ") (setvar tmp7 tmp5)" + e + "})";
    };
    Value u = mems((arms("", "") + " (setmem (range tmp7 32) (sized 32 5)) (return (mem (range (mem (range 64 32)) 32)))}").c_str());
    CHECK_MESSAGE(last(u) == V("(return (sized 32 5))"), dump_trace(u));
    CHECK_MESSAGE(names_set(u).size() == 2, dump_trace(u));
    // tmp5 set again after it: what the word is and tmp7 alone still tell
    const std::string again = " (setvar tmp5 (calldataload 68))";
    u = mems((arms(again, again) + " (setmem (range (mem (range 64 32)) 32) (sized 32 tmp5)) (return (mem (range (mem (range 64 32)) 32)))}").c_str());
    CHECK_MESSAGE(last(u) == V("(return (sized 32 tmp5))"), dump_trace(u));
}

TEST_CASE("r12 words: a word no line of the loop writes is what it was, though a write may be anywhere") {
    Fixture fx;
    // (a compiler's zero kept at 288, the scratch space written through it:
    // `mem[mem[288]] = x`; the loop's counter starts at 0 as well - no name of
    // that word)
    const std::string body = "(setmem (range (mem (range 288 32)) 32) (sized 32 (calldataload 36)))"
                             " (setmem (range (mem (range 64 32)) 32) (sized 32 loop0))"
                             " (setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32)))))";
    auto trace = [&](const std::string& zero, const std::string& more) {
        return "{(setmem (range 288 32) (sized 32 " + zero + ")) (setmem (range 64 32) (sized 32 320))"
               " (while (lt loop0 (and 7 (calldataload 4))) {" + body + more + " (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
               " loopid1 {(setvar loop0 0)}) (return (data (mem (range 288 32)) (mem (range 64 32))))}";
    };
    Value u = mems(trace("0", "").c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // (a write 32 bytes further on each time, over the pointer's word once:
    // neither known)
    u = mems(trace("0", " (setmem (range (mul 32 loop0) 32) (sized 32 (calldataload 68)))").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: what both arms checked holds past the join") {
    Fixture fx;
    // (a length each arm checks before it decodes: the write past it, after
    // the if, misses the word below)
    const std::string check = "(if (gt (calldataload 4) 200) {(revert None)} ";
    auto trace = [&](const std::string& t, const std::string& e) {
        return "{(setmem (range 128 32) (sized 32 (calldataload 100))) (if (calldataload 36) {" + t + "} {" + e +
               "}) (setmem (range (add 160 (calldataload 4)) 32) (sized 32 tmp2)) (return (mem (range 128 32)))}";
    };
    Value u = mems(trace(check + "{(setvar tmp2 1)})", check + "{(setvar tmp2 (calldataload 68))})").c_str());
    CHECK_MESSAGE(last(u) == V("(return (sized 32 (calldataload 100)))"), dump_trace(u));
    // one arm alone: on the other path the length may be any word
    u = mems(trace(check + "{(setvar tmp2 1)})", "(setvar tmp2 (calldataload 68))").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // of a variable the arms set, each its own: its value at their ends
    const std::string of = "(if (gt tmp1 200) {(revert None)} ";
    auto own = [&](const std::string& t, const std::string& e) {
        return "{(setmem (range 128 32) (sized 32 (calldataload 100))) (if (calldataload 36) {" + t + "} {" + e +
               "}) (setmem (range (add 160 tmp1) 32) (sized 32 tmp2)) (return (mem (range 128 32)))}";
    };
    u = mems(own("(setvar tmp1 (calldataload 4)) " + of + "{(setvar tmp2 1)})", "(setvar tmp1 (calldataload 68)) " + of + "{(setvar tmp2 2)})").c_str());
    CHECK_MESSAGE(last(u) == V("(return (sized 32 (calldataload 100)))"), dump_trace(u));
    // set again after the check in one of them
    u = mems(own("(setvar tmp1 (calldataload 4)) " + of + "{(setvar tmp2 1)})",
                 "(setvar tmp1 (calldataload 68)) " + of + "{(setvar tmp2 2) (setvar tmp1 (calldataload 132))})")
                 .c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: a word neither arm writes gets no name") {
    Fixture fx;
    // (32 bytes of a call's return data copied, or as many as there are: the
    // arms' test alone tells the word there; 128 a pointer's word, its read
    // the start of a range)
    const Value u = mems("{(call 1 gas 0xdead 0 None None)"
                         " (setmem (range 128 (min 32 (returndatasize 1))) (returndata_bytes 1 0 (min 32 (returndatasize 1))))"
                         " (if (lt (returndatasize 1) 32) {(setvar tmp2 (returndatasize 1))} {(setvar tmp2 32)})"
                         " (log1 (mem (range (add 512 (and 31 (mem (range 128 32)))) 32)) 5)"
                         " (return (sized 32 tmp2))}");
    CHECK_MESSAGE(names_set(u).size() == 1, dump_trace(u));
    // one it knew before the if, told apart by the arms' tests: what it was
    const Value w = mems("{(setmem (range 128 32) (sized 32 (calldataload 4)))"
                         " (if (eq 5 (calldataload 4)) {(setvar tmp2 1)} {(setvar tmp2 2)})"
                         " (return (data (mem (range 128 32)) (sized 32 tmp2)))}");
    CHECK_MESSAGE(last(w) == V("(return (data (sized 32 (calldataload 4)) (sized 32 tmp2)))"), dump_trace(w));
    CHECK_MESSAGE(names_set(w).size() == 1, dump_trace(w));
}

TEST_CASE("r12 words: the write right after a variable is set to the pointer is at the variable") {
    Fixture fx;
    // (the pointer a long sum: the variable set to it isn't read as the sum;
    // cleanup_vars leaves the word's read in the first write's place)
    const auto rounded = [](int at) { return "(mask_shl 251 5 0 (add 31 (and 1023 (calldataload " + std::to_string(at) + "))))"; };
    const std::string text = "{(setmem (range 64 32) (sized 32 (add 512 " + rounded(36) + " " + rounded(68) + " " + rounded(100) +
                             "))) (if (calldataload 4) {(setvar tmp31 (mem (range 64 32)))"
                             " (setmem (range (mem (range 64 32)) 32) (sized 32 0x5778f37800000000000000000000000000000000000000000000000000000000))"
                             " (setmem (range (add 4 tmp31) 32) (sized 32 32)) (setmem (range (add 36 tmp31) 32) (sized 32 (calldataload 36)))"
                             " (revert (mem (range tmp31 68)))} {}) (stop)}";
    const Value u = mems(text.c_str());
    CHECK_MESSAGE(!has_op(find_line(u, Op::REVERT), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETMEM) == 0, dump_trace(u));
    // (and no sum: a word of the calldata written over the pointer's, its low
    // bits the pointer - c00974's fallback, `mem[uint24(_154)] = ..` then
    // `mem[_31 + 4] = ..`)
    const std::string masked = "{(setmem (range 64 32) (sized 32 (mask_shl 10 0 0 (calldataload 100)))) (setvar tmp31 (mem (range 64 32)))"
                               " (setmem (range (mem (range 64 32)) 32) (sized 32 0x5778f37800000000000000000000000000000000000000000000000000000000))"
                               " (setmem (range (add 4 tmp31) 32) (sized 32 (calldataload 36))) (revert (mem (range tmp31 36)))}";
    const Value v = mems(masked.c_str());
    CHECK_MESSAGE(!has_op(find_line(v, Op::REVERT), Op::MEM), dump_trace(v));
    // (a selector alone, the word read in both places: the variable is no place
    // of the trace's, but the one the write is put at - its floor counts)
    const std::string alone = "{(setmem (range 64 32) (sized 32 (add 512 " + rounded(36) + "))) (setvar tmp31 (mem (range 64 32)))"
                              " (setmem (range (mem (range 64 32)) 32) (sized 32 0x89560ca100000000000000000000000000000000000000000000000000000000))"
                              " (revert (mem (range (mem (range 64 32)) (add 4 tmp31 (mul -1 (mem (range 64 32)))))))}";
    const Value w = mems(alone.c_str());
    CHECK_MESSAGE(!has_op(find_line(w, Op::REVERT), Op::MEM), dump_trace(w));
}

TEST_CASE("r12 words: the low bytes of a word whose others alone are known stay that word's") {
    Fixture fx;
    // (the zeroes before an address: `address(mem[p])`, not the 20 bytes at p + 12
    // cast again)
    const std::string p = "(add 512 (mask_shl 251 5 0 (and 1023 (calldataload 36))))";
    const std::string low = "(sized 32 (mask_shl 160 0 0 (mem (range " + p + " 32))))";
    const Value u = mems(("{(setmem (range " + p + " 12) (sized 12 0)) (log1 " + low + " 5) (stop)}").c_str());
    CHECK_MESSAGE(find_line(u, Op::LOG1)[0] == V(low.c_str()), dump_trace(u));
    // (known: what they are)
    const Value w = mems(("{(setmem (range " + p + " 32) (sized 32 (calldataload 68))) (log1 " + low + " 5) (stop)}").c_str());
    CHECK_MESSAGE(find_line(w, Op::LOG1)[0] == V("(sized 32 (mask_shl 160 0 0 (calldataload 68)))"), dump_trace(w));
}

TEST_CASE("r12 words: the texts two arms write stay texts, a short one with its length") {
    Fixture fx;
    // (a message as its two words in memory: how long it is, its characters
    // and the zeroes behind them)
    auto text = [](const char* n1, const char* w1, const char* n2, const char* w2) {
        return std::string("{(if (calldataload 4) {(setmem (range 160 32) (sized 32 ") + n1 + ")) (setmem (range 192 32) (sized 32 " + w1 +
               "))} {(setmem (range 160 32) (sized 32 " + n2 + ")) (setmem (range 192 32) (sized 32 " + w2 +
               "))}) (log1 (mem (range 160 64)) 5) (return (mem (range 160 64)))}";
    };
    const char* unauthorized = "0x756e617574686f72697a65640000000000000000000000000000000000000000";
    const char* not_provider = "0x6e6f742070726f76696465720000000000000000000000000000000000000000";
    const char* f_token = "0x66546f6b656e0000000000000000000000000000000000000000000000000000";
    Value u = mems(text("12", unauthorized, "12", not_provider).c_str());
    CHECK_MESSAGE(names_set(u).empty(), dump_trace(u));
    u = mems(text("6", f_token, "12", not_provider).c_str());
    CHECK_MESSAGE(names_set(u).empty(), dump_trace(u));
    // (six characters the length in front doesn't count: numbers, a variable
    // for each word)
    u = mems(text("7", f_token, "12", not_provider).c_str());
    CHECK_MESSAGE(names_set(u).size() == 2, dump_trace(u));
    // (at a place the trace computes, c00569's `'104'` and `'124'`: they stay in
    // memory; two numbers, two selectors of printable bytes are a variable)
    auto placed = [](const char* w1, const char* w2) {
        return mems((std::string("{(setvar tmp1 (add 256 (mask_shl 3 0 5 (calldataload 36)))) (if (calldataload 4) {(setmem (range tmp1 32) (sized 32 ") + w1 +
                     "))} {(setmem (range tmp1 32) (sized 32 " + w2 + "))}) (return (mem (range tmp1 32)))}")
                        .c_str());
    };
    u = placed("0x3130340000000000000000000000000000000000000000000000000000000000", "0x3132340000000000000000000000000000000000000000000000000000000000");
    CHECK_MESSAGE(names_set(u).size() == 1, dump_trace(u));
    CHECK(names_set(placed("7", "9")).size() == 2);
    CHECK(names_set(placed("0x6162636400000000000000000000000000000000000000000000000000000000", "0x7778797a00000000000000000000000000000000000000000000000000000000")).size() == 2);
}

TEST_CASE("r12 words: the loop's variable set through a name of the pointer's next value") {
    Fixture fx;
    // (a round after the word was given tmp3: each iteration ends naming the
    // word's sum, tmp4, and setting tmp3 to that - no second variable)
    const Value u = mems("{(setmem (range 128 32) (sized 32 (calldataload 36))) (setmem (range 64 32) (sized 32 1024))"
                         " (while (lt loop0 (and 3 (calldataload 4)))"
                         " {(setmem (range tmp3 32) (sized 32 loop0))"
                         " (setmem (range 64 32) (sized 32 (add 32 tmp3 (mask_shl 251 5 0 (add 31 (and 1023 (calldataload loop0)))))))"
                         " (setvar tmp4 (add 32 tmp3 (mask_shl 251 5 0 (add 31 (and 1023 (calldataload loop0))))))"
                         " (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar tmp3 tmp4)})} loopid1"
                         " {(setvar loop0 0) (setvar tmp3 1024)})"
                         " (setmem (range (mem (range 64 32)) 32) (sized 32 (calldataload 68)))"
                         " (return (data (mem (range 128 32)) (mem (range tmp3 32))))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(names_set(u).size() == 3, dump_trace(u));  // (loop0, tmp3, tmp4)
}

TEST_CASE("r12 words: a word only the iteration that leaves the loop changes is what it was in the others") {
    Fixture fx;
    // (a search, then a buffer allocated where it found: written at 128, not
    // at a variable of the loop; the pointer past the loop, 160 more)
    const Value u = mems("{(setmem (range 64 32) (sized 32 128))"
                         " (while 1 {(if (lt loop0 (and 7 (calldataload 4))) {(continue loopid1 {(setvar loop0 (add 1 loop0))})}"
                         " {(setmem (range (mem (range 64 32)) 32) (sized 32 loop0))"
                         " (log1 (mem (range (mem (range 64 32)) 32)) 5)"
                         " (setmem (range 64 32) (sized 32 (add 160 (mem (range 64 32)))))})} loopid1 {(setvar loop0 0)})"
                         " (setmem (range (mem (range 64 32)) 32) (sized 32 7))"
                         " (return (data (mem (range (mem (range 64 32)) 32)) (mem (range 64 32))))}");
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    const Value w = find_line(u, Op::WHILE);
    REQUIRE(!w.nil());
    const Value set = find_line(w[1], Op::SETMEM);
    CHECK_MESSAGE((set.nil() || set[0] == V("(range 128 32)")), dump_trace(u));
}

TEST_CASE("r12 words: what each arm wrote where its own pointer points is a variable") {
    Fixture fx;
    // (each arm makes a buffer at a pointer of its own, a word of its own in
    // it, and leaves the pointer - or the end of the buffer - at 64)
    auto text = [](const char* p1, const char* w1, const char* p2, const char* w2, const char* read, const char* past = "") {
        auto arm = [&](const char* p, const char* w) {
            const std::string ptr = std::string("(add ") + p + " (mask_shl 251 5 0 (add 31 calldatasize)))";
            return std::string("{(setmem (range 64 32) (sized 32 ") + ptr + ")) (setmem (range (add 32 " + ptr + ") 32) (sized 32 " + w + "))}";
        };
        return "{(if (calldataload 4) " + arm(p1, w1) + " " + arm(p2, w2) + ")" + past + " (return (mem (range " + read + " 32)))}";
    };
    const char* here = "(add 32 (mem (range 64 32)))";
    Value u = mems(text("160", "caller", "288", "(calldataload 36)", here).c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // another word than the one they wrote, and a write past the join that
    // may be anywhere
    u = mems(text("160", "caller", "288", "(calldataload 36)", "(add 64 (mem (range 64 32)))").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    u = mems(text("160", "caller", "288", "(calldataload 36)", here, " (setmem (range (calldataload 68) 32) (sized 32 5))").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: a test of a word bounds the places made of the variable set to it") {
    Fixture fx;
    // (a loop over the lengths at the place kept at 256: each checked through
    // the word, the pointer moved on by it through the variable)
    auto text = [](const char* between) {
        return std::string("{(setmem (range 256 32) (sized 32 (add 36 (calldataload 68)))) (setmem (range 64 32) (sized 32 512))"
                           " (while (lt loop0 (and 3 (calldataload 4)))"
                           " {(setvar tmp1 (mem (range 256 32)))") + between +
               " (if (gt (calldataload (add (mem (range 256 32)) (mul 32 loop0))) 0xffffffffffffffff) {(revert 0)}"
               " {(setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32)) (mul 32 (calldataload (add tmp1 (mul 32 loop0)))))))"
               " (setmem (range (mem (range 64 32)) 32) (sized 32 7))"
               " (continue loopid1 {(setvar loop0 (add 1 loop0))})})} loopid1 {(setvar loop0 0)})"
               " (return (mem (range 64 32)))}";
    };
    Value u = mems(text("").c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // (the word another when the test reads it: nothing bounds the variable's)
    u = mems(text(" (setmem (range 256 32) (sized 32 (calldataload 100)))").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 loops: the pointer an iteration reads is no write anywhere for what its body verifies") {
    Fixture fx;
    // (a struct at 160 whose field points to an array of n words at 224; each
    // iteration allocates 64 bytes and keeps their place in the array: the
    // write through the field misses the word at 64 and the field once the
    // field is known, and it is while no write reaches it)
    auto text = [](const char* most) {
        const std::string n = std::string("(and ") + most + " (calldataload 4))";
        return "{(setmem (range 64 32) (sized 32 (add 256 (mul 32 " + n + ")))) (setmem (range 160 32) (sized 32 224)) (setmem (range 224 32) (sized 32 " + n +
               "))"
               " (while (lt loop0 " + n + ")"
               " {(setvar tmp5 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp5))) (setmem (range tmp5 32) (sized 32 loop0))"
               " (setmem (range (add 32 tmp5) 32) (sized 32 (calldataload (mul 32 loop0))))"
               " (if (lt loop0 (mem (range (mem (range 160 32)) 32)))"
               " {(setmem (range (add 32 (mul 32 loop0) (mem (range 160 32))) 32) (sized 32 tmp5)) (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
               " {(revert None)})} loopid1 {(setvar loop0 0)})"
               " (return (data (mem (range (mem (range 160 32)) 32)) (mem (range 64 32))))}";
    };
    const Value u = mems(text("7").c_str());
    CHECK_MESSAGE(!has_op(find_line(u, Op::WHILE), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 words: a struct and a word of it, the pointer to each a variable of both arms") {
    Fixture fx;
    // (c00067's depositTo: the struct each arm filled at a pointer of its own,
    // the pointer and the place of its third word both handed on, the word
    // written through the second, the struct handed on once more to another
    // join: the struct's words are variables all along)
    const auto arm = [](const char* at, const char* first, const char* second, const char* lines) {
        const std::string p = std::string("(add ") + at + " (mask_shl 251 5 0 (add 31 calldatasize)))";
        std::string l = lines;
        for (usize i; (i = l.find('P')) != std::string::npos;) l.replace(i, 1, p);
        return "{(setmem (range (add 32 " + p + ") 32) (sized 32 " + first + ")) (setmem (range (add 64 " + p + ") 32) (sized 32 " + second +
               ")) " + l + "}";
    };
    const auto trace = [&](const char* other) {
        return "{(if (calldataload 4) {(if (calldataload 36) " +
               arm("160", "caller", "7", "(setvar tmp3 P) (setvar tmp4 (add 64 P))") + " " +
               arm("288", "timestamp", "9", (std::string("(setvar tmp3 P) (setvar tmp4 (add ") + other + " P))").c_str()) +
               ") (setmem (range tmp4 32) (sized 32 (calldataload 68))) (setvar tmp5 tmp3)} " + arm("448", "address", "11", "(setvar tmp5 P)") +
               ") (return (data (mem (range (add 32 tmp5) 32)) (mem (range (add 64 tmp5) 32))))}";
    };
    const Value u = mems(trace("64").c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // (another word of it on the other path: the one written isn't known past
    // the join)
    const Value v = mems(trace("32").c_str());
    CHECK_MESSAGE(has_op(last(v), Op::MEM), dump_trace(v));
}

TEST_CASE("r12 words: a revert whose message each path left in a variable is each path's") {
    Fixture fx;
    // (aave's `require(..., '54')`, `require(..., '56')`: the code of the revert once,
    // the text a word of memory each path wrote, a variable once it is known)
    const auto text = [](const char* first, const char* second) {
        return std::string("{(store 256 0 1 1) (if (calldataload 4) {(if (calldataload 36) {(setvar tmp1 ") + first + ")} {(store 256 0 2 1) (stop)})}"
                           " {(setvar tmp1 " + second + ")}) (revert (data (sized 4 0x08c379a0) (sized 32 32) (sized 32 2) (sized 32 tmp1)))}";
    };
    const char *a = "0x3534000000000000000000000000000000000000000000000000000000000000",
               *b = "0x3536000000000000000000000000000000000000000000000000000000000000";
    const Value u = whole(text(a, b).c_str());
    CHECK_MESSAGE(count_op(u, Op::REVERT) == 2, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    // (no number on one of them: the one line)
    const Value v = whole(text(a, "(calldataload 68)").c_str());
    CHECK_MESSAGE(count_op(v, Op::REVERT) == 1, dump_trace(v));
}

TEST_CASE("r12 words: a place past more lengths than a range keeps tests is past what is below it") {
    Fixture fx;
    // (six lengths, each checked where it is read, a dozen tests of other words
    // between them, then a buffer past them all: the word below, written before
    // the first of the tests, is read by nothing)
    std::string lines, ends, place = "(add 320";
    for (int i = 0; i < 6; ++i) {
        const std::string n = "(calldataload " + std::to_string(4 + 32 * i) + ")";
        lines += " (if (gt " + n + " 18446744073709551615) {(revert None)} {";
        ends += "})";
        for (int k = 0; k < 3; ++k) {
            lines += " (if (gt (calldataload " + std::to_string(1000 + 96 * i + 32 * k) + ") 77) {(revert None)} {";
            ends += "})";
        }
        place += " (mask_shl 251 5 0 (add 31 " + n + "))";
    }
    place += ")";
    const Value u = whole(("{(setmem (range 128 32) (sized 32 (calldataload 900)))" + lines + " (setmem (range " + place +
                           " 32) (sized 32 5)) (return (mem (range " + place + " 64)))" + ends + "}")
                              .c_str());
    CHECK_MESSAGE(count_op(u, Op::SETMEM) == 0, dump_trace(u));
}

TEST_CASE("r12 words: two ends that are one where an arm runs are one past the join") {
    Fixture fx;
    // (an array of n words copied behind its length, none where n is 0: the end
    // of it p + 32 in the one arm, p + 32 * n + 32 in the other; the word written
    // there, read at the sum)
    const auto array = [](const char* test) {
        return std::string("{(setvar tmp1 (add 256 (mask_shl 3 0 5 (calldataload 4)))) (setvar tmp2 (mask_shl 3 0 0 (calldataload 36)))"
                           " (setmem (range tmp1 32) (sized 32 tmp2)) (if ") +
               test + " {(setvar tmp3 (add 32 tmp1))}"
                      " {(setmem (range (add 32 tmp1) (mul 32 tmp2)) (calldata_bytes 68 (mul 32 tmp2))) (setvar tmp3 (add 32 tmp1 (mul 32 tmp2)))})"
                      " (setmem (range tmp3 32) (sized 32 9)) (return (mem (range (add 32 tmp1 (mul 32 tmp2)) 32)))}";
    };
    const Value u = whole(array("(iszero tmp2)").c_str());
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    // (nothing says n is 0 there)
    const Value v = whole(array("(calldataload 100)").c_str());
    CHECK_MESSAGE(has_op(v, Op::MEM), dump_trace(v));

    // (what the other arm read of a call it made: the arm where n is 0 has no
    // such word - it says its own 0; and a product its arm checks stays in it)
    const Value c = whole("{(setvar tmp2 (mask_shl 32 0 0 (calldataload 4))) (if (iszero tmp2) {(setvar tmp3 0)}"
                          " {(call 1 gas 0xdead 0 None (mem (range 0 32))) (setvar tmp1 (mem (range 0 32))) (store 256 0 1 tmp1)"
                          " (setvar tmp3 (mul tmp1 tmp2))}) (store 256 0 2 tmp3) (store 256 0 3 tmp3) (stop)}");
    const Value arms = find_line(c, Op::IF);
    REQUIRE(!arms.nil());
    CHECK_MESSAGE((last(arms[1]) == V("(setvar tmp3 0)") || last(arms[2]) == V("(setvar tmp3 0)")), dump_trace(c));
    const Value p = whole("{(setvar tmp2 (calldataload 4)) (if (iszero tmp2) {(setvar tmp3 0)}"
                          " {(if (iszero (eq 65 (div (mul 65 tmp2) tmp2))) {(revert None)} {(setvar tmp3 (mul 65 tmp2))})})"
                          " (store 256 0 2 tmp3) (store 256 0 3 tmp3) (stop)}");
    const Value checked = find_line(p, Op::IF);
    REQUIRE(!checked.nil());
    CHECK_MESSAGE((last(checked[1]) == V("(setvar tmp3 0)") || last(checked[2]) == V("(setvar tmp3 0)")), dump_trace(p));

    // (a storage string of n bytes, in its slot below 32: the slot's lowest bit
    // says which, and a check before that it does)
    const auto string = [](const char* most) {
        const std::string up = "(mask_shl 251 5 0 (add 31 tmp2))";
        const std::string t = std::string("{(setvar tmp1 256) (setvar tmp2 (mask_shl 6 0 0 (calldataload 4))) (if (eq (storage 1 0 7) (lt tmp2 ") + most +
                              ")) {(revert None)} {}) (if (iszero (storage 1 0 7))"
                              " {(setmem (range tmp1 32) (sized 32 (storage 256 0 7))) (setvar tmp3 (add tmp1 (mul 32 (bool tmp2))))}"
                              " {(setmem (range tmp1 " + up + ") (sized " + up + " 0)) (setvar tmp3 (add tmp1 " + up + "))})"
                              " (return (data (sized 32 (add tmp3 (mul -1 tmp1)))))}";
        const Value m = mems(t.c_str()), l = m[m.size() - 2];
        REQUIRE_MESSAGE(l.is(Op::IF, 3), dump_trace(m));
        return last(l[1]) == last(l[2]);
    };
    CHECK(string("32"));
    CHECK(string("33"));
    CHECK(!string("40"));

    // (an array of the storage's length: read where each arm ends)
    const Value len = whole("{(setvar tmp1 (add 256 (mask_shl 3 0 5 (calldataload 4)))) (if (ge 0 (storage 256 0 9)) {(setvar tmp3 (add 32 tmp1))}"
                            " {(setmem (range (add 32 tmp1) (mul 32 (storage 256 0 9))) (calldata_bytes 68 (mul 32 (storage 256 0 9))))"
                            " (setvar tmp3 (add 32 tmp1 (mul 32 (storage 256 0 9))))}) (return (data (sized 32 (add tmp3 (mul -1 tmp1)))))}");
    CHECK_MESSAGE(last(len) == V("(return (sized 32 (add 32 (mul 32 (storage 256 0 9)))))"), dump_trace(len));
}

TEST_CASE("r12 words: an encoder's end of bytes whose test lost a multiple of a word is one end") {
    Fixture fx;
    // `if not (n + 15) % 32: end = p + n + 79 else: <the zeroes>; end = p +
    // floor32(n + 79) + 32`: the length n + 79, its test without the 64
    const auto end = [](const char* rounded) {
        const std::string n = "(calldataload 4)", q = "(calldataload 36)", mod = "(mask_shl 5 0 0 (add 15 " + n + "))", down = std::string("(mask_shl 251 5 0 (add ") + rounded + " " + n + "))";
        const std::string t = "{(setvar tmp1 (mask_shl 16 0 5 " + q + ")) (if (iszero " + mod + ") {(setvar tmp2 (add 79 tmp1 " + n + "))}"
                              " {(setmem (range (add tmp1 " + down + " " + mod + ") (add 32 (mul -1 " + mod + "))) (sized (add 32 (mul -1 " + mod + ")) 0))"
                              " (setvar tmp2 (add 32 tmp1 " + down + "))}) (return (sized 32 (add tmp2 (mul -1 tmp1))))}";
        const Value v = V(t.c_str()), u = simplify::cleanup_conds(v);
        CHECK_MESSAGE(same_runs(v, u), dump_trace(v) << "\n->\n" << dump_trace(u));
        return has_op(u, Op::IF);
    };
    CHECK(!end("79"));
    // (not a multiple: two ends)
    CHECK(end("80"));
}
