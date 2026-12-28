// Round 10: the causes of the three functions round 9 left with more
// references to raw memory than before round 8, each a generic rule.
//
//  - Two names of one read (mem/memory.cpp alias, replace; read_as). The
//    code reads the free pointer twice, `_1 = mem[64]` ... `_2 = mem[64]`,
//    and builds an error at it: words written through `_1`, the length
//    through the word itself, the revert read through `_2`. The state keeps
//    one name per read: the second took the first's place, the write through
//    the word - compared as `_2` - couldn't be told from the pieces placed
//    through `_1` and dropped them, the revert read its buffer raw (0x's
//    isValidOrderSignature, three reverts). The pieces placed through the
//    older name are placed through the newer from there on; a read and a
//    piece, one through the word, the other through its name, are compared
//    with the words as their names, as a write and a piece were.
//  - A read a name holds, in what a read of memory finds (simplify/mems.cpp
//    held_names). A word copied into a buffer from elsewhere - an array's
//    length, `mem[p + 164] = mem[q]` where `_102 = mem[q]` - was, in the
//    call that reads the buffer, a read of the place it was copied from: the
//    backward walk then had to tell that place from every write between the
//    copy and the call, and kept one it couldn't (c00683's `mem[_18 + 132] =
//    0`, the call's own fifth word). The call reads the name.
//  - A write of the bytes its range holds (simplify/mems.cpp, the forward
//    walk's SETMEM; mem/memory.cpp holds, note_read). A frame's words saved
//    before an inner call and written back after it: the copy of a range
//    onto itself while nothing was known of the words (the line rules drop
//    it), `mem[1280] = _50` once the walk knew what they held - a write that
//    changes nothing and that no line dropped (Curve3pool's
//    calc_withdraw_one_coin: 13 words written back unchanged after each
//    inner call). What is known stays as it is past such a write; the line
//    goes where a read left in the trace may have read the bytes since they
//    were written (the first write stays for it), and stays where none did
//    (the first is then the one the backward walk drops) - unless the bytes
//    were there when the arm being walked began (round 11): the first write
//    is before the branch then, the other paths' to read, and this one is
//    the copy.
//  - A word of memory lot 8 left one read (output/ast_passes.cpp ReadInline,
//    output.hpp inline_word_reads). The naming names a word two reads of the
//    trace share - a checked operation's test and the operation -; lot 8
//    folds the test into the operation's call: `_70 = mem[p]`, then `mem[p]
//    = SafeMath.mul(_70, x) / 10**18`. Read in the line, where that line
//    reads it once as an operand of a value; a variable one line read once
//    before lot 8, the trace's own, stays.
//  - A word a loop's test reads that no iteration changes (simplify/vars.cpp,
//    the naming's WHILE) is named before the loop, as the words its setvars
//    read are: the setvars' read was that name's anchor, and is gone where
//    the memory pass knows what the word held there.
//
// Each checked by running the trace before and after in the trace machine on
// random worlds.
#include "r8_support.hpp"

#include "algebra/facts.hpp"
#include "output/output.hpp"

using namespace pan;
using namespace r8;

namespace {

namespace S = pan::simplify;
using mem::MemState;

Value N(i64 x) { return Value::small(x); }
Value R(Value p, i64 n) { return mem::make_range(p, N(n)); }
std::string D(const std::optional<Value>& v) { return v ? dump(*v) : std::string("(none)"); }

// the lines of v (any depth) of the given op
void lines_of(Value v, Op op, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is_expr() && v.op() == op) out.push_back(v);
    for (Value a : v.args()) lines_of(a, op, out);
}

// inline_word_reads on the trace (text: `{...}`), checked by execution - the
// ast before lot 8 the same with one more read of each of tmp1, tmp2, tmp3
// (a check its call folded)
Value inlined(const std::string& text) {
    Value t = V(text.c_str());
    Value before = V(("{(if (lt tmp1 (add tmp2 tmp3)) {(revert None)} {}) " + text.substr(1)).c_str());
    Value u = output::inline_word_reads(t, before);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// a free pointer the walk doesn't know (a loop moved it up from 160)
const char* kMoved = "{(setmem (range 64 32) (sized 32 160))"
                     " (while (lt loop1 (mask_shl 4 0 0 (calldataload 36)))"
                     " {(setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32)))))"
                     " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])";

}  // namespace

TEST_CASE("r10 causes: the pieces placed through a read's older name are placed through its newer one") {
    Fixture fx;
    const Value fmp = V("(mem (range 64 32))");
    const alg::Facts f =
        alg::Facts{}.with_floor(u64(64), N(128)).with_floor(V("tmp1"), N(128)).with_floor(V("tmp2"), N(128));
    {
        MemState st(false, &f);
        st.alias(V("tmp1"), fmp);
        st.write(R(V("(add 36 (mem (range 64 32)))"), 32), N(3));   // through the word
        st.write(R(V("(add 68 tmp1)"), 32), V("tmp5"));             // through its first name
        st.write(R(V("(add 100 tmp1)"), 32), N(4));
        st.alias(V("tmp2"), fmp);                                   // the word read again
        st.write(R(fmp, 32), N(100));                               // a write through the word itself
        // each word where the newer name reads it
        CHECK(D(st.read(R(V("tmp2"), 32))) == "(sized 32 100)");
        CHECK(D(st.read(R(V("(add 36 tmp2)"), 32))) == "(sized 32 3)");
        CHECK(D(st.read(R(V("(add 68 tmp2)"), 32))) == "(sized 32 tmp5)");
        CHECK(D(st.read(R(V("(add 100 tmp2)"), 32))) == "(sized 32 4)");
        // and the buffer whole: the piece placed through the word and those
        // placed through the name, one read
        st.write(R(V("(add 32 tmp2)"), 4), V("(sized 4 0x28006595)"));
        const auto whole = st.read(R(V("(add 32 tmp2)"), 100));
        REQUIRE(whole);
        CHECK_MESSAGE(!whole->has_flags(F_MEM), dump(*whole));
        CHECK(dump(*whole) == "(data (sized 4 671114645) (sized 32 3) (sized 32 tmp5) (sized 32 4))");
    }
    {
        // the older name set again: nothing placed through it is known any
        // more - not what was written through it since the second read
        MemState st(false, &f);
        st.alias(V("tmp1"), fmp);
        st.write(R(V("(add 68 tmp1)"), 32), V("tmp5"));
        st.alias(V("tmp2"), fmp);
        st.forget_name(V("tmp1"));
        CHECK(D(st.read(R(V("(add 68 tmp2)"), 32))) == "(sized 32 tmp5)");
        CHECK(!st.read(R(V("(add 68 tmp1)"), 32)));
    }
}

TEST_CASE("r10 causes: an error built at the free pointer read twice is the revert's data") {
    Fixture fx;
    // 0x's isValidOrderSignature: the pointer read into tmp1, three words
    // written at it, read again into tmp2, the length written through the
    // word, the pointer moved, the selector, the revert read through tmp2
    const std::string text = std::string(kMoved) +
                             " (setvar tmp1 (mem (range 64 32)))"
                             " (setmem (range (add 36 (mem (range 64 32))) 32) (sized 32 3))"
                             " (setmem (range (add 68 tmp1) 32) (sized 32 (calldataload 4)))"
                             " (setmem (range (add 100 tmp1) 32) (sized 32 4))"
                             " (setvar tmp2 (mem (range 64 32)))"
                             " (setmem (range (mem (range 64 32)) 32) (sized 32 100))"
                             " (setmem (range 64 32) (sized 32 (add 132 tmp1)))"
                             " (setmem (range (add 32 tmp2) 4) (sized 4 0x28006595))"
                             " (revert (mem (range (add 32 tmp2) (mem (range tmp2 32)))))}";
    const Value u = mems(text.c_str());
    const Value r = last(u);
    REQUIRE(r.is(Op::REVERT));
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(dump(r) == "(revert (data (sized 4 671114645) (sized 32 3) (sized 32 (calldataload 4)) (sized 32 4)))",
                  dump_trace(u));
}

TEST_CASE("r10 causes: a read a name holds, in what a read of memory finds, is that name") {
    Fixture fx;
    // a buffer at tmp1 (512 or more); tmp2 a word read below it, copied into
    // the buffer as the read itself (cleanup_vars put the variable's read
    // there: nothing between changes it)
    const std::string q = "(mem (range (add 96 (and 224 (calldataload 132))) 32))";
    const std::string at = "{(setvar tmp1 (add 512 (and 4064 (calldataload 100))))"
                           " (setvar tmp2 " + q + ")"
                           " (setmem (range tmp1 4) (sized 4 0xeac6e716))"
                           " (setmem (range (add 4 tmp1) 32) (sized 32 " + q + "))";
    {
        // a call's data
        const Value u = mems((at + " (staticcall 1 (gas 1) caller None (mem (range tmp1 36))) (stop)}").c_str());
        const Value c = find_line(u, Op::STATICCALL);
        REQUIRE(!c.nil());
        CHECK_MESSAGE(!has_op(c, Op::MEM), dump_trace(u));
        CHECK_MESSAGE(dump(c).find("(sized 32 tmp2)") != std::string::npos, dump_trace(u));
    }
    {
        // a word read back where a value stands
        const Value u = mems((at + " (store 256 0 1 (mem (range (add 4 tmp1) 32))) (stop)}").c_str());
        const Value s = find_line(u, Op::STORE);
        REQUIRE(!s.nil());
        CHECK_MESSAGE(dump(s) == "(store 256 0 1 tmp2)", dump_trace(u));
    }
    {
        // the name set again before the read: the read of the place it held
        // (still what the buffer's word is: nothing wrote there)
        const Value u = mems((at + " (setvar tmp2 (calldataload 4))"
                                   " (store 256 0 1 (mem (range (add 4 tmp1) 32))) (store 256 0 2 tmp2) (stop)}")
                                 .c_str());
        const Value s = find_line(u, Op::STORE);
        REQUIRE(!s.nil());
        CHECK_MESSAGE(dump(s).find("tmp2") == std::string::npos, dump_trace(u));
    }
}

TEST_CASE("r10 causes: a write of the bytes its range holds changes nothing") {
    Fixture fx;
    {
        // MemState::holds: that very range, that very value
        MemState st;
        st.write(R(N(1280), 32), V("tmp5"));
        CHECK(st.holds(R(N(1280), 32), V("tmp5")));
        CHECK(st.holds(R(N(1280), 32), V("(sized 32 tmp5)")));
        CHECK(!st.holds(R(N(1280), 32), V("tmp6")));
        CHECK(!st.holds(R(N(1280), 4), V("tmp5")));
        CHECK(!st.holds(R(N(1312), 32), V("tmp5")));
        // (zeroes of memory nothing wrote: no piece - the write would move msize)
        MemState fresh(true);
        CHECK(!fresh.holds(R(N(1280), 32), N(0)));
        // read since it was written? A read that may be of those bytes
        // says so; one elsewhere doesn't; a write of them starts again
        bool read = true;
        CHECK((st.holds(R(N(1280), 32), V("tmp5"), &read) && !read));
        st.note_read(R(N(64), 32));
        CHECK((st.holds(R(N(1280), 32), V("tmp5"), &read) && !read));
        st.note_read(R(V("(add 1280 (and 32 (calldataload 68)))"), 32));
        CHECK((st.holds(R(N(1280), 32), V("tmp5"), &read) && read));
        st.write(R(N(1280), 32), V("tmp5"));
        CHECK((st.holds(R(N(1280), 32), V("tmp5"), &read) && !read));
        // (where two paths meet: read on either)
        {
            MemState a(st), b(st);
            b.note_read(R(N(1280), 32));
            a.meet(b);
            CHECK((a.holds(R(N(1280), 32), V("tmp5"), &read) && read));
        }
        // a write over it: no longer
        st.write(R(N(1290), 4), V("tmp7"));
        CHECK(!st.holds(R(N(1280), 32), V("tmp5")));
    }
    // a frame's word saved, lines that leave it (a read that may be of it:
    // the first write stays), the word written back, read again: the second
    // write gone
    const std::string maybe = "(mem (range (add 1280 (and 32 (calldataload 68))) 32))";   // the word at 1280 or 1312
    const std::string frame = "{(setmem (range 1280 32) (sized 32 (calldataload 4)))"
                              " (setmem (range 1312 32) (sized 32 (calldataload 36)))"
                              " (setvar tmp1 (mem (range 1280 32)))"
                              " (store 256 0 1 " + maybe + ")";
    auto writes_at = [](Value u, i64 at) {
        std::vector<Value> ws;
        lines_of(u, Op::SETMEM, ws);
        u32 n = 0;
        for (Value w : ws) n += w[0].is(Op::RANGE, 2) && w[0][0] == N(at);
        return n;
    };
    {
        const Value u = whole((frame + " (setmem (range 1280 32) (sized 32 tmp1)) (return " + maybe + ")}").c_str());
        CHECK_MESSAGE(writes_at(u, 1280) == 1, dump_trace(u));
        CHECK_MESSAGE(writes_at(u, 1312) == 1, dump_trace(u));
    }
    {
        // the memory pass alone: the write is the copy of its range onto
        // itself, which the line rules drop
        const Value u = mems((frame + " (setmem (range 1280 32) (sized 32 (calldataload 4))) (return " + maybe + ")}").c_str());
        std::vector<Value> ws;
        lines_of(u, Op::SETMEM, ws);
        u32 copies = 0;
        for (Value w : ws) copies += w[1].is(Op::MEM, 1) && w[1][0] == w[0];
        CHECK_MESSAGE(copies == 1, dump_trace(u));
        const Value v = S::simplify_exps(u);
        CHECK_MESSAGE(writes_at(v, 1280) == 1, dump_trace(v));
        CHECK(same_runs(u, v));
    }
    {
        // the word written with something else in between: the write back
        // stays (the first, which nothing reads before the next, goes)
        const Value u = whole((frame + " (setmem (range 1280 32) (sized 32 (calldataload 100)))"
                                       " (store 256 0 2 " + maybe + ")"
                                       " (setmem (range 1280 32) (sized 32 tmp1)) (return " + maybe + ")}")
                                  .c_str());
        CHECK_MESSAGE(writes_at(u, 1280) == 3, dump_trace(u));
    }
    {
        // no read of the word between the two writes: the second stays
        // where it is, the first - overwritten before anything reads it -
        // is the one that goes (the backward walk's)
        const Value u = mems("{(setmem (range 1280 32) (sized 32 (calldataload 4))) (store 256 0 1 5)"
                             " (setmem (range 1280 32) (sized 32 (calldataload 4)))"
                             " (return (mem (range (add 1280 (and 3 (calldataload 68))) 4)))}");   // (4 of the word's bytes)
        REQUIRE_MESSAGE(u.size() == 3, dump_trace(u));
        CHECK_MESSAGE((u[0].is(Op::STORE) && u[1] == V("(setmem (range 1280 32) (sized 32 (calldataload 4)))")), dump_trace(u));
    }
    {
        // (round 11) - but bytes that were there when the arm being walked
        // began: the write that made them is before the branch, and the
        // other path reads them - it stays whatever this arm does, and the
        // write in the arm is the copy (both stayed: a mapping's key and
        // slot written to the scratch words before a test of the slot, and
        // again in the branch that stores it)
        const std::string w = "(setmem (range 1280 32) (sized 32 (calldataload 4)))";
        const std::string text = "{" + w + " (if (calldataload 36) {" + w +
                                 " (return (mem (range (add 1280 (and 3 (calldataload 68))) 4)))}"
                                 " {(return (mem (range (add 1280 (and 3 (calldataload 100))) 4)))})}";
        const Value u = mems(text.c_str());
        std::vector<Value> ws;
        lines_of(u, Op::SETMEM, ws);
        u32 copies = 0;
        for (Value x : ws) copies += x[1].is(Op::MEM, 1) && x[1][0] == x[0];
        CHECK_MESSAGE(copies == 1, dump_trace(u));
        const Value v = S::simplify_exps(u);
        CHECK_MESSAGE(writes_at(v, 1280) == 1, dump_trace(v));
        CHECK_MESSAGE((v.is_list() && v.size() == 2 && v[0] == V(w.c_str())), dump_trace(v));
        CHECK(same_runs(u, v));
        // (bytes two paths each wrote before they met are no one write's:
        // the write in the arm stays, the two before it - which nothing
        // reads before the next write - go, as they did)
        const std::string two = "{(if (calldataload 100) {" + w + "} {" + w + "}) (if (calldataload 36) {" + w +
                                " (return (mem (range (add 1280 (and 3 (calldataload 68))) 4)))}"
                                " {(setmem (range 1280 32) (sized 32 7))"
                                " (return (mem (range (add 1280 (and 3 (calldataload 132))) 4)))})}";
        const Value u2 = mems(two.c_str());
        ws.clear();
        lines_of(u2, Op::SETMEM, ws);
        for (Value x : ws) CHECK_MESSAGE(!(x[1].is(Op::MEM, 1) && x[1][0] == x[0]), dump_trace(u2));
        CHECK_MESSAGE(writes_at(u2, 1280) == 2, dump_trace(u2));
    }
    {
        // where msize is read, the write stays as it is (the rule that
        // drops the copy doesn't apply there: no copy is made)
        const Value u = whole((frame + " (setmem (range 1280 32) (sized 32 tmp1))"
                                       " (return (sized 32 (add msize " + maybe + ")))}")
                                  .c_str());
        std::vector<Value> ws;
        lines_of(u, Op::SETMEM, ws);
        for (Value w : ws) CHECK_MESSAGE(!w[1].is(Op::MEM, 1), dump_trace(u));
    }
}

TEST_CASE("r10 causes: a word of memory lot 8 left one read, the next line's, is read in that line") {
    Fixture fx;
    const std::string init = "{(setmem (range 0 32) (sized 32 (calldataload 4)))"
                             " (setmem (range 32 32) (sized 32 (calldataload 36)))";
    struct Case {
        const char* lines;
        u32 left;  // the SETVARs left
    };
    const Case cases[] = {
        // a write's value (the word it writes read before it), a variable's,
        // a check's, a store's
        {"(setvar tmp1 (mem (range 0 32))) (setmem (range 0 32) (sized 32 (div (mul tmp1 7) 3))) (return (mem (range 0 64)))}", 0},
        {"(setvar tmp1 (mem (range 0 32))) (setvar tmp2 (add tmp1 5)) (return (sized 32 (mul tmp2 tmp2)))}", 1},
        {"(setvar tmp1 (mem (range 0 32))) (if (lt tmp1 5) {(revert None)} {}) (stop)}", 0},
        {"(setvar tmp1 (mem (range 32 32))) (store 256 0 3 (add tmp1 1)) (stop)}", 0},
        // (round 11) - a store as the storage's forms write it (lot 9's
        // `set`: what the text's stores are), its whole value too
        {"(setvar tmp1 (mem (range 32 32))) (set (st 256 (sr 3) 256) (add tmp1 1)) (stop)}", 0},
        {"(setvar tmp1 (mem (range 32 32))) (set (st 256 (sr 3) 256) tmp1) (stop)}", 0},
        // - and a store of the transient storage (its key a place)
        {"(setvar tmp1 (mem (range 32 32))) (tstore 3 (add tmp1 1)) (stop)}", 0},
        {"(setvar tmp1 (mem (range 32 32))) (tstore (and 3 tmp1) 5) (stop)}", 1},
        // two names set before the line that reads each once
        {"(setvar tmp1 (mem (range 0 32))) (setvar tmp2 (mem (range 32 32)))"
         " (setmem (range 64 32) (sized 32 (div tmp1 (add 1 tmp2)))) (return (mem (range 0 96)))}", 0},
        // the whole of what a write stores: the variable written
        {"(setvar tmp1 (mem (range 0 32))) (setmem (range 64 32) (sized 32 tmp1)) (return (mem (range 0 96)))}", 1},
        // read twice by the line, or by another line too
        {"(setvar tmp1 (mem (range 0 32))) (setmem (range 0 32) (sized 32 (mul tmp1 tmp1))) (return (mem (range 0 32)))}", 1},
        {"(setvar tmp1 (mem (range 0 32))) (setmem (range 0 32) (sized 32 (add tmp1 1))) (return (sized 32 tmp1))}", 1},
        // a line between them that isn't such a name's
        {"(setvar tmp1 (mem (range 0 32))) (setmem (range 0 32) (sized 32 9)) (setmem (range 64 32) (sized 32 (add tmp1 1)))"
         " (return (mem (range 0 96)))}", 1},
        // - or that sets a name the word's place reads
        {"(setvar tmp2 (and 32 (calldataload 68))) (setvar tmp1 (mem (range tmp2 32))) (setvar tmp2 (mem (range 0 32)))"
         " (setmem (range 64 32) (sized 32 (add tmp1 tmp2))) (return (mem (range 0 96)))}", 3},
        // in a place, in a hash, in bytes the printer decodes
        {"(setvar tmp1 (mem (range 0 32))) (setmem (range (and 992 tmp1) 32) (sized 32 5)) (return (mem (range 0 64)))}", 1},
        {"(setvar tmp1 (mem (range 0 32))) (setmem (range 64 32) (sized 32 (mem (range (and 32 tmp1) 32)))) (return (mem (range 0 96)))}", 1},
        {"(setvar tmp1 (mem (range 0 32))) (store 256 0 (and 3 tmp1) 5) (stop)}", 1},
        {"(setvar tmp1 (mem (range 0 32))) (set (st 256 (sr (and 3 tmp1)) 256) 5) (stop)}", 1},
        {"(setvar tmp1 (mem (range 0 32))) (setvar tmp2 (sha3 (data (sized 32 tmp1) (sized 32 4)))) (return (sized 32 (mul tmp2 tmp2)))}", 2},
        {"(setvar tmp1 (mem (range 0 32))) (return (sized 32 tmp1))}", 1},
        {"(setvar tmp1 (mem (range 0 32))) (staticcall 1 (gas 1) caller None (sized 32 tmp1)) (stop)}", 1},
        // on the right of an `and`, in a loop's condition, in a branch
        {"(setvar tmp1 (mem (range 0 32))) (if (land (calldataload 68) (lt tmp1 5)) {(revert None)} {}) (stop)}", 1},
        {"(setvar tmp1 (mem (range 0 32))) (while (lt loop1 (and 7 tmp1)) {(continue loopid1 [(setvar loop1 (add 1 loop1))])}"
         " loopid1 [(setvar loop1 0)]) (stop)}", 3},   // (and the loop's two)
        {"(setvar tmp1 (mem (range 0 32))) (if (calldataload 68) {(setmem (range 64 32) (sized 32 (add tmp1 1)))} {})"
         " (return (mem (range 0 96)))}", 1},
        // more bytes than a word, or fewer: not a word's name
        {"(setvar tmp1 (mem (range 0 4))) (setmem (range 64 32) (sized 32 (add tmp1 1))) (return (mem (range 0 96)))}", 1},
    };
    for (const Case& c : cases) {
        const std::string text = init + " " + c.lines;
        INFO(text);
        const Value u = inlined(text);
        CHECK_MESSAGE(count_op(u, Op::SETVAR) == c.left, dump_trace(u));
    }
    // a variable one line read once before lot 8 - the trace's own, set
    // where the code read the word - stays: tmp1 here, where tmp2's check is
    // the one folded
    {
        const std::string head = init + " (setvar tmp1 (mem (range 0 32))) (setmem (range 0 32) (sized 32 (add tmp1 1)))"
                                        " (setvar tmp2 (mem (range 32 32)))";
        const std::string tail = " (store 256 0 1 (add tmp2 1)) (stop)}";
        const Value before = V((head + " (if (lt tmp2 5) {(revert None)} {})" + tail).c_str());
        const Value t = V((head + tail).c_str());
        const Value u = output::inline_word_reads(t, before);
        CHECK(same_runs(t, u));
        std::vector<Value> sets;
        lines_of(u, Op::SETVAR, sets);
        REQUIRE_MESSAGE(sets.size() == 1, dump_trace(u));
        CHECK(sets[0][0] == V("tmp1"));
        // (no call made: the ast as it is)
        CHECK(output::inline_word_reads(t, t) == t);
    }
    // a line that would print past the long line's width with the read in
    // it keeps the variable (240 columns: the naming keeps a line under it);
    // (r12) one that is past it without the read too reads the word itself
    for (const bool longer : {false, true}) {
        std::string sum = longer ? "tmp1" : "(add tmp1 12345)";
        for (int k = 0; k < (longer ? 12 : 11); ++k)
            sum = "(add " + sum + " (mul (calldataload " + std::to_string(4 + 64 * k) + ") (calldataload " +
                  std::to_string(36 + 64 * k) + ")))";
        const std::string wide = init + " (setvar tmp1 (mem (range 0 32))) (setmem (range 64 32) (sized 32 " + sum +
                                 ")) (return (mem (range 0 96)))}";
        INFO(wide);
        const Value u = inlined(wide);
        CHECK_MESSAGE(count_op(u, Op::SETVAR) == (longer ? 0 : 1), dump_trace(u));
        CHECK(output::print_trace(u).find(longer ? "mem[64] = mem[0] + " : "mem[64] = _1 + ") != std::string::npos);
    }
    // (a read of the gas left is the other rewrite's: this one moves none,
    // and reads no word through the line that sets one)
    const std::string gas = init + " (setvar tmp2 (mem (range 0 32))) (setvar tmp1 gas)"
                                   " (setmem (range 64 32) (sized 32 (add tmp1 tmp2))) (return (mem (range 0 96)))}";
    const Value t = V(gas.c_str());
    CHECK(output::inline_word_reads(t, V(("{(setvar tmp9 (add tmp1 tmp2)) " + gas.substr(1)).c_str())) == t);
}

TEST_CASE("r10 causes: a word a loop's test reads that no iteration changes is named before the loop") {
    Fixture fx;
    // the bound read at each test (the rounds put the variable's read there:
    // nothing in the loop changes the word), read again past the loop
    const std::string head = "{(setmem (range 96 32) (sized 32 (calldataload 4)))";
    const std::string tail = " (store 256 0 1 (mem (range 96 32))) (store 256 0 2 (add 1 (mem (range 96 32)))) (stop)}";
    auto loop = [](const std::string& at) {
        return " (while (lt loop1 (and 7 (mem (range 96 32)))) {(setmem (range " + at + " 32) (sized 32 loop1))"
               " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])";
    };
    auto named = [](const std::string& text) {
        Value t = V(text.c_str());
        Vars vars(t);
        Value u = S::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    {
        // writes past the word: one name, set before the loop, for the test
        // and the lines after it
        const Value u = named(head + loop("(add 512 (mul 32 loop1))") + tail);
        const Value w = find_line(u, Op::WHILE);
        REQUIRE(!w.nil());
        CHECK_MESSAGE(!has_op(w[0], Op::MEM), dump_trace(u));
        std::vector<Value> sets;
        lines_of(u, Op::SETVAR, sets);
        u32 words = 0;
        for (Value x : sets) words += x[1] == V("(mem (range 96 32))");
        CHECK_MESSAGE(words == 1, dump_trace(u));
        CHECK_MESSAGE(count_op(u, Op::MEM) == 1, dump_trace(u));
    }
    {
        // a loop that may write the word: its test reads it as it is at
        // each iteration
        const Value u = named(head + loop("(add 64 (mul 32 loop1))") + tail);
        const Value w = find_line(u, Op::WHILE);
        REQUIRE(!w.nil());
        CHECK_MESSAGE(has_op(w[0], Op::MEM), dump_trace(u));
    }
}
