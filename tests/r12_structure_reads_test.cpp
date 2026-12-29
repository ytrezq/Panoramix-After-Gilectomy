// Round 12, package 7: a condition of several parts is one line (src/output/
// one_read.cpp) - `require a or b` as the source has it, where each part was
// named for the next line's test -, and what both arms of a test end with is
// printed once (one_tail.cpp). Each ast runs before and after in the trace
// machine; what keeps its name; random asts.
#include "r8_support.hpp"

#include "output/output.hpp"

#include <random>
#include <string>

using namespace pan;
using namespace r8;

namespace {

// the ast with the truth values named for one read in the line that reads
// them, checked by execution
Value read_there(const std::string& text) {
    const Value t = V(text.c_str());
    const Value u = output::one_read(t, {});
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
std::string printed(const std::string& text) { return output::print_trace(read_there(text)); }

}  // namespace

TEST_CASE("r12 reads: a condition computed part by part") {
    Fixture fx;
    // require(cd[4] || cd[36] == msg.sender)
    const std::string either = "(setvar tmp5 (lor (calldataload 4) (eq caller (calldataload 36)))) ";
    CHECK(printed("{" + either + "(if (iszero tmp5) {(revert 0)} {}) (stop)}") ==
          "  if not (cd[4] or caller == cd[36]):\n      revert with 0\n");
    CHECK(printed("{" + either + "(if tmp5 {(store 256 0 1 7)} {}) (stop)}") ==
          "  if cd[4] or caller == cd[36]:\n      stor[1] = 7\n");
    // three parts, each named for the next
    const Value u = read_there(
        "{(setvar tmp5 (land (calldataload 4) (calldataload 36))) (setvar tmp6 (lor tmp5 (lt (calldataload 68) 9))) "
        "(setvar tmp7 (land tmp6 (iszero (calldataload 100)))) (if tmp7 {(store 256 0 1 7)} {(store 256 0 1 8)}) (stop)}");
    CHECK(count_op(u, Op::SETVAR) == 0);
    CHECK(output::print_trace(u) ==
          "  if (cd[4] and cd[36] or cd[68] < 9) and not cd[100]:\n      stor[1] = 7\n  else:\n      stor[1] = 8\n");
    // the fewest `not`s: the two sides turned where that takes some away
    CHECK(printed("{(setvar tmp5 (lor (iszero (calldataload 4)) (iszero (calldataload 36)))) "
                  "(if (iszero tmp5) {(store 256 0 1 7)} {(store 256 0 1 8)}) (stop)}") ==
          "  if cd[4] and cd[36]:\n      stor[1] = 7\n  else:\n      stor[1] = 8\n");
    CHECK(printed("{(setvar tmp5 (land (eq (calldataload 4) 3) (lt (calldataload 36) 9))) "
                  "(if (iszero tmp5) {(store 256 0 1 7)} {}) (stop)}") ==
          "  if cd[4] != 3 or cd[36] >= 9:\n      stor[1] = 7\n");
    // a value stored, returned
    CHECK(count_op(read_there("{" + either + "(store 8 0 3 (bool tmp5)) (stop)}"), Op::SETVAR) == 0);
    CHECK(printed("{" + either + "(return (bool tmp5))}") == "  return bool(cd[4] or caller == cd[36])\n");
    // a variable set for each of two tests, in the arms of a third
    const Value w = read_there("{(if (calldataload 68) {" + either + "(if tmp5 {(store 256 0 1 7)} {})} "
                               "{(setvar tmp5 (land (calldataload 100) 1)) (if tmp5 {(store 256 0 1 8)} {})}) (stop)}");
    CHECK(count_op(w, Op::SETVAR) == 0);
}

TEST_CASE("r12 reads: a value given for the return after it") {
    Fixture fx;
    CHECK(printed("{(if (calldataload 4) {(setvar tmp5 (div (calldataload 36) 10000)) (return tmp5)} {}) (setvar tmp5 0) (return tmp5)}") ==
          "  if cd[4]:\n      return cd[36] / 10000\n  return 0\n");
    // read elsewhere too, by another line, or past another line
    const auto kept = [](const std::string& text) { return count_op(read_there(text), Op::SETVAR); };
    CHECK(kept("{(setvar tmp5 (div (calldataload 36) 10000)) (store 256 0 1 tmp5) (return tmp5)}") == 1);
    CHECK(kept("{(if (calldataload 4) {(setvar tmp5 (div (calldataload 36) 7)) (return tmp5)} {}) (setvar tmp5 (calldataload 68)) (store 256 0 1 3) (return tmp5)}") == 2);
    CHECK(kept("{(setvar tmp5 (div (calldataload 36) 10000)) (return (add 1 tmp5))}") == 1);
    // a word of memory keeps its name
    CHECK(kept("{(setmem (range 0 32) (calldataload 4)) (setvar tmp5 (mem (range (calldataload 36) 32))) (return tmp5)}") == 1);
    // (nor where it is a truth value, or one of its parts: into that one's line alone)
    const std::string byte = "(setmem (range 0 32) (calldataload 4)) (setvar tmp5 (eq 7 (mem (range (mask_shl 5 0 0 (calldataload 36)) 32)))) ";
    CHECK(kept("{" + byte + "(return tmp5)}") == 1);
    CHECK(kept("{" + byte + "(setvar tmp6 (lor tmp5 (eq caller (calldataload 68)))) (return tmp6)}") == 1);
    CHECK(kept("{" + byte + "(if tmp5 {(revert None)} {}) (stop)}") == 0);
}

TEST_CASE("r12 reads: what keeps its name") {
    Fixture fx;
    const auto kept = [](const std::string& text) { return count_op(read_there(text), Op::SETVAR); };
    const std::string set = "(setvar tmp5 (lor (calldataload 4) (calldataload 36))) ";
    // read again: past the test, in an arm, twice by the test
    CHECK(kept("{" + set + "(if tmp5 {(store 256 0 1 7)} {}) (return tmp5)}") == 1);
    CHECK(kept("{" + set + "(if tmp5 {(store 256 0 1 tmp5)} {}) (stop)}") == 1);
    CHECK(kept("{" + set + "(if (land tmp5 (lt tmp5 9)) {(store 256 0 1 7)} {}) (stop)}") == 1);
    // two reads of one line's, another set that none reads
    CHECK(kept("{" + set + "(setvar tmp6 (land tmp5 (calldataload 68))) (setvar tmp7 (land tmp5 (calldataload 100))) "
               "(if (land tmp6 tmp7) {(store 256 0 1 7)} {}) (setvar tmp5 (lt caller 3)) (stop)}") == 4 - 2);
    // a line between that is none of these: a store may change what it reads
    CHECK(kept("{(setvar tmp5 (lt (storage 256 0 1) 9)) (store 256 0 1 (calldataload 4)) (if tmp5 {(store 256 0 2 7)} {}) (stop)}") == 1);
    // ... a name its value reads, set again
    CHECK(kept("{(setvar tmp6 (lt (calldataload 4) 9)) (setvar tmp5 (land tmp6 (calldataload 36))) (setvar tmp6 (lt (calldataload 68) 9)) "
               "(if (land tmp5 tmp6) {(store 256 0 1 7)} {}) (stop)}") == 1);
    // read as a number, not as a truth value: an operand like another
    CHECK(kept("{" + set + "(store 256 0 1 (add 1 tmp5)) (stop)}") == 1);
    // set before a loop, read by its test each round
    CHECK(kept("{" + set + "(while (land tmp5 (lt loop1 3)) {(store 256 0 loop1 7) (continue loopid1 {(setvar loop1 (add 1 loop1))})} "
               "loopid1 {(setvar loop1 0)}) (stop)}") == 1 + 2);
}

TEST_CASE("r12 reads: what may fail stays where it was evaluated") {
    Fixture fx;
    // (SafeMath calls: not run here)
    const auto names = [](const char* text) { return count_op(output::one_read(V(text), {}), Op::SETVAR); };
    // the first thing the test evaluates
    CHECK(names("{(setvar tmp5 (lt (safemath 0 (calldataload 4) 5) 9)) (if (lor tmp5 (calldataload 36)) {(store 256 0 1 7)} {}) (stop)}") == 0);
    // a side a run may skip
    CHECK(names("{(setvar tmp5 (lt (safemath 0 (calldataload 4) 5) 9)) (if (lor (calldataload 36) tmp5) {(store 256 0 1 7)} {}) (stop)}") == 1);
    // past another line: that one may stay
    CHECK(names("{(setvar tmp5 (lt (safemath 0 (calldataload 4) 5) 9)) (setvar tmp6 (lt (calldataload 36) 9)) "
                "(if (land tmp5 tmp6) {(store 256 0 1 7)} {}) (stop)}") == 1);
}

TEST_CASE("r12 reads: a line too wide keeps its name") {
    Fixture fx;
    // (nine parts of 40 characters each: the first six in one line, 240 of them at most)
    std::string t = "{";
    std::string last;
    for (u32 i = 0; i < 9; ++i) {
        const std::string part = "(eq (calldataload " + std::to_string(4 + 32 * i) + ") 0x1111111111111111111111111111111111)";
        const std::string name = "tmp" + std::to_string(i + 1);
        t += "(setvar " + name + " " + (i ? "(lor " + last + " " + part + ")" : part) + ") ";
        last = name;
    }
    t += "(if (iszero " + last + ") {(revert 0)} {}) (stop)}";
    const std::string text = printed(t);
    INFO(text);
    u32 lines = 0;
    for (usize at = 0; at < text.size(); ++lines) {
        const usize end = text.find('\n', at);
        CHECK(end - at <= 240);
        at = end + 1;
    }
    CHECK(lines < 7);
    CHECK(lines > 3);
}

TEST_CASE("r12 tails: what both arms of a test end with is printed once") {
    Fixture fx;
    const auto once = [](const std::string& text) {
        const Value t = V(text.c_str());
        const Value u = output::one_tail(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return output::print_trace(u);
    };
    // x differs, y doesn't, nor what is stored
    CHECK(once("{(if (calldataload 4) {(setvar tmp1 5) (setvar tmp2 caller) (store 256 0 1 tmp2)} "
               "{(setvar tmp1 7) (setvar tmp2 caller) (store 256 0 1 tmp2)}) (return tmp1)}") ==
          "  if cd[4]:\n      _1 = 5\n  else:\n      _1 = 7\n  _2 = caller\n  stor[1] = _2\n  return _1\n");
    // one arm nothing else, in an arm of another, in a loop
    CHECK(once("{(if (calldataload 4) {(store 256 0 1 7)} {(if (calldataload 36) {(store 256 0 2 8) (store 256 0 1 7)} {(store 256 0 1 7)})}) (stop)}") ==
          "  if not cd[4]:\n      if cd[36]:\n          stor[2] = 8\n  stor[1] = 7\n");
    CHECK(count_op(output::one_tail(V("{(while (lt loop1 3) {(if (calldataload 4) {(store 256 0 loop1 9) (store 256 0 7 7)} {(store 256 0 7 7)}) "
                                      "(continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)}) (stop)}")),
                   Op::STORE) == 2);
    // what ends both arms stays in each: the check reads as one
    const std::string guard = "{(if (calldataload 4) {(revert 0)} {(store 256 0 1 7) (revert 0)})}";
    CHECK(output::one_tail(V(guard.c_str())) == V(guard.c_str()));
    // the same calls' numbers, another order: nothing in common at their ends
    const std::string other = "{(if (calldataload 4) {(store 256 0 1 7) (store 256 0 2 8)} {(store 256 0 2 8) (store 256 0 1 7)}) (stop)}";
    CHECK(output::one_tail(V(other.c_str())) == V(other.c_str()));
}

TEST_CASE("r12 tails: the same call at the end of both arms, its number its own in each") {
    Fixture fx;
    const auto once = [](const std::string& text) {
        const Value t = V(text.c_str()), u = output::one_tail(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return count_op(u, Op::CALL);
    };
    // target.f(); require(success); x = what it returned
    const auto end = [](const std::string& id, const std::string& name, const std::string& target = "(calldataload 36)") {
        return "(call " + id + " gas " + target + " 0 (sized 4 0x01020304) None) (if (iszero (call_success " + id + ")) {(revert (returndata_bytes " + id +
               " 0 (returndatasize " + id + ")))} {}) (setvar " + name + " (returndata_bytes " + id + " 0 32)) ";
    };
    const auto arms = [](const std::string& t, const std::string& e, const std::string& after = "(return tmp5)") {
        return "{(if (calldataload 4) {(store 256 0 1 7) " + t + "} {(store 256 0 1 8) " + e + "}) " + after + "}";
    };
    CHECK(once(arms(end("1", "tmp5"), end("2", "tmp5"))) == 1);
    // the name each gives it, read in its own end alone
    CHECK(once(arms(end("1", "tmp6") + "(setvar tmp5 (add 1 tmp6)) ", end("2", "tmp7") + "(setvar tmp5 (add 1 tmp7)) ")) == 1);
    // read past the join, or set before the two ends
    CHECK(once(arms(end("1", "tmp6"), end("2", "tmp7"), "(return tmp6)")) == 2);
    CHECK(once(arms("(setvar tmp6 3) " + end("1", "tmp5", "tmp6"), "(setvar tmp7 9) " + end("2", "tmp5", "tmp7"))) == 2);
    // what one of the two returned, told past the join
    CHECK(once(arms(end("1", "tmp5"), end("2", "tmp5"), "(return (add tmp5 (returndatasize 1)))")) == 2);
    // other arguments, another order of two calls
    CHECK(once(arms(end("1", "tmp5"), end("2", "tmp5", "(calldataload 68)"))) == 2);
    CHECK(once(arms(end("1", "tmp5") + end("3", "tmp5", "caller"), end("2", "tmp5", "caller") + end("4", "tmp5"))) == 4);
    // two calls each, the second given what the first returned
    CHECK(once(arms(end("1", "tmp6") + end("3", "tmp5", "tmp6"), end("2", "tmp7") + end("4", "tmp5", "tmp7"))) == 2);
    CHECK(once(arms(end("1", "tmp6") + end("3", "tmp5", "tmp6"), end("2", "tmp7") + end("4", "tmp5", "(calldataload 36)"))) == 4);
    // a loop each, its variables its own
    const auto loop = [](const std::string& id, const std::string& v) {
        return "(while (lt " + v + " 3) {(store 256 0 " + v + " 9) (continue loopid" + id + " {(setvar " + v + " (add 1 " + v + "))})} loopid" + id +
               " {(setvar " + v + " 0)}) ";
    };
    const auto loops = [&](const std::string& text) {
        const Value t = V(text.c_str()), u = output::one_tail(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return count_op(u, Op::WHILE);
    };
    CHECK(loops(arms(loop("1", "loop1"), loop("2", "loop2"), "(stop)")) == 1);
    CHECK(loops(arms(loop("1", "loop1") + "(setvar tmp5 loop1) ", loop("2", "loop2") + "(setvar tmp5 loop2) ")) == 1);
    CHECK(loops(arms(loop("1", "loop1"), loop("2", "loop2") + "(setvar tmp5 loop2) ", "(stop)")) == 2);
}

TEST_CASE("r12 reads: random asts run as before") {
    Fixture fx;
    u32 before = 0, after = 0;
    for (u32 seed = 0; seed < 400; ++seed) {
        std::mt19937 rng(seed);
        const auto pick = [&](usize n) { return u32(rng() % n); };
        u32 names = 0, loops = 0;
        std::vector<std::string> set;  // the variables set so far
        const auto word = [&]() -> std::string {
            return pick(3) ? "(calldataload " + std::to_string(4 + 32 * pick(5)) + ")" : "(storage 256 0 " + std::to_string(pick(3)) + ")";
        };
        auto test = [&](auto&& self, u32 depth) -> std::string {
            switch (pick(depth ? 7 : 3)) {
                case 0: return "(lt " + word() + " " + word() + ")";
                case 1:
                case 2: return set.empty() ? "(iszero " + word() + ")" : set[set.size() - 1 - pick(std::min<usize>(set.size(), 3))];
                case 3: return "(iszero " + self(self, depth - 1) + ")";
                case 4: return "(bool " + self(self, depth - 1) + ")";
                case 5: return "(land " + self(self, depth - 1) + " " + self(self, depth - 1) + ")";
                default: return "(lor " + self(self, depth - 1) + " " + self(self, depth - 1) + ")";
            }
        };
        auto lines = [&](auto&& self, u32 depth) -> std::string {
            std::string s;
            const usize had = set.size();
            for (u32 n = 2 + pick(5); n; --n) {
                const u32 k = pick(10);
                if (k < 5) {
                    const std::string name = pick(5) || set.empty() ? "tmp" + std::to_string(++names) : set[pick(set.size())];
                    s += "(setvar " + name + " " + test(test, 2) + ") ";
                    set.push_back(name);
                } else if (k < 6) {
                    s += "(store 256 0 " + std::to_string(pick(3)) + " " + test(test, 1) + ") ";
                } else if (k < 9 && depth) {
                    const std::string c = test(test, 2), a = self(self, depth - 1), b = pick(2) ? self(self, depth - 1) : "";
                    s += "(if " + c + " {" + a + "} {" + b + "}) ";
                } else if (depth) {
                    const std::string id = std::to_string(++loops);
                    s += "(while (lt loop" + id + " 3) {" + self(self, depth - 1) + "(continue loopid" + id + " {(setvar loop" + id +
                         " (add 1 loop" + id + "))})} loopid" + id + " {(setvar loop" + id + " 0)}) ";
                }
            }
            // (a name an arm sets is read in it alone)
            set.resize(had);
            return s;
        };
        std::string t = "{(setvar tmp1 (lt caller 9)) ";
        names = 1;
        set.push_back("tmp1");
        t += lines(lines, 3) + "(return " + test(test, 1) + ")}";
        INFO(t);
        before += count_op(V(t.c_str()), Op::SETVAR);
        after += count_op(read_there(t), Op::SETVAR);
        // (their tails too)
        const Value was = V(t.c_str()), now = output::one_tail(was);
        CHECK_MESSAGE(same_runs(was, now), dump_trace(was) << "\n->\n" << dump_trace(now));
    }
    CHECK(after < before);
}
