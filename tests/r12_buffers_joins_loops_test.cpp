// Round 12: structs at computed places of memory, past what is written after
// them (simplify/floor.cpp).
//
// Every pass is checked by running the trace before and after in the trace
// machine on random worlds.
#include "r8_support.hpp"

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

Value ret(const std::string& text, Value* whole_trace = nullptr) {
    const Value u = mems(text.c_str());
    if (whole_trace) *whole_trace = u;
    const Value r = last(u);
    REQUIRE(r.is(Op::RETURN));
    return r[0];
}

}  // namespace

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
