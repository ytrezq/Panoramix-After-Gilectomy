// Round 12, T15: the elements of an array of a type narrower than a slot, one in
// each - an address[] -, stored or cleared by a loop: one write of the low bits of
// each slot, the bits above them kept (loops/rewrite.cpp to_store; FIELDS,
// mem/memory.hpp). Each rewrite run in the trace machine beside the original, on
// storages of random words, for no element to eleven.
#include "algebra/construct.hpp"
#include "mem/memory.hpp"
#include "output/output.hpp"
#include "r12_loops_support.hpp"
#include "storage/ends.hpp"

using namespace r12;

namespace {

struct FullWords {
    FullWords() { World::full_words = true; }
    ~FullWords() { World::full_words = false; }
};

std::string num(i64 x) { return std::to_string(x); }
const std::string kCount = "(calldataload 4)", kSlots = "(sha3 (sized 32 5))";  // (0 to 11 elements)

// n elements stored from the slot `first` on, each `value` (P: where it is read, 32
// bytes further each time from `from` on), then the slots read back
std::string stored(const std::string& value, i64 from, i64 bits = 160, const std::string& first = kSlots, const std::string& before = "") {
    std::string v = value;
    if (v.find("P") != std::string::npos) v.replace(v.find("P"), 1, "loop0");
    return "{(if (lt " + kCount + " 256) {" + before + "(while (gt (add " + num(from) + " (mul 32 " + kCount + ")) loop0) {(store " + num(bits) + " 0 (add loop1 " + first + ") " + v +
           ") (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 " + num(from) +
           ") (setvar loop1 0)}) (return (storage_range " + kSlots + " 12))} {(stop)})}";
}
const std::string kData = "(setmem (range 128 384) (calldata_bytes 4 384)) ";
std::string fields(i64 bits, const std::string& b) { return "(store_range " + kSlots + " " + kCount + " (fields " + num(bits) + " " + b + "))"; }

Value one(const std::string& text, const std::string& line) {
    const Value u = passed(text, normal(setmems));
    CHECK(!has_op(u, Op::WHILE));
    CHECK_MESSAGE(dump_trace(u).find(line) != std::string::npos, dump_trace(u));
    return u;
}
void stays(const std::string& text) { CHECK(has_op(passed(text, normal(setmems)), Op::WHILE)); }

}  // namespace

TEST_CASE("r12 fields: an array of addresses stored from memory, the call's data, the storage (c00123, c00072)") {
    Fixture f;
    FullWords full;
    const std::string words = "(mul 32 " + kCount + ")";
    // (the twenty bytes that end each word; the word under a mask; the word as it is)
    one(stored("(mem (range (add 12 P) 20))", 128, 160, kSlots, kData), fields(160, "(mem (range 128 " + words + "))"));
    one(stored("(mask_shl 160 0 0 (mem (range P 32)))", 128, 160, kSlots, kData), fields(160, "(mem (range 128 " + words + "))"));
    one(stored("(mem (range P 32))", 128, 160, kSlots, kData), fields(160, "(mem (range 128 " + words + "))"));
    one(stored("(mask_shl 160 0 0 (calldataload P))", 36), fields(160, "(calldata_bytes 36 " + words + ")"));
    one(stored("(calldata_bytes (add 12 P) 20)", 36), fields(160, "(calldata_bytes 36 " + words + ")"));
    // (a type of another width, from more bytes than it has)
    one(stored("(mem (range (add 8 P) 24))", 128, 136, kSlots, kData), fields(136, "(mem (range 128 " + words + "))"));
    // (another array: read as it was)
    one(stored("(storage 160 0 (add loop1 (sha3 (sized 32 6))))", 128), fields(160, "(words 0 160 (storage_range (sha3 (sized 32 6)) " + kCount + "))"));
}

TEST_CASE("r12 fields: the elements past the new end cleared") {
    Fixture f;
    FullWords full;
    // `while old + sha3(5) > s + sha3(5): address(stor[..]) = 0`, from the new count on
    const std::string old = "(mask_shl 4 0 0 (calldataload 36))";
    const Value u = passed("{(if (lt " + kCount + " 256) {(while (gt (add " + old + " " + kSlots + ") loop0) {(store 160 0 loop0 0) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 " +
                               "{(setvar loop0 (add " + kCount + " " + kSlots + "))}) (return (storage_range " + kSlots + " 16))} {(stop)})}",
                           normal(setmems));
    CHECK(!has_op(u, Op::WHILE));
    CHECK_MESSAGE(dump_trace(u).find("(fields 160 0)") != std::string::npos, dump_trace(u));
}

TEST_CASE("r12 fields: what isn't the low bits of the next word each time stays a loop") {
    Fixture f;
    FullWords full;
    // (the first word would start below 0; fewer bytes than the field has; the slots
    // one apart, read once written; other bits of the slot)
    stays(stored("(mem (range P 20))", 5, 160, kSlots, "(setmem (range 0 384) (calldata_bytes 4 384)) "));
    stays(stored("(mem (range (add 16 P) 16))", 128, 160, kSlots, kData));
    stays(stored("(storage 160 0 (add -1 loop1 " + kSlots + "))", 128));
    std::string high = stored("(mem (range (add 12 P) 20))", 128, 96, kSlots, kData);
    high.replace(high.find("(store 96 0 "), 12, "(store 96 160 ");
    stays(high);
}

TEST_CASE("r12 fields: the slots of one key of a mapping copied to another's, the same key maybe") {
    Fixture f;
    FullWords full;
    auto text = [](const std::string& off, int bits) {
        const std::string n = "(mask_shl 3 0 0 (calldataload 36))", to = "(sha3 (sized 32 (calldataload 4)) (sized 32 7))", from = "(sha3 (sized 32 (mask_shl 2 0 0 (calldataload 36))) (sized 32 7))";
        const std::string b = num(bits);
        return "{(while (lt loop1 " + n + ") {(store " + b + " 0 (add loop1 " + to + ") (storage " + b + " 0 (add " + off + " loop1 " + from + "))) (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 " +
               "{(setvar loop1 0)}) (return (storage_range " + to + " 9))}";
    };
    for (const int bits : {256, 160}) {
        CHECK(!has_op(passed(text("0", bits), normal(setmems)), Op::WHILE));
        CHECK(!has_op(passed(text("1", bits), normal(setmems)), Op::WHILE));
        // (the slot below: of the same key, one the turn before wrote)
        CHECK(has_op(passed(text("-1", bits), normal(setmems)), Op::WHILE));
    }
}

TEST_CASE("r12 fields: one element is a store of its bits, none nothing") {
    Fixture f;
    FullWords full;
    const std::string read = "(return (storage_range " + kSlots + " 3))}";
    const Value one_slot = passed("{(store_range " + kSlots + " 1 (fields 160 (calldata_bytes 68 32))) " + read, [](Value t) { return simplify::simplify_exps(t); });
    CHECK(!has_op(one_slot, Op::STORE_RANGE));
    CHECK_MESSAGE(count_op(one_slot, Op::STORE) == 1, dump_trace(one_slot));
    CHECK(!has_op(passed("{(store_range " + kSlots + " 0 (fields 160 0)) " + read, [](Value t) { return simplify::simplify_exps(t); }), Op::STORE_RANGE));
    // (the bits the write takes: no cast of the words it is given - but the storage's)
    CHECK(!has_op(passed("{(store_range " + kSlots + " 2 (fields 160 (words 0 160 (calldata_bytes 68 64)))) " + read, [](Value t) { return simplify::simplify_exps(t); }), Op::WORDS));
}

TEST_CASE("r12 fields: an array given another's elements, the rest of the old ones cleared (c00123)") {
    Fixture f;
    FullWords full;
    // `signers = _signers`: none to copy or some; then from the new end up to the old one
    const std::string elements = "(while (gt (add 128 (mul 32 " + kCount + ")) loop0) {(store 160 0 (add loop1 " + kSlots + ") (mem (range (add 12 loop0) 20))) (continue loopid1 " +
                                 "{(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 128) (setvar loop1 0)})";
    const std::string cleared = "(while (gt (add tmp2 " + kSlots + ") loop2) {(store 160 0 loop2 0) (continue loopid2 {(setvar loop2 (add 1 loop2))})} loopid2 {(setvar loop2 tmp1)})";
    const std::string text = "{(if (lt " + kCount + " 256) {(setmem (range 128 (mul 32 " + kCount + ")) (calldata_bytes 36 (mul 32 " + kCount + "))) (setvar tmp2 (mask_shl 4 0 0 (storage 256 0 5))) " +
                             "(store 256 0 5 " + kCount + ") (if (iszero " + kCount + ") {(setvar tmp1 " + kSlots + ")} {" + elements + " (setvar tmp1 (add loop1 " + kSlots + "))}) " + cleared +
                             " (return (storage_range " + kSlots + " 16))} {(stop)})}";
    const Value u = passed(text, whole);
    CHECK(!has_op(u, Op::WHILE));
    CHECK_MESSAGE(count_op(u, Op::IF) == 1, dump_trace(u));
    CHECK(count_op(u, Op::STORE_RANGE) == 2);
    CHECK(!has_op(u, Op::MEM));
}

TEST_CASE("r12 fields: an array of the call's data at a place that no test bounds, its length right before it (c00447, c00614)") {
    Fixture f;
    // (a tail of a structure in the call's data: the decoder's tests are of signed words - at 4,
    // or at any word, where the data are zeroes)
    const std::string at = "(mul (calldataload 68) (mask_shl 1 0 0 (calldataload 100)))";
    auto text = [&](const std::string& n) {
        return "{(if (gt " + n + " 1000) {(revert None)} {(while (gt (add 36 " + at + " (mul 32 " + n + ")) loop0) {(store 160 0 (add loop1 " + kSlots +
               ") (calldataload loop0)) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 (add 36 " + at +
               ")) (setvar loop1 0)}) (return (storage_range " + kSlots + " 12))})}";
    };
    const std::string n = "(calldataload (add 4 " + at + "))";
    const Value u = passed(text(n), normal(setmems));
    CHECK_MESSAGE(!has_op(u, Op::WHILE), dump_trace(u));
    CHECK_MESSAGE(dump_trace(u).find(dump(simplify::simplify_exps(V(("{(store_range " + kSlots + " " + n + " (fields 160 (calldata_bytes (add 36 " + at + ") (mul 32 " + n + "))))}").c_str()))[0])) !=
                      std::string::npos,
                  dump_trace(u));
    // (a length that is somewhere else says nothing of the place)
    CHECK(has_op(passed(text("(calldataload 36)"), normal(setmems)), Op::WHILE));
}

TEST_CASE("r12 fields: up to an element of the same array, whose hash the count writes another way (c00144's strings)") {
    Fixture f;
    using storage::detail::name_ends;
    using storage::detail::slots_between;
    // the slot, an array's in a mapping of structs, its second element; tmp7 is the key's hash
    const Value one = Value::small(1), first = V("(add 1 (sha3 (sized 32 (add 3 (sha3 (sized 32 param0) (sized 32 7))))))"), h = V("(sha3 (sized 32 (add 3 tmp7)))"), n = V("(storage 256 0 9)");
    auto count = [&](Value from, Value to) {
        const Value line = mk(Op::STORE_RANGE, first, slots_between(from, to), Value::small(0));
        return name_ends(mk_trace(std::span<const Value>(&line, 1)))[0][1];
    };
    CHECK(count(alg::add(one, h), alg::add(n, h)) == mk(Op::SLOTS_TO, first, alg::add(first, alg::sub(n, one))));
    // (from another of its elements, up to another array's: the number, as the code has it)
    CHECK(!count(h, alg::add(n, h)).is(Op::SLOTS_TO));
    CHECK(!count(alg::add(one, h), alg::add(n, V("(sha3 (sized 32 5))"))).is(Op::SLOTS_TO));
}

TEST_CASE("r12 fields: every pass run, and the text") {
    Fixture f;
    FullWords full;
    // `signers = _signers`: the elements read in the call's data, not in its copy in memory
    const Value u = passed(stored("(mem (range (add 12 P) 20))", 128, 160, kSlots, "(setmem (range 128 (mul 32 " + kCount + ")) (calldata_bytes 36 (mul 32 " + kCount + "))) "), whole);
    CHECK(!has_op(u, Op::WHILE));
    CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(output::print_trace(u).find("address[](stor[sha3(5) len cd[4]]) = call.data[36 len 32 * cd[4]]") != std::string::npos, output::print_trace(u));
}
