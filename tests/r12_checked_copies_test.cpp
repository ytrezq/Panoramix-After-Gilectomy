// Round 12, package 4 (T12, review c00116): a loop that checks each element it
// copies is the loop of its checks, then the copy (loops/checked_copies.cpp).
//
// What a decoder makes of an `address[]` of the calldata, or of what a call
// returned: `require cd[s] == address(cd[s])`, `mem[t] = address(cd[s])`. The
// array is then known in all that reads it. Each rewrite is run before and
// after in the trace machine, elements that pass the check and elements that
// don't; what must not be split - a check that reads what the loop wrote, a
// failure that returns memory, a loop left otherwise - is here too.
#include "r8_support.hpp"

#include "loops/loops.hpp"

using namespace pan;
using namespace r8;

namespace {

const std::string kN = "(and 3 (calldataload 4))";
// the mask of an element: all but its top bit (the random words pass half of the time)
std::string low(const std::string& x) { return "(mask_shl 255 0 0 " + x + ")"; }
std::string check(const std::string& x, const std::string& fail = "(revert None)") {
    return "(if (iszero (eq " + x + " " + low(x) + ")) {" + fail + "} {})";
}
// the elements from the calldata's word at 36 on, to memory at 160
std::string loop(const std::string& body, const std::string& more = "", const std::string& start = "") {
    return " (while (lt loop1 " + kN + ") {" + body + " (continue 1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))"
           " (setvar loop3 (add 32 loop3))" + more + "])} 1 [(setvar loop1 0) (setvar loop2 36) (setvar loop3 160)" + start + "])";
}
const std::string kX = "(calldataload loop2)";
const std::string kSet = " (setmem (range loop3 32) (sized 32 " + low(kX) + ")) ";
// what comes after: the elements read
const std::string kOut = " (return (data (sized 32 loop1) (mem (range 160 96))))}";

// the loops' rewrite, run before and after
Value split(const std::string& text) {
    const Value t = V(text);
    Vars vars(t);
    const Value u = loops::loops_to_setmems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
// the copy's line after a loop that writes nothing; NIL: not split
Value copied(const std::string& text) {
    const Value u = split(text);
    bool loop = false;
    for (Value l : u.args()) {
        if (l.is(Op::SETMEM, 2) && loop) return l;
        loop = (l.is(Op::WHILE, 4) && find_line(l[1], Op::SETMEM).nil()) || (loop && l.is(Op::SETVAR));
    }
    return Value();
}

}  // namespace

TEST_CASE("r12 checked copies: an array of the calldata, each element checked") {
    Fixture fx;
    const Value all = V("(calldata_bytes 36 (mul 32 " + kN + "))"), to = V("(range 160 (mul 32 " + kN + "))");
    // the element stored masked, or as it is; its check before, or after
    for (const std::string& body : {check(kX) + kSet, check(kX) + " (setmem (range loop3 32) (sized 32 " + kX + "))", kSet + check(kX)}) {
        const Value s = copied("{" + loop(body) + kOut);
        REQUIRE_MESSAGE(!s.nil(), body);
        CHECK(s[0] == to);
        CHECK(s[1] == all);
    }
    // the rest of the body in the branch that goes on; the element named
    CHECK(!copied("{(while (lt loop1 " + kN + ") {(if (eq " + kX + " " + low(kX) + ") {" + kSet +
                  " (continue 1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2)) (setvar loop3 (add 32 loop3))])} {(revert None)})}"
                  " 1 [(setvar loop1 0) (setvar loop2 36) (setvar loop3 160)])" + kOut).nil());
    CHECK(!copied("{" + loop("(setvar tmp5 " + kX + ") " + check("tmp5") + " (setmem (range loop3 32) (sized 32 tmp5))") + kOut).nil());
    {
        // the place written is no variable of the loop any more, and what it
        // ends with is still there for what reads it
        const Value u = split("{" + loop(check(kX) + kSet) + " (store 256 0 1 loop3)" + kOut);
        const Value w = find_line(u, Op::WHILE);
        CHECK(w[3].size() == 2);
        Value v;  // (the trace's own, past the loop)
        for (Value l : u.args())
            if (l.is(Op::SETVAR, 2)) v = l;
        REQUIRE(!v.nil());
        CHECK(v[0] == V("loop3"));
        CHECK(alg::sub(v[1], alg::mul(Value::small(32), V(kN))) == Value::small(160));
    }
    // a failure that says why, of no memory
    CHECK(!copied("{" + loop(check(kX, "(revert (data (sized 4 0x12345678) (sized 32 " + kX + ")))") + kSet) + kOut).nil());
}

TEST_CASE("r12 checked copies: an array of memory, apart from where it goes") {
    Fixture fx;
    // the words a copy left at 288, checked, to 160
    const std::string from = "{(setmem (range 288 96) (calldata_bytes 36 96))";
    const auto body = [](const std::string& at) {
        return "(setvar tmp5 (mem (range " + at + " 32))) " + check("tmp5") + " (setmem (range loop3 32) (sized 32 tmp5))";
    };
    const Value s = copied(from + loop(body("(add 252 loop2)")) + kOut);
    REQUIRE(!s.nil());
    CHECK(s[1] == V("(mem (range 288 (mul 32 " + kN + ")))"));
    // (the word the iteration before wrote, 32 bytes back: checked as it was
    // written)
    CHECK(copied(from + loop(body("(add 92 loop2)")) + kOut).nil());
}

TEST_CASE("r12 checked copies: what stays a loop") {
    Fixture fx;
    // no check says that the mask is nothing
    CHECK(copied("{" + loop("(if (eq " + kX + " 7) {(revert None)} {})" + kSet) + kOut).nil());
    // no check at all, a check that ends the run well, one that leaves the loop
    CHECK(copied("{" + loop("(setvar tmp5 " + kX + ")" + kSet + " (store 256 0 1 tmp5)") + kOut).nil());
    CHECK(copied("{" + loop(check(kX, "(return (sized 32 5))") + kSet) + kOut).nil());
    CHECK(copied("{" + loop(check(kX, "(break 1)") + kSet) + kOut).nil());
    // a failure that returns the elements copied so far
    CHECK(copied("{" + loop(check(kX, "(revert (mem (range 160 96)))") + kSet) + kOut).nil());
    // a check of the sum of what is written: the word before
    CHECK(copied("{" + loop("(if (eq (mem (range (add -32 loop3) 32)) 7) {(revert None)} {})" + check(kX) + kSet) + kOut).nil());
    // two writes; another effect
    CHECK(copied("{" + loop(check(kX) + kSet + " (setmem (range (add 320 loop3) 32) (sized 32 5))") + kOut).nil());
    CHECK(copied("{" + loop(check(kX) + kSet + " (log1 None " + kX + ")") + kOut).nil());
    // a place that doesn't move as the source does
    CHECK(copied("{" + loop(check(kX) + " (setmem (range (add loop3 loop3) 32) (sized 32 " + kX + "))") + kOut).nil());
}

TEST_CASE("r12 checked copies: the array read after its loop is the calldata's") {
    Fixture fx;
    const Value t = V("{(setmem (range 64 32) (sized 32 (add 160 (mul 32 " + kN + ")))) (setmem (range 128 32) (sized 32 " + kN + "))" +
                      loop(check(kX) + kSet) + " (log1 (mem (range 128 (add 32 (mul 32 " + kN + ")))) 7) (stop)}");
    const Value u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value l = find_line(u, Op::LOG1), w = find_line(u, Op::WHILE);
    REQUIRE(!l.nil());
    CHECK_MESSAGE(!has_op(l, Op::MEM), dump_trace(u));
    // (the loop keeps what its checks read: not the place written)
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[3].size() <= 2, dump_trace(u));
}
