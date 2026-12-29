// Round 12, package 7: the arms no path takes any more once a stored value
// is carried to its next read (simplify/conds.cpp Conds, effects.cpp
// slots_may_alias): the word of the transient storage a line wrote, a slot
// made of a copy of a read of the state, a slot next to the number a mapping
// is laid out at, the writes a test reads kept among many others. Each
// checked by running the trace before and after in the trace machine on
// random worlds, and beside each the shape where the value may have changed.
#include "r8_support.hpp"

#include <initializer_list>

using namespace pan;
using namespace r8;

namespace {

namespace S = pan::simplify;

const std::string kStatic = "(staticcall 1 gas (calldataload 4) (sized 4 0x01020304) None)";
const std::string kCall = "(call 1 gas (calldataload 4) 0 (sized 4 0x01020304) None)";
const std::string kArms = " {(store 256 0 7 1)} {(store 256 0 7 2)})";

// the lines, then `if cond: stor7 = 1 else: stor7 = 2`: the conditions'
// pass on it, checked by execution
Value decided(std::initializer_list<std::string> lines, const std::string& cond) {
    std::string t = "{";
    for (const std::string& l : lines) t += l + " ";
    t += "(if " + cond + kArms + " (stop)}";
    const Value v = V(t.c_str());
    const Value u = S::cleanup_conds(v);
    CHECK_MESSAGE(same_runs(v, u), dump_trace(v) << "\n->\n" << dump_trace(u));
    return u;
}

bool taken(Value u) { return !has_op(u, Op::IF); }

}  // namespace

TEST_CASE("r12 dead arms: a stored word past a static call, not past a call") {
    Fixture fx;
    const std::string store = "(store 256 0 5 2)", test = "(eq (storage 256 0 5) 2)";
    CHECK(taken(decided({store}, test)));
    // under a static call nothing writes storage, whoever is called back
    CHECK(taken(decided({store, kStatic}, test)));
    CHECK(!taken(decided({store, kCall}, test)));
}

TEST_CASE("r12 dead arms: a word of the transient storage") {
    Fixture fx;
    // a lock taken, then read again by an inlined check
    const std::string lock = "(tstore 0x929eee149b4bd21268 1)", test = "(tload 0x929eee149b4bd21268)";
    CHECK(taken(decided({lock}, test)));
    CHECK(taken(decided({lock, kStatic}, test)));
    CHECK(!taken(decided({lock, kCall}, test)));
    // another key that may be the same one
    CHECK(!taken(decided({lock, "(tstore (calldataload 4) 0)"}, test)));
    CHECK(taken(decided({lock, "(tstore 5 0)"}, test)));
    // a value the key is part of, read before the write: not what the word
    // holds after it
    CHECK(!taken(decided({"(tstore 5 (add 1 (tload 5)))"}, "(eq (tload 5) 1)")));
}

TEST_CASE("r12 dead arms: a slot made of a copy of a read") {
    Fixture fx;
    // tmp1 = tokens[i]; streams[tmp1] = 1; then streams[tokens[i]] is read
    const std::string tokens = "(storage 160 0 (sha3 (sized 32 (calldataload 4)) (sized 32 3)))";
    const std::string copy = "(setvar tmp1 " + tokens + ")";
    const std::string store = "(store 256 0 (sha3 (sized 32 tmp1) (sized 32 5)) 1)";
    const std::string test = "(storage 256 0 (sha3 (sized 32 " + tokens + ") (sized 32 5)))";
    CHECK(taken(decided({copy, store}, test)));
    // the other way: written by the read, tested by the copy
    const std::string store2 = "(store 256 0 (sha3 (sized 32 " + tokens + ") (sized 32 5)) 1)";
    CHECK(taken(decided({copy, store2}, "(storage 256 0 (sha3 (sized 32 tmp1) (sized 32 5)))")));
    // tokens[i] written between: another stream
    CHECK(!taken(decided({copy, store, "(store 160 0 (sha3 (sized 32 (calldataload 4)) (sized 32 3)) (calldataload 36))"},
                         test)));
    // tokens[j]: maybe the same one
    CHECK(!taken(decided({copy, store, "(store 160 0 (sha3 (sized 32 (calldataload 68)) (sized 32 3)) (calldataload 36))"},
                         test)));
    // the variable set again
    CHECK(!taken(decided({copy, "(setvar tmp1 (calldataload 36))", store}, test)));
}

TEST_CASE("r12 dead arms: a slot next to the number a mapping is laid out at") {
    Fixture fx;
    // a namespace: a mapping at its base, a flag eight slots after it
    const std::string base = "0xd2846a11a8bb8c4f0ba4b4ef5e7a5c0b1c0f0a4e5b5e4f3c2d1e0f9a8b7c6db4",
                      flag = "0xd2846a11a8bb8c4f0ba4b4ef5e7a5c0b1c0f0a4e5b5e4f3c2d1e0f9a8b7c6dbc";
    const std::string set = "(store 8 0 " + flag + " 1)", test = "(storage 8 0 " + flag + ")";
    const auto entry = [](const std::string& key, const std::string& at) {
        return "(store 256 0 (sha3 (sized 32 " + key + ") (sized 32 " + at + ")) 7)";
    };
    CHECK(taken(decided({set, entry("(calldataload 4)", base)}, test)));
    // a mapping of a mapping's: the number is in what the inner hash hashes
    CHECK(taken(decided({set, entry("(calldataload 4)", "(sha3 (sized 32 (calldataload 36)) (sized 32 " + base + "))")},
                        test)));
    // a hash of nothing near it: the number may be that very slot, worked
    // out beforehand
    CHECK(!taken(decided({set, entry("(calldataload 4)", "5")}, test)));
    // 2^64 slots away or more: not said
    CHECK(!taken(decided(
        {set, entry("(calldataload 4)", "0xd2846a11a8bb8c4f0ba4b4ef5e7a5c0b1c0f0a4e5b5e4f3d2d1e0f9a8b7c6dbc")}, test)));
}

TEST_CASE("r12 dead arms: the write a test reads kept among many") {
    Fixture fx;
    // a guard's store, sixty others - more than are kept -, its test
    std::string t = "{(store 256 0 5 2) ";
    for (int i = 0; i < 60; ++i) t += "(store 256 0 " + std::to_string(100 + i) + " (calldataload " + std::to_string(4 + 32 * i) + ")) ";
    t += "(if (eq (storage 256 0 5) 2)" + kArms + " (stop)}";
    const Value v = V(t.c_str());
    const Value u = S::cleanup_conds(v);
    CHECK_MESSAGE(same_runs(v, u), dump_trace(u));
    CHECK(taken(u));
}

TEST_CASE("r12 dead arms: what the arms of a test store") {
    Fixture fx;
    // both arms leave the same word; one of them only: not known
    const std::string both = "(if (calldataload 4) {(tstore 5 1) (store 256 0 9 1)} {(tstore 5 1)})";
    const std::string one = "(if (calldataload 4) {(tstore 5 1)} {(store 256 0 9 1)})";
    CHECK(count_op(decided({both}, "(tload 5)"), Op::IF) == 1);
    CHECK(count_op(decided({one}, "(tload 5)"), Op::IF) == 2);
}

// (c00113's maxWithdraw: `assert a + b >= a`, then `a + b > 0` where b isn't 0)
TEST_CASE("r12 dead arms: a checked sum of which one part is not 0") {
    Fixture fx;
    const std::string a = "(calldataload 4)", b = "(calldataload 36)", sum = "(add " + a + " " + b + ")";
    const auto fails = [](const std::string& c) { return "(if " + c + " {(revert None)} {})"; };
    const std::string some = fails("(iszero " + b + ")");
    for (const std::string& checked : {fails("(lt " + sum + " " + a + ")"), fails("(lt " + sum + " " + b + ")")})
        for (const std::string& test : {"(iszero " + sum + ")", "(gt " + sum + " 0)", "(iszero (gt " + sum + " 0))", sum}) {
            CHECK_MESSAGE(taken(decided({checked, some}, test)), checked, test);
            // no word of either, or a sum that may wrap to 0
            CHECK_MESSAGE(!taken(decided({checked}, test)), checked, test);
            CHECK_MESSAGE(!taken(decided({some}, test)), test);
        }
    // one more: never 0 where it doesn't wrap
    CHECK(taken(decided({fails("(lt (add 1 " + a + ") " + a + ")")}, "(iszero (add 1 " + a + "))")));
}
