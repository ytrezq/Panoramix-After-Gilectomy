// Round 12: the words the contract is given that are checked below 2^64 on the
// way to every position made of them (simplify/checked_words.cpp) - words a loop
// reads another of at every iteration, words of an answer of a call it makes
// again -, small words for the algebra (alg::set_variables).
#include "r8_support.hpp"

#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

// what each variable is set to, sorted as simplify_trace's
std::vector<std::pair<Value, Value>> values_of(Value trace) {
    std::vector<std::pair<Value, Value>> pairs;
    std::vector<Value> todo{trace};
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (!(v.is_list() || v.is_expr())) continue;
        if (v.is(Op::SETVAR, 2)) {
            const std::pair<Value, Value> p{v[0], v[1]};
            if (std::find(pairs.begin(), pairs.end(), p) == pairs.end()) pairs.push_back(p);
            continue;
        }
        if (v.is_expr() && !has(v.op(), LINE)) continue;
        for (Value x : v.children()) todo.push_back(x);
    }
    std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) {
        const int c = compare(a.first, b.first);
        return c != 0 ? c < 0 : compare(a.second, b.second) < 0;
    });
    return pairs;
}
// the word is one of those of the trace
bool small(const std::string& text, const std::string& word) {
    const Value t = V(text);
    const auto values = values_of(t);
    alg::set_variables(values, {});
    // (no call is said to run once)
    const std::vector<Value> ws = simplify::checked_words(t, values, [](Value) { return false; });
    alg::clear_variables();
    return std::find(ws.begin(), ws.end(), V(word)) != ws.end();
}

const std::string kMax = "0xffffffffffffffff";
std::string check(const std::string& w) { return " (if (gt " + w + " " + kMax + ") {(revert None)} {})"; }
std::string store(const std::string& w) { return " (setmem (range (add 160 " + w + ") 32) (sized 32 0))"; }
std::string loop(const std::string& body, const std::string& more = "", const std::string& start = "") {
    return " (while (lt loop0 3) {" + body + " (continue loopid1 {(setvar loop0 (add 1 loop0))" + more + "})} loopid1 {(setvar loop0 0)" + start + "})";
}
const std::string kWord = "(calldataload (add 4 (mul 32 loop0)))", kAnswer = "(returndata_bytes 1 0 32)", kCall = " (call 1 gas 0xdead 0 None None)";

}  // namespace

TEST_CASE("r12 path checks: a word of the calldata a loop reads another of at every iteration") {
    Fixture fx;
    CHECK(small("{" + loop(check(kWord) + store(kWord)) + " (stop)}", kWord));
    // a position before the check, one without
    CHECK(!small("{" + loop(store(kWord) + check(kWord) + store(kWord)) + " (stop)}", kWord));
    CHECK(!small("{" + loop(store(kWord)) + " (stop)}", kWord));
    // past the loop: the word of an index no iteration checked
    CHECK(!small("{" + loop(check(kWord) + store(kWord)) + store(kWord) + " (stop)}", kWord));
    // in a branch that checks it; past the join
    const std::string branch = " (if (calldataload 100) {" + check(kWord) + store(kWord) + "} {})";
    CHECK(small("{" + loop(branch) + " (stop)}", kWord));
    CHECK(!small("{" + loop(branch + store(kWord)) + " (stop)}", kWord));
}

TEST_CASE("r12 path checks: a word whose place a line moves") {
    Fixture fx;
    const std::string w = "(calldataload tmp1)", first = "{(setvar tmp1 4)", next = " (setvar tmp1 36)";
    CHECK(small(first + check(w) + store(w) + next + check(w) + store(w) + " (stop)}", w));
    CHECK(!small(first + check(w) + store(w) + next + store(w) + " (stop)}", w));
    // moved by the loop: checked again before its head, or not
    const auto moved = [&](const std::string& more) {
        return first + check(w) + loop(store(w) + " (setvar tmp1 (add 32 tmp1))" + more) + " (stop)}";
    };
    CHECK(small(moved(check(w)), w));
    CHECK(!small(moved(""), w));
}

TEST_CASE("r12 path checks: a variable, a word of memory that holds a value not checked") {
    Fixture fx;
    const std::string w = "(calldataload tmp1)", first = "{(setvar tmp1 4) (setvar tmp5 (calldataload tmp1))";
    // the variable's own value checked by the word's check, by its own
    CHECK(small(first + check(w) + store("tmp5") + " (stop)}", w));
    CHECK(small(first + check("tmp5") + store(w) + " (stop)}", w));
    // the word another one since: its check says nothing of the variable's
    const std::string moved = first + " (setvar tmp1 36)" + check(w) + store(w);
    CHECK(!small(moved + store("tmp5") + " (stop)}", w));
    CHECK(small(moved + check("tmp5") + store("tmp5") + " (stop)}", w));
    // copied to another variable
    CHECK(!small(moved + " (setvar tmp6 tmp5)" + store("tmp6") + " (stop)}", w));
    // read back from memory
    const std::string kept = "{(setmem (range 0 32) (sized 32 (calldataload 4)))", back = store("(mem (range 0 32))");
    CHECK(small(kept + check("(calldataload 4)") + back + store("(calldataload 4)") + " (stop)}", "(calldataload 4)"));
    CHECK(!small(kept + back + check("(calldataload 4)") + store("(calldataload 4)") + " (stop)}", "(calldataload 4)"));
}

TEST_CASE("r12 path checks: a word of the answer of a call a loop makes again") {
    Fixture fx;
    CHECK(small("{" + loop(kCall + check(kAnswer) + store(kAnswer)) + " (stop)}", kAnswer));
    // the last answer, past the loop
    CHECK(small("{" + kCall + check(kAnswer) + loop(kCall + check(kAnswer) + store(kAnswer)) + store(kAnswer) + " (stop)}", kAnswer));
    // checked, then another
    CHECK(!small("{" + loop(kCall + check(kAnswer) + kCall + store(kAnswer)) + " (stop)}", kAnswer));
    CHECK(!small("{" + kCall + check(kAnswer) + loop(store(kAnswer) + kCall) + " (stop)}", kAnswer));
}

// A write of n bytes ran out of gas unless n is below 2^64: past it the word is
// checked, whatever the code tests.
TEST_CASE("r12 path checks: the number of bytes a write has written") {
    Fixture fx;
    const std::string n = "(calldataload 36)", data = "(calldata_bytes 68 " + n + ")";
    const auto copy = [&](const std::string& at, const std::string& len) { return " (setmem (range " + at + " " + len + ") " + data + ")"; };
    CHECK(small("{" + copy("160", n) + store(n) + " (stop)}", n));
    // the length first written, the length of a variable, of a copy in memory
    CHECK(small("{(setmem (range 128 32) (sized 32 " + n + "))" + copy("160", n) + store("(mem (range 128 32))") + store(n) + " (stop)}", n));
    CHECK(small("{(setvar tmp5 " + n + ")" + copy("160", "tmp5") + store(n) + store("tmp5") + " (stop)}", n));
    CHECK(small("{(setmem (range 160 " + n + ") (mem (range 512 " + n + ")))" + store(n) + " (stop)}", n));
    // at every iteration, another word each time
    const std::string each = " (setmem (range 160 " + kWord + ") (calldata_bytes 68 " + kWord + "))";
    CHECK(small("{" + loop(each + store(kWord)) + " (stop)}", kWord));
    CHECK(!small("{" + loop(each) + store(kWord) + " (stop)}", kWord));
    // (its own place too: where n isn't below 2^64 the run ends there)
    CHECK(small("{" + copy("(add 160 " + n + ")", n) + store(n) + " (stop)}", n));
    // a position before it, a write on one path
    CHECK(!small("{" + store(n) + copy("160", n) + " (stop)}", n));
    CHECK(!small("{(if (calldataload 4) {" + copy("160", n) + "} {})" + store(n) + " (stop)}", n));
    // so many words: the product may have wrapped; as many bytes rounded up
    CHECK(!small("{" + copy("160", "(mul 32 " + n + ")") + store(n) + " (stop)}", n));
    CHECK(!small("{" + copy("160", "(mask_shl 251 5 0 (add 31 " + n + "))") + store(n) + " (stop)}", n));
}

// What it is for: the place a loop writes at doesn't wrap around to the words
// below it.
TEST_CASE("r12 path checks: what a loop's checked places leave") {
    Fixture fx;
    Value u = whole(("{(setmem (range 128 32) (sized 32 (calldataload 164)))" + loop(check(kWord) + store(kWord)) + " (return (mem (range 128 32)))}").c_str());
    Value r = find_line(u, Op::RETURN);
    REQUIRE(!r.nil());
    CHECK_MESSAGE(r[0] == V("(sized 32 (calldataload 164))"), dump_trace(u));
    u = whole(("{(setmem (range 128 32) (sized 32 (calldataload 164)))" + loop(store(kWord)) + " (return (mem (range 128 32)))}").c_str());
    r = find_line(u, Op::RETURN);
    REQUIRE(!r.nil());
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(u));
}

// Two strings given to a function that checks no length, copied one after the
// other: the second doesn't wrap around to the free pointer's word.
TEST_CASE("r12 path checks: the free pointer past copies of lengths no line tests") {
    Fixture fx;
    // (the calldata's last word but one, 0 in every world: a run that writes)
    const std::string n = "(calldataload 1000)", m = "(calldataload 1032)", up = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const auto text = [&](const std::string& first) {
        return "{(setmem (range 64 32) (sized 32 4096)) (setmem (range 160 32) (sized 32 " + n + "))" + first + " (setmem (range (add 224 " + up + ") " + m +
               ") (calldata_bytes 100 " + m + ")) (return (mem (range 64 32)))}";
    };
    Value u = whole(text(" (setmem (range 192 " + n + ") (calldata_bytes 68 " + n + "))").c_str());
    CHECK_MESSAGE(last(u) == V("(return (sized 32 4096))"), dump_trace(u));
    // (the first of them not copied: nothing says its length is one)
    u = whole(text("").c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}
