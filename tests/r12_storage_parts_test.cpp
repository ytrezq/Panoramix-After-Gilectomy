// Round 12: the word of a packed slot a variable of the code holds - read
// once, its fields taken of it - as the variables of the slot
// (storage/parts.cpp), and what a variable that holds it with some fields
// cleared writes back (storage/stores.cpp). Each case run by the trace
// machine, raw and rewritten, on 16 storage worlds.
#include "r12_storage_util.hpp"

#include "storage/stores.hpp"

using namespace pan;
using namespace r12_storage;
using storage::detail::split_stores;

namespace {

std::string masked(i64 size, i64 off, i64 shl, const std::string& x) {
    return "(mask_shl " + std::to_string(size) + " " + std::to_string(off) + " " + std::to_string(shl) + " " + x + ")";
}
std::string word(const std::string& x) { return "(sized 32 " + x + ")"; }
// each STORE of a trace: "size@off = value", in order
std::string stores(Value t) {
    std::string s;
    auto rec = [&](auto&& self, Value v) -> void {
        if (v.is(Op::STORE, 4)) s += (s.empty() ? "" : "; ") + dump(v[0]) + "@" + dump(v[1]) + " = " + dump(v[3]);
        for (Value c : v.children()) self(self, c);
    };
    rec(rec, t);
    return s;
}
// the slot 21's fields: an address, a flag at 160, a number at 192 - each read and written on its own
std::vector<FunctionInfo> fields(const std::string& slot = "21") {
    auto read = [&](const std::string& at) { return "{(return (sized 32 (storage " + at + " " + slot + ")))}"; };
    return {fn(0x01000001, read("160 0")), fn(0x01000002, read("8 160")), fn(0x01000003, read("64 192")),
            fn(0x01000004, "{(store 160 0 " + slot + " (mask_shl 160 0 0 param0)) (stop)}"),
            fn(0x01000005, "{(store 8 160 " + slot + " (bool param0)) (stop)}"),
            fn(0x01000006, "{(store 64 192 " + slot + " (mask_shl 64 0 0 param0)) (stop)}")};
}
Analysed with(const std::string& trace, std::vector<FunctionInfo> more) {
    more.insert(more.begin(), fn(0x0f0f0f0f, trace));
    return analyse(more);
}

}  // namespace

TEST_CASE("r12 storage parts: a word read once, two fields taken of it - a variable for each") {
    Fixture f;
    const std::string get = "{(setvar tmp1 (storage 256 0 21)) ";
    // c00162's: the address, tested and called; the flag, logged
    const Analysed a = with(get + "(store 160 0 21 5) (if " + masked(160, 0, 0, "tmp1") + " {(return (data " + word(masked(160, 0, 0, "tmp1")) + " " +
                                word(masked(8, 160, -160, "tmp1")) + "))} {(stop)})}",
                            fields());
    INFO(text(a, 0), storage_text(*a.layout));
    CHECK(text(a, 0) == "  _1 = stor21\n"
                        "  _2 = stor21_160\n"
                        "  stor21 = 5\n"
                        "  if _1:\n"
                        "      return _1, _2\n"
                        "  else:\n"
                        "      stop\n");
    same_runs(a);
    // parts of one field, the field where it is in the word; its bits and-ed; its sign
    const Analysed b = with(get + "(return (data " + word(masked(16, 192, -192, "tmp1")) + " " + word(masked(16, 208, -208, "tmp1")) + " " +
                                word(masked(64, 192, 0, "tmp1")) + " " + word("(and 0xa000000000000000000000000000000000000000000000000000000000000000 tmp1)") +
                                " " + word("(sar 192 tmp1)") + "))}",
                            fields());
    INFO(text(b, 0));
    CHECK(text(b, 0).find("  _1 = stor21_192\n") == 0);
    CHECK(text(b, 0).find("uint16(_1), uint16(_1 >> 16)") != std::string::npos);
    CHECK(text(b, 0).find("_1 << 192") != std::string::npos);
    CHECK(text(b, 0).find("int64(_1)") != std::string::npos);
    CHECK(text(b, 0).find("stor[") == std::string::npos);
    same_runs(b);
    // a word on one path, 0 on the other (c00076's guard)
    const Analysed c = with("{(if param1 {(setvar tmp1 (storage 256 0 21))} {(setvar tmp1 0)}) (return (sized 32 " + masked(160, 0, 0, "tmp1") + "))}",
                            fields());
    INFO(text(c, 0));
    CHECK(text(c, 0).find("_1 = stor21\n") != std::string::npos);
    CHECK(text(c, 0).find("return _1\n") != std::string::npos);
    same_runs(c);
    // the word of a mapping's struct
    const std::string at = "(sha3 (sized 32 param0) (sized 32 5))";
    const Analysed d = with("{(setvar tmp1 (storage 256 0 " + at + ")) (store 160 0 " + at + " 1) (return (data " + word(masked(160, 0, 0, "tmp1")) +
                                " " + word(masked(64, 192, -192, "tmp1")) + "))}",
                            fields(at));
    INFO(text(d, 0));
    CHECK(text(d, 0).find("_1 = address(stor5[_param1].field_0)\n") != std::string::npos);
    CHECK(text(d, 0).find("_2 = stor5[_param1].field_192\n") != std::string::npos);
    CHECK(text(d, 0).find("return _1, _2\n") != std::string::npos);
    same_runs(d);
}

TEST_CASE("r12 storage parts: the high bits of a word in a variable, fields of them taken - a variable for each") {
    Fixture f;
    // c01024's `_9 = stor0 >> 208`: the flags as they were before the line that sets one
    const Analysed a = with("{(setvar tmp1 (storage 96 160 21)) (store 8 160 21 1) (return (data " + word(masked(1, 3, -3, "tmp1")) + " " +
                                word(masked(64, 32, -32, "tmp1")) + "))}",
                            fields());
    INFO(text(a, 0));
    CHECK(text(a, 0).find("  _1 = stor21_160\n  _2 = stor21_192\n  stor21_160 = 1\n") == 0);
    CHECK(text(a, 0).find("stor[") == std::string::npos);
    same_runs(a);
    // (a variable they have only a part of: the bits as they are)
    const Analysed b = with("{(setvar tmp1 (storage 96 80 21)) (store 160 0 21 1) (return (sized 32 " + masked(8, 4, -4, "tmp1") + "))}", fields());
    INFO(text(b, 0));
    CHECK(text(b, 0).find("stor[21]") != std::string::npos);
    same_runs(b);
}

TEST_CASE("r12 storage parts: bits that are two variables side by side, read as one value - the two or-ed") {
    Fixture f;
    // c00076's `stor[13] != 1`, an address and 96 bits; c00017's rate, a number of 72 bits the code packs of 8 and 64 and returns
    auto get = [](const std::string& size, const std::string& off, int slot) {
        return "{(return (sized 32 (storage " + size + " " + off + " " + std::to_string(slot) + ")))}";
    };
    auto put = [](const std::string& size, const std::string& off, int slot) {
        return "{(store " + size + " " + off + " " + std::to_string(slot) + " (mask_shl " + size + " 0 0 param0)) (stop)}";
    };
    const std::vector<FunctionInfo> fns{
        fn(0x01000001, get("160", "0", 13)), fn(0x01000002, get("96", "160", 13)), fn(0x01000003, put("160", "0", 13)), fn(0x01000004, put("96", "160", 13)),
        fn(0x01000005, get("8", "0", 14)),   fn(0x01000006, get("64", "8", 14)),   fn(0x01000007, put("8", "0", 14)),   fn(0x01000008, put("64", "8", 14)),
        fn(0x01000009, get("72", "72", 14)), fn(0x0100000a, put("72", "72", 14)),  fn(0x0100000b, get("64", "144", 14)), fn(0x0100000c, put("64", "144", 14))};
    const Analysed a = with("{(if (eq 1 (storage 256 0 13)) {(return (sized 32 (storage 72 0 14)))} {(return (sized 32 (storage 256 0 14)))})}", fns);
    INFO(text(a, 0), storage_text(*a.layout));
    CHECK(text(a, 0).find("stor13 | stor13_160 << 160") != std::string::npos);
    CHECK(text(a, 0).find("return stor14 | 256 * stor14_8\n") != std::string::npos);
    // (the whole slot of four, its high bits no variable's: the word)
    CHECK(text(a, 0).find("return stor[14]\n") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage parts: a word used whole, across two fields, or of a slot of one variable stays") {
    Fixture f;
    const std::string get = "{(setvar tmp1 (storage 256 0 21)) (store 160 0 21 5) ";
    for (const std::string& use : {std::string("(return (data (sized 32 tmp1) ") + word(masked(8, 160, -160, "tmp1")) + "))}",
                                   "(return " + word(masked(100, 100, -100, "tmp1")) + ")}",
                                   "(setvar tmp2 tmp1) (return " + word(masked(160, 0, 0, "tmp2")) + ")}"}) {
        const Analysed a = with(get + use, fields());
        INFO(text(a, 0));
        CHECK(text(a, 0).find("stor[21]") != std::string::npos);
        CHECK(text(a, 0).find("stor21_160") == std::string::npos);
        same_runs(a);
    }
    // (a variable a call sets too, a number computed: not the word's)
    const Analysed b = with("{(if param1 {(setvar tmp1 (storage 256 0 21))} {(setvar tmp1 param0)}) (return (sized 32 " + masked(160, 0, 0, "tmp1") +
                                "))}",
                            fields());
    CHECK(text(b, 0).find("_1 = stor[21]\n") != std::string::npos);
    same_runs(b);
    // (one variable: the word is it)
    const Analysed c = with(get + "(return (data " + word(masked(160, 0, 0, "tmp1")) + " " + word(masked(8, 160, -160, "tmp1")) + "))}",
                            {fn(0x01000001, "{(return (sized 32 (storage 256 0 21)))}"), fn(0x01000002, "{(store 256 0 21 param0) (stop)}")});
    INFO(text(c, 0));
    CHECK(text(c, 0).find("_1 = stor21\n") != std::string::npos);
    CHECK(text(c, 0).find("_2") == std::string::npos);
    same_runs(c);
}

TEST_CASE("r12 storage parts: a word with fields cleared in a variable, written back with flags - the flags, the cleared ones 0") {
    Fixture f;
    // c00754's emergencyShutdown: an address, four flags at 160, 168, 176 and 184; `_2 = stor[18] & M` clears 160 to 176 and 184 to 192, the
    // third is set over what M left of it, the fourth where it cleared it
    const std::string get = "{(setvar tmp2 (and 0xffffffffffffffff00ff0000ffffffffffffffffffffffffffffffffffffffff (storage 256 0 18))) ";
    const std::string put = "(store 256 0 18 (or " + masked(72, 184, 0, "tmp2") + " " + masked(176, 0, 0, "tmp2") +
                            " 0x010100000000000000000000000000000000000000000000)) (stop)}";
    CHECK(stores(split_stores(V(get + put))) == "16@160 = 0; 8@176 = 1; 8@184 = 1");
    // (no line reads it any more)
    CHECK(!has_op(split_stores(V(get + put)), Op::SETVAR));
    // bits of the slot written since: the variable's; the cleared ones stay 0, whatever was written
    CHECK(stores(split_stores(V(get + "(store 8 0 18 5) " + put))) == "8@0 = 5; 8@0 = " + dump(V(masked(8, 0, 0, "tmp2"))) +
                                                                          "; 16@160 = 0; 8@176 = 1; 8@184 = 1");
    CHECK(stores(split_stores(V(get + "(store 256 0 param1 5) " + put))) ==
          "256@0 = 5; 176@0 = " + dump(V(masked(176, 0, 0, "tmp2"))) + "; 8@176 = 1; 8@184 = 1; 64@192 = " + dump(V(masked(64, 192, -192, "tmp2"))));
    // one field cleared: the word's bits around it, or-ed
    const std::string around = "(or " + masked(80, 176, 0, "(storage 256 0 18)") + " " + masked(168, 0, 0, "(storage 256 0 18)") + ")";
    const std::string one = "{(setvar tmp2 " + around + ") (store 8 176 18 5) (store 256 0 18 (or " + masked(80, 176, 0, "tmp2") + " " +
                            masked(168, 0, 0, "tmp2") + " 0x1000000000000000000000000000000000000000000)) (stop)}";
    CHECK(stores(split_stores(V(one))) == "8@176 = 5; 8@168 = 1; 8@176 = " + dump(V(masked(8, 176, -176, "tmp2"))));
    same_runs(analyse({fn(0x01010101, one)}));
    // an address read elsewhere, put in another slot: one value (c00511's pop, `payees[i] = payees[payees.length - 1]`)
    const std::string other = "{(setvar tmp2 (storage 160 0 18)) (store 256 0 19 tmp2) (stop)}";
    CHECK(split_stores(V(other)) == V(other));
    // the variable set again: nothing known of it
    CHECK(stores(split_stores(V(get + "(setvar tmp2 param1) " + put))).find("16@160") == std::string::npos);
    // ... on a path only
    CHECK(stores(split_stores(V(get + "(if param1 {(setvar tmp2 param0)} {}) " + put))).find("16@160") == std::string::npos);
    for (const std::string mid : {"", "(store 8 0 18 5) ", "(store 256 0 param1 5) ", "(store 8 160 18 7) ", "(setvar tmp2 param1) ",
                                  "(if param1 {(setvar tmp2 param0)} {}) "}) {
        INFO(mid);
        same_runs(analyse({fn(0x01010101, get + mid + put)}));
    }
    // the flags: a variable each, no raw access
    std::vector<FunctionInfo> fns{fn(0x01010101, get + put), fn(0x02020202, "{(return (sized 32 (storage 160 0 18)))}"),
                                  fn(0x03030303, "{(store 24 160 18 65793) (store 8 184 18 0) (stop)}")};
    for (const i64 at : {160, 168, 176, 184})
        fns.push_back(fn(u32(0x04040404 + at), "{(store 8 " + std::to_string(at) + " 18 (bool param0)) (stop)}"));
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 2));
    CHECK(text(a, 0) == "  stor18_160 = 0\n  stor18_168 = 0\n  stor18_176 = 1\n  stor18_184 = 1\n");
    CHECK(text(a, 2) == "  stor18_160 = 1\n  stor18_168 = 1\n  stor18_176 = 1\n  stor18_184 = 0\n");
    CHECK(storage_text(*a.layout).find("  stor18 is address at storage 18\n") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage parts: a word read at the element its own address is the key of - no line of it changes what the next reads") {
    Fixture f;
    auto at = [](const std::string& key) { return "(sha3 (sized 32 " + key + ") (sized 32 5))"; };
    // the next of a list, twice: two lines for the second would read the flag at the address the first has just put
    const Analysed a = with("{(setvar tmp1 (storage 256 0 " + at("param0") + ")) (setvar tmp1 (storage 256 0 " + at(masked(160, 0, 0, "tmp1")) +
                                ")) (return (data " + word(masked(160, 0, 0, "tmp1")) + " " + word(masked(8, 160, -160, "tmp1")) + "))}",
                            fields(at("param0")));
    INFO(text(a, 0), storage_text(*a.layout));
    same_runs(a);
}

TEST_CASE("r12 storage parts: a word stored back as it is, a slot of several variables - the first set to itself") {
    Fixture f;
    // Comet's `baseSupplyIndex += 0` (c01023: 24 lines of `stor[0] = stor[0]`)
    const std::string self = "{(store 256 0 21 (storage 256 0 21)) (stop)}";
    const Analysed a = with(self, fields());
    INFO(text(a, 0));
    CHECK(text(a, 0) == "  stor21 = stor21\n");
    same_runs(a);
    const Analysed b = with(self, {fn(0x01000002, "{(store 256 0 21 param0) (stop)}")});
    CHECK(text(b, 0) == "  stor21 = stor21\n");
    same_runs(b);
}
