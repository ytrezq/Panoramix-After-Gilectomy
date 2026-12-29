// Round 11: the bytes a call returned, as the compiler reads them - past the
// join of `if not return_data.size: p = 96 else: <a buffer allocated, the
// length and the data copied in>; p = buffer`, the bytes both arms hold at
// p: the length's word is return_data.size on both paths (the empty bytes'
// slot at 96 is zeroes, return_data.size 0 on that path), the data the
// call's return data (simplify/mems.cpp join_bases).
//
// Each checked by running the trace before and after on random worlds.
#include "r8_support.hpp"

#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

// a call, then the returned bytes at tmp194 (96, or a buffer at the free
// pointer: its length's word, the data after it), then `tail`; `before`
// written before the call
std::string returned(const std::string& before, const std::string& tail) {
    return "{(setmem (range 64 32) (sized 32 128))" + before +
           " (call 1 gas 0xdead 0 None None)"
           " (if (iszero (returndatasize 1))"
           " {(setvar tmp194 96)}"
           " {(setvar tmp133 (mem (range 64 32)))"
           " (setmem (range 64 32) (sized 32 (add 32 tmp133 (mask_shl 251 5 0 (add 31 (returndatasize 1))))))"
           " (setmem (range tmp133 32) (sized 32 (returndatasize 1)))"
           " (setmem (range (add 32 tmp133) (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
           " (setvar tmp194 tmp133)})" +
           tail + "}";
}

// memory zeroes where nothing wrote, as at a function's start (simplify_trace's
// fresh_memory)
struct Fresh {
    Fresh() { simplify::run_flags().fresh = true; }
    ~Fresh() { simplify::run_flags().fresh = false; }
    Fresh(const Fresh&) = delete;
    Fresh& operator=(const Fresh&) = delete;
};

}  // namespace

TEST_CASE("r11 returned bytes: the length's word at the join of the empty bytes and a buffer") {
    Fixture fx;
    Fresh fresh;
    {
        // the word at tmp194: return_data.size on both paths
        const std::string text = returned("", " (return (mem (range tmp194 32)))");
        const Value u = mems(text.c_str());
        const Value r = last(u);
        REQUIRE(r.is(Op::RETURN));
        CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
        CHECK_MESSAGE(r[0] == V("(sized 32 (returndatasize 1))"), dump_trace(u));
    }
    {
        // the data within the length a test past the join bounds: the
        // return data's first 4 bytes (the bytes known at the variable's
        // place, read with the path's tests)
        const std::string text = returned("", " (if (lt (mem (range tmp194 32)) 4) {(revert None)} {})"
                                              " (return (mem (range (add 32 tmp194) 4)))");
        const Value u = mems(text.c_str());
        const Value r = last(u);
        REQUIRE(r.is(Op::RETURN));
        CHECK_MESSAGE(r[0] == V("(returndata_bytes 1 0 4)"), dump_trace(u));
        // (no test: the bytes may not be there - as it was)
        const std::string none = returned("", " (return (mem (range (add 32 tmp194) 4)))");
        const Value w = mems(none.c_str());
        CHECK_MESSAGE(has_op(last(w), Op::MEM), dump_trace(w));
    }
    {
        // (r12) a loop that writes no memory between the join and the read -
        // a power computed by squaring -, its start read there too: the return
        // data's size in both; one that writes memory: the read stays
        const auto loop = [](const std::string& line) {
            return " (while (lt 1 loop0) {" + line + "(continue loopid3 {(setvar loop0 (div loop0 2)) (setvar loop1 (mul loop1 loop1))})}"
                   " loopid3 {(setvar loop0 (mask_shl 6 0 0 (mem (range tmp194 32)))) (setvar loop1 3)})"
                   " (return (data (mem (range tmp194 32)) (sized 32 loop1)))";
        };
        const Value u = mems(returned("", loop("")).c_str());
        const Value w = find_line(u, Op::WHILE);
        REQUIRE(!w.nil());
        CHECK_MESSAGE(!has_op(w[3], Op::MEM), dump_trace(u));
        CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
        const Value v = mems(returned("", loop("(setmem (range (mask_shl 16 0 0 (calldataload loop0)) 32) (sized 32 7)) ")).c_str());
        CHECK_MESSAGE(!has_op(find_line(v, Op::WHILE)[3], Op::MEM), dump_trace(v));
        CHECK_MESSAGE(has_op(last(v), Op::MEM), dump_trace(v));
    }
    {
        // (a write that may be there between the join and the read: what
        // was known of the place is gone)
        const std::string text = returned("", " (setmem (range (and 0xffff (calldataload 4)) 32) (sized 32 7))"
                                              " (return (mem (range tmp194 32)))");
        const Value u = mems(text.c_str());
        CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    }
    {
        // (the empty bytes' slot written before: its word isn't 0 on the
        // first path - r12: each path's own, a name)
        const std::string text = returned(" (setmem (range 96 32) (sized 32 5))", " (return (mem (range tmp194 32)))");
        const Value u = mems(text.c_str());
        CHECK_MESSAGE(set_apart(u, V("5"), V("(returndatasize 1)")), dump_trace(u));
    }
    {
        // (a test that isn't the length's: 0 on one path, whatever the
        // length is, the length on the other)
        std::string text = returned("", " (return (mem (range tmp194 32)))");
        const std::string at = "(iszero (returndatasize 1))";
        text.replace(text.find(at), at.size(), "(iszero (calldataload 4))");
        const Value u = mems(text.c_str());
        CHECK_MESSAGE(set_apart(u, V("0"), V("(returndatasize 1)")), dump_trace(u));
    }
}

// (r12) A loop's variables start before the loop does: what they start from is
// read with the bytes known at the variable's place, as the lines before the loop
// are - not what the loop's lines read, which run again once it wrote.
TEST_CASE("r12 returned bytes: what a loop past the join starts from is read as the lines before it") {
    Fixture fx;
    Fresh fresh;
    const Value u = mems(returned("",
                                  " (setvar tmp7 (mem (range tmp194 32)))"
                                  " (while (lt loop1 (and 3 (calldataload 4)))"
                                  " {(setmem (range 0 32) (sized 32 (mem (range tmp194 32))))"
                                  " (setmem (range (mul 32 (and 7 (calldataload loop1))) 32) (sized 32 5))"
                                  " (continue 1 [(setvar loop1 (add 1 loop1))])}"
                                  " 1 [(setvar loop1 (mem (range tmp194 32)))])"
                                  " (return (sized 32 (add tmp7 loop1)))")
                             .c_str());
    Value loop, before;
    for (Value l : u.args()) {
        if (l.is(Op::WHILE)) loop = l;
        if (l.is(Op::SETVAR, 2) && l[0] == V("tmp7")) before = l;
    }
    REQUIRE(!loop.nil());
    REQUIRE(!before.nil());
    CHECK_MESSAGE(before[1] == V("(returndatasize 1)"), dump_trace(u));
    CHECK_MESSAGE(loop[3] == V("[(setvar loop1 (returndatasize 1))]"), dump_trace(u));
    CHECK_MESSAGE(has_op(loop[1], Op::MEM), dump_trace(u));
}

// What the test makes 0 in an arm is 0 at the arm's end only where the arm
// changes nothing it reads: a slot tested zero then stored in that arm, the
// other arm's buffer holding the slot's word - the word at the variable's
// place is the slot's on one path, the zero of the empty slot at 96 on the
// other, where the slot now holds what was stored.
TEST_CASE("r11 returned bytes: not what the arm's test made zero where the arm changes it") {
    Fixture fx;
    Fresh fresh;
    const auto text = [](const std::string& in_then) {
        return "{(setmem (range 64 32) (sized 32 128))"
               " (if (iszero (storage 256 0 5))"
               " {" + in_then + " (setvar tmp194 96)}"
               " {(setvar tmp133 (mem (range 64 32)))"
               " (setmem (range 64 32) (sized 32 (add 64 tmp133)))"
               " (setmem (range tmp133 32) (sized 32 (storage 256 0 5)))"
               " (setvar tmp194 tmp133)})"
               " (return (mem (range tmp194 32)))}";
    };
    {
        // (the arm leaves the slot as tested: the slot's word on both paths)
        const Value u = mems(text("").c_str());
        const Value r = last(u);
        REQUIRE(r.is(Op::RETURN));
        CHECK_MESSAGE(r[0] == V("(sized 32 (storage 256 0 5))"), dump_trace(u));
    }
    {
        // (the arm stores the slot: the word at 96 is 0, the slot isn't)
        const Value u = mems(text("(store 256 0 5 7)").c_str());
        CHECK_MESSAGE(set_apart(u, V("0"), V("(storage 256 0 5)")), dump_trace(u));
    }
}

// A struct the code decodes from its copy of a `bytes` argument: `mem[160
// len n] = call.data[100 len n]`, the decoder's `require n >=' 160`, then
// its fields read from the copy at constant places - each the calldata's
// word, within the copy by that test (a signed one: at least a constant
// that isn't negative, n isn't negative either - mems.cpp with_signed),
// wherever the variable set to it is read later. Not a word the trace reads
// as a pointer (an offset of the struct), nor bytes that are no word of the
// copy (read one by one: the rounds' to join).
TEST_CASE("r11 returned bytes: a field of a struct decoded from a copy of calldata is the calldata's word") {
    Fixture fx;
    Fresh fresh;
    // (the length a word of 16 bits: a copy the test's machine can make)
    const std::string len = "(and 65535 (calldataload 68))";
    const auto text = [&](const std::string& test, const std::string& more) {
        return "{(setmem (range 128 32) (sized 32 " + len + "))"
               " (setmem (range 160 " + len + ") (calldata_bytes 100 " + len + "))" +
               test +
               " (setvar tmp5 (mem (range 192 32)))" + more +
               " (setmem (range (add 4096 (and 0xffff (calldataload 4))) 32) (sized 32 7))"
               " (log1 (sized 32 tmp5) 7) (stop)}";
    };
    const std::string test = " (if (slt " + len + " 160) {(revert None)} {})";
    auto value_of = [](Value u, const char* name) {
        std::vector<Value> todo{u};
        while (!todo.empty()) {
            const Value v = todo.back();
            todo.pop_back();
            if (v.is(Op::SETVAR, 2) && v[0] == V(name)) return v[1];
            if (v.is_list() || (v.is_expr() && has(v.op(), LINE)))
                for (Value x : v.children()) todo.push_back(x);
        }
        return Value();
    };
    {
        const Value u = mems(text(test, "").c_str());
        CHECK_MESSAGE(value_of(u, "tmp5") == V("(calldataload 132)"), dump_trace(u));
    }
    {
        // (no test of the length: the word may be past the copy - as it was)
        const Value u = mems(text("", "").c_str());
        CHECK_MESSAGE(value_of(u, "tmp5") == V("(mem (range 192 32))"), dump_trace(u));
    }
    {
        // (a word read as a pointer: its name stays the place's)
        const Value u = mems(text(test, " (setvar tmp6 (mem (range 224 32)))"
                                        " (setvar tmp7 (mem (range (add 160 tmp6) 32)))"
                                        " (setmem (range 0 32) (sized 32 tmp7))")
                                 .c_str());
        CHECK_MESSAGE(value_of(u, "tmp6") == V("(mem (range 224 32))"), dump_trace(u));
        CHECK_MESSAGE(value_of(u, "tmp5") == V("(calldataload 132)"), dump_trace(u));
    }
}

