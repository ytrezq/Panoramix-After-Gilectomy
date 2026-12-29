// Round 12: buffers and structs at the places of merge variables, across joins
// and loops (simplify/joined.hpp, mem/memory.hpp MemState::place).
//
// A buffer, a struct, the bytes a call returned that each path makes at a
// place of its own and gives to one variable: past the join every read through
// the variable was raw memory. At `p + k` both paths hold something they know:
// the same bytes (a fact beside the state's pieces), or a word each of its own
// (a name set at the end of each arm); of two variables that keep one
// difference on both paths, one is the other plus it.
//
// Every pass is checked by running the trace before and after in the trace
// machine on random worlds.
#include "r8_support.hpp"

#include "algebra/compare.hpp"
#include "loops/loops.hpp"
#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

struct Fresh {
    Fresh() { simplify::run_flags().fresh = true; }
    ~Fresh() { simplify::run_flags().fresh = false; }
    Fresh(const Fresh&) = delete;
    Fresh& operator=(const Fresh&) = delete;
};

// the SETVARs of `name` in v (any depth)
u32 sets_of(Value v, Value name) {
    if (!(v.is_expr() || v.is_list())) return 0;
    u32 n = v.is(Op::SETVAR, 2) && v[0] == name ? 1 : 0;
    for (Value a : v.args()) n += sets_of(a, name);
    return n;
}

// what the first SETVAR of `name` in v sets it to; NIL without one
Value set_to(Value v, Value name) {
    if (!(v.is_expr() || v.is_list())) return Value();
    if (v.is(Op::SETVAR, 2) && v[0] == name) return v[1];
    for (Value a : v.args())
        if (const Value r = set_to(a, name); !r.nil()) return r;
    return Value();
}

// whether x stands in v (any depth)
bool has_part(Value v, Value x) {
    if (v == x) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (has_part(a, x)) return true;
    return false;
}

// the free pointer at 128; an if whose arms each make a struct at the free
// pointer - the first through a check whose other branch reverts -, 96 bytes
// (its words) or 128 (one word more, before the struct): tmp9 its place
const std::string kPtr = "(setmem (range 64 32) (sized 32 128))";
std::string structs(const std::string& a0, const std::string& a1, const std::string& b0, const std::string& b1,
                    const std::string& more_a = "", const std::string& more_b = "") {
    return " (if (calldataload 4)"
           " {(if (lt (calldataload 36) 5) {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp1)))"
           " (setmem (range tmp1 32) (sized 32 " + a0 + ")) (setmem (range (add 32 tmp1) 32) (sized 32 " + a1 + "))" + more_a +
           " (setvar tmp9 tmp1)} {(revert None)})}"
           " {(setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp2)))"
           " (setmem (range tmp2 32) (sized 32 77))"
           " (setmem (range (add 32 tmp2) 32) (sized 32 " + b0 + ")) (setmem (range (add 64 tmp2) 32) (sized 32 " + b1 + "))" + more_b +
           " (setvar tmp9 (add 32 tmp2))})";
}
Value ret(const std::string& text, Value* whole_trace = nullptr) {
    const Value u = mems(text.c_str());
    if (whole_trace) *whole_trace = u;
    const Value r = last(u);
    REQUIRE(r.is(Op::RETURN));
    return r[0];
}

// a call, then the returned bytes at tmp194 (96, or a buffer at the free
// pointer: its length's word, the data after it), the buffer made behind an
// allocation check
std::string bytes_checked(const std::string& id = "1") {
    return " (call " + id + " gas 0xdead 0 None None)"
           " (if (iszero (returndatasize " + id + "))"
           " {(setvar tmp194 96)}"
           " {(setvar tmp133 (mem (range 64 32)))"
           " (if (gt (add 32 tmp133 (mask_shl 251 5 0 (add 31 (returndatasize " + id + ")))) 0xffffffffffffffff)"
           " {(revert None)}"
           " {(setmem (range 64 32) (sized 32 (add 32 tmp133 (mask_shl 251 5 0 (add 31 (returndatasize " + id + "))))))"
           " (setmem (range tmp133 32) (sized 32 (returndatasize " + id + ")))"
           " (setmem (range (add 32 tmp133) (returndatasize " + id + ")) (returndata_bytes " + id + " 0 (returndatasize " + id + ")))"
           " (setvar tmp194 tmp133)})})";
}

}  // namespace

TEST_CASE("r12 joins: a struct each arm made at a place of its own, the words alike and the words each its own") {
    Fixture fx;
    Fresh fresh;
    // the first word the same on both paths, the second one of each
    Value u;
    const std::string arms = structs("(calldataload 68)", "11", "(calldataload 68)", "(calldataload 100)");
    CHECK_MESSAGE(ret("{" + kPtr + arms + " (return (mem (range tmp9 32)))}", &u) == V("(sized 32 (calldataload 68))"),
                  dump_trace(u));
    // (no name for the word nothing reads)
    CHECK_MESSAGE(count_op(u, Op::SETVAR) <= 4, dump_trace(u));
    const Value r = ret("{" + kPtr + arms + " (return (mem (range (add 32 tmp9) 32)))}", &u);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    REQUIRE(r.is(Op::SIZED, 2));
    REQUIRE(r[1].is_name());
    // (set once in each arm)
    CHECK_MESSAGE(sets_of(u, r[1]) == 2, dump_trace(u));
    // both, as one range (the length of a log's data)
    CHECK_MESSAGE(!has_op(ret("{" + kPtr + arms + " (return (mem (range tmp9 64)))}"), Op::MEM), dump_trace(u));
    // a part of a word
    CHECK_MESSAGE(!has_op(ret("{" + kPtr + arms + " (return (mem (range (add 12 tmp9) 20)))}", &u), Op::MEM), dump_trace(u));
}

TEST_CASE("r12 joins: not what one arm alone knows, nor past a write that may be there") {
    Fixture fx;
    Fresh fresh;
    Value u;
    const std::string read = " (return (mem (range (add 32 tmp9) 32)))}";
    // an arm that writes at a place the calldata says, after its struct
    CHECK_MESSAGE(has_op(ret("{" + kPtr +
                                 structs("1", "11", "2", "12", " (setmem (range (and 1023 (calldataload 132)) 32) (sized 32 7))") +
                                 read,
                             &u),
                         Op::MEM),
                  dump_trace(u));
    // a write past the join at such a place
    CHECK_MESSAGE(has_op(ret("{" + kPtr + structs("1", "11", "2", "12") +
                                 " (setmem (range (and 1023 (calldataload 132)) 32) (sized 32 7))" + read,
                             &u),
                         Op::MEM),
                  dump_trace(u));
    // a write through the variable: that word is what it wrote, the other stays
    const std::string over = " (setmem (range tmp9 32) (sized 32 (calldataload 132)))";
    CHECK_MESSAGE(!has_op(ret("{" + kPtr + structs("1", "11", "2", "12") + over + read, &u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(ret("{" + kPtr + structs("1", "11", "2", "12") + over + " (return (mem (range tmp9 32)))}", &u) ==
                      V("(sized 32 (calldataload 132))"),
                  dump_trace(u));
    // the variable set again: what it held isn't there
    CHECK_MESSAGE(has_op(ret("{" + kPtr + structs("1", "11", "2", "12") + " (setvar tmp9 (calldataload 132))" + read, &u), Op::MEM),
                  dump_trace(u));
}

// What the lines after write at the free pointer is past the buffer each path
// allocated, wherever that is: the struct is there still - where each path moved
// the pointer past it.
TEST_CASE("r12 joins: a struct past what is allocated after it") {
    Fixture fx;
    Fresh fresh;
    const std::string more =
        " (setvar tmp20 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp20)))"
        " (setmem (range tmp20 32) (sized 32 (calldataload 132))) (setmem (range (add 32 tmp20) 32) (sized 32 3))"
        " (setmem (range (add 4 (mem (range 64 32))) 32) (sized 32 9))";
    Value u;
    CHECK_MESSAGE(!has_op(ret("{" + kPtr + structs("1", "11", "2", "12") + more + " (return (mem (range tmp9 64)))}", &u), Op::MEM),
                  dump_trace(u));
    // (the second path leaves the pointer in its struct: the first write past
    // the join is over the struct's second word)
    CHECK_MESSAGE(has_op(ret("{" + kPtr +
                                 structs("1", "11", "2", "12", "", " (setmem (range 64 32) (sized 32 (add 64 tmp2)))") + more +
                                 " (return (mem (range (add 32 tmp9) 32)))}",
                             &u),
                         Op::MEM),
                  dump_trace(u));
    // (the pointer put back before it by a line after)
    CHECK_MESSAGE(has_op(ret("{" + kPtr + structs("1", "11", "2", "12") + " (setmem (range 64 32) (sized 32 (calldataload 132)))" +
                                 " (setvar tmp20 (mem (range 64 32))) (setmem (range (and 1023 tmp20) 32) (sized 32 5))"
                                 " (return (mem (range (add 32 tmp9) 32)))}",
                             &u),
                         Op::MEM),
                  dump_trace(u));
}

TEST_CASE("r12 joins: joins in an arm, and the names one join after the other") {
    Fixture fx;
    Fresh fresh;
    // three structs: the inner join's variable is the outer's, its word's name too
    const std::string inner = structs("1", "11", "2", "12");
    Value u;
    const Value r = ret("{" + kPtr + " (if (calldataload 164) {" + inner +
                            "} {(setvar tmp3 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp3)))"
                            " (setmem (range tmp3 32) (sized 32 3)) (setmem (range (add 32 tmp3) 32) (sized 32 13)) (setvar tmp9 tmp3)})"
                            " (return (mem (range (add 32 tmp9) 32)))}",
                        &u);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    REQUIRE(r.is(Op::SIZED, 2));
    REQUIRE(r[1].is_name());
    CHECK_MESSAGE(sets_of(u, r[1]) == 3, dump_trace(u));
}

TEST_CASE("r12 joins: a word read through the variable an inner join's variable is copied to") {
    Fixture fx;
    Fresh fresh;
    // (the inner join's tmp9 read by nothing but its copy, tmp10)
    Value u;
    const Value r = ret("{" + kPtr + " (if (calldataload 164) {" + structs("1", "11", "2", "12") +
                            " (setvar tmp10 tmp9)}"
                            " {(setvar tmp3 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp3)))"
                            " (setmem (range tmp3 32) (sized 32 3)) (setmem (range (add 32 tmp3) 32) (sized 32 13)) (setvar tmp10 tmp3)})"
                            " (return (mem (range (add 32 tmp10) 32)))}",
                        &u);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
}

TEST_CASE("r12 joins: variables that keep one difference on both paths are one and its shifts") {
    Fixture fx;
    Fresh fresh;
    // an encoding begun in each arm at its own place: its start, its end,
    // its base again; the data from the one to the other
    Value u;
    const Value r = ret("{" + kPtr +
                            " (if (calldataload 4)"
                            " {(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 5)) (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 36)))"
                            " (setvar tmp10 tmp1) (setvar tmp11 tmp1) (setvar tmp12 (add 64 tmp1))}"
                            " {(setmem (range 128 32) (sized 32 (calldataload 68))) (setmem (range 160 32) (sized 32 5)) (setmem (range 192 32) (sized 32 (calldataload 36)))"
                            " (setvar tmp10 160) (setvar tmp11 160) (setvar tmp12 224)})"
                            " (setmem (range tmp12 32) (sized 32 (calldataload 100)))"
                            " (return (mem (range tmp10 (add 32 tmp12 (mul -1 tmp11)))))}",
                        &u);
    CHECK_MESSAGE(r == V("(data (sized 32 5) (sized 32 (calldataload 36)) (sized 32 (calldataload 100)))"), dump_trace(u));
    // (another difference on each path: as it was)
    CHECK_MESSAGE(has_op(ret("{" + kPtr +
                                 " (if (calldataload 4)"
                                 " {(setmem (range 128 32) (sized 32 5)) (setvar tmp10 128) (setvar tmp12 160)}"
                                 " {(setmem (range 160 32) (sized 32 5)) (setmem (range 192 32) (sized 32 6)) (setvar tmp10 160) (setvar tmp12 224)})"
                                 " (return (mem (range tmp10 (add tmp12 (mul -1 tmp10)))))}",
                             &u),
                         Op::MEM),
                  dump_trace(u));
}

// A place in a variable each path sets a number past the free pointer it knows,
// and the pointer read past the if: what is written past the one is read past the
// other (mems.cpp relate).
TEST_CASE("r12 joins: a place past a variable that is a number away from the pointer read after the if") {
    Fixture fx;
    Fresh fresh;
    const std::string word = "(mem (range 64 32))", some = "(mask_shl 5 0 0 (calldataload 68))";
    const auto text = [&](int second) {
        const auto arm = [&](const std::string& p, int k) {
            return "{(setmem (range 64 32) (sized 32 " + p + ")) (setvar tmp9 (add " + std::to_string(k) + " " + word + "))}";
        };
        return "{" + kPtr + " (if (calldataload 4) " + arm("(add 160 (and 4064 (calldataload 36)))", 90) + " " + arm("224", second) + ")"
               " (setvar tmp5 " + word + ") (setmem (range 64 32) (sized 32 (add 512 tmp5)))"
               " (setmem (range (add 7 tmp9 " + some + ") 32) (sized 32 (calldataload 100)))"
               " (return (mem (range (add 97 tmp5 " + some + ") 32)))}";
    };
    Value u;
    CHECK_MESSAGE(ret(text(90), &u) == V("(sized 32 (calldataload 100))"), dump_trace(u));
    // (each its own number away)
    CHECK_MESSAGE(has_op(ret(text(91), &u), Op::MEM), dump_trace(u));
    // a place that is the variable and a length, no number in the sum: past the
    // pointer as well
    const auto reads = [](Value v, Value name, auto& self) -> bool {
        if (v == name) return true;
        if (!(v.is_expr() || v.is_list())) return false;
        for (Value a : v.args())
            if (self(a, name, self)) return true;
        return false;
    };
    for (const int second : {90, 91}) {
        std::string t = text(second);
        t.insert(t.rfind(" (return"), " (setvar tmp6 (add tmp9 " + some + " (mask_shl 6 0 0 (calldataload 132))))");
        t.insert(t.rfind(" (return"), " (setmem (range tmp6 32) (sized 32 1))");
        u = mems(t.c_str());
        const Value place = set_to(u, V("tmp6"));
        REQUIRE(!place.nil());
        CHECK_MESSAGE(reads(place, V("tmp9"), reads) == (second == 91), dump_trace(u));
    }
}

TEST_CASE("r12 joins: the returned bytes made behind an allocation's check") {
    Fixture fx;
    Fresh fresh;
    Value u;
    CHECK_MESSAGE(ret("{" + kPtr + bytes_checked() + " (return (mem (range tmp194 32)))}", &u) == V("(sized 32 (returndatasize 1))"),
                  dump_trace(u));
    // the length and the data, the range a revert bubbles or a call passes on
    CHECK_MESSAGE(ret("{" + kPtr + bytes_checked() + " (return (mem (range tmp194 (add 32 (returndatasize 1)))))}", &u) ==
                      V("(data (sized 32 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"),
                  dump_trace(u));
    // past a write of the free pointer's word: 96 is not below it
    CHECK_MESSAGE(ret("{" + kPtr + bytes_checked() +
                          " (setmem (range 64 32) (sized 32 (add 4096 (and 4064 (calldataload 4))))) (return (mem (range tmp194 32)))}",
                      &u) == V("(sized 32 (returndatasize 1))"),
                  dump_trace(u));
    // a word across the two - the code's own number (a buffer moved by its
    // selector: `length << 32 | first 4 bytes`), left as it reads it
    CHECK_MESSAGE(has_op(ret("{" + kPtr + bytes_checked() + " (return (mem (range (add 4 tmp194) 32)))}", &u), Op::MEM), dump_trace(u));
    // an array element of the data, inside its length by a test
    CHECK_MESSAGE(!has_op(ret("{" + kPtr + bytes_checked() +
                                  " (if (lt (mem (range tmp194 32)) 64) {(revert None)} {})"
                                  " (return (mem (range (add 64 tmp194) 32)))}",
                              &u),
                          Op::MEM),
                  dump_trace(u));
}

// The bytes a call returned known at their merge variable, a check of their
// length past the join still says which arm it was: where none were returned the
// free pointer is where it was (round 6's arm_decision, of the pointer alone).
TEST_CASE("r12 joins: the free pointer of the arm that a check of the returned bytes' length leaves") {
    Fixture fx;
    Fresh fresh;
    const auto text = [](const std::string& check) {
        return "{" + kPtr +
               " (call 1 gas 0xdead 0 None None) (if (iszero (returndatasize 1)) {(setvar tmp9 96)}"
               " {(setmem (range 64 32) (sized 32 (add 160 (mask_shl 251 5 0 (add 31 (returndatasize 1))))))"
               " (setmem (range 128 32) (sized 32 (returndatasize 1))) (setmem (range 160 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
               " (setvar tmp9 128)}) (if " + check + " {(revert None)}"
               " {(setmem (range (mem (range 64 32)) 32) (sized 32 7)) (return (mem (range 64 32)))})}";
    };
    const auto returned = [](const std::string& t, Value& u) {
        u = mems(t.c_str());
        const Value r = find_line(u, Op::RETURN);
        REQUIRE(!r.nil());
        return r[0];
    };
    Value u;
    CHECK_MESSAGE(returned(text("(mem (range tmp9 32))"), u) == V("(sized 32 128)"), dump_trace(u));
    // (the check reads the length itself)
    CHECK_MESSAGE(!has_op(u[u.size() - 1][0], Op::MEM), dump_trace(u));
    // the other way about, and a check that says nothing of it: not known
    CHECK_MESSAGE(has_op(returned(text("(iszero (mem (range tmp9 32)))"), u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(has_op(returned(text("(lt (mem (range tmp9 32)) (calldataload 4))"), u), Op::MEM), dump_trace(u));
}

// A place past a struct at the free pointer that a variable holds over a call (the
// end of an array the struct's code made there, its length a slot the call may
// store): what is written there leaves the struct, whatever the pointer is
// (floor.cpp past_pointer).
TEST_CASE("r12 floors: a variable set to the free pointer and more is past what is below it") {
    Fixture fx;
    Fresh fresh;
    // (the pointer, a value of each path: known by its floor alone)
    const std::string two = "(if (calldataload 4) {(setmem (range 64 32) (sized 32 160))} {(setmem (range 64 32) (sized 32 224))})",
                      word = "(mem (range 64 32))", field = "(range (add 96 " + word + ") 32)",
                      made = " (setmem " + field + " (sized 32 (calldataload 36)))";
    const auto text = [&](const std::string& past, const std::string& before = "") {
        return "{" + two + (before.empty() ? made : "") + " (setvar tmp5 (add " + past + " " + word + " (mul 32 (storage 8 0 7))))" + before +
               " (call 1 gas 0xdead 0 None None) (setmem (range tmp5 32) (returndata_bytes 1 0 32)) (return (mem " + field + "))}";
    };
    Value u;
    CHECK_MESSAGE(ret(text("320"), &u) == V("(sized 32 (calldataload 36))"), dump_trace(u));
    // (the pointer a variable's)
    const std::string held = "(range (add 96 tmp1) 32)";
    CHECK_MESSAGE(ret("{" + two + " (setvar tmp1 " + word + ") (setmem " + held + " (sized 32 (calldataload 36)))"
                          " (setvar tmp5 (add 320 tmp1 (mul 32 (storage 8 0 7)))) (call 1 gas 0xdead 0 None None)"
                          " (setmem (range tmp5 32) (returndata_bytes 1 0 32)) (return (mem " + held + "))}",
                      &u) == V("(sized 32 (calldataload 36))"),
                  dump_trace(u));
    // over the field for some length of the array; the pointer moved since
    CHECK_MESSAGE(has_op(ret(text("64"), &u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(has_op(ret(text("320", " (setmem (range 64 32) (sized 32 (add 128 (mask_shl 5 5 0 (calldataload 68)))))" + made), &u), Op::MEM),
                  dump_trace(u));
}

// A loop after a chain of allocations - each pointer read and moved on, at least
// the one before: what its writes are past is where the chain began, however many
// links there are (gnosis' MockContract, three strings copied one after the
// other in the body of a loop).
TEST_CASE("r12 floors: a loop past a chain of allocations") {
    Fixture fx;
    for (const int n : {2, 7}) {
        std::string text = "{(if (calldataload 36) {(setmem (range 64 32) (sized 32 224))} {(setmem (range 64 32) (sized 32 320))})";
        for (int k = 1; k <= n; ++k) {
            const std::string p = "tmp" + std::to_string(k);
            text += " (setvar " + p + " (mem (range 64 32))) (setmem (range " + p + " 32) (sized 32 " + std::to_string(k) + ")) (setmem (range 64 32) (sized 32 (add 32 " + p + ")))";
        }
        const std::string last = "tmp" + std::to_string(n);
        text += " (while (lt loop0 (mask_shl 3 0 0 (calldataload 68))) {(setmem (range loop1 32) (sized 32 loop0))"
                " (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1 (add 32 loop1))})} loopid1 {(setvar loop0 0) (setvar loop1 (mem (range 64 32)))})"
                " (store 256 0 1 (add (mem (range 64 32)) (mul -1 " + last + "))) (stop)}";
        const Value u = mems(text.c_str());
        CHECK_MESSAGE(simplify::simplify_exp(find_line(u, Op::STORE)[3]) == Value::small(32), dump_trace(u));
    }
}

// A message made at the free pointer before a call, copied past what the call
// returned: where the copy goes is past it whichever path was taken - the word
// at least the variable that read it, in every pass's floors (floor.cpp
// transfer) -, so the loop that copies it is a copy, the revert's text known.
TEST_CASE("r12 floors: a message copied past the bytes a call returned") {
    Fixture fx;
    const std::string word = "(mem (range 64 32))", rds = "(returndatasize 1)";
    const auto text = [&](const std::string& moved) {
        return "{(if (calldataload 4) {(setmem (range 64 32) (sized 32 4096))} {(setmem (range 64 32) (sized 32 8192))})"
               " (setvar tmp1 " + word + ") (setmem (range 64 32) (sized 32 " + moved + ")) (setmem (range tmp1 32) (sized 32 39))"
               " (setmem (range (add 32 tmp1) 39) b\"Address: low-level delegate call failed\") (call 1 gas 0xdead 0 None None)"
               " (if (iszero " + rds + ") {(setvar tmp3 96)} {(setmem (range 64 32) (sized 32 (add 32 " + word + " (mask_shl 251 5 0 (add 31 " + rds +
               "))))) (setmem (range (add 96 tmp1) 32) (sized 32 " + rds + ")) (setmem (range (add 128 tmp1) " + rds + ") (returndata_bytes 1 0 " + rds +
               ")) (setvar tmp3 (add 96 tmp1))})"
               " (setvar tmp2 " + word + ") (setmem (range tmp2 32) (sized 32 39))"
               " (while (lt loop0 (mem (range tmp1 32))) {(setmem (range (add 32 tmp2 loop0) 32) (mem (range (add 32 tmp1 loop0) 32)))"
               " (continue loopid1 {(setvar loop0 (add 32 loop0))})} loopid1 {(setvar loop0 0)}) (return (mem (range (add 32 tmp2) 39)))}";
    };
    Value u = whole(text("(add 96 " + word + ")").c_str());
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // (moved on by less than the message: the copy may be over it)
    u = whole(text("(add 40 " + word + ")").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

// A struct, then ifs whose arms call something and move the pointer they read
// on: each pointer read past them is past the struct still, whichever arms ran
// (floor.cpp pointer_floor in the walk, floor_join with each path's floors) -
// round after round, the pointers of the arm before known by then.
TEST_CASE("r12 floors: a struct made before ifs that allocate, past what is written at the pointer after them") {
    Fixture fx;
    const std::string two = "(if (calldataload 4) {(setmem (range 64 32) (sized 32 160))} {(setmem (range 64 32) (sized 32 224))})",
                      made = " (setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp1)))"
                             " (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 36)))";
    const auto arm = [](const std::string& id, const std::string& tmp, const std::string& moved = "") {
        const std::string rds = "(returndatasize " + id + ")";
        return " (if (calldataload " + std::to_string(36 + 32 * std::stoi(id)) + ") {(setvar " + tmp + " (mem (range 64 32)))"
               " (call " + id + " gas 0xdead 0 None None) (setmem (range " + tmp + " (min 32 " + rds + ")) (returndata_bytes " + id + " 0 (min 32 " + rds + ")))"
               " (setmem (range 64 32) (sized 32 " + (moved.empty() ? "(add " + tmp + " (mask_shl 251 5 0 (add 31 " + rds + ")))" : moved) + "))} {})";
    };
    const std::string read = " (setvar tmp9 (mem (range 64 32))) (setmem (range tmp9 64) (data (sized 32 7) (sized 32 8)))"
                             " (return (mem (range (add 32 tmp1) 32)))}";
    Value u;
    const auto returned = [&](const std::string& ifs) {
        u = whole(("{" + two + made + ifs + read).c_str());
        const Value r = find_line(u, Op::RETURN);
        REQUIRE(!r.nil());
        return r[0];
    };
    CHECK_MESSAGE(returned(arm("1", "tmp2") + arm("2", "tmp3")) == V("(sized 32 (calldataload 36))"), dump_trace(u));
    // an arm that puts the pointer where the calldata says
    CHECK_MESSAGE(has_op(returned(arm("1", "tmp2") + arm("2", "tmp3", "(mask_shl 5 5 0 (calldataload 132))")), Op::MEM), dump_trace(u));
}

// Two paths leave the free pointer past the same buffer, one through a name that
// read it before: past the if the pointer is past the buffer still, each path's
// sum read with what that path says its names are at least (floor.cpp
// floor_join).
TEST_CASE("r12 floors: a pointer one path moved through a name and the other left at a sum") {
    Fixture fx;
    Fresh fresh;
    const std::string n1 = "(mask_shl 251 5 0 (add 31 (and 255 (calldataload 36))))", word = "(mem (range 64 32))",
                      field = "(range (add 128 " + n1 + ") 32)";
    const auto text = [&](const std::string& from) {
        return "{(setmem (range 64 32) (sized 32 (add 160 " + n1 + "))) (setmem " + field + " (sized 32 (calldataload 68)))"
               " (if (calldataload 4) {(setvar tmp1 " + from + ") (setmem (range 64 32) (sized 32 (add tmp1 (and 4064 (calldataload 100)))))}"
               " {(setmem (range 64 32) (sized 32 (add 192 " + n1 + ")))})"
               " (setmem (range " + word + " 32) (sized 32 7)) (return (mem " + field + "))}";
    };
    Value u;
    CHECK_MESSAGE(ret(text(word), &u) == V("(sized 32 (calldataload 68))"), dump_trace(u));
    // (the name a place 64 bytes before the pointer: over the word)
    CHECK_MESSAGE(has_op(ret(text("(add -64 " + word + ")"), &u), Op::MEM), dump_trace(u));
}

// What two paths' pointers share of the lengths of results of calls made before
// the if (floor.cpp fixed_part): the bytes the first call returned, copied at 128,
// stay known past a write at the pointer that each path moved its own way.
TEST_CASE("r12 floors: the returned bytes below the pointer each path moved its own way") {
    Fixture fx;
    Fresh fresh;
    const std::string rds = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))", bytes = "(range 128 (returndatasize 1))";
    const auto text = [&](const std::string& other) {
        return "{(setmem (range 64 32) (sized 32 128)) (call 1 gas 0xdead 0 None None)"
               " (setmem " + bytes + " (returndata_bytes 1 0 (returndatasize 1)))"
               " (if (calldataload 4) {(setmem (range 64 32) (sized 32 (add 192 " + rds + " (and 4064 (calldataload 36)))))}"
               " {(setmem (range 64 32) (sized 32 " + other + "))})"
               " (setmem (range (mem (range 64 32)) 32) (sized 32 7)) (return (mem " + bytes + "))}";
    };
    Value u;
    CHECK_MESSAGE(ret(text("(add 160 " + rds + " (and 992 (calldataload 68)))"), &u) == V("(returndata_bytes 1 0 (returndatasize 1))"),
                  dump_trace(u));
    // (one path's pointer not past them)
    CHECK_MESSAGE(has_op(ret(text("(add 160 (and 992 (calldataload 68)))"), &u), Op::MEM), dump_trace(u));
}

// The place of a message each path makes past the pointer it knows: a variable
// set on two lines has no value for the algebra, and is at least each path's sum
// (floor.cpp scope_of's merged variables) - what is written there, of a length
// no test bounds, leaves the words below.
TEST_CASE("r12 floors: a place each path sets to a sum of lengths") {
    Fixture fx;
    Fresh fresh;
    const std::string n1 = "(mask_shl 251 5 0 (add 31 (and 255 (calldataload 36))))", word = "(mem (range 64 32))";
    const auto text = [&](const std::string& second) {
        return "{(setmem (range 96 32) (sized 32 (calldataload 68))) (if (calldataload 4)"
               " {(setmem (range 64 32) (sized 32 (add 160 " + n1 + "))) (setvar tmp3 (add 32 " + word + "))}"
               " {(setmem (range 64 32) (sized 32 (add 224 " + n1 + "))) (setvar tmp3 " + second + ")})"
               " (setmem (range tmp3 (and 65535 (calldataload 132))) (calldata_bytes 164 (and 65535 (calldataload 132)))) (return (mem (range 96 32)))}";
    };
    Value u;
    CHECK_MESSAGE(ret(text("(add 40 " + word + ")"), &u) == V("(sized 32 (calldataload 68))"), dump_trace(u));
    // (where the calldata says)
    CHECK_MESSAGE(has_op(ret(text("(and 4095 (calldataload 100))"), &u), Op::MEM), dump_trace(u));
}

// The place of a buffer in a variable, the sum it is too long to be written out
// where it is read: what was written at the sum is read through the variable,
// and the other way about (MemState::hold_sum) - while neither changes.
TEST_CASE("r12 places: what lies at a sum, read through the variable that holds it") {
    Fixture fx;
    Fresh fresh;
    const auto len = [](int at) { return "(mask_shl 251 5 0 (add 31 (and 255 (calldataload " + std::to_string(at) + "))))"; };
    const std::string lens = len(36) + " " + len(68) + " " + len(100);
    const auto sum = [&](int k) { return "(add " + std::to_string(k) + " " + lens + ")"; };
    const std::string set = " (setvar tmp5 " + sum(640) + ")";
    Value u;
    // a field written before the variable was set
    CHECK_MESSAGE(ret("{(setmem (range " + sum(676) + " 32) (sized 32 (calldataload 4)))" + set + " (return (mem (range (add 36 tmp5) 32)))}",
                      &u) == V("(sized 32 (calldataload 4))"),
                  dump_trace(u));
    // one written through it, read at the sum; past a write beside it, over it
    const std::string through = "{" + set + " (setmem (range (add 36 tmp5) 32) (sized 32 (calldataload 4)))";
    CHECK_MESSAGE(ret(through + " (return (mem (range " + sum(676) + " 32)))}", &u) == V("(sized 32 (calldataload 4))"), dump_trace(u));
    CHECK_MESSAGE(ret(through + " (setmem (range " + sum(708) + " 32) (sized 32 7)) (return (mem (range (add 36 tmp5) 32)))}", &u) ==
                      V("(sized 32 (calldataload 4))"),
                  dump_trace(u));
    CHECK_MESSAGE(ret(through + " (setmem (range " + sum(692) + " 32) (sized 32 7)) (return (mem (range (add 36 tmp5) 48)))}", &u) ==
                      V("(data (sized 16 (mask_shl 128 128 -128 (calldataload 4))) (sized 32 7))"),
                  dump_trace(u));
    // as many bytes as a word says (it may say none): one range, by its two spellings
    CHECK_MESSAGE(ret("{" + set + " (setmem (range " + sum(640) + " (calldataload 132)) (calldata_bytes 0 (calldataload 132)))"
                          " (return (mem (range tmp5 (calldataload 132))))}",
                      &u) == V("(calldata_bytes 0 (calldataload 132))"),
                  dump_trace(u));
    // the variable set again, a variable of the sum set again: another place
    CHECK_MESSAGE(has_op(ret(through + " (setvar tmp5 (and 4095 (calldataload 132))) (return (mem (range (add 36 tmp5) 32)))}", &u), Op::MEM),
                  dump_trace(u));
    CHECK_MESSAGE(has_op(ret("{(setvar tmp7 (and 4064 (calldataload 132))) (setvar tmp5 (add 640 tmp7 " + lens + "))"
                                 " (setmem (range (add 36 tmp5) 32) (sized 32 (calldataload 4))) (setvar tmp7 (and 4064 (calldataload 164)))"
                                 " (return (mem (range (add 676 tmp7 " + lens + ") 32)))}",
                             &u),
                         Op::MEM),
                  dump_trace(u));
}

// Two places a number apart, past a word no line tests: what the second write
// leaves of the first (memory.cpp by_distance) - a call's selector, its first
// argument written 4 bytes further.
TEST_CASE("r12 places: a number apart, whatever word they are made of") {
    Fixture fx;
    Fresh fresh;
    for (const std::string at : {"(calldataload 36)", "(mask_shl 251 5 0 (add -14 (calldataload 36)))",
                                 "(mask_shl 251 5 0 (add -14 (mask_shl 9 0 0 (calldataload 36))))"}) {
        const auto p = [&](int k, int n) { return "(range (add " + std::to_string(k) + " " + at + ") " + std::to_string(n) + ")"; };
        // (a read that may be of any of them: no write goes)
        const std::string any = "(mem (range (mask_shl 9 0 0 (calldataload 68)) 32))";
        const auto text = [&](int second) {
            return "{(setmem " + p(32, 32) + " (sized 32 0xadeac05200000000000000000000000000000000000000000000000000000000))"
                   " (setmem " + p(second, 32) + " (sized 32 (calldataload 4))) (return (data (mem " + p(32, 4) + ") " + any + "))}";
        };
        Value u;
        Value r = ret(text(36), &u);
        REQUIRE(r.is(Op::DATA));
        CHECK_MESSAGE(r[0] == V("(sized 4 0xadeac052)"), dump_trace(u));
        // (the write 2 bytes before its end)
        r = ret(text(34), &u);
        REQUIRE(r.is(Op::DATA));
        CHECK_MESSAGE(r[0] == V("(data (sized 2 0xadea) (sized 2 (mask_shl 16 240 -240 (calldataload 4))))"), dump_trace(u));
    }
}

// The last 4 bytes of a call's data copied word by word, the rest of the word as
// it is: once they are known, a run of 4 bytes and the 28 that are there - a write
// of the 4 (V3Migrator's approve(token, 0)).
TEST_CASE("r12 places: a word stored in part, its bytes one after the other") {
    Fixture fx;
    Fresh fresh;
    const std::string at = "tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 7)))";
    const auto text = [&](const std::string& bytes, const std::string& read) {
        return "{" + kPtr + " (call 7 gas 0xdead 0 None None) (setvar tmp1 (add 128 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 68))))))"
               " (setmem (range (add 516 " + at + ") 32) (data " + bytes + ")) (return (mem (range " + read + ")))}";
    };
    const std::string rest = "(mem (range (add 520 " + at + ") 28))";
    Value u;
    Value r = ret(text("(sized 4 (calldataload 4)) " + rest, "(add 516 " + at + ") 4"), &u);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    r = ret(text("(mem (range (add 516 " + at + ") 20)) (sized 12 7)", "(add 536 " + at + ") 12"), &u);
    CHECK_MESSAGE(r == V("(sized 12 7)"), dump_trace(u));
    // (other bytes than its own: they are written)
    r = ret(text("(sized 4 (calldataload 4)) (data (mem (range (add 500 " + at + ") 28)))", "(add 520 " + at + ") 28").insert(1, "(setmem (range 700 2000) (calldata_bytes 4 2000)) "), &u);
    CHECK_MESSAGE(!find_line(u, Op::SETMEM).nil(), dump_trace(u));
}

// The end of an encoding's head, 36 past the free pointer on both paths and one
// number past the array each made as well: the bytes from the pointer to it are
// a number, and what they are known (mems.cpp related: a call's data, not the few
// bytes of a selector - short_slices).
TEST_CASE("r12 joins: a call's data from the pointer to a variable each path set past it") {
    Fixture fx;
    Fresh fresh;
    const std::string word = "(mem (range 64 32))";
    const auto arm = [&](const std::string& p, int more, const std::string& a) {
        const std::string at = more ? "(add " + std::to_string(more) + " " + p + ")" : p;
        const auto past = [&](int k) { return "(add " + std::to_string(more + k) + " " + p + ")"; };
        return "{(setvar " + p + " " + word + ") (setmem (range 64 32) (sized 32 " + past(96) + ")) (setmem (range " + at + " 32) (sized 32 2))"
               " (setmem (range " + past(32) + " 32) (sized 32 " + a + ")) (setmem (range " + past(64) + " 32) (sized 32 9))"
               " (setmem (range " + word + " 32) (sized 32 0xac862bfa00000000000000000000000000000000000000000000000000000000))"
               " (setmem (range (add 4 " + word + ") 32) (sized 32 32)) (setvar tmp9 " + at + ") (setvar tmp8 (add 36 " + word + "))}";
    };
    Value u;
    const Value got = ret("{" + kPtr + " (if (calldataload 4) " + arm("tmp1", 0, "(calldataload 36)") + " " + arm("tmp2", 32, "(calldataload 36)") + ")"
                          " (setmem (range (add 36 " + word + ") 32) (sized 32 (mem (range tmp9 32))))"
                          " (setmem (range (add 68 " + word + ") 64) (mem (range (add 32 tmp9) 64)))"
                          " (return (mem (range " + word + " (add 96 tmp8 (mul -1 " + word + ")))))}",
                          &u);
    CHECK_MESSAGE(got == V("(data (sized 4 0xac862bfa) (sized 32 32) (sized 32 2) (sized 32 (calldataload 36)) (sized 32 9))"), dump_trace(u));
}

// c00743's execute(): both paths leave an array, a selector and the offset of the
// encoding each at a place of its own, the free pointer a number past the array;
// a loop then writes the array's words into the encoding. What the paths left is
// known at the places of their merge variable, the call reads at the pointer: the
// same place by what the join says of the two.
TEST_CASE("r12 joins: a call's data at the pointer, a number past what the paths' variable says") {
    Fixture fx;
    Fresh fresh;
    const std::string sel = "0xac862bfa00000000000000000000000000000000000000000000000000000000";
    const auto arm = [&](const std::string& before, const std::string& base, const std::string& offset) {
        const auto at = [&](int k) { return "(add " + std::to_string(k) + " " + base + ")"; };
        return "{" + before + " (setmem (range " + at(0) + " 32) (sized 32 2)) (setmem (range 64 32) (sized 32 " + at(96) + "))"
               " (setmem (range " + at(96) + " 32) (sized 32 " + sel + ")) (setmem (range " + at(100) + " 32) (sized 32 " + offset + "))"
               " (setvar tmp9 " + at(0) + ") (setvar tmp8 " + at(132) + ")}";
    };
    const auto trace = [&](const std::string& offset, const std::string& dest) {
        return "{(setmem (range 64 32) (sized 32 (add 128 (mask_shl 251 5 0 (add 31 (mask_shl 16 0 0 (calldataload 68)))))))"
               " (setvar tmp1 (mem (range 64 32))) (if (calldataload 4) " + arm("", "tmp1", "32") + " " +
               arm("(call 1 gas 0xdead 0 None None) (setvar tmp2 (mem (range 64 32)))",
                   "tmp2 (mask_shl 251 5 0 (add 31 (mask_shl 16 0 0 (returndatasize 1))))", offset) + ")"
               " (setmem (range tmp8 32) (sized 32 (mem (range tmp9 32))))"
               " (while (lt loop5 2)"
               " {(setmem (range loop7 32) (sized 32 (mask_shl 160 0 0 (mem (range loop6 32)))))"
               " (continue loopid1 {(setvar loop5 (add 1 loop5)) (setvar loop6 (add 32 loop6)) (setvar loop7 (add 32 loop7))})}"
               " loopid1 {(setvar loop5 0) (setvar loop6 (add 32 tmp9)) (setvar loop7 " + dest + ")})"
               " (return (mem (range (mem (range 64 32)) 132)))}";
    };
    Value u;
    const Value got = ret(trace("32", "(add 32 tmp8)"), &u);
    REQUIRE_MESSAGE(got.is(Op::DATA), dump_trace(u));
    REQUIRE_MESSAGE(got.size() >= 3, dump_trace(u));
    CHECK_MESSAGE(got[0] == V("(sized 4 0xac862bfa)"), dump_trace(u));
    CHECK_MESSAGE(got[1] == V("(sized 32 32)"), dump_trace(u));
    CHECK_MESSAGE(got[2] == V("(sized 32 2)"), dump_trace(u));
    // not the offset where the second path wrote another one
    const Value other = ret(trace("(calldataload 36)", "(add 32 tmp8)"), &u);
    CHECK_MESSAGE(!has_part(other, V("(sized 32 32)")), dump_trace(u));
    // nor the selector where the loop may write over it
    const Value over = ret(trace("32", "(add tmp8 (mask_shl 16 0 0 (calldataload 100)) -36)"), &u);
    CHECK_MESSAGE(!has_part(over, V("(sized 4 0xac862bfa)")), dump_trace(u));
}

// A variable both paths set to the free pointer, one of them reading a word it
// knows no value of, the other the sum it wrote there: the word past the if is the
// variable - what is written through the one is at the other (checkUpkeep's
// returned struct, c00686).
TEST_CASE("r12 joins: a variable that is the pointer's word on both paths, one of them reading it") {
    Fixture fx;
    Fresh fresh;
    const std::string word = "(mem (range 64 32))";
    const auto text = [&](const std::string& more) {
        return "{" + kPtr + " (if (calldataload 4)"
               " {(if (calldataload 36) {(setmem (range 64 32) (sized 32 224))} {(setmem (range 64 32) (sized 32 320))}) (setvar tmp9 " + word + ")}"
               " {(setvar tmp1 " + word + ") (setmem (range 64 32) (sized 32 (add 96 tmp1))) (setvar tmp9 (add " + more + " tmp1))})"
               " (setmem (range " + word + " 32) (sized 32 (calldataload 68))) (setmem (range (add 32 tmp9) 32) (sized 32 (calldataload 100)))"
               " (return (mem (range " + word + " (add 64 tmp9 (mul -1 " + word + ")))))}";
    };
    Value u;
    Value got = ret(text("96"), &u);
    CHECK_MESSAGE(got == V("(data (sized 32 (calldataload 68)) (sized 32 (calldataload 100)))"), dump_trace(u));
    // (another place than the word's on the second path)
    got = ret(text("128"), &u);
    CHECK_MESSAGE(has_op(got, Op::MEM), dump_trace(u));
}

// The place an encoder's last write is at, a variable set to a length still in
// memory and more, the free pointer that length and less: what the function
// returns is a number of bytes (c00022's array of actions).
TEST_CASE("r12 places: a variable set to a word of memory and more, beside the pointer") {
    Fixture fx;
    Fresh fresh;
    const std::string len = "(mem (range 384 32))", word = "(mem (range 64 32))";
    const auto text = [&](const std::string& between) {
        // (a length whose last bytes the code wrote one of)
        return "{(setmem (range 384 32) (sized 32 5)) (setmem (range (add 412 (mask_shl 2 0 0 (calldataload 36))) 1) (sized 1 1)) (if (lt " + len + " 1000) {} {(revert None)})"
               " (setmem (range 64 32) (sized 32 (add 475 " + len + "))) (setvar loop9 (add 539 " + len + ")) (setmem (range (add 475 " + len + ") 32) (sized 32 (calldataload 4)))"
               " (setmem (range (add 32 (mem (range 64 32))) 32) (sized 32 8)) (setmem (range loop9 32) (sized 32 (calldataload 68)))" + between +
               " (return (mem (range " + word + " (add 32 loop9 (mul -1 " + word + ")))))}";
    };
    Value u;
    const Value got = ret(text(""), &u);
    CHECK_MESSAGE(got == V("(data (sized 32 (calldataload 4)) (sized 32 8) (sized 32 (calldataload 68)))"), dump_trace(u));
    // (the length written since: another distance)
    const Value other = ret(text(" (setmem (range 384 32) (sized 32 (mask_shl 5 0 0 (calldataload 100))))"), &u);
    CHECK_MESSAGE((has_op(other, Op::MEM) || other.size() != 3), dump_trace(u));
}

// An array of one element less than the one a call returned: its length's test says
// that the other has one at least - so that 32 * n bytes from the length word on
// are that word and the elements (c00027's onSwap, its four arrays).
TEST_CASE("r12 places: an array one shorter, its length tested") {
    Fixture fx;
    Fresh fresh;
    const std::string n = "(returndata_bytes 1 32 32)", data = "(calldata_bytes 4 (add -32 (mul 32 " + n + ")))";
    const auto text = [&](const std::string& test) {
        return "{(call 1 gas 0xdead 0 None None) (if " + test + " {} {(revert None)}) (setmem (range 128 32) (sized 32 (add -1 " + n + ")))"
               " (setmem (range 160 (add -32 (mul 32 " + n + "))) " + data + ") (call 2 gas 0xdead 0 None (mem (range 128 (mul 32 " + n + ")))) (stop)}";
    };
    Value u = mems(text("(le (add -1 " + n + ") 0xffffffffffffffff)").c_str());
    const auto sent = [&] {
        Value c;
        for (Value l : u.args())
            if (l.is(Op::CALL) && l[0] == Value::small(2)) c = l;
        return c;
    };
    CHECK_MESSAGE(!has_op(sent(), Op::MEM), dump_trace(u));
    // (n may be 0)
    u = mems(text("(le " + n + " 0xffffffffffffffff)").c_str());
    CHECK_MESSAGE(has_op(sent(), Op::MEM), dump_trace(u));
}

// The same array returned: its length and its elements one range of memory, read
// as the two they are where every test of the path tells it (c00027's
// getScalingFactors). Not other bytes: what their place is made of reads worse.
TEST_CASE("r12 places: an array one shorter, returned") {
    Fixture fx;
    Fresh fresh;
    const std::string n = "(returndata_bytes 1 32 32)";
    const auto left = [&](const std::string& test, const std::string& length) {
        const Value t = V(("{(call 1 gas 0xdead 0 None None) (if " + test + " {} {(revert None)}) (setmem (range 128 32) (sized 32 " + length + "))"
                           " (setmem (range 160 (add -32 (mul 32 " + n + "))) (calldata_bytes 4 (add -32 (mul 32 " + n + "))))"
                           " (return (data (sized 32 32) (mem (range 128 (mul 32 " + n + "))))) }").c_str());
        const Value u = simplify::cleanup_mems(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return has_op(find_line(u, Op::RETURN), Op::MEM);
    };
    const std::string some = "(le (add -1 " + n + ") 0xffffffffffffffff)";
    CHECK(!left(some, "(add -1 " + n + ")"));
    // n may be 0; the word before the elements isn't how many they are
    CHECK(left("(le " + n + " 0xffffffffffffffff)", "(add -1 " + n + ")"));
    CHECK(left(some, "(add 1 " + n + ")"));
}

// The end of an encoding whose length is a word of the storage: `n % 32` is a
// field of it, and the if on it one line as for any other length (round 11's
// align_ifs; c00098's EvidenceSubmitted).
TEST_CASE("r12 joins: the end of an encoding, its length in the storage") {
    Fixture fx;
    const std::string n = "(storage 256 0 7)", floor = "(mask_shl 251 5 0 " + n + ")", at = "(add 160 " + n + ")";
    const Value u = whole(("{(require (lt " + n + " 300)) (setmem (range 64 32) (sized 32 128)) (setmem (range 128 32) (sized 32 " + n + "))"
                           " (setmem (range 160 (mask_shl 251 5 0 (add 31 " + n + "))) (calldata_bytes 68 (mask_shl 251 5 0 (add 31 " + n + "))))"
                           " (if (iszero (storage 5 0 7)) {(setvar tmp9 " + at + ")}"
                           " {(setmem (range " + at + " (add 32 (mul -1 (storage 5 0 7)))) (sized (add 32 (mul -1 (storage 5 0 7))) 0))"
                           " (setvar tmp9 (add 192 " + floor + "))})"
                           " (log1 (mem (range 128 (add -128 tmp9))) 9) (stop)}").c_str());
    CHECK_MESSAGE(find_line(u, Op::IF).nil(), dump_trace(u));
    CHECK_MESSAGE(!has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
}

// The bytes of a loop written out, one at a time from the calldata: their places
// sums in sums until the next pass, and one run of the calldata (memory.cpp
// next_place).
TEST_CASE("r12 places: single bytes of the calldata one after the other") {
    Fixture fx;
    Fresh fresh;
    const auto bytes = [](const std::string& third) {
        const std::string p = "(and 65535 (calldataload 4))";
        return "{(setmem (range 192 1) (calldata_bytes (add 40 0 " + p + ") 1))"
               " (setmem (range (add 192 (add 1 0)) 1) (calldata_bytes (add 40 (add 1 0) " + p + ") 1))"
               " (setmem (range (add 192 (add 1 (add 1 0))) 1) (calldata_bytes (add 40 " + third + " " + p + ") 1))"
               " (return (mem (range 192 3)))}";
    };
    const Value run = V("(calldata_bytes (add 40 0 (and 65535 (calldataload 4))) 3)");
    Value u;
    CHECK_MESSAGE(ret(bytes("(add 1 (add 1 0))"), &u) == run, dump_trace(u));
    CHECK_MESSAGE(ret(bytes("(add 1 (add 2 0))"), &u) != run, dump_trace(u));
}

// A struct a call returned, copied at the free pointer and taken apart into one
// made past it, the copy rounded to whole words: once the size is checked, the
// words of the one are not where the other's go (mems.cpp with_lower_bounds).
TEST_CASE("r12 places: a returned struct taken apart into one past it") {
    Fixture fx;
    Fresh fresh;
    const std::string rds = "(returndatasize 1)", c = "(mask_shl 251 5 0 (add 31 " + rds + "))";
    const auto text = [&](const std::string& p, const std::string& size) {
        const auto past = [&](int k) { return "(add " + std::to_string(k) + " " + p + " " + c + ")"; };
        const auto at = [&](int k) { return "(range (add " + std::to_string(k) + " " + p + ") 32)"; };
        return "{" + kPtr + " (setvar tmp1 (add 128 (mask_shl 251 5 0 (add 31 (and 255 (calldataload 4)))))) (call 1 gas 0xdead 0 None None)"
               " (setmem (range " + p + " (min 96 " + rds + ")) (returndata_bytes 1 0 (min 96 " + rds + ")))"
               " (if (sge " + rds + " " + size + ") {(setmem (range " + past(0) + " 32) (mem " + at(0) + ")) (setmem (range " + past(32) + " 32) (mem " +
               at(32) + ")) (setmem (range " + past(64) + " 32) (mem " + at(64) + ")) (return (mem (range " + past(0) + " 96)))} {(revert None)})}";
    };
    const auto returned = [](const std::string& t, Value& u) {
        u = mems(t.c_str());
        const Value r = find_line(u, Op::RETURN);
        REQUIRE(!r.nil());
        return r[0];
    };
    Value u;
    CHECK_MESSAGE(returned(text("tmp1", "96"), u) == V("(returndata_bytes 1 0 96)"), dump_trace(u));
    CHECK_MESSAGE(returned(text("128", "96"), u) == V("(returndata_bytes 1 0 96)"), dump_trace(u));
    // (checked at least 32 bytes: the second word may be the copy's first)
    CHECK_MESSAGE(has_op(returned(text("tmp1", "32"), u), Op::MEM), dump_trace(u));
}

// A value of a struct the calldata has at an offset, read from the copy the code
// made of it as an ABI decoder checks it - its low bytes against the whole word:
// that word of the calldata's low bytes (memory.cpp low_bytes).
TEST_CASE("r12 places: the low bytes of a word of the calldata read from its copy") {
    Fixture fx;
    Fresh fresh;
    // (q: what the struct is at, small by itself or not)
    const auto text = [](const std::string& at, int n, const std::string& q) {
        return "{(setmem (range 128 64) (calldata_bytes (add 36 " + q + ") 64)) (if (gt (mem (range " + at + " " + std::to_string(n) +
               ")) 9) {(revert None)} {}) (return (sized 32 1))}";
    };
    const std::string p = "(mask_shl 16 0 0 (calldataload 4))";
    const auto tested = [&](const std::string& t, Value& u) {
        u = mems(t.c_str());
        const Value l = find_line(u, Op::IF);
        REQUIRE(!l.nil());
        return l[0][0];
    };
    Value u;
    CHECK_MESSAGE(tested(text("156", 4, p), u) == V(("(mask_shl 32 0 0 (calldataload (add 36 " + p + ")))").c_str()), dump_trace(u));
    CHECK_MESSAGE(tested(text("172", 20, p), u) == V(("(mask_shl 160 0 0 (calldataload (add 68 " + p + ")))").c_str()), dump_trace(u));
    // its first bytes; a word no test bounds
    CHECK_MESSAGE(tested(text("160", 4, p), u) == V(("(mask_shl 32 224 -224 (calldataload (add 68 " + p + ")))").c_str()), dump_trace(u));
    CHECK_MESSAGE(tested(text("156", 4, "(calldataload 4)"), u) != V("(mask_shl 32 0 0 (calldataload (add 36 (calldataload 4))))"), dump_trace(u));
}

// The names a join makes are set at the end of each arm - past the checks the
// code's own variables are set behind (the VM puts the rest of a function in
// the branch that goes on): what those variables are is known past the join as
// before (mems.cpp end_sets) - the end of a buffer less the free pointer.
TEST_CASE("r12 joins: a variable an arm sets behind a check, a join's name set after the check") {
    Fixture fx;
    Fresh fresh;
    const std::string grown = "(add 192 (mask_shl 5 5 0 (calldataload 68)))";
    const auto text = [&](const std::string& read, const std::string& other = "160") {
        return "{" + kPtr + " (if (calldataload 4)"
               " {(if (lt (calldataload 36) 5) {(setmem (range 64 32) (sized 32 " + grown + ")) (setmem (range 160 32) (sized 32 7))"
               " (setvar tmp8 160) (setvar tmp9 " + grown + ")} {(revert None)})}"
               " {(setmem (range 64 32) (sized 32 160)) (setmem (range 128 32) (sized 32 0)) (setvar tmp8 128) (setvar tmp9 " + other + ")})" +
               read + " (store 256 0 5 (add 64 tmp9 (mul -1 (mem (range 64 32))))) (stop)}";
    };
    const std::string read = " (log1 (mem (range tmp8 32)) 7)";  // (7 or 0: a name)
    Value u = mems(text(read).c_str());
    CHECK_MESSAGE(!has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(find_line(u, Op::STORE) == V("(store 256 0 5 64)"), dump_trace(u));
    // (the variable elsewhere on the other path)
    u = mems(text(read, "192").c_str());
    CHECK_MESSAGE(has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
}

// Bytes as many as a word each arm has a value of its own of: the message one
// path got, the empty one of the other (a zero length's word: no bytes).
TEST_CASE("r12 joins: bytes of a length each arm has its own value of") {
    Fixture fx;
    Fresh fresh;
    const std::string len = "(mask_shl 6 0 0 (calldataload 36))", less = "(mask_shl 4 0 0 (calldataload 68))";
    auto text = [&](const std::string& other, const std::string& tail) {
        return "{" + kPtr + " (if (calldataload 4) {" + other + "}"
               " {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp1)))"
               " (setmem (range tmp1 32) (sized 32 " + len + "))"
               " (setmem (range (add 32 tmp1) " + len + ") (calldata_bytes 68 " + len + "))"
               " (setvar tmp9 tmp1)})" + tail + "}";
    };
    const std::string data = " (return (mem (range (add 32 tmp9) (mem (range tmp9 32)))))";
    Value u;
    // the empty bytes; the same bytes, fewer of them
    CHECK_MESSAGE(!has_op(ret(text("(setvar tmp9 96)", data), &u), Op::MEM), dump_trace(u));
    const std::string fewer = "(setmem (range 128 32) (sized 32 " + less + ")) (setmem (range 160 " + less + ") (calldata_bytes 68 " + less +
                              ")) (setvar tmp9 128)";
    CHECK_MESSAGE(!has_op(ret(text(fewer, data), &u), Op::MEM), dump_trace(u));
    // others than those: not known
    const std::string others = "(setmem (range 128 32) (sized 32 " + less + ")) (setmem (range 160 " + less + ") (calldata_bytes 100 " + less +
                               ")) (setvar tmp9 128)";
    CHECK_MESSAGE(has_op(ret(text(others, data), &u), Op::MEM), dump_trace(u));
    // more bytes than the word says
    CHECK_MESSAGE(has_op(ret(text("(setvar tmp9 96)", " (return (mem (range (add 32 tmp9) 40)))"), &u), Op::MEM), dump_trace(u));
    // words of the storage, 32 * k bytes where the variable of one path is 32 * k and
    // the other's 0: k says how many they are, on that path too
    const std::string k = "(mask_shl 3 0 0 (calldataload 36))", many = "(mask_shl 3 0 5 (calldataload 36))";
    u = mems(("{" + kPtr + " (if (calldataload 4) {(setvar tmp8 0) (setvar tmp9 96)} {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 256 tmp1)))"
              " (setmem (range tmp1 32) (sized 32 " + many + ")) (setmem (range (add 32 tmp1) " + many + ") (storage_range 7 " + k + ")) (setvar tmp8 " + many +
              ") (setvar tmp9 tmp1)}) (return (mem (range (add 32 tmp9) tmp8)))}").c_str());
}

TEST_CASE("r12 loops: what is known at a merge variable's place past a loop that doesn't write there") {
    Fixture fx;
    Fresh fresh;
    const std::string arms = structs("(calldataload 68)", "11", "(calldataload 68)", "(calldataload 100)");
    const std::string read = " (return (mem (range (add 32 tmp9) 32)))}";
    auto loop = [](const std::string& body) {
        return " (while (lt loop0 3) {" + body + " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})";
    };
    Value u;
    // a loop that writes the scratch words, one that writes nothing
    CHECK_MESSAGE(!has_op(ret("{" + kPtr + arms + loop(" (setmem (range 0 32) (sized 32 loop0)) (log1 (mem (range 0 32)) 7)") + read, &u), Op::MEM),
                  dump_trace(u));
    // read in the body
    u = mems(("{" + kPtr + arms + loop(" (log1 (mem (range (add 32 tmp9) 32)) 7)") + " (stop)}").c_str());
    {
        const Value log = find_line(u, Op::LOG1);
        REQUIRE(!log.nil());
        CHECK_MESSAGE(!has_op(log, Op::MEM), dump_trace(u));
    }
    // one that writes the word, one that writes where the calldata says, one
    // that moves the variable: not known past them
    CHECK_MESSAGE(has_op(ret("{" + kPtr + arms + loop(" (setmem (range (add 32 tmp9) 32) (sized 32 loop0))") + read, &u), Op::MEM),
                  dump_trace(u));
    CHECK_MESSAGE(has_op(ret("{" + kPtr + arms + loop(" (setmem (range (and 1023 (calldataload 132)) 32) (sized 32 loop0))") + read, &u), Op::MEM),
                  dump_trace(u));
    CHECK_MESSAGE(has_op(ret("{" + kPtr + arms + loop(" (setvar tmp9 (add 32 tmp9))") + read, &u), Op::MEM), dump_trace(u));
}

// A loop that writes past an array, at a place that reads the array's length
// from its word - `mem[idx + mem[64] + mem[p + ceil32(mem[128])]] = ...` -: the
// length and the field are what they were before the loop (mems.cpp
// verified_head), as the pointer is at least what it was.
TEST_CASE("r12 loops: the length of an array, read in the place a loop writes at") {
    Fixture fx;
    Fresh fresh;
    const std::string n = "(mask_shl 8 0 0 (calldataload 36))", up = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const auto text = [&](const std::string& field, const std::string& read) {
        return "{(setmem (range 64 32) (sized 32 (add 192 " + up + "))) (setmem (range 128 32) (sized 32 " + n + "))"
               " (setmem (range (add 160 " + up + ") 32) (sized 32 " + field + "))"
               " (while (lt loop4097 (mask_shl 7 0 0 (calldataload 68)))"
               " {(setmem (range (add loop4097 (mem (range 64 32)) (mem (range (add 160 (mask_shl 251 5 0 (add 31 (mem (range 128 32))))) 32))) 32)"
               " (sized 32 7)) (continue loopid1 {(setvar loop4097 (add 32 loop4097))})} loopid1 {(setvar loop4097 0)})"
               " (return (mem " + read + "))}";
    };
    Value u;
    CHECK_MESSAGE(ret(text("8", "(range 128 32)"), &u) == V(("(sized 32 " + n + ")").c_str()), dump_trace(u));
    CHECK_MESSAGE(ret(text("8", "(range (add 160 " + up + ") 32)"), &u) == V("(sized 32 8)"), dump_trace(u));
    // a field that takes the write back over the array
    CHECK_MESSAGE(has_op(ret(text("(add -64 (mask_shl 5 5 0 (calldataload 100)))", "(range (add 160 " + up + ") 32)"), &u), Op::MEM),
                  dump_trace(u));
}

// Two arrays encoded one after the other from the free pointer, each by a loop
// up to a length read from memory below it: where the first loop's pointer ends
// is known past it - so is how long the data are (vars.cpp: the loop's
// variables' last values).
TEST_CASE("r12 loops: where a loop ends that copies an array, its length in memory") {
    Fixture fx;
    const auto text = [&](const std::string& to) {
        const auto copy = [&](int k, const std::string& len, const std::string& from, const std::string& at) {
            const auto v = [&](int j) { return "loop" + std::to_string(4096 * k + j); };
            return " (while (lt " + v(1) + " " + len + ") {(setmem (range " + v(3) + " 32) (mem (range " + v(2) + " 32)))"
                   " (continue loopid" + std::to_string(k) + " {(setvar " + v(1) + " (add 1 " + v(1) + ")) (setvar " + v(2) + " (add 32 " + v(2) +
                   ")) (setvar " + v(3) + " (add 32 " + v(3) + "))})} loopid" + std::to_string(k) + " {(setvar " + v(1) + " 0) (setvar " + v(2) + " " +
                   from + ") (setvar " + v(3) + " " + at + ")})";
        };
        // (the two arrays: where the calldata's length says the second is)
        const std::string n = "(mask_shl 2 0 0 (calldataload 4))", m = "(mask_shl 2 0 0 (calldataload 36))", b = "(add 160 (mul 32 " + n + "))",
                          p = "(mem (range 64 32))";
        return "{(setmem (range 128 32) (sized 32 " + n + ")) (setmem (range 160 (mul 32 " + n + ")) (calldata_bytes 68 (mul 32 " + n + ")))"
               " (setmem (range " + b + " 32) (sized 32 " + m + ")) (setmem (range (add 32 " + b + ") (mul 32 " + m + ")) (calldata_bytes 196 (mul 32 " + m + ")))"
               // (a write that may be over a length: what each holds is unknown)
               " (setmem (range (mask_shl 4 5 0 (calldataload 292)) 32) (sized 32 3))"
               " (if (calldataload 324) {(setmem (range 64 32) (sized 32 (add 192 (mul 32 " + n + ") (mul 32 " + m + "))))}"
               " {(setmem (range 64 32) (sized 32 (add 256 (mul 32 " + n + ") (mul 32 " + m + "))))})"
               " (setvar tmp1 (mem (range 128 32))) (setmem (range " + to + " 32) (sized 32 tmp1))" +
               copy(1, "(mem (range 128 32))", "160", "(add 32 " + to + ")") + " (setvar tmp2 (mem (range " + b + " 32))) (setmem (range loop4099 32) (sized 32 tmp2))" +
               copy(2, "(mem (range " + b + " 32))", "(add 32 " + b + ")", "(add 32 loop4099)") +
               " (return (mem (range " + p + " (add 32 loop4099 (mul 32 tmp2) (mul -1 " + p + ")))))}";
    };
    const auto loop_var = [](Value v, auto& self) -> bool {
        if (v.is_name(NameKind::LOOP)) return true;
        if (!(v.is_expr() || v.is_list())) return false;
        for (Value a : v.args())
            if (self(a, self)) return true;
        return false;
    };
    const Value u = whole(text("(mem (range 64 32))").c_str());
    CHECK_MESSAGE(!loop_var(find_line(u, Op::RETURN), loop_var), dump_trace(u));
}

// The place a loop writes at was made before it, and the body sets more names
// than have floors at once (floor.cpp with_var_floor): what the place is at
// least, which nothing in the loop changes, holds at every iteration
// (loop_floors_of) though the walk of the body has lost it.
TEST_CASE("r12 loops: a place past a pointer, through a body of many names") {
    Fixture fx;
    Fresh fresh;
    const auto text = [&](int names, const std::string& least) {
        std::string body;
        for (int k = 0; k < names; ++k) {
            const std::string t = "tmp" + std::to_string(100 + k);
            body += " (setvar " + t + " (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 " + t + ")))"
                    " (setmem (range " + t + " 32) (sized 32 " + std::to_string(k) + "))";
        }
        return "{(setmem (range 128 32) (sized 32 (calldataload 36)))"
               " (if (calldataload 4) {(setmem (range 64 32) (sized 32 320))} {(setmem (range 64 32) (sized 32 " + least + "))})"
               " (setvar tmp1 (mem (range 64 32)))"
               " (setmem (range 64 32) (sized 32 (add tmp1 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 68)))))))"
               " (if (calldataload 100) {(setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32)))))} {})"
               " (setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 tmp2)))"
               " (while (lt loop4097 (mask_shl 2 0 0 (calldataload 132))) {(setmem (range tmp2 32) (sized 32 loop4097))" + body +
               " (continue loopid1 {(setvar loop4097 (add 1 loop4097))})}"
               " loopid1 {(setvar loop4097 0)})"
               " (return (mem (range 128 32)))}";
    };
    Value u;
    for (int names : {2, 70}) CHECK_MESSAGE(ret(text(names, "256"), &u) == V("(sized 32 (calldataload 36))"), dump_trace(u));
    // (a pointer below the word on one path)
    CHECK_MESSAGE(has_op(ret(text(70, "96"), &u), Op::MEM), dump_trace(u));
}

// What was written at a place an earlier call's results say - past the
// ceil32(return_data.size) bytes it returned - is there past a loop that
// makes calls of its own: each call's results are its own.
TEST_CASE("r12 loops: a place an earlier call's return data says, past a loop of other calls") {
    Fixture fx;
    Fresh fresh;
    const std::string at = "(add 128 (mask_shl 251 5 0 (add 31 (returndatasize 1))))";
    auto text = [&](const std::string& body, const std::string& more = "") {
        return "{" + kPtr +
               " (call 1 gas 0xdead 0 None None) (setmem (range 128 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
               " (setmem (range 64 32) (sized 32 (add 32 " + at + ")))"
               " (setmem (range " + at + " 32) (sized 32 (calldataload 36)))"
               " (while (lt loop0 3) {" + body + " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})" +
               more + " (return (mem (range " + at + " 32)))}";
    };
    Value u;
    CHECK_MESSAGE(ret(text(" (call 2 gas 0xbeef 0 None None) (log1 (sized 32 (returndatasize 2)) 7)"), &u) ==
                      V("(sized 32 (calldataload 36))"),
                  dump_trace(u));
    // (the loop makes the call itself: what it says is another's then)
    const std::string own = "{" + kPtr +
                            " (while (lt loop0 3) {(call 1 gas 0xdead 0 None None)"
                            " (setmem (range " + at + " 32) (sized 32 (calldataload 36)))"
                            " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                            " (return (mem (range " + at + " 32)))}";
    CHECK_MESSAGE(has_op(ret(own, &u), Op::MEM), dump_trace(u));
    // (a write in the loop at the free pointer, past it: there still)
    CHECK_MESSAGE(ret(text(" (call 2 gas 0xbeef 0 None None) (setmem (range (mem (range 64 32)) 32) (sized 32 (returndatasize 2)))"), &u) ==
                      V("(sized 32 (calldataload 36))"),
                  dump_trace(u));
}

// Arrays a struct points to, filled by a loop through the struct's fields: `p =
// mem[s + 896]`, `mem[p + 32 * i + 32] = x`. In the walk that verifies the
// loop's head p is what the field holds (mems.cpp known_), so the write is in
// its array - the field, the lengths, the other array's place there past it.
TEST_CASE("r12 loops: arrays filled through the fields that point to them") {
    Fixture fx;
    Fresh fresh;
    // (a byte of the calldata: how many words each array has; 32 times it)
    const std::string n = "(mask_shl 8 248 -248 (calldataload 36))", words = "(mask_shl 8 248 -243 (calldataload 36))",
                      s = "(mask_shl 5 5 0 (calldataload 4))", second = "(range (add 1120 " + s + " " + words + ") 32)";
    const auto at = [&](const std::string& k) { return "(range (add " + k + " " + s + ") 32)"; };
    const auto text = [&](const std::string& body, const std::string& read, const std::string& times = "") {
        return "{(setmem (range 64 32) (sized 32 (add 1152 " + s + " (mask_shl 8 248 -242 (calldataload 36))))) (setmem " + at("896") +
               " (sized 32 (add 1088 " + s + "))) (setmem " + at("928") + " (sized 32 (add 1120 " + s + " " + words + "))) (setmem " + at("1088") +
               " (sized 32 " + n + ")) (setmem " + second + " (sized 32 " + n + ")) (while (lt loop0 " + (times.empty() ? n : times) + ") {" + body +
               " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (mem " + read + "))}";
    };
    const auto fill = [&](const std::string& p, const std::string& k, const std::string& value, bool checked = true) {
        return " (setvar " + p + " (mem " + at(k) + "))" + (checked ? " (if (lt loop0 (mem (range " + p + " 32))) {} {(revert None)})" : "") +
               " (setmem (range (add 32 " + p + " (mul 32 loop0)) 32) (sized 32 " + value + "))";
    };
    // (64 bytes allocated at each iteration, their place kept in the second)
    const std::string made = " (setvar tmp3 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp3)))"
                             " (setmem (range tmp3 32) (sized 32 32)) (setmem (range (add 32 tmp3) 32) (sized 32 (calldataload (add 132 loop0))))";
    const std::string body = fill("tmp1", "896", "(calldataload (add 100 loop0))") + made + fill("tmp2", "928", "tmp3");
    Value u;
    for (const std::string& read : {at("896"), at("928"), at("1088")})
        CHECK_MESSAGE(!has_op(ret(text(body, read), &u), Op::MEM), read << "\n" << dump_trace(u));
    // the second's length, past the first's last word: the rounds after
    u = whole(text(body, second).c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // an index the first's length doesn't bound may be over it
    u = whole(text(fill("tmp1", "896", "7", false), second, "(mask_shl 8 0 0 (calldataload 68))").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // a field the loop sets to what a caller says: the write anywhere
    CHECK_MESSAGE(has_op(ret(text(fill("tmp1", "896", "7", false) + " (setmem " + at("896") + " (sized 32 (mask_shl 8 5 0 (calldataload 100))))", at("1088")), &u), Op::MEM),
                  dump_trace(u));
}

// Two shifts of one field of a word, 32 and 64 times it: the first at most the
// second (algebra/ranges.cpp field_at_zero).
TEST_CASE("r12 places: multiples of one field of a word") {
    Fixture fx;
    const auto field = [](int off, int to) { return "(mask_shl 8 " + std::to_string(off) + " " + std::to_string(to - off) + " (calldataload 4))"; };
    const auto le = [&](const std::string& a, const std::string& b) { return alg::le(V(a), V(b), alg::Top::Memory); };
    CHECK(le("(add 96 " + field(248, 5) + ")", "(add 96 " + field(248, 6) + ")") == Tri::True);
    CHECK(le("(add 96 " + field(248, 6) + ")", "(add 96 (mul 64 " + field(248, 0) + "))") == Tri::True);
    CHECK(le("(add 96 " + field(248, 6) + ")", "(add 96 " + field(248, 5) + ")") == Tri::None);
    CHECK(le("(add 96 " + field(240, 5) + ")", "(add 96 " + field(248, 6) + ")") == Tri::None);
}

// Where a loop's pointer ends, past the free pointer: so many words as the
// length its test read from memory, a variable's (mems.cpp loop_rels) - the
// length of what a call is given then.
TEST_CASE("r12 loops: how far a loop's pointer went, by the name of the length it read") {
    Fixture fx;
    // (the length known on neither path: a write that may be there)
    const std::string at = "(add 128 (mask_shl 5 5 0 (calldataload 4)))", len = "(mem (range " + at + " 32))", word = "(mem (range 64 32))";
    const std::string held = " (setvar tmp3 " + len + ") (if (gt tmp3 1000) {(revert None)} {})";
    const auto length = [&](const std::string& name, Value& u, const std::string& more = "", const std::string& after = "") {
        const Value r = ret("{(if (calldataload 164) {(setmem (range 64 32) (sized 32 4096))} {(setmem (range 64 32) (sized 32 8192))})"
                            " (setmem (range " + at + " 32) (sized 32 5)) (setmem (range (add 128 (mask_shl 5 5 0 (calldataload 36))) 32) (sized 32 3))" +
                                name + " (while (lt loop1 " + len +
                                ") {(setmem (range loop0 32) (sized 32 (calldataload (add 68 (mul 32 loop1)))))" + more +
                                " (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 (add 32 " + word +
                                ")) (setvar loop1 0)})" + after + " (return (mem (range " + word + " (add loop0 (mul -1 " + word + ")))))}",
                            &u);
        REQUIRE(r.is(Op::MEM, 1));
        return r[0][1];
    };
    Value u;
    CHECK_MESSAGE(length(held, u) == V("(add 32 (mul 32 tmp3))"), dump_trace(u));
    // no variable holds it; one the loop sets, one set again after
    CHECK_MESSAGE(has_op(length("", u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(has_op(length(held, u, " (setvar tmp3 7)"), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(has_op(length(held, u, "", " (setvar tmp3 7)"), Op::MEM), dump_trace(u));
}

// A slot's word copied into a struct at the free pointer, read past a call that may
// store the slot: what it was before the call (c00646's event of a stake).
TEST_CASE("r12 snapshots: a slot's word in a struct, past a call") {
    Fixture fx;
    Value u;
    const Value got = ret("{" + kPtr + " (setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp1)))"
                          " (setmem (range tmp1 32) (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 6)))))"
                          " (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 36))) (call 1 gas 0xdead 0 None (sized 32 5))"
                          " (return (mem (range tmp1 64)))}", &u);
    CHECK_MESSAGE(!has_op(got, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(got, Op::STORAGE), dump_trace(u));
}

// A local the code keeps at a constant place, a number computed from a slot (a
// message's hash, its nonce in it), read past the store that moves the slot on:
// the word as it was before, a name set there.
TEST_CASE("r12 snapshots: a word computed from a slot, kept at a constant place, past a store of the slot") {
    Fixture fx;
    Fresh fresh;
    const std::string word = "(sized 32 (add 7 (storage 256 0 5)))", store = " (store 256 0 5 (calldataload 4))";
    Value u;
    const Value r = ret("{(setmem (range 160 32) " + word + ")" + store + " (return (mem (range 160 32)))}", &u);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    REQUIRE(r.is(Op::SIZED, 2));
    CHECK_MESSAGE(r[1].is_name(), dump_trace(u));
    CHECK_MESSAGE(sets_of(u, r[1]) == 1, dump_trace(u));
    // (another slot's store changes nothing: the word itself)
    CHECK_MESSAGE(ret("{(setmem (range 160 32) " + word + ") (store 256 0 6 (calldataload 4)) (return (mem (range 160 32)))}", &u) == V(word.c_str()),
                  dump_trace(u));
    // no name for a word a hash reads, nor for a pointer's
    u = mems(("{(setmem (range 0 32) " + word + ")" + store + " (return (sized 32 (sha3 (mem (range 0 32)))))}").c_str());
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    u = mems(("{(setmem (range 64 32) (sized 32 (add 128 (and 992 (storage 256 0 5)))))" + store +
              " (setmem (range (mem (range 64 32)) 32) (sized 32 1)) (return (mem (range (mem (range 64 32)) 32)))}")
                 .c_str());
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
}

// A word of what a call returned - an offset in it, a length -, checked below
// 2^64 before a position reads it, is below it at every position where the call
// runs once: a place past it doesn't wrap around to the words below (the
// calldata's words have been so: simplify_trace's small words).
TEST_CASE("r12 small words: what a call that runs once returned, checked before a position reads it") {
    Fixture fx;
    const std::string rd = "(returndata_bytes 1 0 32)", call = " (call 1 gas 0xdead 0 None None)",
                      kept = "(setmem (range 128 32) (sized 32 (calldataload 36)))",
                      past = " (setmem (range (add 160 " + rd + ") 32) (sized 32 7))", ret = " (return (mem (range 128 32)))";
    auto checked = [&](const std::string& before, const std::string& after) {
        return "{" + kept + before + " (if (le " + rd + " 0xffffffffffffffff) {" + after + ret + "} {(revert None)})}";
    };
    auto returned = [](const std::string& text, Value& u) {
        u = whole(text.c_str());
        const Value r = find_line(u, Op::RETURN);
        REQUIRE(!r.nil());
        return r[0];
    };
    Value u;
    CHECK_MESSAGE(returned(checked(call, past), u) == V("(sized 32 (calldataload 36))"), dump_trace(u));
    // the call made in either branch of an if: one of them runs
    CHECK_MESSAGE(returned(checked(" (if (calldataload 4) {" + call + "} {(call 1 gas 0xbeef 0 None None)})", past), u) ==
                      V("(sized 32 (calldataload 36))"),
                  dump_trace(u));
    // no check; the call made again past the check
    CHECK_MESSAGE(has_op(returned("{" + kept + call + past + ret + "}", u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(has_op(returned(checked(call, " (call 1 gas 0xbeef 0 None None)" + past), u), Op::MEM), dump_trace(u));
    // A position that reads it before its check: on the path that returns the check
    // held, so that write was past 160 as well. (Where it doesn't hold, the write is
    // at a place no gas pays for: the machine can't run it - exhausted -, the trace
    // without it reverts at the check. Nothing to compare there.)
    const Value t = V(checked(call + past, past).c_str());
    u = simplify::simplify_trace(t);
    CHECK_MESSAGE(find_line(u, Op::RETURN)[0] == V("(sized 32 (calldataload 36))"), dump_trace(u));
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    int ran = 0;
    for (int s = 0; s < 32; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Exhausted) {
            CHECK_MESSAGE(b.status == exec::Status::Revert, "world " << s << ": " << show(b));
            continue;
        }
        ++ran;
        CHECK_MESSAGE((a.status == b.status && a.data == b.data && w1.effects == w2.effects), "world " << s << ": " << show(a) << " vs " << show(b));
    }
    CHECK(ran > 0);
}

// The same word read back from the buffer the returned bytes were copied to: a
// word of memory until the memory pass reads it as what the call returned, its
// check then a check of that.
TEST_CASE("r12 small words: a word a pass reads back from memory, checked there") {
    Fixture fx;
    const auto text = [](const std::string& check) {
        return "{(call 1 gas 0xdead 0 None None) (setmem (range 128 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
               " (if (slt (returndatasize 1) 32) {(revert None)} {}) (setvar tmp1 (mem (range 128 32)))" + check +
               " (setmem (range 96 32) (sized 32 (calldataload 36))) (setmem (range (add 160 tmp1) 32) (sized 32 7))"
               " (return (mem (range 96 32)))}";
    };
    Value u = whole(text(" (if (gt tmp1 0xffffffffffffffff) {(revert None)} {})").c_str());
    Value r = find_line(u, Op::RETURN);
    REQUIRE(!r.nil());
    CHECK_MESSAGE(r[0] == V("(sized 32 (calldataload 36))"), dump_trace(u));
    // (the word, a word of the call's now, small: no write at a place that may
    // be anywhere)
    CHECK_MESSAGE(!has_op(find_line(u, Op::SETMEM), Op::MEM), dump_trace(u));
}

// The error each arm builds at the free pointer, where one of them had moved it,
// the revert past the join of a length that is a number: in each arm, its text
// known (IPOR's removeAsset).
TEST_CASE("r12 joins: a revert of a number of bytes at the pointer an arm moved, in each arm") {
    Fixture fx;
    const auto error = [](int at, const std::string& text) {
        return " (setmem (range " + std::to_string(at) + " 32) (sized 32 0x08c379a000000000000000000000000000000000000000000000000000000000))"
               " (setmem (range " + std::to_string(at + 4) + " 32) (sized 32 32)) (setmem (range " + std::to_string(at + 36) + " 32) (sized 32 8))"
               " (setmem (range " + std::to_string(at + 68) + " 32) (sized 32 " + text + "))";
    };
    const Value u = whole(("{(setmem (range 64 32) (sized 32 192)) (if (calldataload 4) {(setmem (range 64 32) (sized 32 256))" +
                           error(256, "0x49504f525f323030000000000000000000000000000000000000000000000000") + "} {" +
                           error(192, "0x49504f525f303030000000000000000000000000000000000000000000000000") +
                           "}) (revert (mem (range (mem (range 64 32)) 100)))}").c_str());
    u32 reverts = 0;
    const auto look = [&](auto&& self, Value v) -> void {
        if (!(v.is_expr() || v.is_list())) return;
        if (v.is(Op::REVERT)) {
            ++reverts;
            CHECK_MESSAGE(!has_op(v, Op::MEM), dump_trace(u));
        }
        for (Value a : v.args()) self(self, a);
    };
    look(look, u);
    CHECK_MESSAGE(reverts == 2, dump_trace(u));
}

// The code of two checks' ends shared: the text of the error a number each arm
// sets, one revert past the join - each arm's says its own (conds.cpp
// sink_numbers).
TEST_CASE("r12 joins: a revert whose text each arm sets, in each arm") {
    Fixture fx;
    const auto text = [](const std::string& a, const std::string& b, const std::string& tail = "") {
        return "{(if (calldataload 4) {(if (calldataload 36) {(setvar tmp8 1)} {(setvar tmp8 (calldataload 68))})"
               " (if tmp8 {(stop)} {(setvar tmp7 " + a + ")})} {(setvar tmp7 " + b + ")})" + tail +
               " (revert (data (sized 4 0x08c379a0) (sized 32 32) (sized 32 2) (sized 32 (add 1 tmp7))))}";
    };
    const std::string kA = "0x3832000000000000000000000000000000000000000000000000000000000000",
                      kB = "0x3737000000000000000000000000000000000000000000000000000000000000";
    const auto aligned = [](const std::string& s) {
        const Value t = V(s), u = simplify::align_ifs(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    Value u = aligned(text(kA, kB));
    CHECK_MESSAGE(count_op(u, Op::REVERT) == 2, dump_trace(u));
    CHECK_MESSAGE(last(u).is(Op::IF), dump_trace(u));
    const auto reads_name = [](Value v, auto& self) -> bool {
        if (v.is_name(NameKind::TMP)) return true;
        if (!(v.is_expr() || v.is_list())) return false;
        for (Value a : v.args())
            if (self(a, self)) return true;
        return false;
    };
    CHECK_MESSAGE(!reads_name(find_line(u, Op::REVERT), reads_name), dump_trace(u));
    // a word that isn't a number in one arm, one number in both, one the
    // lines past the join set: as it was
    CHECK(count_op(aligned(text(kA, "(calldataload 100)")), Op::REVERT) == 1);
    CHECK(count_op(aligned(text(kA, kA)), Op::REVERT) == 1);
    CHECK(count_op(aligned(text(kA, kB, " (setvar tmp7 (calldataload 100))")), Op::REVERT) == 1);
    // an arm that ends with an if whose branches leave a number each: in each of
    // the three, a pass for each if; not in five
    const auto at = [](int k) { return "(calldataload " + std::to_string(4 + 32 * k) + ")"; };
    const auto pick = [&](int k, const std::string& a, const std::string& b) { return "(if " + at(k) + " {" + a + "} {" + b + "})"; };
    const auto leaves = [](int k) { return "(setvar tmp7 " + std::to_string(1000 + k) + ")"; };
    const std::string end = " (revert (data (sized 4 0x08c379a0) (sized 32 tmp7)))}";
    const auto passes = [&](const std::string& s) {
        Value t = V(s.c_str());
        for (int k = 0; k < 4; ++k) {
            const Value n = simplify::align_ifs(t);
            CHECK_MESSAGE(same_runs(t, n), dump_trace(t) << "\n->\n" << dump_trace(n));
            t = n;
        }
        return t;
    };
    u = passes("{" + pick(0, pick(1, leaves(1), pick(2, "(stop)", "") + " " + leaves(2)), leaves(3)) + end);
    CHECK_MESSAGE(count_op(u, Op::REVERT) == 3, dump_trace(u));
    const auto each_revert = [&](Value v, auto& self) -> bool {
        if (v.is(Op::REVERT)) return reads_name(v, reads_name);
        if (!(v.is_expr() || v.is_list())) return false;
        for (Value a : v.args())
            if (self(a, self)) return true;
        return false;
    };
    CHECK_MESSAGE(!each_revert(u, each_revert), dump_trace(u));
    u = passes("{" + pick(0, pick(1, leaves(1), pick(2, leaves(2), pick(3, leaves(3), leaves(4)))), leaves(5)) + end);
    CHECK_MESSAGE(count_op(u, Op::REVERT) == 1, dump_trace(u));
}

// An encoding whose head has a word in two parts - the low byte of a word read at
// a pointer, the zeroes before it -: whole, `uint8(mem[p + 160])`, where the
// place is a pointer's and a number (passes.cpp regroup_head), its array found.
TEST_CASE("r12 places: an encoding's word in two parts, read at a pointer") {
    Fixture fx;
    const auto text = [](const std::string& at) {
        return "{(setvar tmp5 (mem (range 64 32))) (setmem (range (add 160 tmp5) 32) (sized 32 (calldataload 36)))"
               " (return (data (sized 32 64) (sized 31 0) (mem (range " + at + " 1)) (sized 32 2) (sized 2 0x1234) (sized 30 0)))}";
    };
    const auto read = [](const std::string& s) {
        const Value t = V(s.c_str()), u = simplify::postprocess_exps(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return has_op(u, Op::ARR);
    };
    // (a length that is a word of memory nothing knows)
    CHECK(read("{(setmem (range (mask_shl 4 5 0 (calldataload 4)) 32) (sized 32 2)) (return (data (sized 32 64) (sized 32 (calldataload 36))"
               " (mem (range 256 32)) (calldata_bytes 68 (mem (range 256 32))) (sized (add (mul -1 (mem (range 256 32)))"
               " (mask_shl 251 5 0 (add 31 (mem (range 256 32))))) 0)))}"));
    CHECK(read(text("(add 191 tmp5)")));
    // (a place that may be one of the first bytes of memory: at the pointer
    // itself, or past a word no line tests, where it may have wrapped)
    CHECK(!read(text("tmp5")));
    CHECK(!read(text("(add 191 (calldataload 68))")));
}

// The last 4 bytes of a call's data, an amount that is a sum: written with the 28
// bytes that follow them, as they are, the write of the 4 (PairFlash's transfer:
// every write of its function stayed for that read).
TEST_CASE("r12 places: the bytes kept beside a sum moved up") {
    Fixture fx;
    const std::string up = "0x100000000000000000000000000000000000000000000000000000000";
    const auto line = [&](const std::string& more, const std::string& kept) {
        return "(setmem (range (add 420 tmp5) 32) (sized 32 (or (add (mul " + up + " (calldataload 4)) " + more + ") " + kept + ")))";
    };
    const std::string kept = "(mem (range (add 424 tmp5) 28))", sum = "(mul " + up + " (calldataload 36))";
    const auto split = [](const std::string& l) { return mem::split_setmem(V(l.c_str())).size(); };
    CHECK(split(line(sum, kept)) == 2);
    // (a term that has bits below: no field)
    CHECK(split(line("(calldataload 36)", kept)) == 1);
    // the first bytes of a word kept and the others cleared: a write of these (the
    // end of a call's data made of words, c00569)
    {
        const Value t = V(("{(setvar tmp5 (mem (range 64 32))) (setmem (range (add 36 tmp5) 32) (sized 32 (calldataload 4)))"
                           " (setmem (range (add 64 tmp5) 32) (sized 32 (mul " + up + " (mem (range (add 64 tmp5) 4)))))"
                           " (return (mem (range (add 36 tmp5) 60)))}").c_str());
        const Value r = simplify::cleanup_mems(t);
        CHECK_MESSAGE(same_runs(t, r), dump_trace(t) << "\n->\n" << dump_trace(r));
        CHECK_MESSAGE(find_line(r, Op::RETURN)[0] == V("(data (sized 32 (calldataload 4)) (sized 28 0))"), dump_trace(r));
    }
    // so no write of the function is left for the bytes the line reads over itself
    Value u;
    CHECK_MESSAGE(ret("{(setvar tmp5 (mem (range 64 32))) (setmem (range (add 388 tmp5) 32) (sized 32 7)) " + line(sum, kept) +
                          " (return (mem (range (add 420 tmp5) 4)))}",
                      &u) == V("(sized 4 (mask_shl 32 0 0 (add (calldataload 4) (calldataload 36))))"),
                  dump_trace(u));
    CHECK_MESSAGE(!has_op(u, Op::SETMEM), dump_trace(u));
}

// An id made of a hash's bytes and one of its own, in a buffer: stored, one value,
// not the fields of a struct (c00551's list of upkeeps). Bytes of two places are.
TEST_CASE("r12 places: a buffer's word stored, some of its bytes known") {
    Fixture fx;
    const auto split = [](const std::string& low) {
        const Value l = V(("(store 256 0 5 (or (mul 0x10000000000000000000000000000000000 (mem (range (add 352 tmp2) 15)))"
                           " (mask_shl 128 0 0 (mem (range " + low + " 16)))))").c_str());
        return mem::split_store(l).size();
    };
    CHECK(split("(add 368 tmp2)") == 1);
    CHECK(split("(add 384 tmp2)") > 1);
    // the same of the hash itself, its type set where it was; a word that isn't
    // a hash: a struct copied, a field of it changed
    const auto store = [](const std::string& word, const std::string& low) {
        const Value l = V(("(store 256 0 5 (or (mask_shl 32 224 0 " + word + ") (mask_shl 8 0 128 (calldataload 100)) (mask_shl 128 0 " + low + " " + word + ")))").c_str());
        return mem::split_store(l).size();
    };
    CHECK(store("(sha3 (sized 32 (calldataload 4)))", "0") == 1);
    CHECK(store("(calldataload 4)", "0") > 1);
    const std::vector<std::pair<Value, Value>> held{{V("tmp7"), V("(sha3 (mem (range 128 64)))")}, {V("tmp8"), V("(storage 256 0 9)")}};
    alg::set_variables(held, {});
    CHECK(store("tmp7", "0") == 1);
    CHECK(store("tmp8", "0") > 1);
    alg::clear_variables();
}

// The zeroes after a string, up to the next word, which is where the string ends
// for some lengths: known past the write of that word (c00753's key, a hash of
// two strings).
TEST_CASE("r12 places: the padding before a word right past it") {
    Fixture fx;
    const std::string n = "(calldataload (add 4 (calldataload 4)))", up = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const auto text = [&](const std::string& next) {
        return "{(if (gt " + n + " 0xffffffffffffffff) {(revert None)} {}) (setmem (range 480 " + n + ") (calldata_bytes (add 36 (calldataload 4)) " + n + "))"
               " (setmem (range (add 480 " + n + ") 32) (sized 32 0)) (setmem (range " + next + " 32) (sized 32 (calldataload 36)))"
               " (return (mem (range 480 (add 32 " + up + "))))}";
    };
    CHECK_MESSAGE(!has_op(whole(text("(add 480 " + up + ")").c_str()), Op::MEM), dump_trace(whole(text("(add 480 " + up + ")").c_str())));
    // (a word that may be before the string's end)
    CHECK(has_op(whole(text("(add 480 (mask_shl 16 0 0 (calldataload 68)))").c_str()), Op::MEM));
}

// A field of a struct holding what a slot held: known past a store that may be the
// slot's, or that adds to it - named before it (c00646's event, c00667's amount).
TEST_CASE("r12 snapshots: a struct's word before a store that may be its slot's") {
    Fixture fx;
    const std::string slot = "(add 1 (mul 3 (calldataload 4)) (sha3 (sized 32 6)))", read = "(storage 256 0 " + slot + ")";
    const auto text = [&](const std::string& store) {
        return "{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 128 tmp1) 32) (sized 32 " + read + ")) " + store +
               " (log0 (mem (range (add 128 tmp1) 32))) (stop)}";
    };
    for (const std::string& store : {std::string("(store 256 0 (calldataload 36) 1)"), "(store 256 0 " + slot + " (add 5 " + read + "))"}) {
        const Value u = mems(text(store).c_str());
        const Value l = find_line(u, Op::LOG0);
        CHECK_MESSAGE((!has_op(l, Op::MEM) && !has_op(l, Op::STORAGE)), dump_trace(u));
    }
    // (another slot: the slot still)
    const Value u = mems(text("(store 256 0 2 1)").c_str());
    CHECK_MESSAGE(has_part(find_line(u, Op::LOG0), V(read.c_str())), dump_trace(u));
}

// A word each path of an if wrote where the free pointer it moved points, with a
// value of its own (c00137's vote, open or not, the first word of what the function
// returns): a name each sets, no memory past the join.
TEST_CASE("r12 joins: a word past the pointer that each path moved") {
    Fixture fx;
    const std::string up = "(mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36))))", word = "(mem (range 64 32))";
    const auto text = [&](const std::string& at_a, const std::string& at_b, const std::string& after) {
        return "{(setmem (range 64 32) (sized 32 128)) (if (calldataload 4)"
               " {(setmem (range 64 32) (sized 32 (add 416 " + up + "))) (setmem (range (add " + at_a + " " + up + ") 32) (sized 32 1))}"
               " {(setmem (range 64 32) (sized 32 (add 352 " + up + "))) (setmem (range (add " + at_b + " " + up + ") 32) (sized 32 (calldataload 68)))})" + after +
               " (setvar tmp5 " + word + ") (return (data (mem (range (add 32 tmp5) 32)) (sized 32 9)))}";
    };
    Value r = find_line(whole(text("448", "384", "").c_str()), Op::RETURN);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(r));
    // (at places as far from each path's pointer as 32 and 0; written since)
    r = find_line(whole(text("448", "352", "").c_str()), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
    r = find_line(whole(text("448", "384", " (setmem (range (mask_shl 16 0 0 (calldataload 100)) 32) (sized 32 (calldataload 132)))").c_str()), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
}

// A slot of a mapping in a mapping isn't one of another's own: a hash is hashed where
// the other has a small number. A list's length read from its slot is what memory has
// of it past a loop that clears `consumers[list[i]][id]` (c00004).
TEST_CASE("r12 loops: a slot's word in memory past stores into a nested mapping" * doctest::skip(!simplify::kNestedSlots)) {
    Fixture fx;
    Fresh fresh;
    const auto slot = [](const std::string& key, const std::string& of) { return "(sha3 (sized 32 " + key + ") (sized 32 " + of + "))"; };
    const auto apart = [&](const std::string& a, const std::string& b) {
        return simplify::storage_may_alias(V(("(storage 256 0 " + a + ")").c_str()), V(("(storage 256 0 " + b + ")").c_str()));
    };
    const std::string id = "(calldataload 4)", who = "(calldataload 36)", nested = slot(id, slot(who, "4"));
    CHECK(apart(nested, "(add 2 " + slot(id, "5") + ")") == Tri::False);
    CHECK(apart(nested, slot(id, slot(who, "6"))) == Tri::False);
    CHECK(apart(nested, slot(id, slot("caller", "4"))) == Tri::None);
    CHECK(apart(slot(id, who), slot(id, "5")) == Tri::None);
    CHECK(apart(slot(id, "tmp3"), slot(id, "5")) == Tri::None);
    {
        const Value t = V(("{(setvar tmp3 " + slot(who, "4") + ") (stop)}").c_str());
        Vars vars(t);
        CHECK(apart(slot(id, "tmp3"), slot(id, "5")) == Tri::False);
    }
    const auto loop = [&](const std::string& cleared) {
        const std::string n = "(storage 256 0 (add 2 " + slot(id, "5") + "))";
        const Value u = mems(("{(setmem (range 128 32) (sized 32 " + n + ")) (while (lt loop1 (mem (range 128 32))) {(if (lt loop1 (mem (range 128 32))) {(store 256 0 " +
                              slot(id, slot("(calldataload (add 68 (mul 32 loop1)))", cleared)) +
                              " 0) (continue loopid1 {(setvar loop1 (add 1 loop1))})} {(revert (sized 32 50))})} loopid1 {(setvar loop1 0)})"
                              " (return (data (mem (range 128 32))))}").c_str());
        return has_op(u, Op::MEM);
    };
    CHECK(!loop("4"));
    // (a mapping at what may be the list's own place)
    CHECK(loop("(calldataload 36)"));
}

// A word of a struct that one path writes two bytes of, the others as they were: a
// name both paths give its value, as where each wrote it whole (c00785's ltv, its
// value in the event and the call after).
TEST_CASE("r12 joins: a word one path holds in parts") {
    Fixture fx;
    Fresh fresh;
    const std::string word = "(returndata_bytes 1 0 32)";
    const auto left = [&](const std::string& written, const std::string& there = "{}") {
        const Value t = V(("{(call 1 gas 0xdead 0 None None) (setvar tmp4 (add 128 (mask_shl 251 5 0 (add 31 (returndatasize 1)))))"
                           " (setmem (range tmp4 32) (sized 32 " + word + ")) (if (calldataload 4) {(store 256 0 1 5) " + written + "} " + there + ")"
                           " (return (data (mem (range tmp4 32)) (mem (range (add 32 tmp4) 32)))) }").c_str());
        const Value u = simplify::cleanup_mems(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return find_line(u, Op::RETURN)[0][0].has_flags(F_MEM);
    };
    CHECK(!left("(setmem (range (add 30 tmp4) 2) (sized 2 0))"));
    CHECK(!left("(setmem (range tmp4 4) (sized 4 (calldataload 36))) (setmem (range (add 30 tmp4) 2) (sized 2 0))"));
    // (each path in parts of its own: neither has the word whole)
    CHECK(left("(setmem (range (add 30 tmp4) 2) (sized 2 0))", "{(setmem (range tmp4 1) (sized 1 7))}"));
    // a write that goes on past the word
    CHECK(left("(setmem (range (add 31 tmp4) 2) (sized 2 0))"));
}

// A library's copy of n >= 32 bytes: the first word, then the rest, from a copy of the
// calldata whose place there no test bounds (Wyvern's order). The bytes hashed are the
// calldata's on both paths.
TEST_CASE("r12 places: a copy that goes on past its first word") {
    Fixture fx;
    const std::string n = "(mask_shl 7 0 0 (calldataload 4))", from = "(add 36 (calldataload 36))";
    const auto text = [&](const std::string& first, const std::string& rest) {
        return "{(setmem (range 128 " + n + ") (calldata_bytes " + from + " " + n + ")) (if (lt " + n + " 32) {(setmem (range 512 " + n + ") (mem (range 128 " + n +
               ")))} {(setmem (range 512 32) (mem (range " + first + " 32))) (setmem (range 544 (add -32 " + n + ")) (mem (range " + rest + " (add -32 " + n +
               "))))}) (return (data (sized 32 (sha3 (mem (range 512 " + n + "))))))}";
    };
    Value r = find_line(whole(text("128", "160").c_str()), Op::RETURN);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(r));
    // the word of another place; the rest from a byte further
    r = find_line(whole(text("129", "160").c_str()), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
    r = find_line(whole(text("128", "161").c_str()), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
}

// A copy byte by byte whose loop is tested where its lines end (cETH's error text,
// `while True: assert s < 24; mem[p + s + 96 len 1] = mem[p + s + 32 len 1]; if s +
// 1 < 24: s = s + 1, continue`): a line, the index past it its last iteration's.
TEST_CASE("r12 loops: a copy tested where its lines end") {
    Fixture fx;
    const auto text = [](const std::string& first, const std::string& last, const std::string& step = "1", const std::string& start = "0") {
        return "{(setmem (range 128 32) (sized 32 (calldataload 4))) (setmem (range 160 32) (sized 32 (calldataload 36)))"
               " (while (bool 1) {" + first + " (setmem (range (add 224 loop1) 1) (mem (range (add 128 loop1) 1)))"
               " (if " + last + " {(continue loopid1 {(setvar loop1 (add " + step + " loop1))})} {})} loopid1 {(setvar loop1 " + start + ")})"
               " (return (data (mem (range 224 32)) (sized 32 loop1)))}";
    };
    const std::string check = "(if (ge loop1 24) {(revert None)} {})";
    const auto lines = [](const std::string& t) {
        const Value v = V(t.c_str()), u = loops::loops_to_setmems(v);
        CHECK_MESSAGE(same_runs(v, u), dump_trace(v) << "\n->\n" << dump_trace(u));
        return u;
    };
    Value u = lines(text(check, "(lt (add 1 loop1) 24)"));
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    CHECK_MESSAGE(set_to(u, V("loop1")) == Value::small(23), dump_trace(u));
    // (the test's other way round; no check)
    CHECK(!has_op(lines(text("", "(iszero (ge (add 1 loop1) 24))")), Op::WHILE));
    // (a test that fails where the loop starts: one iteration all the same; a check of its own)
    CHECK(has_op(lines(text("", "(lt (add 1 loop1) 24)", "1", "30")), Op::WHILE));
    CHECK(has_op(lines(text("(if (ge loop1 23) {(revert None)} {})", "(lt (add 1 loop1) 24)")), Op::WHILE));
}

// A pointer that a variable holds, and the buffer it is the start of, past a loop
// that fills it with more words than a summary has places for: the head's
// hypotheses know the variable first, so that what lies at the word and what lies
// past the variable are both kept (c00534's array of structs, whose returned bytes
// were `mem[mem[64]]` and `mem[mem[64] + 64 len 2112 * n + _307 - mem[64]]`). The
// pointer is any word past 128: a loop moved it before.
TEST_CASE("r12 places: a pointer a variable holds, past a loop of many writes") {
    Fixture fx;
    const auto text = [](const std::string& first) {
        std::string words;
        for (int k = 0; k < 34; ++k)
            words += " (setmem (range (add " + std::to_string(32 * k) + " loop2) 32) (mem (range (add " + std::to_string(32 * k) + " tmp394) 32)))";
        const std::string n = "(mask_shl 8 0 0 (calldataload 4))", word = "(mem (range 64 32))";
        return "{(setmem (range 64 32) (sized 32 128)) (while (lt loop9 (mask_shl 8 0 0 (calldataload 132))) {(setmem (range 64 32) (sized 32 (add 64 " + word + ")))"
               " (continue loopid9 {(setvar loop9 (add 1 loop9))})} loopid9 {(setvar loop9 0)}) (setvar tmp307 " + word + ")"
               " (setmem (range 64 32) (sized 32 (add 96 tmp307))) (setvar tmp308 " + word + ")"
               " (setmem (range " + word + " 32) (sized 32 32)) (setmem (range (add 32 tmp308) 32) (sized 32 " + n + "))"
               " (while (lt loop1 " + n + ") {(setvar tmp394 (mem (range loop3 32)))" + words +
               " (continue loopid1 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add 1088 loop2)) (setvar loop3 (add 32 loop3))})} loopid1"
               " {(setvar loop1 0) (setvar loop2 " + first + ") (setvar loop3 (add 128 (mask_shl 6 5 0 (calldataload 36))))})"
               " (return (data (mem (range " + word + " 32)) (mem (range (add 32 " + word + ") 32))"
               " (mem (range (add 64 " + word + ") (add tmp308 (mul -1 " + word + ") (mul 1088 " + n + "))))))}";
    };
    Value r = find_line(whole(text("(add 64 tmp308)").c_str()), Op::RETURN);
    CHECK_MESSAGE((has_part(r, V("(sized 32 32)")) && has_part(r, V("(sized 32 (mask_shl 8 0 0 (calldataload 4)))"))), dump_trace(r));
    // (a loop that may write below the buffer: neither)
    r = find_line(whole(text("(add 64 (mask_shl 8 0 0 (calldataload 68)))").c_str()), Op::RETURN);
    CHECK_MESSAGE((!has_part(r, V("(sized 32 32)")) && !has_part(r, V("(sized 32 (mask_shl 8 0 0 (calldataload 4)))"))), dump_trace(r));
}
