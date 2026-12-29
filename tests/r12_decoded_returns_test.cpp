// Round 12: what a call returned, read where its own words say - a decoder's
// reads of the bytes it copied to memory (simplify/mems.cpp in_copy) -,
// placed by the decoder's tests as inequalities of integers
// (algebra/entail.hpp follows_le).
#include "r8_support.hpp"

#include "algebra/entail.hpp"
#include "algebra/facts.hpp"
#include "loops/loops.hpp"

using namespace pan;
using namespace r8;

namespace {

// a world whose call answers words: the first an offset (small, or none a
// decoder takes), the others numbers of all sizes; 0 to 11 words, or a few
// bytes more
struct Decoded final : exec::SimpleHost {
    explicit Decoded(u64 seed) : seed_(seed) {
        // (an index, a length, then words: addresses mostly)
        calldata.resize(4 + 32 * 8);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        for (usize w = 0; w < 8; ++w)
            for (usize i = 0; i < (w < 2 ? 31u : 12u); ++i)
                if (w < 2 || mix(seed + w) % 8) calldata[4 + 32 * w + i] = 0;
        calldata[35] = u8(mix(seed ^ 5) % 6);
        calldata[67] = u8(mix(seed ^ 9) % 6);
    }
    exec::CallResult call(exec::CallKind kind, const Word256& target, const Word256& value,
                          std::span<const u8> input) override {
        (void)exec::SimpleHost::call(kind, target, value, input);  // (noted)
        const u64 h = mix(seed_ + 77 * u64(++calls_));
        std::vector<u8> out((h % 12) * 32 + ((h >> 8) % 4 == 0 ? (h >> 16) % 32 : 0));
        for (usize w = 0; w * 32 < out.size(); ++w) {
            const u64 k = mix(h ^ (w * 1099511628211u));
            u8 b[32] = {};
            if (w == 0 || k % 3 == 0) {
                // an offset, a length: small, or as far as a word goes
                const u64 small[] = {0, 32, 64, 96, 160, 5, 1, 33};
                const u64 v = small[(k >> 8) % 8];
                for (int i = 0; i < 8; ++i) b[31 - i] = u8(v >> (8 * i));
                if ((k >> 16) % 6 == 0)
                    for (int i = 0; i < 24; ++i) b[i] = 0xff;
                if ((k >> 16) % 6 == 1) b[22] = 1;
            } else {
                for (int i = 0; i < 32; ++i) b[i] = u8(mix(k + u64(i)));
            }
            for (usize i = 0; i < 32 && w * 32 + i < out.size(); ++i) out[w * 32 + i] = b[i];
        }
        return exec::CallResult{true, out};
    }

private:
    u64 seed_;
    u32 calls_ = 0;
};

bool same_decoded(Value t, Value u, int n = 400) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    int returned = 0;
    for (int s = 0; s < n; ++s) {
        Decoded w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        // (a loop of more trips than a run is given)
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        returned += a.status == exec::Status::Return;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    // (the tests of the text let some answers through)
    CHECK(returned > n / 40);
    return true;
}

// (small: a word of the calldata the trace checks before all else)
Value decoded(const std::string& text, Op line = Op::RETURN, const char* small = "(calldataload 36)") {
    const Value t = V(text);
    Vars vars(t);
    if (const Value w[] = {V(small)}; text.find(std::string("(if (gt ") + small) != std::string::npos) (void)alg::add_small_words(w);
    const Value u = simplify::cleanup_mems(t);
    CHECK_MESSAGE(same_decoded(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value r = find_line(u, line);
    REQUIRE(!r.nil());
    return r[0];
}

// a call, all it returned copied to tmp7 (the free pointer), the first word an
// offset below 2^64
const std::string kCopied =
    "{(setmem (range 64 32) (sized 32 (add 128 (mask_shl 8 0 5 (calldataload 4))))) (setvar tmp7 (mem (range 64 32)))"
    " (call 1 gas 0xdead 0 None None)"
    " (setmem (range tmp7 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
    " (setmem (range 64 32) (sized 32 (add tmp7 (mask_shl 251 5 0 (add 31 (returndatasize 1))))))"
    " (if (slt (returndatasize 1) 32) {(revert None)} {}) (setvar tmp1 (mem (range tmp7 32)))";
const std::string kOffset = " (if (gt tmp1 0xffffffffffffffff) {(revert None)} {})";

EvmInt word_of_sum(const std::vector<std::pair<int, i64>>& s, i64 c, const std::vector<EvmInt>& w, bool integer) {
    EvmInt r(c);
    for (const auto& [i, k] : s) r += EvmInt(k) * w[usize(i)];
    return integer ? r : r.word();
}

}  // namespace

TEST_CASE("r12 entail: positions compared by the tests of the path") {
    Fixture fx;
    const auto le = [](const char* a, const char* b, std::initializer_list<const char*> tests, const char* base = "tmp1") {
        alg::Facts f;
        for (const char* t : tests) f = f.with_cond(V(t));
        return alg::follows_le(V(a), V(b), V(base), f);
    };
    const char *end = "(add tmp1 (returndatasize 1))", *small = "(le tmp2 0xffffffffffffffff)";
    // a struct of 352 bytes at the offset tmp2: its first 11 words
    const char* room = "(iszero (slt (add (returndatasize 1) (mul -1 tmp2)) 352))";
    CHECK(le("(add 32 tmp1 tmp2)", end, {small, room}));
    CHECK(le("(add 352 tmp1 tmp2)", end, {small, room}));
    CHECK(!le("(add 353 tmp1 tmp2)", end, {small, room}));
    // the length's word of a string: both sides sums, signed and strict
    const char* first = "(slt (add 31 tmp1 tmp2) (add tmp1 (returndatasize 1)))";
    CHECK(le("(add 32 tmp1 tmp2)", end, {small, first}));
    CHECK(!le("(add 33 tmp1 tmp2)", end, {small, first}));
    // an element, its index below a length tested by where the array ends
    const char* array = "(iszero (gt (add 32 tmp1 tmp2 (mul 32 tmp3)) (add tmp1 (returndatasize 1))))";
    CHECK(le("(add 64 tmp1 tmp2 (mul 32 tmp4))", end, {small, "(le tmp3 0xffffffffffffffff)", array, "(lt tmp4 tmp3)"}));
    CHECK(!le("(add 64 tmp1 tmp2 (mul 32 tmp4))", end, {small, "(le tmp3 0xffffffffffffffff)", array, "(le tmp4 tmp3)"}));
    // the index a word of the calldata: below 2^64 by the test itself
    CHECK(le("(add 32 tmp1 (mul 32 (calldataload 4)))", "(add tmp1 (mul 32 tmp3))", {"(le tmp3 0xffffffffffffffff)", "(lt (calldataload 4) tmp3)"}));
    CHECK(!le("(add 32 tmp1 (mul 32 (calldataload 4)))", "(add tmp1 (mul 32 (calldataload 36)))", {"(lt (calldataload 4) (calldataload 36))"}));
    // one of the operands of a test that holds, or of one that doesn't
    CHECK(le("(add 32 tmp1 tmp2)", end, {small, "(and (lt tmp3 9) (slt (add 31 tmp1 tmp2) (add tmp1 (returndatasize 1))))"}));
    CHECK(le("(add 32 tmp1 tmp2)", end, {small, "(iszero (or (lt tmp3 9) (sge (add 31 tmp1 tmp2) (add tmp1 (returndatasize 1)))))"}));
    CHECK(!le("(add 32 tmp1 tmp2)", end, {small, "(or (lt tmp3 9) (slt (add 31 tmp1 tmp2) (add tmp1 (returndatasize 1))))"}));
    // a length rounded up to words: no less than it is, no more than 31 past it
    const char *up = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))", *past = "(add tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1))))";
    CHECK(le("(returndatasize 1)", up, {}, "0"));
    CHECK(le(up, "(add 31 (returndatasize 1))", {}, "0"));
    CHECK(!le(up, "(add 30 (returndatasize 1))", {}, "0"));
    CHECK(le("(add 32 tmp1 tmp2 (mul 32 tmp3))", past, {small, "(le tmp3 0xffffffffffffffff)", array}));
    CHECK(!le("(add 33 tmp1 tmp2 (mul 32 tmp3))", past, {small, "(le tmp3 0xffffffffffffffff)", array}));
    // (of a word that may be 2^64 or more: 31 more may wrap)
    CHECK(!le("(calldataload 4)", "(mask_shl 251 5 0 (add 31 (calldataload 4)))", {}, "0"));
    // a word on both sides that nothing bounds: x + 32 may be past x + 64
    CHECK(le("(add 32 tmp2)", "(add 64 tmp2)", {small}));
    CHECK(!le("(add 32 (calldataload 4))", "(add 64 (calldataload 4))", {}));
    // an offset nothing bounds, of the calldata or read from memory: the
    // test's sum may wrap; the place itself where it is no position
    CHECK(!le("(add 32 tmp1 (calldataload 4))", end, {"(slt (add 31 tmp1 (calldataload 4)) (add tmp1 (returndatasize 1)))"}));
    CHECK(!le("(add 32 tmp1 tmp2)", end, {first}));
    CHECK(!le("(add 32 tmp1 (mem (range 128 32)))", end, {"(slt (add 31 tmp1 (mem (range 128 32))) (add tmp1 (returndatasize 1)))"}));
    CHECK(!le("(add 32 tmp1 tmp2)", end, {small, first}, "0"));
    // one of the calldata checked before every position made of it (small)
    const Value w[] = {V("(calldataload 4)")};
    CHECK(alg::add_small_words(w));
    CHECK(!alg::add_small_words(w));
    CHECK(le("(add 32 tmp1 (calldataload 4))", end, {"(slt (add 31 tmp1 (calldataload 4)) (add tmp1 (returndatasize 1)))"}));
    alg::clear_variables();
}

// A word that is at most a sum the path knows is below 2^64, though the sum may
// wrap: an allocation's two tests.
TEST_CASE("r12 entail: a word below 2^64 by two tests") {
    Fixture fx;
    const auto small = [](std::initializer_list<const char*> tests) {
        alg::Facts f;
        for (const char* t : tests) f = f.with_cond(V(t));
        return alg::small_by_tests(V("tmp1"), f);
    };
    const char *top = "(le (add tmp1 tmp2) 0xffffffffffffffff)", *no_wrap = "(iszero (lt (add tmp1 tmp2) tmp1))";
    CHECK(small({top, no_wrap}));
    CHECK(small({"(iszero (or (gt (add tmp1 tmp2) 0xffffffffffffffff) (lt (add tmp1 tmp2) tmp1)))"}));
    CHECK(!small({top}));
    CHECK(!small({no_wrap}));
    CHECK(!small({top, "(lt (add tmp1 tmp2) tmp1)"}));
    CHECK(!small({top, "(iszero (slt (add tmp1 tmp2) tmp1))"}));
    CHECK(!small({"(le (add tmp1 tmp2) 0x10000000000000000)", no_wrap}));
}

// Where follows_le says yes, it is so for every value of the words the tests let
// through - words of all sizes, the sums of the tests as the EVM computes them.
TEST_CASE("r12 entail: what follows holds for every word the tests let through") {
    Fixture fx;
    // (the last: the one before it, rounded up to words)
    const char* const names[] = {"tmp1", "tmp2", "tmp3", "(returndatasize 1)", "(mask_shl 251 5 0 (add 31 (returndatasize 1)))"};
    const std::vector<EvmInt> pool = {EvmInt(0), EvmInt(1), EvmInt(2), EvmInt(31), EvmInt(32), EvmInt(33), EvmInt(64), EvmInt(352), EvmInt(1 << 20),
                                      EvmInt::pow2(64) - EvmInt(1), EvmInt::pow2(64) - EvmInt(64), EvmInt::pow2(64), EvmInt::pow2(255),
                                      EvmInt::pow2(256) - EvmInt(32), EvmInt::pow2(256) - EvmInt(1)};
    u64 h = 12345;
    auto next = [&](u64 n) { return (h = mix(h + 0x9e3779b97f4a7c15ull)) % n; };
    using Terms = std::vector<std::pair<int, i64>>;
    struct Side {
        Terms t;
        i64 c;
    };
    auto text = [&](const Side& s) {
        if (s.t.empty()) return std::to_string(s.c);
        std::string r = "(add " + std::to_string(s.c);
        for (const auto& [i, k] : s.t) r += " (mul " + std::to_string(k) + " " + names[i] + ")";
        return r + ")";
    };
    auto side = [&] {
        Side s;
        const i64 consts[] = {0, 0, 31, 32, 64, 352};
        const i64 coeffs[] = {1, 1, 1, 32, -1};
        s.c = consts[next(6)];
        for (int i = 0; i < 5; ++i)
            if (next(2)) s.t.emplace_back(i, coeffs[next(5)]);
        return s;
    };
    const char* const ops[] = {"lt", "le", "slt", "sle"};
    int yes = 0;
    for (int round = 0; round < 6000; ++round) {
        Side a = side(), b = side();
        struct Test {
            Side x, y;
            u64 op;
            bool holds;
        };
        std::vector<Test> tests;
        const u64 n = 1 + next(3);
        for (u64 k = 0; k < n; ++k) {
            Test t{side(), side(), next(4), next(2) == 0};
            if (next(2)) {
                // (one that says something of the question)
                t.x = a;
                t.y = b;
                t.x.c += i64(next(3)) * 32 - 32;
                if (!t.holds) std::swap(t.x, t.y);
            }
            tests.push_back(t);
        }
        std::vector<bool> below;
        alg::Facts f;
        for (int i = 0; i < 3; ++i) {
            below.push_back(next(4) != 0);
            if (below.back()) f = f.with_cond(V(std::string("(le ") + names[i] + " 0xffffffffffffffff)"));
        }
        for (const Test& t : tests) {
            const std::string c = std::string("(") + ops[t.op] + " " + text(t.x) + " " + text(t.y) + ")";
            f = f.with_cond(V(t.holds ? c : "(iszero " + c + ")"));
        }
        if (!alg::follows_le(V(text(a)), V(text(b)), Value::small(0), f)) continue;
        ++yes;
        for (int s = 0; s < 300; ++s) {
            std::vector<EvmInt> w;
            for (int i = 0; i < 4; ++i) w.push_back(pool[next(i == 3 ? 11 : pool.size())]);
            w.push_back(floordiv(w[3] + EvmInt(31), EvmInt(32)) * EvmInt(32));
            bool through = true;
            for (int i = 0; i < 3; ++i) through = through && (!below[usize(i)] || w[usize(i)] < EvmInt::pow2(64));
            for (const Test& t : tests) {
                EvmInt x = word_of_sum(t.x.t, t.x.c, w, false), y = word_of_sum(t.y.t, t.y.c, w, false);
                if (t.op >= 2) {
                    x = x.to_signed();
                    y = y.to_signed();
                }
                through = through && ((t.op % 2 ? x <= y : x < y) == t.holds);
            }
            if (!through) continue;
            const EvmInt ia = word_of_sum(a.t, a.c, w, true), ib = word_of_sum(b.t, b.c, w, true);
            CHECK_MESSAGE((ia <= ib && ia == ia.word() && ib == ib.word()), text(a) << " <= " << text(b));
        }
    }
    CHECK(yes > 300);
}

TEST_CASE("r12 decoded returns: a field of the struct an offset of the data points to") {
    Fixture fx;
    const std::string room = " (if (slt (add (returndatasize 1) (mul -1 tmp1)) 96) {(revert None)} {})";
    // the first word is the data's; each field its word
    CHECK(decoded(kCopied + " (return (mem (range tmp7 32)))}") == V("(returndata_bytes 1 0 32)"));
    CHECK(decoded(kCopied + kOffset + room + " (return (mem (range (add tmp1 tmp7) 32)))}") == V("(returndata_bytes 1 tmp1 32)"));
    CHECK(decoded(kCopied + kOffset + room + " (return (mem (range (add 64 tmp1 tmp7) 32)))}") == V("(returndata_bytes 1 (add 64 tmp1) 32)"));
    // the low bytes of a field; past what the test says; no test of the offset
    CHECK(decoded(kCopied + kOffset + room + " (return (mem (range (add 76 tmp1 tmp7) 20)))}") == V("(returndata_bytes 1 (add 76 tmp1) 20)"));
    CHECK(has_op(decoded(kCopied + kOffset + room + " (return (mem (range (add 72 tmp1 tmp7) 32)))}"), Op::MEM));
    CHECK(has_op(decoded(kCopied + room + " (return (mem (range (add 64 tmp1 tmp7) 32)))}"), Op::MEM));
    // a write over the data, and one past it (the free pointer)
    CHECK(has_op(decoded(kCopied + kOffset + room + " (setmem (range (add 32 tmp7) 32) (sized 32 7)) (return (mem (range (add 32 tmp1 tmp7) 32)))}"),
                 Op::MEM));
    CHECK(decoded(kCopied + kOffset + room +
                  " (setmem (range (add 32 (mem (range 64 32))) 32) (sized 32 7)) (return (mem (range (add 32 tmp1 tmp7) 32)))}") ==
          V("(returndata_bytes 1 (add 32 tmp1) 32)"));
    // another call since: the first one's bytes still
    CHECK(decoded(kCopied + kOffset + room + " (call 2 gas 0xbeef 0 None None) (return (mem (range (add 32 tmp1 tmp7) 32)))}") ==
          V("(returndata_bytes 1 (add 32 tmp1) 32)"));
}

// An offset that positions are made of is the call's word in its test first -
// unchecked, it may be anything -, then, a word the test bounds before any
// position reads it, everywhere.
TEST_CASE("r12 decoded returns: an offset read from memory, its test first") {
    Fixture fx;
    const std::string o = "(mem (range tmp7 32))", check = " (if (gt " + o + " 0xffffffffffffffff) {(revert None)} {})",
                      room = " (if (slt (add (returndatasize 1) (mul -1 " + o + ")) 96) {(revert None)} {})",
                      field = " (return (mem (range (add 64 tmp7 " + o + ") 32)))}";
    const std::string text = kCopied + check + room + field;
    const Value t = V(text);
    {
        Vars vars(t);
        const Value u = simplify::cleanup_mems(t);
        CHECK_MESSAGE(same_decoded(t, u), dump_trace(u));
        const Value w = V("(returndata_bytes 1 0 32)");
        bool tested = false;
        for (Value l : u.args())
            if (l.is(Op::IF, 3) && l[0].is(Op::GT, 2) && l[0][0] == w) tested = true;
        CHECK_MESSAGE(tested, dump_trace(u));
        CHECK_MESSAGE(has_op(find_line(u, Op::RETURN), Op::MEM), dump_trace(u));
    }
    const Value u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_decoded(t, u), dump_trace(u));
    const Value r = find_line(u, Op::RETURN);
    REQUIRE(!r.nil());
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(find_line(u, Op::IF), Op::MEM), dump_trace(u));
    // no test: memory's word, and what is read there
    const Value s = V(kCopied + room + field), v = simplify::simplify_trace(s);
    CHECK_MESSAGE(same_decoded(s, v), dump_trace(v));
    CHECK_MESSAGE(has_op(find_line(v, Op::RETURN), Op::MEM), dump_trace(v));
}

TEST_CASE("r12 decoded returns: a string in the data, its length and its bytes") {
    Fixture fx;
    // (offset, then the length's word and that many bytes after it)
    const std::string head = " (if (slt (add 31 tmp1 tmp7) (add tmp7 (returndatasize 1))) {} {(revert None)}) (setvar tmp2 (mem (range (add tmp1 tmp7) 32)))",
                      small = " (if (gt tmp2 0xffffffffffffffff) {(revert None)} {})",
                      fits = " (if (gt (add 32 tmp1 tmp2 tmp7) (add tmp7 (returndatasize 1))) {(revert None)} {})";
    CHECK(decoded(kCopied + kOffset + head + " (return (sized 32 tmp2))}") == V("(sized 32 tmp2)"));
    CHECK(decoded(kCopied + kOffset + head + " (return (mem (range (add tmp1 tmp7) 32)))}") == V("(returndata_bytes 1 tmp1 32)"));
    CHECK(decoded(kCopied + kOffset + head + small + fits + " (return (mem (range (add 32 tmp1 tmp7) tmp2)))}") ==
          V("(returndata_bytes 1 (add 32 tmp1) tmp2)"));
    // no test of where it ends; a length that may be anything
    CHECK(has_op(decoded(kCopied + kOffset + head + small + " (return (mem (range (add 32 tmp1 tmp7) (and 63 tmp2))))}"), Op::MEM));
    // from an offset to the end: the two ends are the same sum whatever the
    // offset is - below the place too, where nothing bounds it
    const std::string rest = " (return (mem (range (add tmp7 (calldataload 36)) (add (returndatasize 1) (mul -1 (calldataload 36))))))}";
    CHECK(has_op(decoded(kCopied + rest), Op::MEM));
    CHECK(decoded(kCopied + " (if (gt (calldataload 36) (returndatasize 1)) {(revert None)} {})" + rest) ==
          V("(returndata_bytes 1 (calldataload 36) (add (returndatasize 1) (mul -1 (calldataload 36))))"));
}

// An array taken out of the calldata word by word, each tested: past the loop
// memory holds the words, and an element read is the calldata's.
TEST_CASE("r12 filled arrays: what a loop that copies checked words leaves") {
    Fixture fx;
    const auto text = [](const std::string& test, const std::string& word, const std::string& more, const std::string& rest,
                         const std::string& start = "160") {
        return "{(setvar tmp6 0) (setmem (range 128 32) (sized 32 (calldataload 36))) (if (gt (calldataload 36) 0xffff) {(revert None)} {})"
               " (while (lt loop1 (add 68 (mul 32 (calldataload 36)))) {(if " +
               test + " {" + more + " (setmem (range loop0 32) (sized 32 " + word +
               ")) (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 32 loop1))})} {(revert None)})} loopid1 {(setvar loop0 " +
               start + ") (setvar loop1 68)})" + rest + "}";
    };
    const std::string cd = "(calldataload loop1)", address = "(mask_shl 160 0 0 (calldataload loop1))",
                      checked = "(eq " + cd + " " + address + ")",
                      element = " (if (lt (calldataload 4) (calldataload 36)) {(return (mem (range (add 160 (mul 32 (calldataload 4))) 32)))} {(revert None)})";
    const Value want = V("(calldata_bytes (add 68 (mul 32 (calldataload 4))) 32)");
    CHECK(decoded(text(checked, cd, "", element)) == want);
    // the word written cleaned: the test says it is the word
    CHECK(decoded(text(checked, address, "", element)) == want);
    // set to a name first
    CHECK(decoded(text(checked, "tmp5", " (setvar tmp5 " + cd + ")", element)) == want);
    // the length before it, the array whole
    CHECK(decoded(text(checked, cd, "", " (return (mem (range 128 32)))")) == V("(sized 32 (calldataload 36))"));
    CHECK(decoded(text(checked, cd, "", " (return (mem (range 160 (mul 32 (calldataload 36)))))")) ==
          V("(calldata_bytes 68 (mul 32 (calldataload 36)))"));
    // read by a pointer another loop moves, with its index: tested by the
    // one, by the other
    const auto walked = [](const std::string& test, const std::string& step = "32", const std::string& in_body = "") {
        return " (while " + test + " {(log1 (mem (range loop3 32)) loop2)" + in_body +
               " (continue loopid2 {(setvar loop2 (add 1 loop2))" + (step.empty() ? "" : " (setvar loop3 (add " + step + " loop3))") +
               "})} loopid2 {(setvar loop2 0) (setvar loop3 160)}) (return (sized 32 1))";
    };
    const Value at_index = V("(calldata_bytes (add 68 (mul 32 loop2)) 32)");
    CHECK(decoded(text(checked, cd, "", walked("(lt loop2 (calldataload 36))")), Op::LOG1) == at_index);
    CHECK(decoded(text(checked, cd, "", walked("(lt loop3 (add 160 (mul 32 (calldataload 36))))")), Op::LOG1) == at_index);
    // (every other element: past the end; the pointer moved by a line)
    CHECK(has_op(decoded(text(checked, cd, "", walked("(lt loop2 (calldataload 36))", "64")), Op::LOG1), Op::MEM));
    CHECK(has_op(decoded(text(checked, cd, "", walked("(lt loop2 (calldataload 36))", "", " (setvar loop3 (add 32 loop3))")), Op::LOG1), Op::MEM));
    // cleaned with no test that says so: the word cleaned (a copy of words each
    // read the same: loops_to_setmems)
    CHECK(decoded(text("(lt " + cd + " 0xffffffffffffffffffffffffffffffffffffffffffffffff)", address, "", element)) ==
          V("(sized 32 (mask_shl 160 0 0 (calldataload (add 68 (mul 32 (calldataload 4))))))"));
    // another effect on the way; an index that isn't below the length
    CHECK(has_op(decoded(text(checked, cd, " (setmem (range 160 32) (sized 32 7))", element)), Op::MEM));
    CHECK(has_op(decoded(text(checked, cd, "", " (return (mem (range (add 160 (mul 32 (and 7 (calldataload 4)))) 32)))")), Op::MEM));
    // a place made of what the iteration before left in a name: `mem[s] =
    // cd[tmp6 + idx]; tmp6 = idx & 32`
    CHECK(has_op(decoded(text(checked, "(calldataload (add tmp6 loop1)))) (setvar tmp6 (and 32 loop1", "", element)), Op::MEM));
}

// An array copied from its slots, read by an index: the slot's word.
TEST_CASE("r12 filled arrays: an element of a copy of an array's slots") {
    Fixture fx;
    const auto text = [](const std::string& rest) {
        return "{(if (gt (calldataload 36) 0xffff) {(revert None)} {})"
               " (setmem (range 160 (mul 32 (calldataload 36))) (storage_range (sha3 (sized 32 7)) (calldataload 36)))" +
               rest + "}";
    };
    const std::string below = " (if (lt (calldataload 4) (calldataload 36)) {} {(revert None)})";
    const Value slot = alg::add(V("(calldataload 4)"), V("(sha3 (sized 32 7))"));
    const auto is_slot = [&](Value v, i64 bytes, i64 bits) {
        return v.is(Op::SIZED, 2) && v[0] == Value::small(bytes) && v[1].is(Op::STORAGE, 3) && v[1][0] == Value::small(bits) &&
               v[1][1] == Value::small(0) && v[1][2] == slot;
    };
    Value r = decoded(text(below + " (return (mem (range (add 160 (mul 32 (calldataload 4))) 32)))"));
    CHECK_MESSAGE(is_slot(r, 32, 256), dump(r));
    r = decoded(text(below + " (return (mem (range (add 172 (mul 32 (calldataload 4))) 20)))"));
    CHECK_MESSAGE(is_slot(r, 20, 160), dump(r));
    // past the length for all the tests say; a slot of them stored since
    CHECK(has_op(decoded(text(" (return (mem (range (add 160 (mul 32 (and 7 (calldataload 4)))) 32)))")), Op::MEM));
    CHECK(has_op(decoded(text(below + " (store 256 0 (sha3 (sized 32 7)) 5) (return (mem (range (add 160 (mul 32 (calldataload 4))) 32)))")), Op::MEM));
}

// Arrays a loop fills with a function of its index (simplify/rows.hpp): the
// word at the place of an index is that function of it.
TEST_CASE("r12 rows: an array a loop fills with a function of its index") {
    Fixture fx;
    const std::string n = "(calldataload 36)", j = "(calldataload 4)";
    const auto text = [&](const std::string& body, const std::string& rest, const std::string& more = "", const std::string& start = "") {
        return "{(if (gt " + n + " 0xffff) {(revert None)} {}) (while (lt loop1 " + n + ") {" + body +
               " (continue loopid1 {(setvar loop1 (add 1 loop1))" + more + "})} loopid1 {(setvar loop1 0)" + start + "})" + rest + "}";
    };
    const std::string below = " (if (lt " + j + " " + n + ") {} {(revert None)})", at_j = "(range (add 160 (mul 32 " + j + ")) 32)",
                      f = " (setmem (range (add 160 (mul 32 loop1)) 32) (sized 32 (add 7 (mul 3 loop1))))";
    CHECK(decoded(text(f, below + " (return (mem " + at_j + "))")) == V("(sized 32 (add 7 (mul 3 (calldataload 4))))"));
    // a few bytes of the word
    CHECK(!has_op(decoded(text(f, below + " (return (mem (range (add 188 (mul 32 " + j + ")) 4)))")), Op::MEM));
    // not for an index that may be past the length, nor two words of it
    CHECK(has_op(decoded(text(f, " (return (mem (range (add 160 (mul 32 (and 7 " + j + "))) 32)))")), Op::MEM));
    CHECK(has_op(decoded(text(f, below + " (return (mem (range (add 144 (mul 32 " + j + ")) 32)))")), Op::MEM));
    // each word written again by the next iteration; one of them written since
    CHECK(has_op(decoded(text(f + " (setmem (range (add 192 (mul 32 loop1)) 32) (sized 32 1))", below + " (return (mem " + at_j + "))")), Op::MEM));
    CHECK(has_op(decoded(text(f, below + " (setmem (range (add 160 (mul 32 (and 3 (calldataload 68)))) 32) (sized 32 1)) (return (mem " + at_j + "))")),
                 Op::MEM));
    // what the loop leaves early, what it changes
    CHECK(has_op(decoded(text(" (if (eq loop1 3) {(break loopid1)} {})" + f, below + " (return (mem " + at_j + "))")), Op::MEM));
    CHECK(has_op(decoded(text(" (setmem (range (add 160 (mul 32 loop1)) 32) (sized 32 (storage 256 0 5))) (store 256 0 5 loop1)",
                              below + " (return (mem " + at_j + "))")),
                 Op::MEM));
}

// Structs a loop allocates one after the other, their places in an array:
// through the array to a field of one of them.
TEST_CASE("r12 rows: an array of structs of one size") {
    Fixture fx;
    const std::string n = "(calldataload 36)", j = "(calldataload 4)", first = "(add 160 (mul 32 " + n + "))";
    const std::string fill =
        "{(if (gt " + n + " 0xffff) {(revert None)} {}) (while (lt loop1 " + n + ") {(setmem (range 64 32) (sized 32 (add 64 loop2)))"
        " (setmem (range loop2 32) (sized 32 0)) (setmem (range loop2 32) (sized 32 (calldataload (add 68 (mul 32 loop1)))))"
        " (setmem (range (add 32 loop2) 32) (sized 32 loop1)) (setmem (range (add 160 (mul 32 loop1)) 32) (sized 32 loop2))"
        " (continue loopid1 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add 64 loop2))})} loopid1 {(setvar loop1 0) (setvar loop2 " + first + ")})"
        " (if (lt " + j + " " + n + ") {} {(revert None)})";
    const auto field = [&](const std::string& k) {
        return " (return (mem (range (add " + k + " (mem (range (add 160 (mul 32 " + j + ")) 32))) 32)))}";
    };
    CHECK(decoded(fill + field("0")) == V("(sized 32 (calldataload (add 68 (mul 32 (calldataload 4)))))"));
    CHECK(decoded(fill + field("32")) == V("(sized 32 (calldataload 4))"));
    // the other field of one of them written
    const std::string one = " (setmem (range (add 32 " + first + " (mul 64 (and 3 (calldataload 68)))) 32) (sized 32 9))";
    CHECK(decoded(fill + one + field("0")) == V("(sized 32 (calldataload (add 68 (mul 32 (calldataload 4)))))"));
    CHECK(has_op(decoded(fill + one + field("32")), Op::MEM));
    // one field of each written by a loop, through the array: the other stays
    const std::string all = " (while (lt loop3 " + n + ") {(setmem (range (add 32 (mem (range (add 160 (mul 32 loop3)) 32))) 32) (sized 32 (add 5 loop3)))"
                            " (continue loopid2 {(setvar loop3 (add 1 loop3))})} loopid2 {(setvar loop3 0)})";
    CHECK(decoded(fill + all + field("0")) == V("(sized 32 (calldataload (add 68 (mul 32 (calldataload 4)))))"));
}

// The array a decoder copies out of the bytes returned, word by word, to memory
// past them: a line - its end is past its start and before the buffer's, by the
// decoder's own tests (c00439's, c00445's, c00481's loops). Not without the test
// that it ends within them, nor to a place that may be among them.
TEST_CASE("r12 decoded returns: the loop that copies an array out of the answer") {
    Fixture fx;
    const std::string p = "tmp7", size = "(returndatasize 1)", up = "(mask_shl 251 5 0 (add 31 " + size + "))", o = "(returndata_bytes 1 0 32)",
                      n = "(returndata_bytes 1 " + o + " 32)", top = "0xffffffffffffffff", end = "(add 32 " + p + " " + o + " (mul 32 " + n + "))";
    const auto check = [](const std::string& c) { return " (if " + c + " {(revert None)} {})"; };
    const std::string within = check("(gt " + end + " (add " + p + " " + size + "))"),
                      alloc = check("(or (gt (add " + p + " " + up + ") " + top + ") (lt (add " + p + " " + up + ") " + p + "))");
    const auto lines = [&](const std::string& tests, const std::string& to) {
        const Value t = V("{(setmem (range 64 32) (sized 32 (add 128 (mask_shl 8 0 5 (calldataload 4))))) (setvar tmp7 (mem (range 64 32))) (call 1 gas 0xdead 0 None None)"
                          " (setmem (range " + p + " " + size + ") (returndata_bytes 1 0 " + size + "))" + check("(slt " + size + " 32)") +
                          check("(gt " + o + " " + top + ")") + check("(gt " + n + " " + top + ")") + tests +
                          " (while (lt loop2 " + end + ") {(setmem (range loop1 32) (mem (range loop2 32))) (continue loopid1 {(setvar loop1 (add 32 loop1))"
                          " (setvar loop2 (add 32 loop2))})} loopid1 {(setvar loop1 " + to + ") (setvar loop2 (add 32 " + p + " " + o + "))})"
                          " (return (data (mem (range " + to + " 96)) (sized 32 loop1) (sized 32 loop2)))}");
        const Value u = loops::loops_to_setmems(t);
        CHECK_MESSAGE(same_decoded(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return !has_op(u, Op::WHILE);
    };
    const std::string to = "(add 32 " + p + " " + up + ")";
    CHECK(lines(alloc + within, to));
    CHECK(!lines(alloc, to));
    CHECK(!lines(alloc + within, "(add 64 " + p + ")"));
}
