// Round 12, T31: the length of a bytes the code decodes by two arms - s >> 1
// when the slot's bit 0 is set, (s >> 1) & 0x7f when it isn't - printed as
// the fields `field_1` and `uint7(field_1)` of the slot, four lines before
// every use of a string in storage (4,656 times in 344 texts of the two
// corpora): the bytes' length, in one line (storage/lengths.cpp). Every case
// run by the trace machine, raw and rewritten; the near misses stay.
#include "r12_storage_util.hpp"

#include "storage/internal.hpp"
#include "storage/lengths.hpp"

using namespace pan;
using namespace r12_storage;
using storage::detail::join_lengths;

namespace {

std::string read(int size, int off, const std::string& slot) {
    return "(storage " + std::to_string(size) + " " + std::to_string(off) + " " + slot + ")";
}
std::string arms(const std::string& cond, const std::string& then, const std::string& other, const std::string& v = "tmp1") {
    return "(if " + cond + " {(setvar " + v + " " + then + ")} {(setvar " + v + " " + other + ")})";
}
// the code's own check of the encoding, and the length returned
std::string checked(const std::string& slot) {
    return " (if (eq " + read(1, 0, slot) + " (lt tmp1 32)) {(revert None)} {(return (sized 32 tmp1))})";
}

const std::string kName = "(add 5 (sha3 (sized 32 param0) (sized 32 5)))";

}  // namespace

TEST_CASE("r12 storage lengths: the two arms of a string's length - name.length, of a member, of a slot") {
    Fixture f;
    auto decoded = [](const std::string& slot) { return arms(read(1, 0, slot), read(255, 1, slot), read(7, 1, slot)); };
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{" + decoded(kName) + checked(kName) + "}"),
        // (the short one's arm first)
        fn(0x02020202, "{" + arms("(iszero " + read(1, 0, "6") + ")", read(7, 1, "6"), read(255, 1, "6")) + checked("6") + "}"),
        // its data, and another member of the struct
        fn(0x03030303, "{(return (data (sized 32 (storage 256 0 (sha3 (sized 32 " + kName + ")))) (sized 32 (storage 256 0 (add 1 (sha3"
                       " (sized 32 param0) (sized 32 5)))))))}"),
    };
    CHECK(join_lengths(V("{" + decoded(kName) + "}")) == V("{(setvar tmp1 (storage 256 0 (length " + kName + ")))}"));
    CHECK(join_lengths(V("{" + decoded("6") + "}")) == V("{(setvar tmp1 (storage 256 0 (length (loc 6))))}"));
    // (the word's low bit read once, by its name: the check of the encoding and
    // the copy of the bytes read it too - c00114)
    const std::string bit = "(setvar tmp2 " + read(1, 0, "6") + ") (setmem (range 0 32) (sized 32 param0)) ";
    const std::string l = read(255, 1, "6"), s = read(7, 1, "6"), len = "(setvar tmp1 (storage 256 0 (length (loc 6))))";
    CHECK(join_lengths(V("{" + bit + arms("tmp2", l, s) + "}")) == V("{" + bit + len + "}"));
    CHECK(join_lengths(V("{" + bit + arms("(iszero tmp2)", s, l) + "}")) == V("{" + bit + len + "}"));
    // - not of a slot written since, of another's, of a name set again
    for (const std::string& t : {bit + "(store 256 0 6 1) " + arms("tmp2", l, s), bit + "(setvar tmp2 (calldataload 4)) " + arms("tmp2", l, s),
                                 "(setvar tmp2 " + read(1, 0, "7") + ") " + arms("tmp2", l, s), arms("tmp2", l, s)})
        CHECK(join_lengths(V("{" + t + "}")) == V("{" + t + "}"));
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2), storage_text(*a.layout));
    CHECK(text(a, 0).find("_1 = stor5[_param1].field_1280.length\n") != std::string::npos);
    CHECK(text(a, 0).find("uint7(") == std::string::npos);
    CHECK(text(a, 1).find("_1 = stor6.length\n") != std::string::npos);
    CHECK(storage_text(*a.layout).find("    stor5[key].field_1280 is bytes\n") != std::string::npos);
    CHECK(storage_text(*a.layout).find("  stor6 is bytes at storage 6\n") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage lengths: no other two arms - they stay, and the slot written whole stays one value") {
    Fixture f;
    const std::string c = read(1, 0, "6"), l = read(255, 1, "6"), s = read(7, 1, "6");
    for (const std::string& t : {
             arms(c, s, l),                                      // the arms the other way
             arms("(iszero " + c + ")", l, s),                   //
             arms(c, read(255, 1, "7"), s),                      // another slot's word
             arms(read(1, 0, "7"), l, s),                        // another's bit
             arms(read(1, 1, "6"), l, s),                        // another bit
             arms(c, read(248, 1, "6"), s),                      // fewer bits of a long one
             arms(c, l, read(6, 1, "6")),                        // of a short one
             arms(c, l, "7"),                                    //
             "(if " + c + " {(setvar tmp1 " + l + ")} {(setvar tmp2 " + s + ")})",
             "(if " + c + " {(setvar tmp1 " + l + ") (store 256 0 6 1)} {(setvar tmp1 " + s + ")})",
             "(if " + c + " {(setvar tmp1 " + l + ")} {})",
         }) {
        INFO(t);
        const Value v = V("{(setvar tmp1 0) (setvar tmp2 0) " + t + " (return (data (sized 32 tmp1) (sized 32 tmp2)))}");
        CHECK(join_lengths(v) == v);
        std::vector<FunctionInfo> fns{fn(0x01010101, "{(stop)}")};
        fns[0].trace = v;
        same_runs(analyse(fns));
    }
    // a string set: its word one value, no field of a bit and one of the rest
    const Analysed a = analyse({
        fn(0x01010101, "{" + arms(c, l, s) + checked("6") + "}"),
        fn(0x02020202, "{(store 256 0 6 (add 1 (mul 2 param0))) (stop)}"),
        fn(0x03030303, "{(store 256 0 6 0) (stop)}"),
    });
    INFO(storage_text(*a.layout), text(a, 1));
    CHECK(storage_text(*a.layout) == "def storage:\n  stor6 is bytes at storage 6\n\n");
    same_runs(a);
    // (the split of a number put there that is no string's: its word, where another line writes the slot whole)
    const Analysed b = analyse({
        fn(0x01010101, "{" + arms(c, l, s) + checked("6") + "}"),
        fn(0x02020202, "{(store 8 0 6 17) (store 184 8 6 0) (store 64 192 6 0x6f737469756d4c50) (stop)}"),
        fn(0x03030303, "{(store 256 0 6 0) (stop)}"),
    });
    INFO(text(b, 1), text(b, 2));
    CHECK(text(b, 1).starts_with("  stor6 = 0x6f737469756d4c50000000000000000000000000000000000000000000000011"));
    CHECK(text(b, 2) == "  stor6 = 0\n");
    CHECK(storage_text(*b.layout) == "def storage:\n  stor6 is bytes at storage 6\n\n");
    same_runs(b);
}

TEST_CASE("r12 storage lengths: a short string put in a string - its text, in one line") {
    Fixture f;
    // c00994's initialize: `_name = "ostiumLP"`, the word of it and of twice its length taken apart by the split (48 lines in 24 texts)
    auto decoded = [](const std::string& slot) { return arms(read(1, 0, slot), read(255, 1, slot), read(7, 1, slot)); };
    const std::string word = "0x6f737469756d4c50000000000000000000000000000000000000000000000010";
    const Analysed a = analyse({
        fn(0x01010101, "{" + decoded("6") + checked("6") + "}"),
        fn(0x02020202, "{(store 8 0 6 16) (store 184 8 6 0) (store 64 192 6 0x6f737469756d4c50) (stop)}"),
        // a member of a mapping's struct, whole; bytes that are no text
        fn(0x03030303, "{" + decoded(kName) + " (store 256 0 " + kName + " " + word + ") (stop)}"),
        fn(0x04040404, "{(store 256 0 6 0x0102000000000000000000000000000000000000000000000000000000000004) (stop)}"),
        fn(0x05050505, "{(return (data (sized 32 (storage 256 0 (sha3 (sized 32 " + kName + ")))) (sized 32 (storage 256 0 (sha3 (sized 32 param0)"
                       " (sized 32 5))))))}"),
        // (31 bytes, the most; a number at a slot that is no string's)
        fn(0x06060606, "{(store 256 0 6 0x616161616161616161616161616161616161616161616161616161616161613e) (stop)}"),
        fn(0x07070707, "{(store 256 0 8 " + word + ") (stop)}"),
    });
    INFO(text(a, 1), text(a, 2), text(a, 3), text(a, 5), text(a, 6), storage_text(*a.layout));
    CHECK(text(a, 1) == "  stor6[all] = 'ostiumLP'\n");
    CHECK(text(a, 2).find("  stor5[_param1].field_1280[all] = 'ostiumLP'\n") != std::string::npos);
    CHECK(text(a, 3) == "  stor6[all] = Bytes(2, 0x0102)\n");
    CHECK(text(a, 5) == "  stor6[all] = 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'\n");
    CHECK(text(a, 6).find("[all]") == std::string::npos);
    same_runs(a);
    using storage::detail::short_bytes;
    CHECK(short_bytes(V(word)) == V("(sized 8 0x6f737469756d4c50)"));
    for (const char* w : {"0", "16", "0x6f737469756d4c50000000000000000000000000000000000000000000000011",
                          "0x6f737469756d4c50000000000000000000000000000000000000000000000110",
                          "0x6f737469756d4c5000000000000000000000000000000000000000000000000e",
                          "0x6161616161616161616161616161616161616161616161616161616161616140"})
        CHECK(short_bytes(V(w)).nil() == (std::string(w) != "16"));
}
