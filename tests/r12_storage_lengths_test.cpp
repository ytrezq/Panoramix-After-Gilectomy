// Round 12, T31: the length of a bytes the code decodes by two arms - s >> 1
// when the slot's bit 0 is set, (s >> 1) & 0x7f when it isn't - printed as
// the fields `field_1` and `uint7(field_1)` of the slot, four lines before
// every use of a string in storage (4,656 times in 344 texts of the two
// corpora): the bytes' length, in one line (storage/lengths.cpp). Every case
// run by the trace machine, raw and rewritten; the near misses stay.
#include "r12_storage_util.hpp"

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
    // a number put there, a short string: twice its length, zeroes, its text, the split's three stores - one word where another line
    // writes the slot whole (c00994's 'ostiumLP', 48 lines in 24 texts of a bit and a number moved by it: expect/68_storage.txt)
    const Analysed b = analyse({
        fn(0x01010101, "{" + arms(c, l, s) + checked("6") + "}"),
        fn(0x02020202, "{(store 8 0 6 16) (store 184 8 6 0) (store 64 192 6 0x6f737469756d4c50) (stop)}"),
        fn(0x03030303, "{(store 256 0 6 0) (stop)}"),
    });
    INFO(text(b, 1), text(b, 2));
    CHECK(text(b, 1) == "  stor6 = 0x6f737469756d4c50000000000000000000000000000000000000000000000010  # 'ostiumLP'\n");
    CHECK(text(b, 2) == "  stor6 = 0\n");
    CHECK(storage_text(*b.layout) == "def storage:\n  stor6 is bytes at storage 6\n\n");
    same_runs(b);
}
