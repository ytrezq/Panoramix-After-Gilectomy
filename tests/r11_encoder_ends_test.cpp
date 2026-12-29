// Round 11: an encoder's end of bytes, one value on both paths.
//
//  - A word written with bits of its own read masked off (simplify/lines.cpp
//    cleared_bytes): `mem[p] = ~(256**k - 1) & mem[p]` is the write of k zero
//    bytes at p + 32 - k (and `(256**k - 1) & mem[p]` of 32 - k at p), k a
//    count of bytes at most 32 - the encoder's last word of bytes cleared past
//    their end, `mem[q + floor32(n)] = ~(256**(32 - n % 32) - 1) & mem[q +
//    floor32(n)]`, is `mem[q + n len 32 - n % 32] = 0`.
//  - An if on a count's alignment whose arms agree (simplify/conds.cpp
//    align_ifs): `if not n % 32: end = q + n else: <those zeroes>; end = q +
//    floor32(n) + 32` is, on both paths, `mem[q + n len ceil32(n) - n] = 0;
//    end = q + ceil32(n)` - the else arm with what it knows written in, which
//    is the then arm where n % 32 is 0. The memory pass then reads the buffer
//    whole: the call, return or log of the bytes encoded (USDC's permit, Safe
//    L2's SafeMultiSigTransaction). Not where the end is the free pointer's
//    next value (a memory object's: its name stays the base of what follows).
//  - A write of bytes the state holds within a write before it (simplify/
//    mems.cpp, the forward walk's SETMEM): the zeroes a selector's word has
//    after its 4 bytes written again - the line goes; the state's pieces as
//    the write leaves them (where an if's arms join, the piece one arm
//    writes is the piece the other writes: a merge variable for the two).
//  - A merge variable that is the end of ranges from one base (simplify/
//    conds.cpp RebaseEnds): `v = B + a` and `v = B + b` on two paths, read
//    only as `mem[B len v - B]`, is the length - `v = a`, `v = b`, `mem[B
//    len v]`.
//  - The revert or return at the join of two paths whose data ends at a
//    merge variable (simplify/conds.cpp sink_tail): in each arm, read with
//    that arm's memory - the error each path builds decoded.
//
// Each checked by running the trace before and after on random worlds.
#include "r8_support.hpp"

#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

namespace S = pan::simplify;

// the encoder's end of n bytes (n: calldata word at 36, at most 255) copied
// to q = 160 from calldata, the last word's tail cleared, the end in tmp9;
// then `tail`
std::string encoder(const std::string& then_end, const std::string& tail) {
    const std::string n = "tmp1";
    const std::string floor = "(mask_shl 251 5 0 " + n + ")";
    return "{(setvar tmp1 (and 255 (calldataload 36))) (setmem (range 64 32) (sized 32 128)) (setmem (range 128 32) (sized 32 " + n + "))"
           " (setmem (range 160 (mask_shl 251 5 0 (add 31 " + n + "))) (calldata_bytes 68 (mask_shl 251 5 0 (add 31 " + n +
           "))))"
           " (if (iszero (mask_shl 5 0 0 " + n + ")) {(setvar tmp9 " + then_end + ")}"
           " {(setvar tmp4 (add 160 " + floor + "))"
           " (setmem (range tmp4 32) (sized 32 (and (not (add -1 (exp 256 (add 32 (mul -1 (mask_shl 5 0 0 " + n +
           ")))))) (mem (range tmp4 32)))))"
           " (setvar tmp9 (add 32 tmp4))})" +
           tail + "}";
}
const std::string kN = "tmp1";
const std::string kEnd = "(add 160 " + kN + ")";

}  // namespace

TEST_CASE("r11 encoder ends: a word's bytes masked off are those bytes written zero") {
    Fixture fx;
    struct Case {
        const char* value;  // the word written at 512, its read `M`
        const char* want;   // the line made (empty: as it was)
    };
    const std::string k = "(add 32 (mul -1 (mask_shl 5 0 0 (calldataload 4))))";  // 32 - x % 32: in [1, 32]
    const std::string m = "(mem (range 512 32))";
    const std::string hi = "(and (not (add -1 (exp 256 " + k + "))) " + m + ")";
    const std::string lo = "(and (add -1 (exp 256 " + k + ")) " + m + ")";
    const std::string wide = "(and (not (add -1 (exp 256 (calldataload 4)))) " + m + ")";  // (a count of any size)
    for (const auto& [value, low_kept] :
         {std::pair{hi, false}, std::pair{lo, true}, std::pair{wide, false}}) {
        const std::string text = "{(setmem (range 512 32) (sized 32 (calldataload 68)))"
                                 " (setmem (range 512 32) (sized 32 " + value + "))"
                                 " (return (mem (range 512 32)))}";
        INFO(text);
        const Value t = V(text.c_str());
        const Value u = S::simplify_exps(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(u));
        const Value w = u[1];
        REQUIRE(w.is(Op::SETMEM, 2));
        if (value == wide) {
            // (a count past 32: the mask may clear the whole word - as it was)
            CHECK_MESSAGE(w[0] == V("(range 512 32)"), dump_trace(u));
            continue;
        }
        CHECK_MESSAGE(w[1].is(Op::SIZED, 2), dump_trace(u));
        CHECK_MESSAGE((w[1].is(Op::SIZED, 2) && w[1][1] == Value::small(0)), dump_trace(u));
        // (the low bytes kept: the zeroes from 512; the high ones: to 544)
        CHECK_MESSAGE((low_kept ? w[0][0] == Value::small(512) : w[0][0] != Value::small(512)), dump_trace(u));
    }
}

TEST_CASE("r12 encoder ends: a word whose first bytes are kept, the others cleared, by a number") {
    Fixture fx;
    // (a word of a buffer cut after its 17 bytes: the bytes there, moved up)
    const auto wrote = [](const std::string& value) {
        const Value t = V(("{(setmem (range 512 64) (calldata_bytes 68 64)) (setmem (range 512 32) (sized 32 " + value + ")) (return (mem (range 512 64)))}").c_str());
        const Value u = S::simplify_exps(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(u));
        return u[1];
    };
    CHECK(wrote("(mask_shl 136 0 120 (mem (range 512 17)))") == V("(setmem (range 529 15) (sized 15 0))"));
    CHECK(wrote("(mask_shl 136 120 0 (mem (range 512 32)))") == V("(setmem (range 529 15) (sized 15 0))"));
    // the low bytes kept (an address cleaned), bytes from elsewhere, moved
    CHECK(wrote("(mask_shl 160 0 0 (mem (range 512 32)))")[0] == V("(range 512 32)"));
    CHECK(wrote("(mask_shl 136 0 120 (mem (range 513 17)))")[0] == V("(range 512 32)"));
    CHECK(wrote("(mask_shl 128 0 120 (mem (range 512 17)))")[0] == V("(range 512 32)"));
}

TEST_CASE("r11 encoder ends: an if on a count's alignment whose arms agree is its else arm, on both paths") {
    Fixture fx;
    {
        // the bytes returned whole: the encoder's end one value, the buffer
        // read as the calldata copied and the zeroes after it
        const std::string text = encoder(kEnd, " (return (mem (range 128 (add -128 tmp9))))");
        const Value t = V(text.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(same_runs(t, a), dump_trace(a));
        CHECK_MESSAGE(!has_op(a, Op::IF), dump_trace(a));
        Vars vars(t);
        const Value u = whole(text.c_str());
        CHECK_MESSAGE(!has_op(u, Op::IF), dump_trace(u));
        const Value r = last(u);
        REQUIRE(r.is(Op::RETURN));
        CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    }
    {
        // arms that don't agree (the then arm's end one byte further): as
        // they were
        const std::string text = encoder("(add 161 " + kN + ")", " (return (mem (range 128 (add -128 tmp9))))");
        const Value t = V(text.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(has_op(a, Op::IF), dump_trace(a));
    }
    {
        // the end the free pointer's next value: its name stays
        const std::string text = encoder(kEnd, " (setmem (range 64 32) (sized 32 tmp9)) (return (mem (range 128 (add -128 tmp9))))");
        const Value t = V(text.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(has_op(a, Op::IF), dump_trace(a));
    }
    {
        // an arm with a line other than a variable's or memory's: as it was
        std::string text = encoder(kEnd, " (return (mem (range 128 (add -128 tmp9))))");
        const std::string at = "(setvar tmp9 " + kEnd + ")";
        text.replace(text.find(at), at.size(), "(store 256 0 3 1) " + at);
        const Value t = V(text.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(has_op(a, Op::IF), dump_trace(a));
    }
}

TEST_CASE("r12 encoder ends: the word a padded copy ends in, its bytes there already, is its zeroes") {
    Fixture fx;
    // (66 bytes - a prefix and two words -, then the word they end in, cleared
    // past them: the value known, no read of memory left in it; memory read
    // anywhere after: every write stays)
    const auto run = [](const std::string& last_word) {
        const Value t = V(("{(setvar tmp1 (calldataload 4)) (setvar tmp2 (calldataload 36)) (setmem (range 576 64) (calldata_bytes 100 64))"
                           " (setmem (range 512 66) (data (sized 2 6401) (sized 32 tmp1) (sized 32 tmp2)))"
                           " (setmem (range 576 32) (sized 32 " + last_word + "))"
                           " (log1 (mem (range 512 96)) 7) (return (mem (range (and 1023 (calldataload 100)) 32)))}").c_str());
        const Value u = S::cleanup_mems(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(u));
        return u;
    };
    const Value ends = run("(mask_shl 16 0 240 tmp2)");
    CHECK_MESSAGE(ends[4] == V("(setmem (range 578 30) (sized 30 0))"), dump_trace(ends));
    CHECK_MESSAGE(ends[5][0] == V("(data (sized 2 6401) (sized 32 tmp1) (sized 32 tmp2) (sized 30 0))"), dump_trace(ends));
    // other bytes than those there: the word it is
    CHECK(run("(mask_shl 16 16 224 tmp2)")[4][0] == V("(range 576 32)"));
    CHECK(run("(mask_shl 16 0 240 tmp1)")[4][0] == V("(range 576 32)"));
    // (a word that begins what is there - an error's selector, written again: it
    // says how the bytes are read, the write stays the word's)
    const Value again = S::cleanup_mems(V("{(setmem (range 512 32) (sized 32 (calldataload 4))) (setmem (range 512 32) (sized 32 (mask_shl 32 224 0 (calldataload 4))))"
                                          " (return (mem (range (and 1023 (calldataload 100)) 32)))}"));
    CHECK_MESSAGE(again[1][0] == V("(range 512 32)"), dump_trace(again));
}

// The same of a count that is a sum, 29 bytes of a text before another's: its remainder
// has a normal form of its own, `(n - 3) % 32` for (n + 29) % 32; the reverts written in
// each arm (c00905's `call to check target failed: `).
TEST_CASE("r12 encoder ends: the count a sum, its remainder the one of another number") {
    Fixture fx;
    const std::string n = "(mask_shl 8 0 0 (calldataload 4))", l = "(add 29 " + n + ")", mod = "(mask_shl 5 0 0 (add -3 " + n + "))",
                      floor = "(mask_shl 251 5 0 " + l + ")";
    const auto trace = [&](const std::string& less, const std::string& start = "0") {
        return "{(setmem (range 128 32) (sized 32 " + l + ")) (setmem (range 160 (mask_shl 251 5 0 (add 31 " + l + "))) (calldata_bytes 36 (mask_shl 251 5 0 (add 31 " + l +
               ")))) (if (iszero " + mod + ") {(revert (data (sized 32 32) (mem (range 128 (add 32 " + l + ")))))}"
               " {(setmem (range (add 160 " + start + " " + floor + ") 32) (sized 32 (and (not (add -1 (exp 256 (add 32 (mul -1 " + mod +
               "))))) (mem (range (add 160 " + floor + ") 32))))) (revert (data (sized 32 32) (mem (range 128 (add " + less + " " + floor + ")))))})}";
    };
    const Value t = V(trace("64").c_str());
    const Value a = S::align_ifs(S::simplify_exps(t));
    CHECK_MESSAGE(same_runs(t, a), dump_trace(a));
    CHECK_MESSAGE(!has_op(a, Op::IF), dump_trace(a));
    // (a word more or fewer past the join; the bytes before the count's end cleared)
    CHECK(has_op(S::align_ifs(S::simplify_exps(V(trace("96").c_str()))), Op::IF));
    CHECK(has_op(S::align_ifs(S::simplify_exps(V(trace("32").c_str()))), Op::IF));
    CHECK(has_op(S::align_ifs(S::simplify_exps(V(trace("64", "-32").c_str()))), Op::IF));
}

TEST_CASE("r12 encoder ends: the ends of bytes past their last whole word, a common part taken out of both") {
    Fixture fx;
    // `if not n % 32: tmp9 = n % 32 else: mem[160 + n len 32 - n % 32] = 0;
    // tmp9 = 32`, read as 160 + floor32(n) + tmp9: ceil32(n) - floor32(n) on
    // both paths
    const std::string n = "(and 1023 (calldataload 4))", mod = "(mask_shl 5 0 0 " + n + ")", floor = "(mask_shl 251 5 0 " + n + ")";
    const auto trace = [&](const std::string& there) {
        return "{(setmem (range 128 32) (sized 32 " + n + ")) (setmem (range 160 " + n + ") (calldata_bytes 36 " + n + "))"
               " (if (iszero " + mod + ") {(setvar tmp9 " + mod + ")} {(setmem (range (add 160 " + n + ") (add 32 (mul -1 " + mod +
               "))) (sized (add 32 (mul -1 " + mod + ")) 0)) (setvar tmp9 " + there + ")})"
               " (return (mem (range 128 (add 32 " + floor + " tmp9))))}";
    };
    const Value t = V(trace("32"));
    const Value a = S::align_ifs(S::simplify_exps(t));
    CHECK_MESSAGE(same_runs(t, a), dump_trace(a));
    CHECK_MESSAGE(!has_op(a, Op::IF), dump_trace(a));
    // (another number of the other arm: as it was)
    CHECK(has_op(S::align_ifs(S::simplify_exps(V(trace("33")))), Op::IF));
    CHECK(has_op(S::align_ifs(S::simplify_exps(V(trace("64")))), Op::IF));
}

TEST_CASE("r11 encoder ends: zeroes written again where a word written before has them") {
    Fixture fx;
    // a selector's word, then its 28 bytes after the selector cleared (a
    // read between: the first write stays for it; memory read anywhere
    // after: the writes stay) - the second write goes
    const Value u = mems("{(setmem (range 512 32) (sized 32 0x8129fc1c00000000000000000000000000000000000000000000000000000000))"
                         " (store 256 0 1 (mem (range 512 4)))"
                         " (setmem (range 516 28) (sized 28 0))"
                         " (return (mem (range (and 1023 (calldataload 100)) 32)))}");
    u32 zeroes = 0;
    std::vector<Value> todo{u};
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (v.is(Op::SETMEM, 2) && v[0] == V("(range 516 28)") && !v[1].is(Op::MEM)) ++zeroes;
        if (v.is_list())
            for (Value x : v.args()) todo.push_back(x);
    }
    CHECK_MESSAGE(zeroes == 0, dump_trace(u));
    CHECK_MESSAGE(count_op(S::simplify_exps(u), Op::SETMEM) == 1, dump_trace(u));
    // (bytes that differ: the write stays)
    const Value w = mems("{(setmem (range 512 32) (sized 32 (calldataload 4)))"
                         " (store 256 0 1 (mem (range 512 4)))"
                         " (setmem (range 516 28) (sized 28 0))"
                         " (return (mem (range (and 1023 (calldataload 100)) 32)))}");
    CHECK_MESSAGE(count_op(w, Op::SETMEM) == 2, dump_trace(w));
}

TEST_CASE("r11 encoder ends: a write of the bytes a piece holds leaves the pieces it would") {
    Fixture fx;
    // a struct's words zero (at a place the code computes), one arm writes
    // its second word zero again, the other a value: past the join the word
    // is a name each arm sets to its value (Forward::join_names) - the
    // pieces of both arms the same
    const std::string at = "(add 32 tmp28)";
    const std::string text = "{(setvar tmp28 (add 256 (mask_shl 251 5 0 (and 1023 (calldataload 100)))))"
                             " (setmem (range tmp28 96) (sized 96 0))"
                             " (if (iszero (calldataload 4))"
                             " {(setmem (range " + at + " 32) (sized 32 0))}"
                             " {(setmem (range " + at + " 32) (sized 32 (and 0xffffffffffffffffffffffffffffffffffffffff (calldataload 36))))})"
                             " (return (mem (range " + at + " 32)))}";
    const Value u = mems(text.c_str());
    const Value r = last(u);
    REQUIRE(r.is(Op::RETURN));
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    // (the then arm's write the bytes the piece holds: no write of them left)
    const Value i = find_line(u, Op::IF);
    REQUIRE(!i.nil());
    CHECK_MESSAGE(count_op(S::simplify_exps(i[1]), Op::SETMEM) == 0, dump_trace(u));
}

namespace {

// an error built at the free pointer (128) on two paths - its selector, a
// word or two, n bytes of calldata - its end in tmp9; then `tail`
std::string two_errors(const std::string& tail) {
    return "{(setmem (range 64 32) (sized 32 128)) (setvar tmp2 (and 127 (calldataload 4)))"
           " (if (iszero (calldataload 36))"
           " {(setmem (range 128 32) (sized 32 0xaaaaaaaa00000000000000000000000000000000000000000000000000000000))"
           " (setmem (range 132 32) (sized 32 (calldataload 68)))"
           " (setmem (range 164 tmp2) (calldata_bytes 100 tmp2))"
           " (setvar tmp9 (add 164 tmp2))}"
           " {(setmem (range 128 32) (sized 32 0xbbbbbbbb00000000000000000000000000000000000000000000000000000000))"
           " (setmem (range 132 32) (sized 32 7))"
           " (setmem (range 164 32) (sized 32 (calldataload 68)))"
           " (setmem (range 196 tmp2) (calldata_bytes 100 tmp2))"
           " (setvar tmp9 (add 196 tmp2))})" +
           tail + "}";
}

// the trace's last line an if whose arms both end in a revert
bool sunk(Value t) {
    const Value l = last(t);
    if (!l.is(Op::IF, 3)) return false;
    return last(l[1]).is(Op::REVERT) && last(l[2]).is(Op::REVERT);
}

}  // namespace

TEST_CASE("r11 encoder ends: the revert at a join whose data ends at a merge variable, in each arm") {
    Fixture fx;
    {
        // the error's bytes, from the free pointer to tmp9: in each arm,
        // each decoded
        const std::string text = two_errors(" (revert (mem (range (mem (range 64 32)) (add tmp9 (mul -1 (mem (range 64 32)))))))");
        const Value t = V(text.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(same_runs(t, a), dump_trace(a));
        CHECK_MESSAGE(sunk(a), dump_trace(a));
        const Value u = whole(text.c_str());
        CHECK_MESSAGE(count_op(u, Op::REVERT) == 2, dump_trace(u));
        std::vector<Value> todo{u};
        while (!todo.empty()) {
            const Value v = todo.back();
            todo.pop_back();
            if (v.is(Op::REVERT)) CHECK_MESSAGE(!has_op(v, Op::MEM), dump_trace(u));
            if (v.is_list() || (v.is_expr() && !v.is(Op::REVERT)))
                for (Value x : v.args()) todo.push_back(x);
        }
    }
    for (const char* tail : {
             // (the data's length no merge variable's: the join reads it)
             " (revert (mem (range 128 36)))",
             // (no revert nor return of the bytes: an event's)
             " (log1 (mem (range 128 (add -128 tmp9))) 7) (stop)",
         }) {
        const std::string text = two_errors(tail);
        INFO(text);
        const Value t = V(text.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(!last(a).is(Op::IF), dump_trace(a));
    }
    {
        // an arm that ends: nothing after the if on its path
        std::string text = two_errors(" (revert (mem (range (mem (range 64 32)) (add tmp9 (mul -1 (mem (range 64 32)))))))");
        const std::string at = "(setvar tmp9 (add 164 tmp2))";
        text.replace(text.find(at), at.size(), at + " (revert None)");
        const Value t = V(text.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(!last(a).is(Op::IF), dump_trace(a));
    }
}

TEST_CASE("r12 encoder ends: how far the end of padded bytes is from their start, the end the free pointer's next value") {
    Fixture fx;
    // abi.encode(x, abi.encode(bytes)): the inner bytes' end is the base of the
    // outer ones - its name stays -, their length is what the code writes in
    // front of them, `end - start - 32`, reads back and pads
    const std::string n = "(mask_shl 10 0 0 (calldataload 36))", low = "(mask_shl 5 0 0 (calldataload 36))";
    const std::string down = "(mask_shl 5 5 0 (calldataload 36))", up = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const auto text = [&](const std::string& other) {
        return "{(if (calldataload 100) {(setvar tmp13 128)} {(setvar tmp13 192)})"
               " (setmem (range (add 32 tmp13) " + n + ") (calldata_bytes 68 " + n + "))"
               " (if (iszero " + low + ") {(setvar tmp30 (add 32 tmp13 " + n + "))}"
               " {(setmem (range (add 32 tmp13 " + n + ") (add 32 (mul -1 " + low + "))) (sized (add 32 (mul -1 " + low + ")) 0))"
               " (setvar tmp30 (add " + other + " tmp13 " + down + "))})"
               " (setmem (range tmp13 32) (sized 32 (add -32 tmp30 (mul -1 tmp13)))) (setmem (range 64 32) (sized 32 tmp30))"
               " (log1 (mem (range tmp13 32)) 7) (return (mem (range 64 32)))}";
    };
    Value u = mems(text("64").c_str());
    CHECK_MESSAGE(find_line(u, Op::LOG1)[0] == V(("(sized 32 " + up + ")").c_str()), dump_trace(u));
    // (the arms' ends aren't one: the difference as it is)
    u = mems(text("96").c_str());
    CHECK_MESSAGE(has_op(find_line(u, Op::LOG1)[0], Op::MUL), dump_trace(u));
}

TEST_CASE("r12 encoder ends: what a function returns past a pointer each arm lost stays once") {
    Fixture fx;
    // each arm reads the free pointer it knows nothing of, and moves it past
    // what the call returned: the word written there may be the pointer's own -
    // each arm's copy of the return as raw as the one past the join
    const auto text = [](const char* pointer) {
        return std::string("{(if (calldataload 4)"
                           " {(setvar tmp7 ") + pointer + ") (setvar tmp9 (add 32 tmp7)) (setmem (range 64 32) (sized 32 tmp9))}"
                           " {(setvar tmp8 " + pointer + ") (setvar tmp9 (add 64 tmp8)) (setmem (range 64 32) (sized 32 tmp9))})"
                           " (setmem (range tmp9 32) (sized 32 (calldataload 68)))"
                           " (return (mem (range (mem (range 64 32)) (add 32 tmp9 (mul -1 (mem (range 64 32)))))))}";
    };
    CHECK_MESSAGE(!last(S::align_ifs(V(text("(mem (range 64 32))").c_str()))).is(Op::IF), dump_trace(S::align_ifs(V(text("(mem (range 64 32))").c_str()))));
    // (a pointer the arm made: in each)
    const Value a = S::align_ifs(V(text("(add 128 (mask_shl 251 5 0 (and 1023 (calldataload 36))))").c_str()));
    CHECK_MESSAGE(last(a).is(Op::IF), dump_trace(a));
}

TEST_CASE("r12 encoder ends: the base of a merge variable's ranges set again elsewhere") {
    Fixture fx;
    // a loop that encodes at a pointer it moves at each iteration's end:
    // nothing sets the pointer between the end's assignments and the log
    const std::string base = "(add 128 (mask_shl 251 5 0 (and 1023 (calldataload 4))))";
    const std::string ends = "(if (iszero (calldataload (add 36 (mul 32 loop0))))"
                             " {(setmem (range tmp23 32) (sized 32 (calldataload 68))) (setvar tmp21 (add 32 tmp23))}"
                             " {(setmem (range tmp23 64) (calldata_bytes 68 64)) (setvar tmp21 (add 64 tmp23))})";
    const std::string log = " (log1 (mem (range tmp23 (add tmp21 (mul -1 tmp23)))) 7)";
    const auto text = [&](const std::string& before, const std::string& body, const std::string& sets) {
        return "{(setvar tmp23 " + base + ")" + before + " (while (lt loop0 3) {" + body + " (continue loopid1 {(setvar loop0 (add 1 loop0))" + sets +
               "})} loopid1 {(setvar loop0 0)}) (stop)}";
    };
    const std::string moved = " (setvar tmp23 (add 96 tmp23))";
    const auto made = [&](const std::string& s) {
        INFO(s);
        const Value t = V(s.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(same_runs(t, a), dump_trace(a));
        const Value l = find_line(a, Op::LOG1);
        REQUIRE(!l.nil());
        return l[0] == V("(mem (range tmp23 tmp21))");
    };
    CHECK(made(text("", ends + log, moved)));
    // (moved between them; the end read by the next iteration, or on a path
    // that didn't set it; set in one iteration, the base the one of the next)
    CHECK(!made(text("", ends + moved + log, "")));
    CHECK(!made(text(" (setvar tmp21 (add 32 tmp23))", log + " " + ends + moved, "")));
    CHECK(!made(text(" (setvar tmp21 (add 32 tmp23))", "(if (calldataload 100) {" + ends + "} {})" + log, moved)));
    {
        // more added to the length, a range from a place past the base; a base
        // made of the size of what a call returned, no call before the last
        // of them
        const std::string size = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))", at = "(add 128 " + size + ")";
        const std::string s = "{(call 1 gas 0xdead 0 None None) (if (iszero (calldataload 36))"
                              " {(setmem (range " + at + " 32) (sized 32 (calldataload 68))) (setvar tmp21 (add 160 " + size + "))}"
                              " {(setmem (range " + at + " 64) (calldata_bytes 68 64)) (setvar tmp21 (add 192 " + size + "))})"
                              " (setmem (range tmp21 32) (sized 32 9))"
                              " (log1 (mem (range " + at + " (add 32 tmp21 (mul -1 " + at + ")))) 7)"
                              " (log1 (mem (range (add 4 " + at + ") (add 28 tmp21 (mul -1 " + at + ")))) 8) (stop)}";
        const Value t = V(s.c_str());
        // (tmp21 read as a place too: as it was)
        CHECK(S::align_ifs(S::simplify_exps(t)) == S::simplify_exps(t));
        std::string s2 = s;
        const std::string w = " (setmem (range tmp21 32) (sized 32 9))";
        s2.erase(s2.find(w), w.size());
        const Value v = V(s2.c_str()), a = S::align_ifs(S::simplify_exps(v));
        CHECK_MESSAGE(same_runs(v, a), dump_trace(a));
        const Value i = find_line(a, Op::IF);
        REQUIRE(!i.nil());
        CHECK_MESSAGE(last(i[1]) == V("(setvar tmp21 32)"), dump_trace(a));
        CHECK_MESSAGE(last(i[2]) == V("(setvar tmp21 64)"), dump_trace(a));
    }
}

TEST_CASE("r11 encoder ends: a merge variable read only as the end of ranges from one base is their length") {
    Fixture fx;
    const auto text = [](const std::string& base, const std::string& extra) {
        return "{(setvar tmp23 " + base + ")"
               " (if (iszero (calldataload 36))"
               " {(setmem (range tmp23 32) (sized 32 (calldataload 68))) (setvar tmp21 (add 32 tmp23))}"
               " {(setmem (range tmp23 64) (calldata_bytes 68 64)) (setvar tmp21 (add 64 tmp23))})" +
               extra + " (log1 (mem (range tmp23 (add tmp21 (mul -1 tmp23)))) 7) (stop)}";
    };
    const std::string base = "(add 128 (mask_shl 251 5 0 (and 1023 (calldataload 4))))";
    {
        const std::string s = text(base, "");
        const Value t = V(s.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        CHECK_MESSAGE(same_runs(t, a), dump_trace(a));
        const Value log = find_line(a, Op::LOG1);
        REQUIRE(!log.nil());
        CHECK_MESSAGE(log[0] == V("(mem (range tmp23 tmp21))"), dump_trace(a));
        const Value i = find_line(a, Op::IF);
        REQUIRE(!i.nil());
        CHECK_MESSAGE(last(i[1]) == V("(setvar tmp21 32)"), dump_trace(a));
        CHECK_MESSAGE(last(i[2]) == V("(setvar tmp21 64)"), dump_trace(a));
    }
    {
        // (the variable read as more than the length: as it was)
        const std::string s = text(base, " (setmem (range 64 32) (sized 32 tmp21))");
        INFO(s);
        const Value t = V(s.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        const Value log = find_line(a, Op::LOG1);
        REQUIRE(!log.nil());
        CHECK_MESSAGE(log[0] != V("(mem (range tmp23 tmp21))"), dump_trace(a));
    }
    {
        // (a base that reads memory, the free pointer's word itself: no
        // one value where the variable is set and where it's read)
        const std::string fp = "(mem (range 64 32))";
        const std::string s = "{(setmem (range 64 32) (sized 32 " + base + "))"
                              " (if (iszero (calldataload 36))"
                              " {(setmem (range " + fp + " 32) (sized 32 (calldataload 68))) (setvar tmp21 (add 32 " + fp + "))}"
                              " {(setmem (range " + fp + " 64) (calldata_bytes 68 64)) (setvar tmp21 (add 64 " + fp + "))})"
                              " (log1 (mem (range " + fp + " (add tmp21 (mul -1 " + fp + ")))) 7) (stop)}";
        INFO(s);
        const Value t = V(s.c_str());
        const Value a = S::align_ifs(S::simplify_exps(t));
        const Value i = find_line(a, Op::IF);
        REQUIRE(!i.nil());
        CHECK_MESSAGE(last(i[1]) != V("(setvar tmp21 32)"), dump_trace(a));
    }
}

TEST_CASE("r12 encoder ends: two merge variables set side by side, one the end of ranges from the other, is their length") {
    Fixture fx;
    // a call's data at one of two places, its end set with it
    const auto text = [](const std::string& a, const std::string& b, const std::string& tail) {
        return "{(setmem (range 0 640) (calldata_bytes 4 640)) (if (calldataload 100) {" + a + "} {" + b + "})" + tail + "}";
    };
    const std::string out = " (log1 (mem (range tmp26 (add tmp28 (mul -1 tmp26)))) 7) (stop)";
    const auto made = [&](const std::string& t) {
        const Value v = V(t), u = S::align_ifs(S::simplify_exps(v));
        CHECK_MESSAGE(same_runs(v, u), dump_trace(v) << "\n->\n" << dump_trace(u));
        const Value l = find_line(u, Op::LOG1);
        REQUIRE(!l.nil());
        return l[0];
    };
    const Value length = V("(mem (range tmp26 tmp28))");
    CHECK(made(text("(setvar tmp26 512) (setvar tmp28 580)", "(setvar tmp26 480) (setvar tmp28 548)", out)) == length);
    CHECK(made(text("(setvar tmp26 512) (setvar tmp27 7) (setvar tmp28 580)", "(setvar tmp26 480) (setvar tmp27 9) (setvar tmp28 520)",
                    " (store 256 0 1 tmp27)" + out)) == length);
    CHECK(made(text("(setvar tmp26 (add 64 (and 63 (calldataload 36)))) (setvar tmp28 (add 96 (and 63 (calldataload 36))))",
                    "(setvar tmp26 480) (setvar tmp28 (add 68 tmp26))", out)) == length);
    // not: the end set before, on one path only, another start set since, the
    // end read as a value
    for (const std::string& t : {text("(setvar tmp28 580) (setvar tmp26 512)", "(setvar tmp26 480) (setvar tmp28 548)", out),
                                 text("(setvar tmp26 512) (setvar tmp28 580)", "(setvar tmp26 480) (setvar tmp28 548) (setvar tmp26 500)", out),
                                 text("(setvar tmp26 512) (setvar tmp28 580)", "(setvar tmp26 480) (setvar tmp28 548)", " (setvar tmp26 416)" + out),
                                 text("(setvar tmp26 512) (setvar tmp28 580)", "(setvar tmp26 480) (setvar tmp28 548)", " (store 256 0 1 tmp28)" + out)})
        CHECK_MESSAGE(made(t) != length, t);
}
