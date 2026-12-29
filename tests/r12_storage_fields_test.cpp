// Round 12, T30: a packed slot's fields (tranche 3: a write of several fields
// at once took their slot for one variable - `address(stor18 >> 8)` in 491
// lines of c00471). The write is split in its fields' - each run of ones of
// the constant the word is masked with a field kept, the tests of the path
// bounding the values put in (storage/stores.cpp, mem::split_store) -, the
// writes of what the slot holds dropped, a slot nothing writes cut in the
// fields its reads take. Every case run by the trace machine, raw and
// rewritten, on 16 storage worlds.
#include "r12_storage_util.hpp"

#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "algebra/masks.hpp"
#include "mem/memory.hpp"
#include "storage/stores.hpp"

using namespace pan;
using namespace r12_storage;

namespace {

const std::string kSlot = "(storage 256 0 18)";
Value small(i64 x) { return Value::small(x); }
Value lines(std::initializer_list<Value> ls) { return mk_trace(std::span<const Value>(ls.begin(), ls.size())); }
std::string masked(i64 size, i64 off, i64 shl, const std::string& x) {
    return "(mask_shl " + std::to_string(size) + " " + std::to_string(off) + " " + std::to_string(shl) + " " + x + ")";
}
// each STORE of a trace, its slot's bits: "size@off", in order
std::string stores(Value t) {
    std::string s;
    auto rec = [&](auto&& self, Value v) -> void {
        if (v.is(Op::STORE, 4)) s += (s.empty() ? "" : " ") + dump(v[0]) + "@" + dump(v[1]);
        for (Value c : v.children()) self(self, c);
    };
    rec(rec, t);
    return s;
}

}  // namespace

TEST_CASE("r12 storage fields: a write between the fields it keeps - its own, the slot one variable per field") {
    Fixture f;
    // owner (address, bits 8..168) set between initialized (bool, bits 0..8)
    // and the count above it, both kept by one mask of the word
    const Value keep = alg::band(V(kSlot), V("0x" + std::string(22, 'f') + std::string(40, '0') + "ff"));
    const Value word = alg::bor(alg::mask(160, 0, 8, V("param1")), keep);
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(stop)}"),
        fn(0x02020202, "{(if (eq caller " + masked(160, 8, -8, kSlot) + ") {(return (sized 32 (storage 8 0 18)))} {(revert None)})}"),
        fn(0x03030303, "{(return (sized 32 (storage 88 168 18)))}"),
    };
    fns[0].trace = lines({mk(Op::STORE, small(256), small(0), small(18), word), V("(stop)")});
    CHECK(stores(storage::detail::split_stores(fns[0].trace)) == "160@8");
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), storage_text(*a.layout));
    CHECK(text(a, 1).find("stor18_8") != std::string::npos);
    CHECK(text(a, 1).find(">> 8") == std::string::npos);
    CHECK(text(a, 0).find("stor18_8 = address(_param2)") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage fields: a value bounded by the path's test is its field's; not bounded, the write stays whole") {
    Fixture f;
    // status (an enum of 3) moved to its byte, tested or not before it
    const Value value = V("(mul 256 param1)");
    const Value keep = alg::band(V(kSlot), alg::bnot(V("0xff00")));
    const Value word = alg::bor(value, keep);
    const Value store = mk(Op::STORE, small(256), small(0), small(18), word);
    auto when = [&](const char* cond) {
        return lines({mk(Op::IF, V(cond), lines({store, V("(stop)")}), V("{(revert None)}"))});
    };
    using storage::detail::split_stores;
    CHECK(stores(split_stores(when("(lt param1 3)"))) == "8@8");
    CHECK(stores(split_stores(when("(le param1 255)"))) == "8@8");
    // (the value as it is: no more bits than the test leaves it)
    CHECK(has(split_stores(when("(lt param1 3)")), V("(store 8 8 18 param1)")));
    // (256: the next field's first bit)
    CHECK(stores(split_stores(when("(le param1 256)"))) == "256@0");
    CHECK(stores(split_stores(when("(lt param2 3)"))) == "256@0");
    // (the test of a value a line changed since: no bound)
    const Value moved = V("(storage 256 0 7)");
    const Value w2 = alg::bor(alg::mul(small(256), moved), keep);
    const Value s2 = mk(Op::STORE, small(256), small(0), small(18), w2);
    auto after = [&](const char* between) {
        SmallVec<Value, 4> body;
        if (*between) body.push_back(V(between));
        body.push_back(s2);
        body.push_back(V("(stop)"));
        return lines({mk(Op::IF, mk(Op::LT, moved, small(3)), mk_trace(body.span()), V("{(revert None)}"))});
    };
    CHECK(stores(split_stores(after(""))) == "8@8");
    CHECK(stores(split_stores(after("(store 256 0 8 param1)"))) == "256@0 8@8");
    CHECK(stores(split_stores(after("(store 256 0 7 param1)"))) == "256@0 256@0");
    CHECK(stores(split_stores(after("(store 256 0 param2 param1)"))) == "256@0 256@0");
    // the runs
    for (const Value t : {when("(lt param1 3)"), when("(le param1 256)"), after(""), after("(store 256 0 7 param1)")}) {
        std::vector<FunctionInfo> fns{fn(0x01010101, "{(stop)}")};
        fns[0].trace = t;
        same_runs(analyse(fns));
    }
}

TEST_CASE("r12 storage fields: the bits a variable took of the slot, written back - dropped where they are still there") {
    Fixture f;
    using storage::detail::split_stores;
    // an initializer: _1 = stor18; the flag set; then the word of _1 with it
    const std::string get = "(setvar tmp1 (storage 256 0 18)) ", high = masked(184, 72, -72, "tmp1");
    const std::string back = " (store 184 72 18 " + high + ") (stop)}";
    CHECK(stores(split_stores(V("{" + get + "(store 8 64 18 1)" + back))) == "8@64");
    // the bits written since - those only -, a slot that may be the same, the
    // variable's own slot's, the variable set again: written
    CHECK(stores(split_stores(V("{" + get + "(store 8 72 18 1)" + back))) == "8@72 8@72");
    CHECK(stores(split_stores(V("{" + get + "(store 256 0 param1 1)" + back))) == "256@0 184@72");
    CHECK(stores(split_stores(V("{" + get + "(setvar tmp1 param1)" + back))) == "184@72");
    // ... on one path only
    CHECK(stores(split_stores(V("{" + get + "(if param1 {(store 256 0 18 param2)} {})" + back))) == "256@0 184@72");
    // ... in a loop's body, before and after its turn
    CHECK(stores(split_stores(V("{" + get + "(while (lt loop1 3) {(store 184 72 18 " + high +
                                ") (store 256 0 18 loop1) (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1"
                                " 0)}) (stop)}"))) == "184@72 256@0");
    // other bits of the variable than the slot's there: a write
    CHECK(stores(split_stores(V("{" + get + "(store 8 0 18 " + masked(8, 8, -8, "tmp1") + ") (stop)}"))) == "8@0");
    for (const std::string mid : {"(store 8 64 18 1)", "(store 8 72 18 1)", "(store 256 0 param1 1)", "(setvar tmp1 param1)"}) {
        INFO(mid);
        same_runs(analyse({fn(0x01010101, "{" + get + mid + back)}));
    }
}

TEST_CASE("r12 storage fields: a word or a field stored back as it is, beside the stores of others - no line; alone, one") {
    Fixture f;
    using storage::detail::split_stores;
    const std::string self = "(store 256 0 18 (storage 256 0 18)) ";
    CHECK(stores(split_stores(V("{" + self + "(store 8 64 18 1) (stop)}"))) == "8@64");
    CHECK(stores(split_stores(V("{(store 8 64 18 1) " + self + "(stop)}"))) == "8@64");
    CHECK(stores(split_stores(V("{" + self + self + "(stop)}"))) == "256@0");
    CHECK(stores(split_stores(V("{" + self + "(store 8 64 19 1) (stop)}"))) == "256@0 8@64");
    // so a field of it: c00137's bool beside the dates, c00820's balance and mode
    const std::string low = "(store 8 0 18 (storage 8 0 18)) ", high = "(store 8 248 18 (storage 8 248 18)) ";
    CHECK(stores(split_stores(V("{(store 64 8 18 param0) " + low + high + "(store 64 72 18 param1) (stop)}"))) == "64@8 64@72");
    CHECK(stores(split_stores(V("{(store 64 8 18 param0) " + low + high + "(stop)}"))) == "64@8");
    CHECK(stores(split_stores(V("{" + low + high + "(store 64 8 19 param0) (stop)}"))) == "8@248 64@8");
    CHECK(stores(split_stores(V("{(store 64 8 18 param0) (store 8 0 18 (storage 8 8 18)) (stop)}"))) == "64@8 8@0");
    for (const std::string& t : {"{" + self + "(store 8 64 18 1) (stop)}", "{" + self + self + "(stop)}",
                                 "{(store 64 8 18 param0) " + low + high + "(store 64 72 18 param1) (stop)}"})
        same_runs(analyse({fn(0x01010101, t)}));
}

TEST_CASE("r12 storage fields: a slot nothing writes - the fields its reads take; a whole-word read keeps one variable") {
    Fixture f;
    std::vector<FunctionInfo> two{
        fn(0x01010101, "{(return (sized 32 (storage 160 0 21)))}"),
        fn(0x02020202, "{(return (sized 32 (storage 64 160 21)))}"),
    };
    const Analysed a = analyse(two);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1));
    CHECK(text(a, 1).find("stor21_160") != std::string::npos);
    CHECK(text(a, 1).find(">>") == std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage fields: a word put at once, one value under numbers, and read whole - one variable") {
    Fixture f;
    // a digest (c00493's, c00511's): (1 << 240) | (hash & (2^240 - 1)), as split
    const std::string put = "(store 240 0 14 (sha3 (sized 32 param0))) (store 8 240 14 1) (store 8 248 14 0)";
    const std::string get = "{(return (sized 32 (storage 256 0 14)))}";
    auto lines_with = [](const std::string& t, const std::string& name) {
        usize n = 0;
        for (usize at = t.find(name); at != std::string::npos; at = t.find(name, t.find('\n', at))) ++n;
        return n;
    };
    {
        const Analysed a = analyse({fn(0x01010101, "{" + put + " (stop)}"), fn(0x02020202, get)});
        INFO(storage_text(*a.layout), text(a, 0), text(a, 1));
        CHECK(storage_text(*a.layout) == "def storage:\n  stor14 is uint256 at storage 14\n\n");
        CHECK(lines_with(text(a, 0), "stor14") == 1);
        CHECK(text(a, 0).find("stor14 = ") != std::string::npos);
        CHECK(text(a, 1) == "  return stor14\n");
        same_runs(a);
    }
    // the word of an element, by its place
    {
        const std::string slot = "(add 1 (sha3 (sized 32 param1) (sized 32 5)))";
        std::string at = put, read = get;
        for (std::string* s : {&at, &read})
            for (usize i = s->find(" 14"); i != std::string::npos; i = s->find(" 14")) s->replace(i, 3, " " + slot);
        const Analysed a = analyse({fn(0x01010101, "{" + at + " (store 256 0 (sha3 (sized 32 param1) (sized 32 5)) caller) (stop)}"),
                                    fn(0x02020202, read)});
        INFO(storage_text(*a.layout), text(a, 0), text(a, 1));
        CHECK(lines_with(text(a, 0), "field_256") == 1);
        CHECK(text(a, 0).find("field_496") == std::string::npos);
        same_runs(a);
    }
    // a part of it read, or written, on its own; two values: its fields
    for (const std::string& t : {std::string("{(return (sized 32 (storage 8 240 14)))}"), std::string("{(store 8 240 14 2) (stop)}"),
                                 std::string("{(store 240 0 14 param1) (store 16 240 14 param2) (stop)}")}) {
        const Analysed a = analyse({fn(0x01010101, "{" + put + " (stop)}"), fn(0x02020202, get), fn(0x03030303, t)});
        INFO(t, storage_text(*a.layout), text(a, 0));
        CHECK(storage_text(*a.layout).find("stor14 is uint240 at storage 14\n") != std::string::npos);
        CHECK(text(a, 0).find("stor14_240 = 1") != std::string::npos);
        same_runs(a);
    }
}

TEST_CASE("r12 storage fields: a number, its quotient and its remainder by 32 - one variable, as most lines read it") {
    Fixture f;
    // c00002's count of observations: an array packed 32 an element's slot is indexed with it
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(store 256 0 4 (storage 32 224 7)) (if (lt param0 (storage 32 224 7)) {(return (sized 32 (storage 32 224 7)))} {(revert"
                       " None)})}"),
        fn(0x02020202, "{(store 256 0 4 (storage 5 224 7)) (return (sized 32 (storage 27 229 7)))}"),
    };
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1));
    CHECK(storage_text(*a.layout) == "def storage:\n  stor4 is uint256 at storage 4\n  stor7_224 is uint32 at storage 7 offset 224\n\n");
    CHECK((text(a, 0) + text(a, 1)).find("stor[") == std::string::npos);
    same_runs(a);
    // two fields, both read at once by one line: they
    fns[0] = fn(0x01010101, "{(return (sized 32 (storage 32 224 7)))}");
    fns[1] = fn(0x02020202, "{(store 256 0 4 (storage 5 224 7)) (store 256 0 5 (storage 27 229 7)) (if (storage 5 224 7) {(return (sized 32 (storage"
                            " 27 229 7)))} {(stop)})}");
    const Analysed b = analyse(fns);
    INFO(storage_text(*b.layout), text(b, 0), text(b, 1));
    CHECK(storage_text(*b.layout).find("stor7_224 is uint5 at storage 7 offset 224\n") != std::string::npos);
    CHECK(storage_text(*b.layout).find("stor7_229 is uint27 at storage 7 offset 229\n") != std::string::npos);
    same_runs(b);
}

TEST_CASE("r12 storage fields: the fields of an element's word added up, each where it is - the word") {
    Fixture f;
    // Balancer's packed balance (c00029): cash and managed changed by one addition of the whole word
    auto word = [](const std::string& slot) {
        return "(add (mul param1 -5192296858534827628530496329220095) (mul 26959946667150639794667015087019630673637144422540572481103610249216"
               " (storage 32 224 " + slot + ")) (storage 112 0 " + slot + ") (mul 5192296858534827628530496329220096 (storage 112 112 " + slot + ")))";
    };
    const std::string at = "(sha3 (sized 32 param0) (sized 32 5))";
    const Analysed a = analyse({fn(0x01010101, "{(store 256 0 " + at + " " + word(at) + ") (stop)}"),
                                fn(0x02020202, "{(return (data (sized 32 (storage 112 0 " + at + ")) (sized 32 (storage 112 112 " + at + "))))}"),
                                // a variable's fields: they stay, one missing too
                                fn(0x03030303, "{(return (sized 32 " + word("6") + "))}"),
                                fn(0x04040404, "{(return (sized 32 (add (mul 5192296858534827628530496329220096 (storage 112 112 " + at + ")) (storage"
                                               " 112 0 " + at + "))))}")});
    INFO(text(a, 0), text(a, 2), text(a, 3), storage_text(*a.layout));
    CHECK(text(a, 0).find("<< 112") == std::string::npos);
    CHECK(text(a, 0).find("5192296858534827628530496329220096") == std::string::npos);
    CHECK(text(a, 2).find("stor6_112") != std::string::npos);
    CHECK(text(a, 3).find("field_112") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage fields: a word saved for one of its fields - the field, wherever it is in the word") {
    Fixture f;
    // c00042's skipDefaultCheck, a byte at 184: kept, set, put back
    const std::string flag = masked(8, 184, -184, "tmp1");
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(setvar tmp1 (storage 256 0 21)) (store 8 184 21 1) (if param1 {(store 8 184 21 (bool " + flag + "))} {}) (return (sized 32 " +
                           flag + "))}"),
        fn(0x02020202, "{(return (sized 32 (storage 184 0 21)))}"),
        // two fields of it: a variable each (r12_storage_parts)
        fn(0x03030303, "{(setvar tmp1 (storage 256 0 21)) (store 184 0 21 7) (return (data (sized 32 " + flag + ") (sized 32 " +
                           masked(184, 0, 0, "tmp1") + ")))}"),
    };
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2));
    CHECK(text(a, 0).find("_1 = stor21_184\n") != std::string::npos);
    CHECK(text(a, 0).find("stor21_184 = bool(_1)") != std::string::npos);
    CHECK(text(a, 0).find("return _1\n") != std::string::npos);
    CHECK(text(a, 0).find(">> 184") == std::string::npos);
    CHECK(text(a, 1) == "  return stor21\n");
    CHECK(text(a, 2).find("_1 = stor21\n") != std::string::npos);
    CHECK(text(a, 2).find("= stor21_184\n") != std::string::npos);
    same_runs(a);
    // tested where it is (an initializer's `bool isTopLevelCall = !$._initializing`), zero or not: the field
    const std::string kept = masked(8, 64, 0, "tmp1"), word = "{(setvar tmp1 (storage 256 0 22)) (store 8 64 22 1) (if (iszero " + kept + ") {";
    const Analysed b = analyse({fn(0x01010101, word + "(store 8 64 22 0) (stop)} {(return (sized 32 (bool " + kept + ")))})}"),
                                fn(0x02020202, "{(return (sized 32 (storage 64 0 22)))}")});
    INFO(storage_text(*b.layout), text(b, 0));
    CHECK(text(b, 0).find("_1 = stor22_64\n") != std::string::npos);
    CHECK(text(b, 0).find("Mask(") == std::string::npos);
    CHECK(text(b, 0).find("stor[") == std::string::npos);
    same_runs(b);
    // kept where it is in a value: the field, moved there
    const Analysed c = analyse({fn(0x01010101, word + "(stop)} {(return (sized 32 " + kept + "))})}"), fn(0x02020202, "{(return (sized 32 (storage 64 0 22)))}")});
    INFO(text(c, 0));
    CHECK(text(c, 0).find("_1 = stor22_64\n") != std::string::npos);
    CHECK(text(c, 0).find("return _1 << 64\n") != std::string::npos);
    same_runs(c);
}

TEST_CASE("r12 storage fields: a field returned at the top of a word (a bytes20) - it, where another starts after it") {
    Fixture f;
    const std::string top = "{(return (sized 32 (mul 0x1000000000000000000000000 (storage 256 0 68))))}";
    const Analysed a = analyse({fn(0x01010101, top), fn(0x02020202, "{(return (sized 32 (storage 32 160 68)))}"),
                                fn(0x03030303, "{(store 64 192 68 param0) (stop)}")});
    INFO(storage_text(*a.layout), text(a, 0));
    CHECK(text(a, 0) == "  return stor68 << 96\n");
    CHECK(storage_text(*a.layout).find("at storage 68\n") != std::string::npos);
    same_runs(a);
    // (a field in the middle of it: c00502's stableBorrowOffset, a bytes4's place)
    const Analysed m = analyse({fn(0x01010101, "{(return (sized 32 (mul 0x100000000000000000000000000000000000000000000000000000000 (storage 168 88"
                                               " 68))))}"),
                                fn(0x02020202, "{(store 16 120 68 param0) (stop)}"), fn(0x03030303, "{(return (sized 32 (storage 32 88 68)))}")});
    INFO(storage_text(*m.layout), text(m, 0));
    CHECK(text(m, 0) == "  return stor68_88 << 224\n");
    same_runs(m);
    // no other field in it: a number, times 2^96
    const Analysed b = analyse({fn(0x01010101, top), fn(0x02020202, "{(store 256 0 68 param0) (stop)}")});
    CHECK(text(b, 0) == "  return stor68 << 96\n");
    CHECK(storage_text(*b.layout) == "def storage:\n  stor68 is uint256 at storage 68\n\n");
    same_runs(b);
}

TEST_CASE("r12 storage fields: more bits read than an operation keeps - the field they are of") {
    Fixture f;
    // a bytes4 at 160 returned at the top of a word, read with the zeroes above it (12 contracts' `stor[2].field_160 << 224`)
    const Analysed a = analyse({
        fn(0x01010101, "{(return (sized 32 (mul 0x100000000000000000000000000000000000000000000000000000000 (storage 96 160 2))))}"),
        fn(0x02020202, "{(store 32 160 2 (mask_shl 32 224 -224 param0)) (stop)}"),
        fn(0x03030303, "{(return (sized 32 (storage 160 0 2)))}"),
    });
    INFO(storage_text(*a.layout), text(a, 0));
    CHECK(text(a, 0) == "  return stor2_160 << 224\n");
    same_runs(a);
    // flags kept by a constant of eight bits, read with the fields above them (c01024)
    const Analysed b = analyse({
        fn(0x01010101, "{(store 8 208 3 (or (and 247 (storage 48 208 3)) (mask_shl 1 0 3 param0))) (stop)}"),
        fn(0x02020202, "{(return (sized 32 (storage 8 208 3)))}"),
        fn(0x03030303, "{(return (sized 32 (storage 40 216 3)))}"),
    });
    INFO(storage_text(*b.layout), text(b, 0));
    CHECK(text(b, 0).find("stor[") == std::string::npos);
    CHECK(text(b, 0).find("stor3_208 & 247") != std::string::npos);
    same_runs(b);
    // the high half as a signed number (Uniswap's BalanceDelta, liquidityNet)
    const Analysed c = analyse({
        fn(0x01010101, "{(return (data (sized 32 (sar 128 (storage 256 0 4))) (sized 32 (mask_shl 128 0 0 (sar 128 (storage 256 0 4))))))}"),
        fn(0x02020202, "{(store 128 0 4 (mask_shl 128 0 0 param0)) (store 128 128 4 (mask_shl 128 0 0 param1)) (stop)}"),
    });
    INFO(storage_text(*c.layout), text(c, 0));
    CHECK(text(c, 0) == "  return int128(stor4_128), stor4_128\n");
    same_runs(c);
}

TEST_CASE("r12 storage fields: bits of an element's word at an offset computed at runtime, of two sizes - the word's") {
    Fixture f;
    const std::string at = "(sha3 (sized 32 param0) (sized 32 5))", bits = "(mask_shl 5 0 3 param1)";
    const Analysed a = analyse({
        fn(0x01010101, "{(return (sized 32 (storage 8 " + bits + " " + at + ")))}"),
        fn(0x02020202, "{(return (sized 32 (storage 16 " + bits + " " + at + ")))}"),
        fn(0x03030303, "{(store 8 " + bits + " " + at + " (mask_shl 8 0 0 param2)) (stop)}"),
    });
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2));
    for (usize i = 0; i < 3; ++i) {
        CHECK(text(a, i).find("stor[") == std::string::npos);
        CHECK(text(a, i).find("stor5[_param1]") != std::string::npos);
    }
    same_runs(a);
}

TEST_CASE("r12 storage fields: a slot nothing writes, its word read whole - one number where a part is no whole bytes, or few lines read it") {
    Fixture f;
    auto read = [](u32 sel, const char* at) { return fn(sel, "{(return (sized 32 (storage " + std::string(at) + " 9)))}"); };
    // Fluid's dexVariables2, a uint256 the code packs (c00607, c00610, c00615)
    const Analysed a = analyse({read(1, "256 0"), read(2, "30 112"), read(3, "2 0"), read(4, "30 112")});
    CHECK(storage_text(*a.layout) == "def storage:\n  stor9 is uint256 at storage 9\n\n");
    CHECK(text(a, 0) == "  return stor9\n");
    same_runs(a);
    // whole bytes: as many lines read the word as a part of it, or fewer
    const Analysed b = analyse({read(1, "256 0"), read(2, "160 0"), read(3, "8 160")});
    CHECK(storage_text(*b.layout) == "def storage:\n  stor9 is uint256 at storage 9\n\n");
    const Analysed c = analyse({read(1, "256 0"), read(2, "160 0"), fn(3, "{(if (storage 160 0 9) {(return (sized 32 (storage 8 160 9)))} {(stop)})}")});
    INFO(storage_text(*c.layout));
    CHECK(storage_text(*c.layout).find("  stor9_160 is uint8 at storage 9 offset 160\n") != std::string::npos);
    CHECK(text(c, 1) == "  return stor9\n");
    for (const Analysed* x : {&b, &c}) same_runs(*x);
}

TEST_CASE("r12 storage fields: the elements of an array packed in slots, their index a stored field, the first alone") {
    Fixture f;
    // a diamond's selectors: `facet.selectors[selectorToFacet[s].position]`, and the first at the top of a word (c00649, c00704: 122 accesses)
    const std::string p = "(storage 16 160 (sha3 (sized 32 param0) (sized 32 5)))", data = "(sha3 (sized 32 9))";
    const Analysed a = analyse({
        fn(0x01010101, "{(store 32 (mask_shl 3 0 5 " + p + ") (add (mask_shl 13 3 -3 " + p + ") " + data + ") (mask_shl 32 0 0 param1)) (stop)}"),
        fn(0x02020202, "{(if (lt param0 (storage 256 0 9)) {(return (sized 32 (storage 32 (mask_shl 3 0 5 param0) (add (mask_shl 253 3 -3 param0) " +
                           data + "))))} {(revert None)})}"),
        fn(0x03030303, "{(return (sized 32 (mul 0x100000000000000000000000000000000000000000000000000000000 (storage 256 0 " + data + "))))}"),
        fn(0x04040404, "{(store 16 160 (sha3 (sized 32 param0) (sized 32 5)) (mask_shl 16 0 0 param1)) (stop)}"),
    });
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2));
    CHECK(storage_text(*a.layout).find("  stor9 is array of uint32 at storage 9\n") != std::string::npos);
    CHECK(text(a, 0).find("stor9[") == 2);
    CHECK(text(a, 0).find("] = uint32(_param2)\n") != std::string::npos);
    CHECK(text(a, 2) == "  return stor9[0] << 224\n");
    for (usize i = 0; i < 3; ++i) CHECK(text(a, i).find("stor[") == std::string::npos);
    same_runs(a);
    // a flag in an array of bytes, its index a field of 32 bits (c00002's `stor4[stor3_80]`): 8 times five bits are below 256
    const std::string i5 = "(mul 8 (storage 5 80 3))", at = "(add (storage 27 85 3) (sha3 (sized 32 4)))";
    const Analysed e = analyse({
        fn(0x01010101, "{(if (mask_shl 8 " + i5 + " (mul -8 (storage 5 80 3)) (storage 256 0 " + at + ")) {(store 8 " + i5 + " " + at + " 0) (stop)} {(stop)})}"),
        fn(0x02020202, "{(store 32 80 3 (mask_shl 32 0 0 param0)) (if (lt param1 (storage 32 80 3)) {(return (sized 32 (storage 32 80 3)))}"
                       " {(return (sized 32 (add 1 (storage 32 80 3))))})}"),
    });
    INFO(storage_text(*e.layout), text(e, 0));
    CHECK(text(e, 0).find("if stor4[stor3_80]:\n") != std::string::npos);
    CHECK(text(e, 0).find("stor4[stor3_80] = 0\n") != std::string::npos);
    same_runs(e);
    // a fixed array of them, the index a member of a struct (CryptoKitties' `cooldowns[kitty.cooldownIndex]`)
    const std::string kitty = "(add 1 (sha3 (sized 32 param0) (sized 32 5)))";
    const Analysed g = analyse({
        fn(0x01010101, "{(return (sized 32 (storage 32 (mul 32 (storage 3 224 " + kitty + ")) (add 3 (storage 13 227 " + kitty + ")))))}"),
        fn(0x02020202, "{(if (lt param0 14) {(return (sized 32 (storage 32 (mask_shl 3 0 5 param0) (add 3 (mask_shl 253 3 -3 param0)))))} {(revert None)})}"),
        fn(0x03030303, "{(store 16 224 " + kitty + " (mask_shl 16 0 0 param1)) (stop)}"),
    });
    INFO(storage_text(*g.layout), text(g, 0));
    CHECK(text(g, 0) == "  return stor3[uint16(stor5[_param1].field_480)]\n");
    same_runs(g);
    // (as the code has it: the word of the array moved by the whole index' low bits, no mask of its own narrowed yet)
    const std::string low = "(mask_shl 3 0 5 (storage 16 224 " + kitty + "))";
    const Analysed h = analyse({
        fn(0x01010101, "{(return (sized 32 (mask_shl 32 " + low + " (mul -1 " + low + ") (storage 256 0 (add 3 (storage 13 227 " + kitty + "))))))}"),
        fn(0x02020202, "{(if (lt param0 14) {(return (sized 32 (storage 32 (mask_shl 3 0 5 param0) (add 3 (mask_shl 253 3 -3 param0)))))} {(revert None)})}"),
        fn(0x03030303, "{(store 16 224 " + kitty + " (mask_shl 16 0 0 param1)) (stop)}"),
    });
    INFO(storage_text(*h.layout), text(h, 0));
    CHECK(text(h, 0) == "  return stor3[uint16(stor5[_param1].field_480)]\n");
    same_runs(h);
    // the last one, by the length, put at another's place: read before the length changes, or not
    const std::string len = "(storage 256 0 9)", last = "(add -1 " + len + ")", bit = "(mask_shl 3 0 5 " + last + ")";
    const std::string take = "(setvar tmp1 (storage 256 0 (add (mask_shl 253 3 -3 " + last + ") " + data + "))) ";
    const std::string put = "(store 32 (mask_shl 3 0 5 param0) (add (mask_shl 253 3 -3 param0) " + data + ") (mask_shl 32 " + bit + " (mul -1 " + bit +
                            ") tmp1)) ";
    const std::string pop = "(store 256 0 9 " + last + ") ";
    for (const bool before : {true, false}) {
        const Analysed b = analyse({
            fn(0x01010101, "{" + take + (before ? put + pop : pop + put) + "(stop)}"),
            fn(0x02020202, "{(if (lt param0 (storage 256 0 9)) {(return (sized 32 (storage 32 (mask_shl 3 0 5 param0) (add (mask_shl 253 3 -3"
                           " param0) " + data + "))))} {(revert None)})}"),
        });
        INFO(before, storage_text(*b.layout), text(b, 0));
        CHECK((text(b, 0).find("_1 = stor9[stor9.length - 1]\n") != std::string::npos) == before);
        CHECK((text(b, 0).find("stor9[_param1] = _1\n") != std::string::npos) == before);
        same_runs(b);
    }
    // ... its place in the slot by a variable that has the length: no element's index, the word; the array's other elements as they were
    // (c00838)
    const std::string held = "(mask_shl 3 0 5 (add -1 tmp2))";
    const Analysed d = analyse({
        fn(0x01010101, "{(setvar tmp2 " + len + ") " + take + "(store 32 (mask_shl 3 0 5 param0) (add (mask_shl 253 3 -3 param0) " + data +
                           ") (mask_shl 32 " + held + " (mul -1 " + held + ") tmp1)) (stop)}"),
        fn(0x02020202, "{(if (lt param0 (storage 256 0 9)) {(return (sized 32 (storage 32 (mask_shl 3 0 5 param0) (add (mask_shl 253 3 -3"
                       " param0) " + data + "))))} {(revert None)})}"),
        // (read there at once: of the word, one of them still)
        fn(0x03030303, "{(setvar tmp2 " + len + ") (return (sized 32 (storage 32 " + held + " (add (mask_shl 253 3 -3 " + last + ") " + data + "))))}"),
    });
    INFO(storage_text(*d.layout), text(d, 0), text(d, 1), text(d, 2));
    CHECK(storage_text(*d.layout).find("  stor9 is array of uint32 at storage 9\n") != std::string::npos);
    CHECK(text(d, 0).find("stor9[_param1] = Mask(32, 32 * ((_2 - 1) % 8), _1) >> 32 * ((_2 - 1) % 8)\n") != std::string::npos);
    CHECK(text(d, 1).find("return stor9[_param1]\n") != std::string::npos);
    CHECK(text(d, 2).find(", stor9.words[(stor9.length - 1) / 8]) >> ") != std::string::npos);
    same_runs(d);
}

TEST_CASE("r12 storage fields: an array of a few values packed in a slot, read by its word moved, written an element at a time") {
    Fixture f;
    // c00994's uint16[2]: `uint16(stor[3 + i / 16] >> 16 * (i % 16))`; two of them put in the slot, the rest of it cleared
    const std::string low = "(mask_shl 4 0 4 param0)", slot = "(add 3 (mask_shl 252 4 -4 param0))";
    const std::vector<FunctionInfo> writes{
        fn(0x01010101, "{(store 16 0 3 (mask_shl 16 0 0 param0)) (store 16 16 3 (mask_shl 16 0 0 param1)) (store 224 32 3 0) (stop)}"),
        // (four of them at once, from the first on: no element of 64 bits)
        fn(0x03030303, "{(store 64 0 3 (mask_shl 64 0 0 param0)) (stop)}"),
    };
    auto read_by = [&](const std::string& value) {
        std::vector<FunctionInfo> fns = writes;
        fns.push_back(fn(0x02020202, "{(if (lt param0 2) {(return (sized 32 " + value + "))} {(revert None)})}"));
        return analyse(std::move(fns));
    };
    const Analysed a = read_by("(mask_shl 16 0 0 (shr " + low + " (storage 256 0 " + slot + ")))");
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2));
    CHECK(storage_text(*a.layout).find("  stor3 is uint16[2] at storage 3\n") != std::string::npos);
    CHECK(text(a, 0) == "  stor3[0] = uint16(_param1)\n  stor3[1] = uint16(_param2)\n  stor3.words[0].field_32 = 0\n");
    CHECK(text(a, 1) == "  uint64(stor3.words[0].field_0) = uint64(_param1)\n");
    CHECK(text(a, 2).find("return stor3[_param1]\n") != std::string::npos);
    same_runs(a);
    // (values the code packs by itself in a word of a mapping's, of an array's - c00435's 128 states of two bits: its arithmetic, as it has it)
    const std::string bits = "(mask_shl 2 0 0 (shr (mask_shl 7 0 1 param0) (storage 256 0 ", word = "(mask_shl 249 7 -7 param0)";
    const Analysed s = analyse({fn(0x01010101, "{(return (sized 32 " + bits + "(sha3 (sized 32 " + word + ") (sized 32 9)))))))}"),
                                fn(0x02020202, "{(if (lt param0 512) {(return (sized 32 " + bits + "(add 3 " + word + "))))))} {(revert None)})}")});
    INFO(storage_text(*s.layout), text(s, 0), text(s, 1));
    CHECK(storage_text(*s.layout).find("  stor9 is mapping of uint256 at storage 9\n") != std::string::npos);
    for (const usize i : {usize(0), usize(1)}) {
        CHECK(text(s, i).find("Mask(") == std::string::npos);
        CHECK(text(s, i).find(" % 4\n") != std::string::npos);
    }
    same_runs(s);
    // (more bits than there are from the last place on, a place past the word: not of one element)
    for (const std::string& value : {"(mask_shl 32 0 0 (shr " + low + " (storage 256 0 " + slot + ")))",
                                     "(mask_shl 16 0 0 (shr (mask_shl 5 0 4 param0) (storage 256 0 " + slot + ")))"}) {
        const Analysed b = read_by(value);
        INFO(value, storage_text(*b.layout), text(b, 2));
        CHECK(text(b, 2).find("stor3[_param1]") == std::string::npos);
        CHECK(text(b, 2).find(" >> ") != std::string::npos);
        same_runs(b);
    }
}

TEST_CASE("r12 storage fields: a number the code computes, written and returned whole, its halves read in more lines - one variable") {
    Fixture f;
    // UniswapV3Pool's feeProtocol: `feeProtocol0 + (feeProtocol1 << 4)`
    auto halves = [](u32 selector, const std::string& half) {
        return fn(selector, "{(if " + half + " {(return (sized 32 (div param0 " + half + ")))} {(return (sized 32 (add 1 " + half + ")))})}");
    };
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(store 8 232 0 (mask_shl 8 0 0 (add (mask_shl 8 0 0 param0) (mask_shl 4 0 4 param1)))) (stop)}"),
        fn(0x02020202, "{(return (sized 32 (storage 8 232 0)))}"),
        halves(0x03030303, "(storage 4 232 0)"),
        halves(0x04040404, "(storage 4 236 0)"),
    };
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2), text(a, 3));
    CHECK(storage_text(*a.layout).find("  stor0_232 is uint8 at storage 0 offset 232\n") != std::string::npos);
    CHECK(text(a, 0) == "  stor0_232 = uint8(uint8(_param1) + 16 * (_param2 % 16))\n");
    CHECK(text(a, 1) == "  return stor0_232\n");
    for (usize i = 0; i < 4; ++i) CHECK(text(a, i).find("stor[") == std::string::npos);
    same_runs(a);
    // (two fields put side by side: each its own)
    fns[0] = fn(0x01010101, "{(store 4 232 0 (mask_shl 4 0 0 param0)) (store 4 236 0 (mask_shl 4 0 0 param1)) (stop)}");
    const Analysed b = analyse(fns);
    INFO(storage_text(*b.layout), text(b, 0), text(b, 1));
    CHECK(storage_text(*b.layout).find("  stor0_236 is uint4 at storage 0 offset 236\n") != std::string::npos);
    CHECK(text(b, 0) == "  stor0_232 = _param1 % 16\n  stor0_236 = _param2 % 16\n");
    same_runs(b);
}

TEST_CASE("r12 storage fields: two halves of a slot updated at once, by a mapping's element - a variable each") {
    Fixture f;
    // c00714's funds: `available -= x; reserved += x`, x a field of rounds[id]: no slot 13, whatever the id is
    const Value x = V("(storage 128 96 (add 1 (sha3 (sized 32 param0) (sized 32 10))))"), minus = alg::mul(small(-1), x);
    const Value lo = alg::mask(128, 0, 0, alg::add(V("(storage 128 0 13)"), minus)), hi = alg::add(V("(storage 128 128 13)"), x);
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(stop)}"),
        fn(0x02020202, "{(return (sized 32 (storage 128 0 13)))}"),
        fn(0x03030303, "{(return (sized 32 (storage 128 128 13)))}"),
        fn(0x04040404, "{(return (sized 32 " + dump(x) + "))}"),
    };
    fns[0].trace = lines({mk(Op::STORE, small(256), small(0), small(13), alg::bor(lo, alg::mask(128, 0, 128, hi))), V("(stop)")});
    CHECK(stores(storage::detail::split_stores(fns[0].trace)) == "128@0 128@128");
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 2));
    CHECK(storage_text(*a.layout).find("  stor13 is uint128 at storage 13\n") != std::string::npos);
    CHECK(storage_text(*a.layout).find("  stor13_128 is uint128 at storage 13 offset 128\n") != std::string::npos);
    CHECK(text(a, 0) == "  stor13 = uint128(stor13 - uint128(stor10[_param1].field_352))\n  stor13_128 += uint128(stor10[_param1].field_352)\n");
    CHECK(text(a, 0).find(">> 128") == std::string::npos);
    CHECK(text(a, 2) == "  return stor13_128\n");
    same_runs(a);
    // (x a word of a slot the function is given: it may be 13)
    const Value y = V("(storage 128 96 param1)"), up = alg::add(V("(storage 128 128 13)"), y);
    const Value given = lines({mk(Op::STORE, small(256), small(0), small(13),
                                  alg::bor(alg::mask(128, 0, 0, alg::add(V("(storage 128 0 13)"), alg::mul(small(-1), y))), alg::mask(128, 0, 128, up))), V("(stop)")});
    CHECK(stores(storage::detail::split_stores(given)) == "256@0");
}

TEST_CASE("r12 storage fields: the fields of a word saved and put back, the last bits cleared on their own - a variable each") {
    Fixture f;
    // Uniswap v4's Slot0 (a price, a tick, two fees, 24 bits of nothing), set by fields, or from a word: `uint24(stor[32].field_208) = fee`
    const std::string price = "(store 160 0 32 (mask_shl 160 0 0 param0)) (store 24 160 32 (mask_shl 24 0 0 param1)) ";
    const Analysed a = analyse({
        fn(0x01010101, "{" + price + "(store 24 184 32 0) (store 24 208 32 (mask_shl 24 0 0 param2)) (store 24 232 32 0) (stop)}"),
        fn(0x02020202, "{" + price + "(store 72 184 32 (mask_shl 72 184 -184 param3)) (stop)}"),
        fn(0x03030303, "{(return (data (sized 32 (storage 24 184 32)) (sized 32 (storage 24 208 32))))}"),
        fn(0x04040404, "{(return (data (sized 32 (storage 256 0 32)) (sized 32 (storage 160 0 32))))}"),
    });
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2), text(a, 3));
    for (const char* v : {"  stor32_184 is uint24 at storage 32 offset 184\n", "  stor32_208 is uint24 at storage 32 offset 208\n",
                          "  stor32_232 is uint24 at storage 32 offset 232\n"})
        CHECK(storage_text(*a.layout).find(v) != std::string::npos);
    CHECK(text(a, 0).find("  stor32_184 = 0\n  stor32_208 = uint24(_param3)\n  stor32_232 = 0\n") != std::string::npos);
    CHECK(text(a, 1).find("  stor32_232 = _param4 >> 232\n") != std::string::npos);
    CHECK(text(a, 2) == "  return stor32_184, stor32_208\n");
    for (usize i = 0; i < 3; ++i) CHECK(text(a, i).find("stor[") == std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage fields: some bits of an array's element written - of the element, not of a slot's number") {
    Fixture f;
    // a struct's two fields put in the slot of an array the code reads whole words of, the rest of it cleared
    const Analysed a = analyse({
        fn(0x01010101, "{(store 16 0 3 (mask_shl 16 0 0 param0)) (store 16 16 3 (mask_shl 16 0 0 param1)) (store 224 32 3 0) (stop)}"),
        fn(0x02020202, "{(if (lt param0 4) {(return (sized 32 (storage 256 0 (add 3 param0))))} {(revert None)})}"),
        // (an element of an array at its hash)
        fn(0x03030303, "{(if (lt param0 (storage 256 0 9)) {(store 128 128 (add param0 (sha3 (sized 32 9))) (mask_shl 128 0 0 param1))"
                       " (return (sized 32 (storage 256 0 (add param0 (sha3 (sized 32 9))))))} {(revert None)})}"),
    });
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2));
    CHECK(text(a, 0) == "  uint16(stor3[0]) = uint16(_param1)\n  uint16(stor3[0].field_16) = uint16(_param2)\n  stor3[0].field_32 = 0\n");
    CHECK(text(a, 1).find("return stor3[_param1]\n") != std::string::npos);
    CHECK(text(a, 2).find("stor9[_param1].field_128 = uint128(_param2)\n") != std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage fields: flags set together, read apart (c00042's three, one uint24) - a variable each") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 8 0 286)))}"),
        fn(0x02020202, "{(return (sized 32 (bool (storage 8 8 286))))}"),
        fn(0x03030303, "{(return (sized 32 (bool (storage 8 16 286))))}"),
        // the writes the optimizer merged, one read apart too
        fn(0x04040404, "{(store 24 0 286 0) (stop)}"),
        fn(0x05050505, "{(if (storage 8 0 286) {(store 16 8 286 257) (stop)} {(store 8 16 286 0) (store 8 0 286 1) (stop)})}"),
    };
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 1), text(a, 3), text(a, 4));
    CHECK(storage_text(*a.layout) == "def storage:\n"
                                     "  stor286 is uint8 at storage 286\n"
                                     "  stor286_8 is uint8 at storage 286 offset 8\n"
                                     "  stor286_16 is uint8 at storage 286 offset 16\n"
                                     "\n");
    CHECK(text(a, 1) == "  return bool(stor286_8)\n");
    CHECK(text(a, 3) == "  stor286 = 0\n  stor286_8 = 0\n  stor286_16 = 0\n");
    CHECK(text(a, 4).find("stor286_8 = 1\n") != std::string::npos);
    CHECK(text(a, 4).find("257") == std::string::npos);
    same_runs(a);
}

TEST_CASE("r12 storage fields: a number a split cut - its low byte, the zeroes above it - is its variable's, read as one") {
    Fixture f;
    // OpenZeppelin's Initializable: uint64 _initialized; bool _initializing
    // (101 contracts of the two corpora: a uint8, a uint56 and 110 raw reads)
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(setvar tmp1 (storage 64 0 22)) (if (storage 8 64 22) {(revert None)} {(store 8 0 22 1) (store 56 8 22 0)"
                       " (store 8 64 22 1) (return (sized 32 tmp1))})}"),
        fn(0x02020202, "{(store 8 64 22 0) (stop)}"),
        fn(0x03030303, "{(return (sized 32 (storage 64 0 22)))}"),
    };
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0));
    CHECK(storage_text(*a.layout) == "def storage:\n"
                                     "  stor22 is uint64 at storage 22\n"
                                     "  stor22_64 is uint8 at storage 22 offset 64\n"
                                     "\n");
    CHECK(text(a, 0).find("stor22 = 1\n") != std::string::npos);
    CHECK(text(a, 0).find("stor22_64 = 1\n") != std::string::npos);
    CHECK(text(a, 2) == "  return stor22\n");
    same_runs(a);
    // the low byte written without the others: a variable of its own; read: a part of the number
    for (const bool write : {true, false}) {
        std::vector<FunctionInfo> more = fns;
        more.push_back(fn(0x04040404, write ? "{(store 8 0 22 2) (stop)}" : "{(return (sized 32 (storage 8 0 22)))}"));
        const Analysed b = analyse(more);
        INFO(storage_text(*b.layout));
        CHECK(storage_text(*b.layout).find(write ? "stor22 is uint8 at storage 22\n" : "stor22 is uint64 at storage 22\n") !=
              std::string::npos);
        same_runs(b);
    }
}

TEST_CASE("r12 storage fields: a number over two fields at once - the fields the reads take (c01023's indexes)") {
    Fixture f;
    // Comet's initializeStorage: baseSupplyIndex = baseBorrowIndex = 1e15, two uint64 of slot 0 set by
    // one constant, cut by its bytes: bits 8 to 120, zeroes around them. Only reads show the fields
    // (the writes of a field with its own value have no line)
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(store 8 0 0 0) (store 112 8 0 " + std::string("72057594037927936003906250000000") + ") (store 8 120 0 0) (stop)}"),
        fn(0x02020202, "{(return (sized 32 (storage 64 0 0)))}"),
        fn(0x03030303, "{(return (sized 32 (storage 64 64 0)))}"),
        fn(0x04040404, "{(return (sized 32 (storage 64 128 0)))}"),
    };
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 2));
    CHECK(storage_text(*a.layout).find("  stor0 is uint64 at storage 0\n  stor0_64 is uint64 at storage 0 offset 64\n") !=
          std::string::npos);
    CHECK(text(a, 1) == "  return stor0\n");
    CHECK(text(a, 2) == "  return stor0_64\n");
    CHECK(text(a, 0).find("stor0_64 = ") != std::string::npos);
    CHECK(text(a, 0).find("stor0_8") == std::string::npos);
    same_runs(a);
    // read by nothing: the parts the numbers make
    const Analysed b = analyse({fns[0], fns[3]});
    CHECK(storage_text(*b.layout).find("stor0_8 is uint112") != std::string::npos);
    same_runs(b);
}

TEST_CASE("r12 storage fields: split_word - what the slot's mask and the values' bits show") {
    Fixture f;
    auto fields = [&](Value w, const alg::Facts* facts = nullptr) {
        std::string s;
        const auto r = mem::split_word(w, true, facts);
        if (!r) return std::string("none");
        for (const mem::Field& x : *r)
            if (x.value != Value::small(0)) s += (s.empty() ? "" : " ") + std::to_string(x.size) + "@" + std::to_string(x.off);
        return s;
    };
    const Value stor = V(kSlot);
    // two runs of ones: two fields kept, the one between set
    const Value two = alg::band(stor, alg::bnot(V("0xffff0000")));
    CHECK(fields(alg::bor(two, alg::mask(16, 0, 16, V("param1")))) == "16@0 16@16 224@32");
    // (the value's bits may reach the next field: no split)
    CHECK(fields(alg::bor(two, alg::mul(Value::small(65536), V("param1")))) == "none");
    alg::Facts facts;
    CHECK(fields(alg::bor(two, alg::mul(Value::small(65536), V("param1"))), &facts) == "none");
    facts = facts.with(V("(lt param1 65536)"), true);
    CHECK(fields(alg::bor(two, alg::mul(Value::small(65536), V("param1"))), &facts) == "16@0 16@16 224@32");
    // (bits both sides may have: an OR of them, no field of either)
    CHECK(fields(alg::bor(alg::band(stor, V("0xffff")), alg::mask(16, 0, 8, V("param1")))) == "none");
}
