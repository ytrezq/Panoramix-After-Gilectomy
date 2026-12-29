// Round 12: a string of the storage copied to memory (mem/memory.hpp,
// MemState::string_bytes; its meet).
//
// solc copies `string name` as its slot keeps it: nothing where its length n is
// 0, the slot's word but its low byte where n is below 32, else the words at
// keccak(slot). Past those two tests both paths hold the string's n bytes,
// `name[all]` - and the text had `mem[p len n]`, the two copies and their tests.
//
// Every pass is checked by running the trace before and after in the trace
// machine, on slots of both forms and on words no string has: an odd word whose
// length is below 32, an even one whose length is past 31. The copy reads these by
// their length, not by their low bit; so does SALL (exec/machine.cpp getter_bytes).
#include "r12_loops_support.hpp"

#include "algebra/compare.hpp"
#include "mem/memory.hpp"
#include "simplify/joined.hpp"

using namespace r12;

namespace {

// the string at slot 3: its low byte the seed's; every other slot a random word
struct Strings final : exec::SimpleHost {
    u64 seed;
    explicit Strings(u64 s) : seed(s) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 4; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_answer = exec::CallResult{true, std::vector<u8>(64, u8(seed))};
    }
    Word256 initial(const Word256& slot) override {
        u8 b[32];
        slot.to_be(b);
        u64 h = seed;
        for (u8 x : b) h = mix(h ^ x);
        Word256 w;
        for (int k = 0; k < 4; ++k) w.limb[k] = mix(h + u64(k) * 0x9e3779b97f4a7c15ull);
        if (slot == Word256::of(3)) {
            static constexpr u8 low[] = {0,          2 * 1,      2 * 5,      2 * 31,     2 * 32 + 1, 2 * 33 + 1, 2 * 64 + 1,
                                         2 * 97 + 1, 2 * 7 + 1,  2 * 40,     254,        255,        1};
            const u8 k = low[seed % std::size(low)];
            if (k & 1) return Word256::of(k);  // (its length and the bit, no more)
            w.limb[0] = (w.limb[0] & ~u64(0xff)) | k;
        }
        return w;
    }
};

bool same_strings(Value t, Value u) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < 52; ++s) {
        Strings w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug || a.status != b.status || a.data != b.data ||
            w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << exec::status_name(a.status) << " " << a.note << " / " << exec::status_name(b.status)
                             << " " << b.note);
            return false;
        }
    }
    return true;
}

Value simplified(const std::string& text) {
    const Value t = V(text.c_str()), u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_strings(t, u), text << "\n->\n" << dump_trace(u));
    return u;
}

const std::string kLen = "(storage 256 0 (length (loc 3)))";
const std::string kShort = "(sized 32 (mul 256 (storage 248 8 3)))";

// the words of an n long string, as the loop that copies them is a line
std::string words(const std::string& n, const std::string& less = "-1", const std::string& slot = "3") {
    return "(setmem (range 160 (add 32 (mask_shl 251 5 0 (add " + less + " " + n + ")))) (storage_range (sha3 (sized 32 " + slot +
           ")) (add 1 (mask_shl 251 5 -5 (add " + less + " " + n + ")))))";
}
std::string copied(const std::string& n, const std::string& test, const std::string& yes, const std::string& no) {
    return "(if " + n + " {(if " + test + " {" + yes + "} {" + no + "})} {})";
}
std::string hashed(const std::string& n) { return " (return (data (sized 32 (sha3 (mem (range 160 " + n + "))))))"; }
const std::string kWord = "(setmem (range 160 32) " + kShort + ")";

}  // namespace

TEST_CASE("r12 strings: a length decoded is below 2^255, rounding it up doesn't wrap") {
    Fixture fx;
    CHECK(alg::le(V(kLen.c_str()), V(("(mask_shl 251 5 0 (add 31 " + kLen + "))").c_str()), alg::Top::Word) == Tri::True);
}

TEST_CASE("r12 strings: the two forms of a string, its bytes past them" * doctest::skip(!mem::kStorageStrings)) {
    Fixture fx;
    const std::string set = "{(setvar tmp1 " + kLen + ") ";
    // the long form under the test, or under its else
    for (const std::string& t : {copied("tmp1", "(lt 31 tmp1)", words("tmp1"), kWord), copied("tmp1", "(ge 31 tmp1)", kWord, words("tmp1")),
                                 copied(kLen, "(lt 31 " + kLen + ")", words(kLen), kWord),
                                 // (no test of 0: the word written for no byte)
                                 "(if (lt 31 tmp1) {" + words("tmp1") + "} {" + kWord + "})"}) {
        const Value r = simplified(set + t + hashed("tmp1") + "}");
        CAPTURE(dump_trace(r));
        CHECK(has_op(r, Op::SALL));
        CHECK(!has_op(r, Op::MEM));
        CHECK(!has_op(r, Op::SETMEM));
        CHECK(!has_op(r, Op::IF));
    }
}

TEST_CASE("r12 strings: the length by the slot's low bit, the encoding checked" * doctest::skip(!mem::kStorageStrings)) {
    Fixture fx;
    const std::string bit = "(storage 1 0 3)";
    const std::string set = "{(if " + bit + " {(setvar tmp1 (storage 255 1 3))} {(setvar tmp1 (storage 7 1 3))})";
    const std::string check = " (if (eq " + bit + " (lt tmp1 32)) {(revert None)} {})";
    const std::string all = "(setmem (range 160 (mask_shl 251 5 0 (add 31 tmp1))) (storage_range (sha3 (sized 32 3)) (mask_shl 251 5 -5 (add 31 tmp1))))";
    const std::string by_bit = " (if " + bit + " {" + all + "} {" + kWord + "})";
    // the length is the slot's, by two arms
    Value r = simplified(set + " (return (data (sized 32 tmp1)))}");
    CHECK_MESSAGE(!has_op(r, Op::IF), dump_trace(r));
    // the copy by the low bit, after the check that it says what the length does
    r = simplified(set + check + by_bit + hashed("tmp1") + "}");
    CHECK_MESSAGE(has_op(r, Op::SALL), dump_trace(r));
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(r));
    // (without the check: an even word of 40 bytes, an odd one of 7: not the string's)
    r = simplified(set + by_bit + hashed("tmp1") + "}");
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
}

TEST_CASE("r12 strings: what isn't a string's copy stays" * doctest::skip(!mem::kStorageStrings)) {
    Fixture fx;
    const std::string set = "{(setvar tmp1 " + kLen + ") ", if31 = "(lt 31 tmp1)";
    const auto raw = [&](const std::string& t) {
        const Value r = simplified(set + t + "}");
        CHECK_MESSAGE(has_op(r, Op::MEM), t << "\n->\n" << dump_trace(r));
    };
    // the word of another slot, the words of another, the word shifted
    raw(copied("tmp1", if31, words("tmp1"), "(setmem (range 160 32) (sized 32 (mul 256 (storage 248 8 4))))") + hashed("tmp1"));
    raw(copied("tmp1", if31, words("tmp1", "-1", "4"), kWord) + hashed("tmp1"));
    raw(copied("tmp1", if31, words("tmp1"), "(setmem (range 160 32) (sized 32 (storage 248 8 3)))") + hashed("tmp1"));
    // a string of 32 bytes taken for a short one (its word's low byte isn't there); of 31 for a long one
    raw(copied("tmp1", "(lt 32 tmp1)", words("tmp1"), kWord) + hashed("tmp1"));
    raw(copied("tmp1", "(lt 30 tmp1)", words("tmp1"), kWord) + hashed("tmp1"));
    // a word fewer than the string has, where n is a multiple of 32 and one
    raw(copied("tmp1", if31, words("tmp1", "-2"), kWord) + hashed("tmp1"));
    // more bytes than the string's; another length
    raw(copied("tmp1", if31, words("tmp1"), kWord) + hashed("(add 1 tmp1)"));
    raw(copied("tmp1", if31, words("tmp1"), kWord) + " (setvar tmp1 (storage 256 0 7))" + hashed("(mask_shl 5 0 0 tmp1)"));
    // the slot stored since: the memory holds what the string was
    raw(copied("tmp1", if31, words("tmp1"), kWord) + " (store 256 0 3 (calldataload 4))" + hashed("tmp1"));
    // a byte of it written since
    raw(copied("tmp1", if31, words("tmp1"), kWord) + " (setmem (range (add 160 (mask_shl 5 0 0 (calldataload 36))) 1) (sized 1 7))" + hashed("tmp1"));
}

// ---- (for the experiment's build: r12_told_places_test.cpp) ----
//
// Round 12: the place of a write told by the tests before it (simplify/mems.cpp,
// Forward::place_by_tests).
//
// `buffer[digits] = c` where `digits - 1 < buffer.length` was checked, `result[i -
// start] = x` where `i - start < result.length` was: a place made of words nothing
// bounds, whose sum the check does. The write is in the array, so the words before it
// - its length, the free pointer - are what they were; in a loop too, at every
// iteration (verified_head). And a write that was made of n bytes had n below 2^64:
// what lies past it is past it (an old compiler's array argument, no test of its
// length).

namespace {

Value simplified_p(const std::string& text) {
    const Value t = V(text.c_str()), u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_runs(t, u), text << "\n->\n" << dump_trace(u));
    return u;
}
Value last_of(Value t, Op op) {
    Value r;
    const auto walk = [&](const auto& self, Value v) -> void {
        if (!(v.is_expr() || v.is_list())) return;
        if (v.is(op)) r = v;
        for (Value a : v.args()) self(self, a);
    };
    walk(walk, t);
    return r;
}

}  // namespace

TEST_CASE("r12 told places: the digits of a number, from the end of their buffer" * doctest::skip(!simplify::kToldPlaces)) {
    Fixture fx;
    const auto text = [](const std::string& place, const std::string& check, const std::string& bound = "(gt (calldataload 36) 64)") {
        return "{(if " + bound + " {(revert None)} {}) (setmem (range 64 32) (sized 32 (add 192 (mask_shl 251 5 0 (add 31 (calldataload 36))))))"
               " (setmem (range 128 32) (sized 32 (calldataload 36)))"
               " (while (bool loop2) {(if (le (add -1 loop1) loop1) {(if " + check + " {(setmem (range " + place + " 1) (sized 1 (add 48 (mod loop2 10))))"
               " (continue loopid1 {(setvar loop1 (add -1 loop1)) (setvar loop2 (div loop2 10))})} {(revert (sized 32 50))})} {(revert (sized 32 17))})}"
               " loopid1 {(setvar loop1 (calldataload 36)) (setvar loop2 (calldataload 4))})"
               " (return (data (mem (range 128 32)) (mem (range 64 32)) (sized 32 loop1)))}";
    };
    const std::string in = "(lt (add -1 loop1) (mem (range 128 32)))";
    Value r = last_of(simplified_p(text("(add 159 loop1)", in)), Op::RETURN);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(r));
    // a byte lower: the first may be the length's last one; no test of the index
    r = last_of(simplified_p(text("(add 158 loop1)", in)), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
    r = last_of(simplified_p(text("(add 159 loop1)", "(lt (add -1 loop1) (calldataload 68))")), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
    // a length nothing bounds
    r = last_of(simplified_p(text("(add 159 loop1)", in, "0")), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
}

TEST_CASE("r12 told places: a page of a list, its elements by how far they are from its start" * doctest::skip(!simplify::kToldPlaces)) {
    Fixture fx;
    const auto text = [](const std::string& at) {
        return "{(if (gt (calldataload 4) 64) {(revert None)} {}) (setmem (range 64 32) (sized 32 (add 160 (mul 32 (calldataload 4)))))"
               " (setmem (range 128 32) (sized 32 (calldataload 4)))"
               " (while (lt loop1 (add (calldataload 4) (calldataload 36))) {(if (lt (add loop1 (mul -1 (calldataload 36))) (mem (range 128 32)))"
               " {(setmem (range " + at + " 32) (sized 32 (storage 256 0 loop1))) (continue loopid1 {(setvar loop1 (add 1 loop1))})} {(revert (sized 32 50))})}"
               " loopid1 {(setvar loop1 (calldataload 36))}) (return (data (mem (range 128 32)) (mem (range 64 32))))}";
    };
    Value r = last_of(simplified_p(text("(add 160 (mul 32 loop1) (mul -32 (calldataload 36)))")), Op::RETURN);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(r));
    // the element two before
    r = last_of(simplified_p(text("(add 96 (mul 32 loop1) (mul -32 (calldataload 36)))")), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
    // the index alone, not what the test is of
    r = last_of(simplified_p(text("(add 160 (mul 32 loop1))")), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
}

TEST_CASE("r12 told places: past the bytes of a write that was made" * doctest::skip(!simplify::kToldPlaces)) {
    Fixture fx;
    const auto text = [](const std::string& copied, const std::string& at) {
        return "{(setmem (range 64 32) (sized 32 (add 160 (mul 32 (calldataload 4))))) (setmem (range 160 " + copied + ") (calldata_bytes 36 " + copied + "))"
               " (setmem (range " + at + " 32) (sized 32 (calldataload 68))) (return (data (mem (range 64 32)) (mem (range (mem (range 64 32)) 32))))}";
    };
    const std::string n = "(mul 32 (calldataload 4))";
    Value r = last_of(simplified_p(text(n, "(add 160 " + n + ")")), Op::RETURN);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(r));
    // half of them copied; the place 96 before it
    r = last_of(simplified_p(text("(mask_shl 251 5 0 (calldataload 4))", "(add 160 " + n + ")")), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
    r = last_of(simplified_p(text(n, "(add 64 " + n + ")")), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
}

// An array one path makes, the empty one of the other: as many elements as the
// variable both arms give its length to (c00481's active operators).
TEST_CASE("r12 told places: an array of one path, none of the other" * doctest::skip(!simplify::kToldPlaces)) {
    Fixture fx;
    const std::string n = "(mask_shl 3 0 0 (calldataload 68))";
    const auto text = [&](const std::string& none, const std::string& bytes = "(calldata_bytes 100 (mul 32 (mask_shl 3 0 0 (calldataload 68))))") {
        return "{(if (calldataload 4) {(setvar tmp1 (add 160 (mask_shl 8 0 0 (calldataload 36)))) (setmem (range tmp1 32) (sized 32 " + n + "))"
               " (setmem (range (add 32 tmp1) (mul 32 " + n + ")) " + bytes + ")} {(setmem (range 128 32) (sized 32 " + none + ")) (setvar tmp1 128)})"
               " (setvar tmp2 (mem (range tmp1 32))) (return (data (sized 32 tmp2) (mem (range (add 32 tmp1) (mul 32 tmp2)))))}";
    };
    Value r = last_of(simplified_p(text("0")), Op::RETURN);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(r));
    // (one element on the other path, no one wrote it)
    r = last_of(simplified_p(text("1")), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
}

// The free pointer past the ifs of a function that calls in some of its branches, each
// join with a variable of its own for it: `_47` is the pointer on every path (c00167's
// state(uint256)).
TEST_CASE("r12 told places: a chain of joins, a variable of each the pointer's word" * doctest::skip(!simplify::kToldPlaces)) {
    Fixture fx;
    const auto text = [](const std::string& other) {
        return "{(setmem (range 64 32) (sized 32 128)) (if (calldataload 4) {(if (calldataload 36) {(setmem (range 64 32) (sized 32 (add 160 (mask_shl 8 0 0 (calldataload 68)))))"
               " (setvar tmp1 (add 160 (mask_shl 8 0 0 (calldataload 68)))) (setvar tmp2 5)} {(setvar tmp1 128) (setvar tmp2 7)}) (setvar tmp3 tmp1) (setvar tmp4 tmp2)}"
               " {(setvar tmp3 " + other + ") (setvar tmp4 2)}) (setmem (range tmp3 32) (sized 32 tmp4)) (return (mem (range (mem (range 64 32)) (add 32 tmp3 (mul -1 (mem (range 64 32)))))))}";
    };
    Value r = last_of(simplified_p(text("128")), Op::RETURN);
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(r));
    // (32 past it on one path)
    r = last_of(simplified_p(text("160")), Op::RETURN);
    CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(r));
}
