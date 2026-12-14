// Round 8: the references to raw memory the text is left with - what the
// passes after the joins, the loop heads and the copies (r8_join_names,
// r8_loop_heads, r8_copy_tails) do for them.
//
//  - A word of a buffer read twice or more where a value stands - a test, an
//    operand - is a variable set to it once, read by name (simplify/vars.cpp
//    place_words, the naming's last pass): the rounds put a variable's read
//    of memory where the variable is read wherever the floors show the word
//    unchanged (so that the memory pass may read through it on a path that
//    knows more), and the floors the joins now keep show it more often -
//    Safe's execTransaction read `mem[ceil32(signatures.length) + 672]` five
//    times where it had `_19`. A loop's bound read from memory is named
//    before the loop when no iteration changes it.
//  - A join inside an arm left the word a name: the join of that arm with
//    the other uses it, the other arm set to its word - not one more name
//    set to the first at every level of a chain of ifs (0x's fillOrder:
//    `_47 = _46`, `_48 = _47`, ... for the order's status).
//  - The name of a join is set where its word is written, when that word is
//    a value computed there (simplify/mems.cpp named_at_writes): the lines
//    after the write read the name, not the value written out again.
//    (A hash of memory written to a word and held by two lines or more is
//    read from the word - hash_fold, the walk after the rounds: pinned on
//    the text that showed it, tests/readability/expect/52_memory_refs.txt.)
//  - A word copied into a buffer from elsewhere, between bytes not known,
//    is read with them unless it counts the bytes after it (mem/memory.cpp
//    read_as): one read of memory, not three - but an array's length before
//    its elements stays the word the return is decoded by.
//  - Where two arms leave the free pointer with floors that can't be
//    ordered, the floor past them is what their fixed parts share
//    (simplify/floor.cpp floor_join, shared_fixed) - `2 * ceil32(n)`, which
//    the algebra writes as one shifted mask, sharing `ceil32(n)` with the
//    other arm's.
//
// (The user's bytecode, the round's reason - no reference to raw memory left
// in its text: r7_user_bytecode_test.cpp.)
//
// Each pass is checked by running the trace before and after in the trace
// machine on random worlds.
#include "r8_support.hpp"

#include "simplify/floor.hpp"

using namespace pan;
using namespace r8;

namespace {

namespace S = pan::simplify;

// the SETVARs in v (any depth) whose value is a name: `_a = _b`
u32 name_copies(Value v) {
    if (!(v.is_expr() || v.is_list())) return 0;
    u32 n = v.is(Op::SETVAR, 2) && v[1].is_name() ? 1 : 0;
    for (Value a : v.args()) n += name_copies(a);
    return n;
}

// the names v's SETVARs set (any depth), each once
void set_names(Value v, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is(Op::SETVAR, 2) && std::find(out.begin(), out.end(), v[0]) == out.end()) out.push_back(v[0]);
    for (Value a : v.args()) set_names(a, out);
}

// name_values on the trace, checked by execution
Value named(const std::string& text) {
    Value t = V(text.c_str());
    Vars vars(t);
    Value u = S::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the first IF of a trace (NIL: none)
Value first_if(Value t) {
    for (Value l : t.args())
        if (l.is(Op::IF)) return l;
    return Value();
}
// the index in list of its first line of op whose value reads `inside` (-1: none)
int index_of(Value list, Op op, Op inside) {
    for (u32 i = 0; i < list.size(); ++i)
        if (list[i].is(op) && has_op(list[i], inside)) return int(i);
    return -1;
}

// a place that isn't a constant: 512 past a byte of the calldata
const std::string P = "(add 512 (mask_shl 8 0 0 (calldataload 4)))";
const std::string W = "(mem (range " + P + " 32))";

}  // namespace

TEST_CASE("r8 memory refs: a buffer's word two lines read where a value stands is a variable set once") {
    Fixture fx;
    // the word read by two lines: one name, set before the first
    Value u = named("{(store 256 0 1 " + W + ") (store 256 0 2 (add 1 " + W + ")) (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 1, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
    CHECK_MESSAGE((u.size() > 0 && u[0].is(Op::SETVAR, 2) && u[0][1] == V(W.c_str())), dump_trace(u));
    // read once: no name
    u = named("{(store 256 0 1 " + W + ") (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    // a write that may be anywhere between the two reads: two reads (the
    // second isn't the first's value)
    u = named("{(store 256 0 1 " + W + ") (setmem (range (and 8160 (calldataload 36)) 32) (sized 32 7))"
              " (store 256 0 2 (add 1 " + W + ")) (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::MEM) == 2, dump_trace(u));
    // a loop's bound and a line past it: named before the loop, which
    // writes no memory
    u = named("{(while (lt loop0 (and 15 " + W + ")) {(store 256 0 loop0 1) (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
              " loopid1 {(setvar loop0 0)}) (store 256 0 99 " + W + ") (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 1, dump_trace(u));
    CHECK_MESSAGE((u.size() > 0 && u[0].is(Op::SETVAR, 2) && u[0][1] == V(W.c_str())), dump_trace(u));
    // ... not when an iteration may write the word: the bound is read at
    // every test
    u = named("{(while (lt loop0 (and 15 " + W + ")) {(setmem (range (and 8160 (calldataload 36)) 32) (sized 32 loop0))"
              " (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
              " loopid1 {(setvar loop0 0)}) (return (sized 32 1))}");
    CHECK_MESSAGE(has_op(find_line(u, Op::WHILE)[0], Op::MEM), dump_trace(u));
}

TEST_CASE("r8 memory refs: the variable set to the word is its name; a line the trace has twice keeps its reads") {
    Fixture fx;
    // tmp1 is set to the word: the lines after it read tmp1, no other name
    Value u = named("{(setvar tmp1 " + W + ") (store 256 0 1 (add 1 tmp1)) (store 256 0 2 " + W + ") (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::MEM) == 1, dump_trace(u));
    // the line two branches go on with (the folder writes it once after
    // the if): the same in both, whatever name one of them has for the word
    const std::string shared = "(store 256 0 7 (add 1 " + W + "))";
    u = named("{(if (calldataload 36)"
              " {(setvar tmp1 " + W + ") (store 256 0 1 (add 2 tmp1)) " + shared + " (return (sized 32 1))}"
              " {" + shared + " (return (sized 32 1))})}");
    const Value f = first_if(u);
    REQUIRE_MESSAGE((!f.nil() && f.size() > 2 && f[1].size() >= 2 && f[2].size() >= 2), dump_trace(u));
    CHECK_MESSAGE(f[1][f[1].size() - 2] == V(shared.c_str()), dump_trace(u));
    CHECK_MESSAGE(f[2][f[2].size() - 2] == V(shared.c_str()), dump_trace(u));
}

TEST_CASE("r8 memory refs: a sum both branches name is named once, before the if") {
    Fixture fx;
    // the base of a buffer past two rounded lengths and an array's words:
    // read at three places in each branch and after the if
    const std::string base = "(mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 4))))"
                             " (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36))))"
                             " (mul 32 (mask_shl 8 0 0 (calldataload 68)))";
    auto word = [&](int k) { return "(mem (range (add " + std::to_string(k) + " " + base + ") 32))"; };
    Value u = named("{(if (calldataload 100)"
                    " {(store 256 0 1 " + word(320) + ") (store 256 0 2 " + word(352) + ")}"
                    " {(store 256 0 3 " + word(384) + ") (store 256 0 4 " + word(416) + ")})"
                    " (store 256 0 5 " + word(448) + ") (return (sized 32 1))}");
    // one variable set to the sum, a line of the trace's top before the if
    u32 sums = 0;
    int at = -1, the_if = -1;
    for (u32 i = 0; i < u.size(); ++i) {
        if (u[i].is(Op::SETVAR, 2) && u[i][1].is(Op::ADD) && at < 0) at = int(i);
        if (u[i].is(Op::IF) && the_if < 0) the_if = int(i);
    }
    std::function<void(Value)> count = [&](Value v) {
        if (!(v.is_expr() || v.is_list())) return;
        if (v.is(Op::SETVAR, 2) && v[1].is(Op::ADD) && count_op(v[1], Op::MASK_SHL) >= 2) ++sums;
        for (Value a : v.args()) count(a);
    };
    count(u);
    CHECK_MESSAGE(sums == 1, dump_trace(u));
    CHECK_MESSAGE((at >= 0 && the_if >= 0 && at < the_if), dump_trace(u));
}

TEST_CASE("r8 memory refs: a length the bytes of a return read is a variable, the array read from it") {
    Fixture fx;
    // the length at P (a byte, written before), its bytes after it, the
    // padding to a word: an array's encoding, the length read from memory
    const std::string setw = "(setmem (range " + P + " 32) (sized 32 (mask_shl 8 0 0 (calldataload 36))))";
    const std::string data = "(mem (range (add 32 " + P + ") " + W + "))";
    const std::string pad = "(sized (add (mask_shl 251 5 0 (add 31 " + W + ")) (mul -1 " + W + ")) 0)";
    Value u = named("{" + setw + " (return (data (sized 32 32) (sized 32 " + W + ") " + data + " " + pad + "))}");
    const Value r = last(u);
    REQUIRE(r.is(Op::RETURN));
    // the word read once, into a variable; the return an array of that length
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
    CHECK_MESSAGE(has_op(r, Op::ARR), dump_trace(u));
    CHECK_MESSAGE(count_op(r, Op::MEM) == 1, dump_trace(u));
}

TEST_CASE("r8 memory refs: a loop that only counts to a bound read from memory is dropped") {
    Fixture fx;
    // (a write that may be anywhere: the bound isn't a value the pass knows)
    const std::string loop = "{(setmem (range (and 8160 (calldataload 164)) 32) (sized 32 (calldataload 132)))"
                             " (while (lt loop0 (and 15 " + W + ")) {(continue loopid1 {(setvar loop0 (add 1 loop0))})}"
                             " loopid1 {(setvar loop0 0)})";
    Value u = whole((loop + " (return (sized 32 1))}").c_str());
    CHECK_MESSAGE(count_op(u, Op::WHILE) == 0, dump_trace(u));
    // its counter read after it: the bound it reached, read from the word
    u = whole((loop + " (return (sized 32 loop0))}").c_str());
    CHECK_MESSAGE(count_op(u, Op::WHILE) == 0, dump_trace(u));
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r8 memory refs: a join's name is set where its word is written, a value computed there") {
    Fixture fx;
    const std::string at = "{(setvar tmp1 (add 512 (and 4064 (calldataload 100))))";
    // the first arm writes a product, then stores; the second a word of the
    // calldata (a value that says where things are: left at the arm's end)
    Value u = mems((at + " (if (calldataload 4)"
                         " {(setmem (range tmp1 32) (sized 32 (mul (calldataload 36) (calldataload 68)))) (store 256 0 5 1)}"
                         " {(setmem (range tmp1 32) (sized 32 (calldataload 36))) (store 256 0 6 1)})"
                         " (return (mem (range tmp1 32)))}")
                       .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    const Value f = first_if(u);
    REQUIRE_MESSAGE((!f.nil() && f.size() > 2), dump_trace(u));
    // the product's name before the store, in the write's place
    const int set = index_of(f[1], Op::SETVAR, Op::MUL), store = index_of(f[1], Op::STORE, Op::STORE);
    CHECK_MESSAGE((set >= 0 && store >= 0 && set < store), dump_trace(u));
    // the other arm's at its end
    REQUIRE(f[2].size() > 0);
    CHECK_MESSAGE(f[2][f[2].size() - 1].is(Op::SETVAR, 2), dump_trace(u));
}

TEST_CASE("r8 memory refs: a join inside an arm left the word a name - the outer join's too") {
    Fixture fx;
    const std::string at = "{(setvar tmp1 (add 512 (and 4064 (calldataload 100))))";
    // a status written in each branch of a chain of ifs, returned past them
    Value u = mems((at + " (if (calldataload 4)"
                         " {(if (calldataload 36)"
                         "  {(if (calldataload 68) {(setmem (range tmp1 32) (sized 32 3))} {(setmem (range tmp1 32) (sized 32 6))})}"
                         "  {(setmem (range tmp1 32) (sized 32 4))})}"
                         " {(setmem (range tmp1 32) (sized 32 2))})"
                         " (return (mem (range tmp1 32)))}")
                       .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // one name, set to each branch's value: no name set to another
    CHECK_MESSAGE(name_copies(u) == 0, dump_trace(u));
    std::vector<Value> names;
    set_names(u, names);
    CHECK_MESSAGE(names.size() == 2, dump_trace(u));  // (tmp1 and the word's)
    CHECK(count_op(u, Op::SETVAR) == 5);
    // the inner join in the second arm: the same
    u = mems((at + " (if (calldataload 4)"
                   " {(setmem (range tmp1 32) (sized 32 2))}"
                   " {(if (calldataload 36) {(setmem (range tmp1 32) (sized 32 3))} {(setmem (range tmp1 32) (sized 32 6))})})"
                   " (return (mem (range tmp1 32)))}")
                 .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(name_copies(u) == 0, dump_trace(u));
    names.clear();
    set_names(u, names);
    CHECK_MESSAGE(names.size() == 2, dump_trace(u));
    // a name the word held before the if isn't this join's: the arm that
    // leaves the word as it was ends set to it (the name before still what
    // it was for the lines that read it)
    u = mems((at + " (if (calldataload 4) {(setmem (range tmp1 32) (sized 32 3))} {(setmem (range tmp1 32) (sized 32 6))})"
                   " (store 256 0 1 (mem (range tmp1 32)))"
                   " (if (calldataload 36) {(setmem (range tmp1 32) (sized 32 9))} {})"
                   " (return (mem (range tmp1 32)))}")
                 .c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    names.clear();
    set_names(u, names);
    CHECK_MESSAGE(names.size() == 3, dump_trace(u));
}

TEST_CASE("r8 memory refs: a word copied between bytes not known is read with them, an array's length is not") {
    Fixture fx;
    // a buffer at tmp1; tmp2 a word read elsewhere, copied at tmp1 + 64
    const std::string at = "{(setvar tmp1 (add 512 (and 4064 (calldataload 100))))"
                           " (setvar tmp2 (mem (range (add 96 (and 992 (calldataload 132))) 32)))"
                           " (setmem (range (add 64 tmp1) 32) (sized 32 tmp2))";
    // read with 64 bytes before it and a length the word doesn't count
    // after: one read of memory
    Value u = mems((at + " (return (mem (range tmp1 (add 128 (and 992 (calldataload 164))))))}").c_str());
    {
        const Value r = last(u);
        REQUIRE(r.is(Op::RETURN));
        CHECK_MESSAGE(r[0].is(Op::MEM, 1), dump_trace(u));
    }
    // the bytes after it counted by the word (32 a word: an array's length
    // before its elements): the word stays apart
    u = mems((at + " (return (mem (range tmp1 (add 96 (mul 32 (and 31 tmp2))))))}").c_str());
    {
        const Value r = last(u);
        REQUIRE(r.is(Op::RETURN));
        CHECK_MESSAGE(r[0].is(Op::DATA), dump_trace(u));
        CHECK_MESSAGE(count_op(r, Op::MEM) == 2, dump_trace(u));
    }
}

TEST_CASE("r8 memory refs: the floor two arms share is made of their fixed parts") {
    Fixture fx;
    const char* ca = "(mask_shl 251 5 0 (add 31 (calldataload 4)))";    // ceil32(a)
    const char* cb = "(mask_shl 251 5 0 (add 31 (calldataload 36)))";   // ceil32(b)
    const std::string a = ca, b = cb;
    auto floor_after = [&](const std::string& ft, const std::string& fe) {
        const alg::Facts t = S::floor_transfer(alg::Facts{}, V(("(setmem (range 64 32) " + ft + ")").c_str()));
        const alg::Facts e = S::floor_transfer(alg::Facts{}, V(("(setmem (range 64 32) " + fe + ")").c_str()));
        return S::floor_join(alg::Facts{}, alg::Facts{}, t, e).floor_of(64);
    };
    auto same = [&](Value got, const std::string& want) {
        return !got.nil() && alg::sub(got, V(want.c_str())) == Value::small(0);
    };
    // past pointers each arm read into a name of its own: the constant
    // both are at least, and the calldata's lengths both hold
    Value f = floor_after("(add 900 tmp1 " + a + ")", "(add 800 tmp2 " + a + " " + b + ")");
    CHECK_MESSAGE(same(f, "(add 800 " + a + ")"), dump(f));
    // twice a length in one arm (one mask shifted by a bit, as the algebra
    // writes it), once in the other: once
    f = floor_after("(add 900 tmp1 (mask_shl 250 5 1 (add 31 (calldataload 4))) " + b + ")", "(add 800 tmp2 " + a + " " + b + ")");
    CHECK_MESSAGE(same(f, "(add 800 " + a + " " + b + ")"), dump(f));
    // nothing fixed shared but a constant: as before, what the ranges of
    // the two say (a constant, or none)
    f = floor_after("(add 900 tmp1)", "(add 800 tmp2 " + a + ")");
    CHECK_MESSAGE((f.nil() || f.is_int()), dump(f));
    // a length taken away in an arm: no fixed part - the constant alone
    // (what each is at least as a whole)
    f = floor_after("(add 900 tmp1 " + a + ")", "(add 800 tmp2 (mul -1 " + b + ") " + a + ")");
    CHECK_MESSAGE((f.nil() || f.is_int()), dump(f));
}
