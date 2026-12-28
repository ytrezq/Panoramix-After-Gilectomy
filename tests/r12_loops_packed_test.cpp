// Round 12, T15: a packed array copied out of the storage, element by element -
// uint32[], uint8[], bool[], int24[]: eight, thirty-two, ten of them to a slot -,
// as one write of the values it packs (loops/packed.cpp; WORDS' packed kind,
// mem/memory.hpp). Each rewrite run in the trace machine beside the original, on
// storages of random words, for no element to eleven.
#include "mem/memory.hpp"
#include "output/output.hpp"
#include "r12_loops_support.hpp"

using namespace r12;

namespace {

struct FullWords {
    FullWords() { World::full_words = true; }
    ~FullWords() { World::full_words = false; }
};

std::string num(i64 x) { return std::to_string(x); }

// n, how many elements: 0 to 11 in the worlds, below 256 by the path's check
const std::string kCount = "(calldataload 4)";

// a compiler's loop for elements of k bytes, n of them, from the slot 9 on: `read`
// the word read with W the slot's word shifted down (W: the element from the first
// bit on); peeled: the first one written before the loop
struct Loop {
    i64 k = 4;
    std::string read = "(mask_shl 32 0 0 W)";
    bool peeled = false;
    std::string byte0 = "0", step = "", after = "", first = "";
    std::string text() const {
        const std::string carry = "(div (add " + num(2 * k - 1) + " loop2) 32)";
        const std::string next2 = "(mul (add " + (step.empty() ? num(k) : step) + " loop2) (add 1 (mul -1 " + carry + ")))", next1 = "(add loop1 " + carry + ")";
        const std::string word = "(div (storage 256 0 (add 9 " + (peeled ? next1 : "loop1") + ")) (exp 256 " + (peeled ? next2 : "loop2") + "))";
        std::string v = read;
        v.replace(v.find("W"), 1, word);
        const std::string at = peeled ? "(add 32 loop0)" : "loop0", end = "(add 512 (mul 32 " + kCount + "))";
        const std::string loop = "(while (gt " + end + " " + at + ") {(setmem (range " + at + " 32) " + v + ") (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 " + next1 +
                                 ") (setvar loop2 " + next2 + ")})} loopid1 {(setvar loop0 512) (setvar loop1 0) (setvar loop2 " + byte0 + ")})";
        return "{(if (lt " + kCount + " 256) {" + (peeled ? "(if " + kCount + " {" + (first.empty() ? "" : "(setmem (range 512 32) " + first + ") ") + loop + "} {})" : loop) + " (return (data (mem (range 512 (mul 32 " + kCount + "))) (sized 32 " +
               (after.empty() ? "1" : after) + ")))} {(stop)})}";
    }
};

}  // namespace

TEST_CASE("r12 packed: an array of narrow values copied out of its slots (c00041, c00077, c01035)") {
    Fixture f;
    FullWords full;
    auto one = [](const Loop& l, i64 bits, bool cleaned = false) {
        const Value u = passed(l.text(), normal(setmems));
        CHECK(!has_op(u, Op::WHILE));
        CHECK(count_op(u, Op::SETMEM) == 1);
        CHECK(count_op(u, Op::WORDS) == (cleaned ? 2 : 1));
        CHECK(dump_trace(u).find("(words 5 " + num(bits) + " (storage_range 9 ") != std::string::npos);
    };
    one(Loop{}, 32);
    one(Loop{.k = 1, .read = "(mask_shl 8 0 0 W)"}, 8);
    one(Loop{.k = 16, .read = "(mask_shl 128 0 0 W)"}, 128);
    one(Loop{.k = 1, .read = "(bool (mask_shl 8 0 0 W))"}, 8, true);
    // ten to a slot, two bytes of each unused; signed
    one(Loop{.k = 3, .read = "(mask_shl 24 0 0 W)"}, 24);
    one(Loop{.k = 3, .read = "(signextend 2 W)"}, 24, true);
    // the first element before the loop, the others from the second on
    one(Loop{.peeled = true, .first = "(storage 32 0 9)"}, 32);
    one(Loop{.k = 1, .read = "(mask_shl 8 0 0 W)", .peeled = true, .first = "(mask_shl 8 0 0 (storage 256 0 9))"}, 8);
}

TEST_CASE("r12 packed: what isn't the next element each time, or is read on, stays a loop") {
    Fixture f;
    FullWords full;
    auto stays = [](const Loop& l) { CHECK(has_op(passed(l.text(), normal(setmems)), Op::WHILE)); };
    stays(Loop{.step = "8"});
    stays(Loop{.byte0 = "4"});
    stays(Loop{.byte0 = "1"});
    stays(Loop{.after = "loop1"});
    stays(Loop{.after = "loop2"});
    stays(Loop{.peeled = true});
    stays(Loop{.peeled = true, .first = "(storage 32 0 10)"});
    // the counter's last value, read after it: set
    const Value u = passed(Loop{.after = "loop0"}.text(), normal(setmems));
    CHECK(!has_op(u, Op::WHILE));
    CHECK(count_op(u, Op::SETVAR) == 1);
}

TEST_CASE("r12 packed: what the memory holds after the copy, its text") {
    Fixture f;
    FullWords full;
    // returned whole, encoded again
    const Value u = passed(Loop{}.text(), whole);
    CHECK(!has_op(u, Op::SETMEM));
    CHECK(count_op(u, Op::WORDS) == 1);
    CHECK(output::print_trace(u).find("uint32[](packed stor[9 len cd[4]])") != std::string::npos);
    // its first values, one of them, one past the first: known, known, the memory's
    const Value w = V("(words 5 32 (storage_range 9 40))");
    CHECK(mem::slice(w, V("0"), V("64")) == std::optional<Value>(V("(words 5 32 (storage_range 9 2))")));
    CHECK(mem::slice(w, V("0"), V("32")) == std::optional<Value>(mem::sized(V("32"), mem::clean_word(mem::WordKind::Low, 32, V("(storage 256 0 9)")))));
    CHECK(!mem::slice(w, V("32"), V("64")));
    const Value two[2] = {w, V("(words 5 32 (storage_range 49 8))")};
    CHECK(mem::concat(two).is(Op::DATA, 2));
    CHECK(mem::words(mem::WordKind::Low, 64, w) == w);
}
