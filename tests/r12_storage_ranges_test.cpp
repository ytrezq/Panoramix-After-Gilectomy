// Round 12, package 8: the ranges of slots a copy or a delete of an array's
// data covers, printed from the array's element - `stor5[id].field_512[0 len
// n] = 0`, not `stor[sha3(sha3(id, 5) + 2) len n] = 0` (5,281 ranges of the
// two corpora's texts) -; the slots hashed of constants alone (a set's root,
// keccak(slot . 0x978aab92): c00520's 322 raw lines, c00574's 319); an
// array's length shifted (c00138's `length / 2`, printed as a field). Each
// case run by the trace machine, raw and rewritten, and as text.
#include "r12_storage_util.hpp"

#include "algebra/construct.hpp"
#include "storage/ends.hpp"

#include "validate/scan.hpp"
#include "validate/text_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

using namespace pan;
using namespace r12_storage;

namespace {

bool holds(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

}  // namespace

TEST_CASE("r12 storage ranges: the data of an array, of a struct's array, of a bytes - from its element") {
    Fixture f;
    const std::string pool = "(sha3 (sized 32 param0) (sized 32 5))";
    std::vector<FunctionInfo> fns{
        // the copies: an array at 13, an array and a bytes in a struct
        fn(0x01010101, "{(setmem (range 128 64) (storage_range (sha3 (sized 32 13)) 2))"
                       " (setmem (range 192 96) (storage_range (add 1 (sha3 (sized 32 (add 2 " + pool + ")))) 3))"
                       " (setmem (range 288 32) (storage_range (sha3 (sized 32 (add 3 " + pool + "))) 1))"
                       " (return (mem (range 128 192)))}"),
        // a delete, from an index the code computes, and a copy into it
        fn(0x02020202, "{(store_range (add param1 (sha3 (sized 32 (add 2 " + pool + ")))) 2 0)"
                       " (store_range (sha3 (sized 32 13)) 2 (storage_range (add 1 (sha3 (sized 32 (add 2 " + pool + ")))) 2)) (stop)}"),
        // what says the arrays are ones
        fn(0x03030303, "{(if (lt param1 (storage 256 0 13)) {(return (sized 32 (storage 160 0 (add param1 (sha3 (sized 32 13))))))}"
                       " {(revert None)})}"),
        fn(0x04040404, "{(if (lt param1 (storage 256 0 (add 2 " + pool + "))) {(return (sized 32 (storage 256 0 (add param1 (sha3"
                       " (sized 32 (add 2 " + pool + "))))))) } {(revert None)})}"),
        fn(0x05050505, "{(return (sized 32 (storage 256 0 (length (add 3 " + pool + ")))))}"),
    };
    const Analysed a = analyse(fns);
    const std::string t = text(a, 0), u = text(a, 1);
    INFO(t, u, storage_text(*a.layout));
    CHECK(holds(t, "stor13[0 len 2]"));
    CHECK(holds(t, "stor5[_param1].field_512[1 len 3]"));
    CHECK(holds(t, "stor5[_param1].field_768[0 len 1]"));
    CHECK(holds(u, "stor5[_param1].field_512[_param2 len 2] = 0\n"));
    CHECK(holds(u, "stor13[0 len 2] = stor5[_param1].field_512[1 len 2]\n"));
    CHECK(!holds(t + u, "stor["));
    same_runs(a);
}

TEST_CASE("r12 storage ranges: at an element hashed slot first, where the contract's other mappings are hashed key first") {
    Fixture f;
    // c00593's signing keys: the five words of keccak(SLOT . operator . index) cleared, the index one of two by the path: no access has that hash
    auto at = [](const std::string& i) { return "(sha3 (sized 32 7) (sized 32 param0) (sized 32 " + i + "))"; };
    auto get = [](const std::string& slot) { return "{(return (sized 32 (storage 256 0 " + slot + ")))}"; };
    const Analysed a = analyse({
        fn(0x01010101, "{(if param2 {(setvar tmp1 param1)} {(setvar tmp1 (add 1 param1))}) (store_range " + at("tmp1") + " 5 0) (stop)}"),
        fn(0x02020202, "{(if (lt param2 5) {(return (sized 32 (storage 256 0 (add param2 " + at("param1") + "))))} {(revert None)})}"),
        fn(0x03030303, get("(sha3 (sized 32 param0) (sized 32 3))")),
        fn(0x04040404, get("(sha3 (sized 32 param0) (sized 32 4))")),
        fn(0x05050505, get("(sha3 (sized 32 param0) (sized 32 5))")),
    });
    INFO(text(a, 0), text(a, 1), storage_text(*a.layout));
    CHECK(holds(text(a, 0), "stor7[concat(_param1, _1)][0 len 5] = 0\n"));
    CHECK(holds(text(a, 1), "return stor7[concat(_param1, _param2)][_param3]\n"));
    CHECK(holds(text(a, 2), "return stor3[_param1]\n"));
    same_runs(a);
}

TEST_CASE("r12 storage ranges: the rest of an array cleared up to its old length - name[i ..< j]") {
    Fixture f;
    // (1,475 lines of the two corpora: `stor[_21 len -_21 + max(_21, _19 + sha3(7))] = 0`)
    using storage::detail::slots_between;
    const Value d13 = V("(sha3 (sized 32 13))"), d14 = V("(sha3 (sized 32 14))"), old = V("tmp1");
    const std::string member = "(add 2 (sha3 (sized 32 param0) (sized 32 5)))";
    auto clear = [&](Value first, Value end) { return mk(Op::STORE_RANGE, first, slots_between(first, end), Value::small(0)); };
    auto trace = [](std::initializer_list<Value> ls) { return mk_trace(std::span<const Value>(ls.begin(), ls.size())); };
    auto by_path = [](const std::string& v, const std::string& base) {
        return V("(if param1 {(setvar " + v + " (add param1 " + base + "))} {(setvar " + v + " " + base + ")})");
    };
    const Value get = V("(setvar tmp1 (storage 256 0 13))"), stop = V("(stop)");
    std::vector<FunctionInfo> fns(5, fn(0x01010101, "{(stop)}"));
    for (u32 i = 0; i < 5; ++i) fns[i] = fn(0x01010101 * (i + 1), "{(stop)}");
    // from the first element on, from the second
    fns[0].trace = trace({get, V("(store 256 0 13 param0)"), clear(d13, alg::add(old, d13)), stop});
    fns[1].trace = trace({get, clear(alg::add(Value::small(1), d13), alg::add(old, d13)), stop});
    // from where the copy ended: the array's first slot, or past what was put in it
    fns[2].trace = trace({get, by_path("tmp2", "(sha3 (sized 32 13))"), clear(V("tmp2"), alg::add(old, d13)), stop});
    // ... its data's slot in a variable
    fns[3].trace = trace({V("(setvar tmp1 (storage 256 0 " + member + "))"), V("(setvar tmp3 (sha3 (sized 32 " + member + ")))"),
                          by_path("tmp2", "tmp3"), clear(V("tmp2"), V("(add tmp1 tmp3)")), stop});
    // up to a slot of another array: the number as it is
    fns[4].trace = trace({get, clear(d13, alg::add(old, d14)), stop});
    for (const char* t : {"{(return (sized 32 (storage 256 0 (add param1 (sha3 (sized 32 13))))))}",
                          "{(return (sized 32 (storage 256 0 (add param1 (sha3 (sized 32 (add 2 (sha3 (sized 32 param0) (sized 32"
                          " 5)))))))))}"})
        fns.push_back(fn(0x01010101 * u32(fns.size() + 1), t));
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), text(a, 2), text(a, 3), text(a, 4), storage_text(*a.layout));
    CHECK(holds(text(a, 0), "stor13[0 ..< _1] = 0\n"));
    CHECK(holds(text(a, 1), "stor13[1 ..< _1] = 0\n"));
    CHECK(holds(text(a, 2), "_2 = _param2\n"));
    CHECK(holds(text(a, 2), "_2 = 0\n"));
    CHECK(holds(text(a, 2), "stor13[_2 ..< _1] = 0\n"));
    // (its data's slot kept: the others count from it)
    CHECK(holds(text(a, 3), "stor5[_param1].field_512[_2 ..< _1] = 0\n"));
    CHECK(!holds(text(a, 3), "_3 = 0\n"));
    CHECK(!holds(text(a, 0) + text(a, 1) + text(a, 2) + text(a, 3), "stor["));
    CHECK(!holds(text(a, 0) + text(a, 1) + text(a, 2), "sha3("));
    CHECK(!holds(text(a, 4), "..<"));
    CHECK(holds(text(a, 4), "sha3(14)"));
    same_runs(a);
}

TEST_CASE("r12 storage ranges: elements packed in a slot, or of several slots - the words of the array's data") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(store_range (sha3 (sized 32 13)) 2 0) (store_range (sha3 (sized 32 14)) 4 0) (stop)}"),
        // 13: numbers of 64 bits, 4 a slot; 14: structs of two slots
        fn(0x02020202, "{(if (lt param0 (storage 256 0 13)) {(return (sized 32 (storage 64 (mask_shl 2 0 6 param0) (add (mask_shl 254 2 -2 param0)"
                       " (sha3 (sized 32 13))))))} {(revert None)})}"),
        fn(0x03030303, "{(if (lt param0 (storage 256 0 14)) {(return (data (sized 32 (storage 256 0 (add (mul 2 param0) (sha3 (sized 32"
                       " 14))))) (sized 32 (storage 256 0 (add 1 (mul 2 param0) (sha3 (sized 32 14)))))))} {(revert None)})}"),
        // a struct returned whole, three slots (c00019, c00540), and what says it is one
        fn(0x04040404, "{(return (storage_range (sha3 (sized 32 param0) (sized 32 23)) 3))}"),
        fn(0x05050505, "{(store 256 0 (add 1 (sha3 (sized 32 param0) (sized 32 23))) param1) (return (sized 32 (storage 160 0 (add 2 (sha3 (sized 32"
                       " param0) (sized 32 23))))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 3), storage_text(*a.layout));
    CHECK(holds(text(a, 0), "stor13.words[0 len 2] = 0"));
    CHECK(holds(text(a, 0), "stor14.words[0 len 4] = 0"));
    CHECK(holds(text(a, 3), "return stor23[_param1].words[0 len 3]"));
    same_runs(a);
}

TEST_CASE("r12 storage ranges: a slot of packed elements copied, changed, cleared whole - the word of the array's data") {
    Fixture f;
    // c00478's `uint32[]` read by a loop over its slots, written element by element under a mask that moves; the rest of it cleared
    const std::string data = "(sha3 (sized 32 11))", at = "(add param1 " + data + ")", bits = "(mul 8 (mod param2 32))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (data (sized 32 (storage 256 0 " + at + ")) (sized 32 (storage 32 " + bits + " " + at + "))))}"),
        fn(0x02020202, "{(store 32 " + bits + " " + at + " (mask_shl 32 0 0 param0)) (store 256 0 (add 1 " + at + ") param0) (stop)}"),
        // what says it is an array of 32 bits
        fn(0x03030303, "{(if (lt param0 (storage 256 0 11)) {(return (sized 32 (storage 32 (mask_shl 3 0 5 param0) (add (mask_shl 253 3 -3 param0) " + data +
                           "))))} {(revert None)})}"),
        fn(0x04040404, "{(setvar tmp1 (storage 256 0 11)) (store 256 0 11 param0) (stop)}"),
        // a fixed array of them
        fn(0x05050505, "{(if (lt param0 16) {(return (sized 32 (storage 32 (mask_shl 3 0 5 param0) (add 20 (mask_shl 253 3 -3 param0)))))} {(revert None)})}"),
        fn(0x06060606, "{(return (data (sized 32 (storage 256 0 20)) (sized 32 (storage 256 0 21))))}"),
    };
    // (up to its old end)
    using storage::detail::slots_between;
    const Value first = V("(add param1 " + data + ")"), end = V("(add (mask_shl 253 3 -3 (add 7 tmp1)) " + data + ")");
    fns[3].trace = mk_trace({V("(setvar tmp1 (storage 256 0 11))"), V("(store 256 0 11 param0)"),
                             mk(Op::STORE_RANGE, first, slots_between(first, end), Value::small(0)), V("(stop)")});
    const Analysed a = analyse(fns);
    INFO(storage_text(*a.layout), text(a, 0), text(a, 1), text(a, 3), text(a, 4), text(a, 5));
    CHECK(holds(storage_text(*a.layout), "  stor11 is array of uint32 at storage 11\n"));
    CHECK(holds(text(a, 0), "return stor11.words[_param2], "));
    CHECK(holds(text(a, 0), ", stor11.words[_param2]) >> "));
    CHECK(holds(text(a, 1), "  stor11.words[_param2] = "));
    CHECK(holds(text(a, 1), "  stor11.words[_param2 + 1] = _param1\n"));
    CHECK(holds(text(a, 2), "return stor11[_param1]\n"));
    CHECK(holds(text(a, 3), "stor11.words[_param2 ..< "));
    for (usize i = 0; i < 6; ++i) CHECK(!holds(text(a, i), "stor["));
    same_runs(a);
}

TEST_CASE("r12 storage ranges: slots taken side by side, never one alone - an array in its place") {
    Fixture f;
    const std::string few = "(lt (storage 256 0 40) 8)";
    std::vector<FunctionInfo> fns{
        // a list from the slot after its length on (Harvest's rewardTokens: 48 reads in 24 contracts, `stor[0x45418d9b.. len stor4541]`)
        fn(0x01010101, "{(if " + few + " {(return (data (sized 32 32) (arr (storage 256 0 40) (words 0 160 (storage_range 41 (storage 256 0 40))))))}"
                       " {(revert None)})}"),
        // a fixed array copied whole (c00161: `stor[159 len 8]`)
        fn(0x02020202, "{(return (storage_range 60 3))}"),
        // rows of three put one by one after the first, that the code indexes, nothing else said of them
        fn(0x03030303, "{(store_range 80 3 (storage_range 60 3)) (store_range 83 3 (storage_range 60 3)) (store_range 86 3 0) (stop)}"),
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (add 80 (mul 3 param0)))))}"),
        // one of the slots a variable of its own (c00776), the first read alone too (c00113's list with its length)
        fn(0x05050505, "{(return (data (storage_range 100 4) (sized 32 (storage 160 0 102))))}"),
        fn(0x06060606, "{(if (lt (storage 256 0 110) 8) {(return (storage_range 110 (add 1 (storage 256 0 110))))} {(revert None)})}"),
        // one stored there next to a variable (113's), nothing else said of it
        fn(0x07070707, "{(store_range 112 2 0) (store 256 0 113 param0) (stop)}"),
        // numbers of 64 bits, each in a slot of its own: no array of this text packs them so
        fn(0x08080808, "{(return (words 0 64 (storage_range 120 3)))}"),
        // ... packed, three of them in one slot: no slots after it
        fn(0x09090909, "{(return (words 5 64 (storage_range 130 3)))}"),
        fn(0x0a0a0a0a, "{(store 256 0 131 param0) (stop)}"),
    };
    const Analysed a = analyse(fns);
    const std::string s = storage_text(*a.layout);
    INFO(text(a, 0), text(a, 1), text(a, 2), text(a, 4), text(a, 5), text(a, 6), text(a, 7), text(a, 8), s);
    CHECK(holds(text(a, 0), "address[](stor41[0 len stor40])"));
    CHECK(holds(s, "  stor40 is uint256 at storage 40\n"));
    CHECK(holds(s, "  stor41 is fixed array of address at storage 41\n"));
    CHECK(holds(text(a, 1), "return stor60[0 len 3]\n"));
    CHECK(holds(s, "  stor60 is uint256[3] at storage 60\n"));
    CHECK(holds(text(a, 2), "stor80.words[0 len 3] = stor60[0 len 3]\n"));
    CHECK(holds(text(a, 2), "stor83[0 len 3] = stor60[0 len 3]\n"));
    CHECK(holds(text(a, 2), "stor86[0 len 3] = 0\n"));
    CHECK(holds(s, "  stor83 is uint256[3] at storage 83\n"));
    // (as it is: the name of a slot that has another would say it is that one)
    CHECK(holds(text(a, 4), "stor[100 len 4]"));
    CHECK(holds(s, "  stor102 is address at storage 102\n"));
    CHECK(holds(text(a, 5), "stor[110 len "));
    CHECK(holds(s, "  stor110 is uint256 at storage 110\n"));
    CHECK(holds(text(a, 6), "stor[112 len 2] = 0\n"));
    CHECK(!holds(s, "stor112"));
    CHECK(holds(text(a, 7), "uint64[](stor120[0 len 3])"));
    CHECK(holds(s, "  stor120 is uint256[3] at storage 120\n"));
    CHECK(holds(s, "  stor131 is uint256 at storage 131\n"));
    CHECK(!holds(s, "[3] at storage 130"));
    same_runs(a);
}

TEST_CASE("r12 storage ranges: a fixed array is as long as what takes it whole - the slots inside it are its elements") {
    Fixture f;
    auto at = [](const std::string& slot) { return "(return (sized 32 (storage 256 0 " + slot + ")))"; };
    std::vector<FunctionInfo> fns{
        // c00161's `address[9] route, uint256[3][4] params`: each indexed, passed whole to a call
        fn(0x01010101, "{" + at("(add 120 (mask_shl 3 0 0 param0))") + "}"),
        fn(0x02020202, "{" + at("(add 129 (mul 3 param0))") + "}"),
        fn(0x03030303, "{(return (data (words 0 160 (storage_range 120 9)) (storage_range 129 12)))}"),
        // the first read, then the eight others; a row read, one stored; one element alone
        fn(0x04040404, "{(return (data (sized 32 (storage 160 0 120)) (words 0 160 (storage_range 121 8))))}"),
        fn(0x05050505, "{(store_range 129 3 0) (store_range 132 3 (storage_range 121 3)) (store 256 0 123 param0) (stop)}"),
        // the variable after them, its own
        fn(0x06060606, "{(store 256 0 141 param0) (store_range 142 3 0) (stop)}"),
    };
    const Analysed a = analyse(fns);
    const std::string s = storage_text(*a.layout);
    INFO(text(a, 2), text(a, 3), text(a, 4), text(a, 5), s);
    CHECK(holds(s, "  stor120 is uint256[9] at storage 120\n"));
    CHECK(holds(s, "  stor129 is fixed array of 4 struct of 3 slots at storage 129\n"));
    for (const char* inside : {"stor121", "stor123", "stor132"}) CHECK(!holds(s, inside));
    CHECK(holds(text(a, 2), "address[](stor120[0 len 9])"));
    CHECK(holds(text(a, 3), "address[](stor120[1 len 8])"));
    CHECK(holds(text(a, 4), "stor129.words[0 len 3] = 0\n"));
    CHECK(holds(text(a, 4), "stor129.words[3 len 3] = stor120[1 len 3]\n"));
    CHECK(holds(text(a, 4), "stor120[3] = _param1\n"));
    CHECK(holds(text(a, 5), "stor141 = _param1\n"));
    CHECK(holds(text(a, 5), "stor142[0 len 3] = 0\n"));
    same_runs(a);
}

TEST_CASE("r12 storage ranges: name[i len n] in a text - the slots of n elements from the i-th on") {
    using namespace validate;
    using namespace validate::text;
    const std::string head =
        "def storage:\n"
        "  list is array of address at storage 13\n"
        "  packed is array of uint64 at storage 14\n"
        "  stor5 is mapping of struct of 4 slots at storage 5\n"
        "    stor5[key].field_512 is array of uint256\n"
        "    stor5[key].field_768 is bytes\n"
        "  stor6_root is uint256 at storage 0x5161f6cf94df74b42d39d0ff43c42c426cfd5583f693d83fed36178f3de1b028"
        "  # sha3(6, Bytes(4, 0x978aab92))\n"
        "\n";
    Program program = parse(head +
                            "def set(uint256 p, uint256 n): # not payable\n"
                            "  list[1 len n] = call.data[68 len 32 * n]\n"
                            "  stor5[p].field_512[0 len 2] = list[1 len 2]\n"
                            "  stor5[p].field_768[2 len 1] = 0\n"
                            "  return list[0 len 3], stor5[p].field_512[1 len 1]\n");
    for (const auto& e : program.errors) MESSAGE(e);
    CHECK(program.errors.empty());
    Interpreter interp(program);
    SeededWorld world{WorldConfig{.seed = 5, .random = true}};
    const auto self = world.contract_address();
    State state{world, self, Bytes{0x00}};
    CallContext cc;
    cc.caller = world.actors().front();
    cc.origin = cc.caller;
    const auto sel = selector_of("set(uint256,uint256)");
    for (int i = 3; i >= 0; --i) cc.calldata.push_back(static_cast<std::uint8_t>(sel >> (8 * i)));
    for (const Word w : {Word{0x77}, Word{2}, Word{0xaaaa}, Word{0xbbbb}}) append_word(cc.calldata, w);
    const auto r = interp.run(state, cc);
    REQUIRE(r.end.status == Status::return_);
    auto hash = [](std::initializer_list<Word> ws) {
        Bytes out;
        for (const auto& w : ws) append_word(out, w);
        return keccak256(out);
    };
    const Word e = hash({0x77, 5}), l = hash({13});
    CHECK(r.storage_diff.at(l + 1) == 0xaaaa);
    CHECK(r.storage_diff.at(l + 2) == 0xbbbb);
    CHECK(r.storage_diff.at(hash({e + 2})) == 0xaaaa);
    CHECK(r.storage_diff.at(hash({e + 2}) + 1) == 0xbbbb);
    CHECK(r.storage_diff.at(hash({e + 3}) + 2) == 0);
    Bytes want;
    for (const Word w : {world.storage(self, l), Word{0xaaaa}, Word{0xbbbb}, Word{0xbbbb}}) append_word(want, w);
    CHECK(r.end.data == want);
    // name[i ..< j]: from the i-th's slot up to the j-th's, none when it is no further
    const auto run_text = [&](const std::string& body) {
        Program p = parse(head + "def g(): # not payable\n" + body);
        for (const auto& e : p.errors) MESSAGE(e);
        CHECK(p.errors.empty());
        Interpreter in(p);
        State s{world, self, Bytes{0x00}};
        CallContext c = cc;
        c.calldata.clear();
        const auto gs = selector_of("g()");
        for (int i = 3; i >= 0; --i) c.calldata.push_back(static_cast<std::uint8_t>(gs >> (8 * i)));
        return in.run(s, c);
    };
    const auto up = run_text("  list[1 ..< 3] = 0\n  list[5 ..< 2] = 0\n  stor5[7].field_512[4 ..< 4] = 0\n");
    CHECK(up.end.status == Status::stop);
    const auto word = [&](const Word& slot) {
        const auto it = up.storage_diff.find(slot);
        return it == up.storage_diff.end() ? world.storage(self, slot) : it->second;
    };
    CHECK(word(l + 1) == 0);
    CHECK(word(l + 2) == 0);
    // (no other slot: a word that was 0 already is no difference)
    for (const auto& [slot, value] : up.storage_diff) CHECK((slot == l + 1 || slot == l + 2));
    CHECK(run_text("  packed[1 ..< 2] = 0\n").end.status == Status::unsupported);
    // the words of an array's data, whatever its elements: name.words[i], with a range from one on, up to another
    const Word pk = hash({14});
    const auto ws = run_text("  packed.words[0] = 7\n  packed.words[1 len 2] = 0\n  packed.words[3 ..< 4] = 0\n"
                             "  packed[9] = packed.words[0] + packed[4]\n  stor5[7].words[1] = 9\n"
                             "  return packed.words[2], packed.words[2].slot\n");
    REQUIRE(ws.end.status == Status::return_);
    const auto now = [&](const Word& slot) {
        const auto it = ws.storage_diff.find(slot);
        return it == ws.storage_diff.end() ? world.storage(self, slot) : it->second;
    };
    CHECK(now(pk) == 7);
    CHECK(now(pk + 1) == 0);
    CHECK(now(pk + 2) == Word{7} << 64);
    CHECK(now(pk + 3) == 0);
    CHECK(now(hash({7, 5}) + 1) == 9);
    Bytes both;
    for (const Word w : {Word{7} << 64, pk + 2}) append_word(both, w);
    CHECK(ws.end.data == both);
    CHECK(run_text("  stor6_root.words[1] = 0\n").end.status == Status::unsupported);
    CHECK(!parse(head + "def g(): # not payable\n  packed.words = 0\n").errors.empty());
    // (its bracket closed by `]` as any: a statement goes on past the end of a line in it)
    CHECK(parse(head + "def g(): # not payable\n  packed.words[1 +\n         2] = 0\n  log 0x12: packed.words[0],\n         packed.words[1]\n").errors.empty());
    // (no end elsewhere than in an element's brackets)
    CHECK(!parse(head + "def g(): # not payable\n  mem[0 ..< 32] = 0\n").errors.empty());
    CHECK(!parse(head + "def g(): # not payable\n  stor[0 ..< 32] = 0\n").errors.empty());
    // (elements four a slot: no range of slots from one)
    Program none = parse(head + "def f(): # not payable\n  packed[1 len 2] = 0\n");
    CHECK(none.errors.empty());
    Interpreter bad(none);
    State fresh{world, self, Bytes{0x00}};
    cc.calldata.clear();
    const auto fs = selector_of("f()");
    for (int i = 3; i >= 0; --i) cc.calldata.push_back(static_cast<std::uint8_t>(fs >> (8 * i)));
    CHECK(bad.run(fresh, cc).end.status == Status::unsupported);
}

TEST_CASE("r12 storage hashed: a slot hashed of constants alone - its own, not a mapping's element") {
    Fixture f;
    // a set kept at a slot (EnumerableSetLib's root: keccak(slot . seed),
    // slot first, the seed 4 bytes): its elements from the root on, the
    // positions a mapping hashed with the root
    const std::string base = "0xa70a07defbd4aa681e6834c0c45f48279262d903d23e46456d62b7d6ef638000";
    const std::string root = "(sha3 (sized 32 " + base + ") (sized 4 0x978aab92))";
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(if (lt param0 (storage 95 1 " + root + ")) {(return (sized 32 (storage 160 96 (add param0 " + root + "))))}"
                       " {(revert None)})}"),
        fn(0x02020202, "{(if (storage 256 0 (sha3 (sized 32 param0) (sized 32 " + root + "))) {(stop)}"
                       " {(store 256 0 (sha3 (sized 32 param0) (sized 32 " + root + ")) param1) (stop)})}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 " + base.substr(0, base.size() - 1) + "2)))}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), text(a, 1), storage_text(*a.layout));
    CHECK(!holds(text(a, 0) + text(a, 1), "concat("));
    CHECK(!holds(text(a, 0) + text(a, 1), "stor["));
    CHECK(!holds(storage_text(*a.layout), "mapping (slot first)"));
    // (named after the slot in the hash, whose own variable it is not)
    CHECK(holds(text(a, 1), "storA70A_root[_param1] = _param2\n"));
    CHECK(holds(storage_text(*a.layout), "  storA70A_root is "));
    CHECK(holds(text(a, 2), "return storA70A\n"));
    same_runs(a);
    // the same slot hashed with a key the code computes, too: a mapping
    fns.push_back(fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 " + base + ") (sized 4 param0)))))}"));
    const Analysed b = analyse(fns);
    INFO(text(b, 0), storage_text(*b.layout));
    CHECK(holds(storage_text(*b.layout), "is mapping (slot first) of"));
    CHECK(holds(text(b, 0), "[concat(Bytes(4, 0x978aab92))]"));
    same_runs(b);
    // bytes that are text: the key of a mapping of names
    const Analysed c = analyse({fn(0x01010101, "{(return (sized 32 (storage 256 0 (sha3 b\"max\" (sized 32 6)))))}")});
    INFO(text(c, 0), storage_text(*c.layout));
    CHECK(holds(storage_text(*c.layout), "stor6 is mapping of uint256 at storage 6"));
    same_runs(c);
}

TEST_CASE("r12 storage forms: a length shifted is arithmetic on the length (c00138)") {
    Fixture f;
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(if (gt param0 (storage 255 1 109)) {(stop)} {(revert None)})}"),
        fn(0x02020202, "{(if (lt param0 (storage 256 0 109)) {(return (sized 32 (storage 160 0 (add param0 (sha3 (sized 32 109))))))}"
                       " {(revert None)})}"),
        fn(0x03030303, "{(store 256 0 109 0) (stop)}"),
    };
    const Analysed a = analyse(fns);
    INFO(text(a, 0), storage_text(*a.layout));
    CHECK(holds(text(a, 0), "_param1 > stor109.length / 2"));
    CHECK(!holds(text(a, 0), "field_1"));
    same_runs(a);
}
