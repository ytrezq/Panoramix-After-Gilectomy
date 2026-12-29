// The memory model (lot 4, src/mem/memory.hpp): widths, ranges, slices,
// reads assembled from writes, splits - on hand-made values, and checked by
// execution: the trace machine (lot 11) runs the writes then the read as it
// is and as assembled, on random calldata, and the bytes must agree.
#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "mem/memory.hpp"

using namespace pan;
using namespace pan::mem;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture() {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

Value S(i64 x) { return Value::small(x); }
Value R(i64 start, i64 len) { return make_range(S(start), S(len)); }
std::string D(Value v) { return v.nil() ? std::string("NIL") : dump(v); }
std::string D(std::optional<Value> v) { return v ? dump(*v) : std::string("nullopt"); }
std::string DV(std::span<const Value> vs) {
    std::string s = "[";
    for (Value v : vs) s += (s.size() > 1 ? " " : "") + dump(v);
    return s + "]";
}

// random values for what expressions read, a storage field read as the
// bits of its slot's word
struct StorageEnv final : alg::Env {
    alg::RandomEnv base;
    explicit StorageEnv(u64 seed) : base(seed) {}
    std::optional<Word256> value(Value v, alg::Evaluator& ev) override {
        if (v.is(Op::STORAGE, 3) && v[0].is_small() && v[1].is_small() && !(v[0] == Value::small(256) && v[1] == Value::small(0))) {
            auto slot = base.value(mk(Op::STORAGE, Value::small(256), Value::small(0), v[2]), ev);
            if (!slot) return std::nullopt;
            const i64 off = v[1].small_val();
            return alg::mask_shl_word(v[0].small_val(), off, -off, *slot);
        }
        return base.value(v, ev);
    }
};

// a deterministic generator (splitmix64)
struct Rng {
    u64 s;
    u64 next() {
        u64 z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    u64 below(u64 n) { return next() % n; }
    bool coin(u64 one_in) { return below(one_in) == 0; }
};

// one trace run as a selector function's body
exec::Outcome run(Value trace, exec::SimpleHost& host) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    fn.selector = 1;
    fn.entry.selector = 1;
    fn.trace = trace;
    std::vector<FunctionInfo> fns{fn};
    exec::Program p;
    p.functions = fns;
    exec::Machine m(p);
    return m.run(host, fns[0]);
}

exec::SimpleHost random_host(Rng& rng) {
    exec::SimpleHost h;
    h.calldata.resize(4 + 32 * 12);
    for (u8& b : h.calldata) b = u8(rng.next());
    // a few edge words
    for (int k = 0; k < 3; ++k) {
        u64 at = 4 + 32 * rng.below(12);
        u8 fill = rng.coin(2) ? 0xff : 0x00;
        for (u64 i = 0; i < 32; ++i) h.calldata[at + i] = fill;
    }
    h.code.resize(200);
    for (u8& b : h.code) b = u8(rng.next());
    return h;
}

// the bytes a trace ending in RETURN(data) returns
std::optional<std::vector<u8>> returned(Value lines_before, Value data, exec::SimpleHost host) {
    SmallVec<Value, 16> lines;
    for (Value l : lines_before.args()) lines.push_back(l);
    lines.push_back(mk(Op::RETURN, data));
    exec::Outcome o = run(mk_trace(lines.span()), host);
    if (o.status != exec::Status::Return) return std::nullopt;
    return o.data;
}

}  // namespace

TEST_CASE("mem: widths") {
    Fixture fx;
    CHECK(is_bytes(V("(mem (range 64 32))")));
    CHECK(is_bytes(V("(sized 4 caller)")));
    CHECK(is_bytes(None));
    CHECK(!is_bytes(V("caller")));
    CHECK(!is_bytes(V("(add 1 caller)")));

    CHECK(D(width_of(V("(sized 4 caller)"))) == "4");
    CHECK(D(width_of(V("(mem (range 64 (calldataload 4)))"))) == "(calldataload 4)");
    CHECK(D(width_of(V("(data (sized 4 caller) (mem (range 0 28)))"))) == "32");
    CHECK(D(width_of(V("(data (sized 4 caller) (calldata_bytes 4 (calldataload 4)))"))) ==
          "(add 4 (calldataload 4))");
    CHECK(D(width_of(V("(returndata_bytes 1 0 32)"))) == "32");
    CHECK(D(width_of(V("(extcode_bytes caller (range 0 20))"))) == "20");
    CHECK(!width_of(V("caller")));
    CHECK(!width_of(V("(arr 1 (sized 32 caller))")));
    CHECK(!width_of(V("(data (sized 4 caller) (arr 1 (sized 32 caller)))")));
    CHECK(width_u64(V("(sized 20 caller)")) == 20u);

    // sized: as n bytes
    CHECK(D(sized(32, V("caller"))) == "(sized 32 caller)");
    CHECK(D(sized(32, V("(sized 32 caller)"))) == "(sized 32 caller)");
    CHECK(D(sized(20, V("(sized 32 caller)"))) == "(sized 20 caller)");
    CHECK(D(sized(32, V("(sized 20 caller)"))) == "(sized 32 (mask_shl 160 0 0 caller))");
    CHECK(D(sized(4, V("(mem (range 64 32))"))) == "(mem (range 92 4))");
    CHECK(D(sized(34, V("(mem (range 64 32))"))) == "(data (sized 2 0) (mem (range 64 32)))");
    CHECK(D(sized(1, S(0x1234))) == "(sized 1 52)");
    CHECK(D(sized(32, S(-1))) == D(mk(Op::SIZED, S(32), alg::sub(S(0), S(1)))));

    // keep_width
    CHECK(D(keep_width(V("(mem (range 64 32))"), V("caller"))) == "(sized 32 caller)");
    CHECK(D(keep_width(V("(sized 20 caller)"), V("(calldataload 4)"))) == "(sized 20 (calldataload 4))");
    CHECK(D(keep_width(V("(mem (range 64 32))"), V("(mem (range 0 32))"))) == "(mem (range 0 32))");
    CHECK(D(keep_width(V("caller"), V("origin"))) == "origin");  // (a word in a word's place)
    CHECK(D(keep_width(V("(arr 1 (sized 32 caller))"), V("origin"))) == "(arr 1 (sized 32 caller))");  // (bytes of no known width)
    CHECK(D(keep_widths(V("(sha3 tmp2097178 (sized 32 caller))"), V("(sha3 tmp52 (sized 32 caller))"))) == "(sha3 tmp52 (sized 32 caller))");
    CHECK(D(keep_widths(V("(return (mem (range 0 32)))"), V("(return caller)"))) == "(return (sized 32 caller))");
    CHECK(D(keep_widths(V("(setmem (range 0 4) (mem (range 64 4)))"), V("(setmem (range 0 4) (mem (range 64 32)))"))) ==
          "(setmem (range 0 4) (mem (range 92 4)))");
    CHECK(D(keep_widths(V("(log1 (mem (range 0 32)) 7)"), V("(log1 (mem (range 0 32)) 8)"))) == "(log1 (mem (range 0 32)) 8)");

    // implicit widths (the printer's)
    CHECK(implicit_width(V("caller")) == 32u);
    CHECK(implicit_width(V("(mask_shl 160 0 0 caller)")) == 20u);
    CHECK(implicit_width(V("(mask_shl 32 0 224 caller)")) == 32u);
    CHECK(implicit_width(V("(storage 8 0 1)")) == 1u);
    CHECK(!implicit_width(V("(mask_shl 1 0 0 caller)")));
    CHECK(!implicit_width(V("(mem (range 0 32))")));

    // byte operands
    auto ops = [](const char* s) {
        auto v = byte_operands(V(s));
        return std::vector<int>(v.begin(), v.end());
    };
    CHECK(ops("(return (mem (range 0 32)))") == std::vector<int>{0});
    CHECK(ops("(sha3 (sized 32 1) (sized 32 2))") == std::vector<int>{0, 1});
    CHECK(ops("(call 1 gas caller 0 None None)") == std::vector<int>{4, 5});
    CHECK(ops("(staticcall 1 gas caller None None)") == std::vector<int>{3, 4});
    CHECK(ops("(arr 2 (sized 32 1) (sized 32 2))") == std::vector<int>{1, 2});
    CHECK(ops("(setmem (range 0 32) (sized 32 1))").empty());
}

TEST_CASE("mem: ranges") {
    Fixture fx;
    // python memloc's asserts
    Value rd = V("(add 256 (mask_shl 246 5 0 (returndata_bytes 1 128 32)))");
    CHECK(overlaps(make_range(rd, S(32)), R(160, 96)) == Tri::False);
    CHECK(overlaps(R(260, 32), R(292, 32)) == Tri::False);
    CHECK(overlaps(R(324, 32), R(292, 32)) == Tri::False);
    CHECK(overlaps(R(292, 32), R(300, 32)) == Tri::True);
    CHECK(overlaps(R(300, 32), R(292, 32)) == Tri::True);
    CHECK(overlaps(R(64, 0), R(60, 32)) == Tri::False);
    CHECK(contains(R(64, 10), R(64, 32)) == Tri::False);
    CHECK(contains(R(64, 32), R(64, 10)) == Tri::True);
    CHECK(contains(R(64, 32), R(64, 32)) == Tri::True);
    CHECK(contains(R(64, 32), make_range(V("tmp1"), S(32))) == Tri::None);
    CHECK(contains(R(64, 32), R(1000, 0)) == Tri::True);
    // (a length that may be 0: contained then)
    CHECK(contains(R(10, 32), make_range(S(100), V("(calldataload 4)"))) != Tri::True);

    // symbolic: a base below 256, and words of memory
    Value b = V("(mask_shl 8 0 0 (calldataload 0))");
    auto Rb = [&](i64 off, i64 len) { return make_range(alg::add(b, S(off)), S(len)); };
    CHECK(overlaps(Rb(0, 32), Rb(32, 32)) == Tri::False);
    CHECK(overlaps(Rb(0, 32), Rb(31, 32)) == Tri::True);
    CHECK(contains(Rb(0, 64), Rb(16, 32)) == Tri::True);
    CHECK(contains(Rb(0, 32), Rb(16, 32)) == Tri::False);
    CHECK(overlaps(Rb(0, 32), R(1000, 32)) == Tri::False);
    CHECK(overlaps(Rb(0, 32), R(100, 32)) == Tri::None);
    // a length not known
    Value n = V("(calldataload 36)");
    CHECK(overlaps(make_range(S(64), n), R(64, 32)) == Tri::None);
    CHECK(overlaps(make_range(S(64), n), R(0, 64)) == Tri::False);
    CHECK(overwrites(R(64, 64), R(80, 16)) == Tri::True);
    CHECK(overwrites(R(64, 64), R(128, 16)) == Tri::False);
    CHECK(overwrites(R(64, 64), R(120, 16)) == Tri::None);
    CHECK(overwrites(R(64, 64), R(120, 0)) == Tri::False);
}

TEST_CASE("mem: survivors") {
    Fixture fx;
    CHECK(DV(survivors(R(64, 32), R(70, 10))) == "[(range 64 6) (range 80 16)]");
    CHECK(DV(survivors(R(64, 32), make_range(S(70), alg::add(V("(mask_shl 8 0 0 caller)"), S(100))))) ==
          "[(range 64 6)]");
    Value x = V("(calldataload 4)");
    CHECK(DV(survivors(make_range(S(64), x), make_range(S(70), alg::add(V("(mask_shl 8 0 0 caller)"), S(100))))) ==
          "[(range 64 (calldataload 4))]");
    CHECK(DV(survivors(R(64, 32), R(0, 200))) == "[]");
    CHECK(DV(survivors(R(64, 32), R(96, 32))) == "[(range 64 32)]");
    CHECK(DV(survivors(R(64, 32), R(64, 1))) == "[(range 65 31)]");
}

TEST_CASE("mem: slices") {
    Fixture fx;
    CHECK(D(slice(V("(mem (range 32 10))"), S(2), S(4))) == "(mem (range 34 2))");
    Value m = V("(sized 4 (mask_shl 32 0 0 (calldataload 0)))");
    CHECK(D(slice(m, S(0), S(4))) == D(m));
    CHECK(D(slice(m, S(2), S(4))) == "(sized 2 (mask_shl 16 0 0 (calldataload 0)))");
    CHECK(D(slice(m, S(0), S(2))) == "(sized 2 (mask_shl 16 16 -16 (calldataload 0)))");
    CHECK(D(slice(V("(sized 32 caller)"), S(12), S(32))) == "(sized 20 (mask_shl 160 0 0 caller))");
    CHECK(D(slice(V("(sized 32 (mask_shl 160 0 0 caller))"), S(0), S(12))) == "(sized 12 0)");
    // (zeroes then a 4-byte number: that number on 8 bytes)
    CHECK(D(slice(V("(sized 40 caller)"), S(4), S(12))) == "(sized 8 (mask_shl 32 224 -224 caller))");
    CHECK(D(slice(V("(calldata_bytes 4 (calldataload 4))"), S(32), S(64))).find("calldata_bytes 36") !=
          std::string::npos);
    CHECK(D(slice(V("(data (sized 4 caller) (mem (range 0 28)))"), S(2), S(10))) ==
          "(data (sized 2 (mask_shl 16 0 0 caller)) (mem (range 0 6)))");
    CHECK(D(slice(V("b\"abcdefghijklmnopqrstuvwxyz0123456789\""), S(30), S(36))) ==
          D(sized(6, mk_int_be(std::span<const u8>(reinterpret_cast<const u8*>("456789"), 6)))));
    CHECK(!slice(V("(sall (sv stor0))"), S(0), S(4)));
    // masks of memory reads
    CHECK(D(narrow_mem_mask(V("(mask_shl 160 0 0 (mem (range 64 32)))"))) == "(mem (range 76 20))");
    CHECK(D(narrow_mem_mask(V("(mask_shl 32 224 -224 (mem (range 64 32)))"))) == "(mem (range 64 4))");
    CHECK(D(narrow_mem_mask(V("(mask_shl 8 8 0 (mem (range 64 32)))"))) ==
          D(alg::mask(8, 0, 8, V("(mem (range 94 1))"))));
    CHECK(!narrow_mem_mask(V("(mask_shl 4 0 0 (mem (range 64 32)))")));
    CHECK(!narrow_mem_mask(V("(mask_shl 8 0 0 (mem (range 64 (calldataload 4))))")));
    CHECK(D(resize_bytes(V("(mem (range 64 32))"), S(4))) == "(mem (range 92 4))");
    CHECK(!resize_bytes(V("(sall (sv stor0))"), S(4)));
    CHECK(D(bare_element(V("(sized 20 (mask_shl 160 0 0 caller))"))) == "(mask_shl 160 0 0 caller)");
    CHECK(D(bare_element(V("(sized 32 (mask_shl 160 0 0 caller))"))) == "(sized 32 (mask_shl 160 0 0 caller))");
    CHECK(D(bare_element(V("(sized 32 caller)"))) == "caller");
    // a source whose offset may wrap around 2^256 isn't moved
    CHECK(!slice(V("(calldata_bytes (calldataload 4) 64)"), S(32), S(64)));
    // zeroes are zeroes at any length, symbolic bounds included (the ABI padding after a
    // calldata copy: a read of ceil32(cds) - cds of the 32 zero bytes written past it)
    Value lo = V("(add 4 calldatasize)"), hi = V("(add 30 calldatasize)");
    auto z = slice(V("(sized 32 0)"), lo, hi);
    REQUIRE(z);
    CHECK(D(*z) == "(sized 26 0)");
    auto zs = slice(V("(sized 32 0)"), S(0), V("(mask_shl 5 0 0 calldatasize)"));
    REQUIRE(zs);
    CHECK(width_of(*zs) == V("(mask_shl 5 0 0 calldatasize)"));
    // (as a word, if as_word can tell its width: zero)
    if (auto w = as_word(*zs)) CHECK(*w == S(0));
}

TEST_CASE("mem: concat and as_word") {
    Fixture fx;
    Value parts1[] = {V("(mem (range 0 4))"), V("(mem (range 4 28))")};
    CHECK(D(concat(parts1)) == "(mem (range 0 32))");
    Value parts2[] = {V("(sized 4 (mask_shl 32 224 -224 caller))"), V("(sized 28 (mask_shl 224 0 0 caller))")};
    CHECK(D(concat(parts2)) == "(sized 32 caller)");
    Value parts3[] = {V("(sized 2 1)"), V("(sized 2 2)"), V("(data)"), V("(sized 0 caller)")};
    CHECK(D(concat(parts3)) == "(sized 4 65538)");
    Value parts4[] = {V("(data (sized 1 1) (mem (range 0 1)))"), V("(mem (range 1 1))")};
    CHECK(D(concat(parts4)) == "(data (sized 1 1) (mem (range 0 2)))");
    Value parts5[] = {V("(sized 12 0)"), V("(sized 20 caller)")};
    CHECK(D(concat(parts5)) == "(sized 32 caller)");
    Value parts6[] = {V("(sized 12 0)"), V("(sized 20 (calldataload 4))")};
    CHECK(D(concat(parts6)) == "(data (sized 12 0) (sized 20 (calldataload 4)))");
    Value parts7[] = {V("(sized 40 0)"), V("(sized 30 0)")};
    CHECK(D(concat(parts7)) == "(sized 70 0)");
    // zeroes, then the last 20 bytes of a word of return data or calldata:
    // that word as an address (TestCurrency's label(address(..), ..): the
    // printer decodes the call's words) - a word of memory stays two parts
    // (its mask is the narrower read again, simplify_exps's)
    Value parts8[] = {V("(sized 12 0)"), V("(returndata_bytes 1 12 20)")};
    CHECK(D(concat(parts8)) == "(sized 32 (mask_shl 160 0 0 (returndata_bytes 1 0 32)))");
    Value parts9[] = {V("(sized 12 0)"), V("(calldata_bytes 16 20)")};
    CHECK(D(concat(parts9)) == "(sized 32 (mask_shl 160 0 0 (calldataload 4)))");
    Value parts10[] = {V("(sized 12 0)"), V("(returndata_bytes 1 8 20)")};
    CHECK(D(concat(parts10)) == "(data (sized 12 0) (returndata_bytes 1 8 20))");
    Value parts11[] = {V("(sized 12 0)"), V("(mem (range 268 20))")};
    CHECK(D(concat(parts11)) == "(data (sized 12 0) (mem (range 268 20)))");

    CHECK(D(as_word(V("(sized 32 caller)"))) == "caller");
    CHECK(D(as_word(V("(sized 20 caller)"))) == "(mask_shl 160 0 0 caller)");
    CHECK(D(as_word(V("(calldata_bytes 4 32)"))) == "(calldataload 4)");
    CHECK(D(as_word(V("(calldata_bytes 4 4)"))) == "(mask_shl 32 224 -224 (calldataload 4))");
    CHECK(D(as_word(V("(mem (range 0 32))"))) == "(mem (range 0 32))");
    CHECK(D(as_word(V("(data (sized 4 2835717307) (sized 28 (mask_shl 160 0 0 caller)))"))) ==
          D(alg::bor(alg::mask(32, 0, 224, S(2835717307)), alg::mask(160, 0, 0, V("caller")))));
    CHECK(!as_word(V("(mem (range 0 33))")));
}

// Round 12: the length and the data of an encoding stay two parts, a word
// copied in two is one again, the word past a run of zeroes is a word.
TEST_CASE("mem: concat - a length and its data, a word in two parts, a word past zeroes") {
    Fixture fx;
    Rng rng{1212};
    const Value pre = mk_trace({mk(Op::SETMEM, R(0, 64), V("(calldata_bytes 4 64)"))});
    // (the same bytes, by execution)
    const auto joined = [&](std::initializer_list<const char*> parts) {
        SmallVec<Value, 4> vs;
        for (const char* p : parts) vs.push_back(V(p));
        const Value c = concat(vs.span());
        for (int k = 0; k < 8; ++k) {
            const exec::SimpleHost host = random_host(rng);
            const auto want = returned(pre, mk(Op::DATA, vs.span()), host), have = returned(pre, c, host);
            REQUIRE(want.has_value());
            REQUIRE(have.has_value());
            CHECK(*want == *have);
        }
        return D(c);
    };
    // a length, then as many bytes as some word says: two things
    const std::string n = "(mask_shl 5 0 0 (calldataload 36))", data = "(calldata_bytes 68 " + n + ")";
    CHECK(joined({"(calldata_bytes 36 32)", data.c_str()}) == "(data (calldata_bytes 36 32) " + data + ")");
    // (not words: the bytes of one piece)
    CHECK(joined({"(calldata_bytes 64 4)", data.c_str()}) == "(calldata_bytes 64 (add 4 " + n + "))");
    // the first word of what a call returned, then the rest of it: all of it
    Value rest[] = {V("(returndata_bytes 1 0 32)"), V("(returndata_bytes 1 32 (add -32 (returndatasize 1)))")};
    CHECK(D(concat(rest)) == "(returndata_bytes 1 0 (returndatasize 1))");
    // the last 4 bytes of a word, cast to 4 bytes: the word; cast to fewer: a
    // number of its own
    CHECK(joined({"(mem (range 0 28))", "(sized 4 (mask_shl 32 0 0 (mem (range 28 4))))"}) == "(mem (range 0 32))");
    CHECK(joined({"(mem (range 0 28))", "(sized 4 (mask_shl 16 0 0 (mem (range 28 4))))"}) ==
          "(data (mem (range 0 28)) (sized 4 (mask_shl 16 0 0 (mem (range 28 4)))))");
    // zeroes up to the last bytes of a word: words of zeroes, and the word
    CHECK(joined({"(sized 44 0)", "(sized 20 caller)"}) == "(data (sized 32 0) (sized 32 caller))");
    CHECK(joined({"(sized 76 0)", "(sized 20 caller)"}) == "(data (sized 64 0) (sized 32 caller))");
    // (no end of a word there; no more than a word of zeroes)
    CHECK(joined({"(sized 40 0)", "(sized 20 caller)"}) == "(data (sized 40 0) (sized 20 caller))");
    CHECK(joined({"(sized 32 0)", "(sized 20 caller)"}) == "(data (sized 32 0) (sized 20 caller))");
}

// Round 12: an offset is a word: calldata.size - 64 of a shorter calldata is one of
// the last there are, past the end - zeroes, the 64 bytes from it on -, and
// calldata.size - 32 may be the place of its first bytes.
TEST_CASE("mem: the bytes of the calldata at an offset that may be below 0") {
    Fixture fx;
    const Value both = V("(calldata_bytes (add -64 calldatasize) 64)");
    const Value first = V("(calldata_bytes (add -64 calldatasize) 32)"), last = V("(calldata_bytes (add -32 calldatasize) 32)");
    const Value parts[] = {first, last};
    CHECK(concat(parts) == mk(Op::DATA, first, last));
    CHECK(slice(both, S(0), S(32)) == std::optional<Value>(first));
    CHECK(!slice(both, S(32), S(64)));
    // as many bytes, by a test: one
    const alg::Facts f = alg::Facts{}.with(V("(gt 64 calldatasize)"), false);
    CHECK(slice(both, S(32), S(64), &f) == std::optional<Value>(last));
    // by execution, 40 bytes of calldata, then 100
    Rng rng{64};
    exec::SimpleHost host = random_host(rng);
    for (const usize n : {usize(40), usize(100)}) {
        host.calldata.resize(n, 7);
        const auto one = returned(mk_trace({}), both, host), two = returned(mk_trace({}), mk(Op::DATA, first, last), host);
        REQUIRE(one.has_value());
        REQUIRE(two.has_value());
        CHECK((*one == *two) == (n >= 64));
    }
}

TEST_CASE("mem: the storage's words, STORAGE_RANGE (a copy loop's)") {
    Fixture fx;
    const Value n = V("(mask_shl 3 0 0 (calldataload 4))");
    const Value some = mk(Op::STORAGE_RANGE, S(5), n);
    CHECK(is_bytes(some));
    CHECK(D(width_of(some)) == D(alg::mul(S(32), n)));
    const Value three = mk(Op::STORAGE_RANGE, S(5), S(3));
    CHECK(width_u64(three) == std::optional<u64>(96));
    // whole words of it (a slot's word, 32 bytes, as a word: the slot's)
    CHECK(D(slice(three, S(32), S(96))) == "(storage_range 6 2)");
    CHECK(D(slice(three, S(32), S(64))) == "(storage_range 6 1)");
    CHECK(D(as_word(V("(storage_range 6 1)"))) == "(storage 256 0 6)");
    CHECK(D(as_word(V("(storage_range 6 0)"))) == "0");
    CHECK(!as_word(three));
    // not the bytes of a word apart
    CHECK(!slice(three, S(16), S(48)));
    // consecutive slots one part, the others apart
    Value parts1[] = {V("(sized 32 (storage 256 0 4))"), three, V("(storage_range 8 2)")};
    CHECK(D(concat(parts1)) == "(storage_range 4 6)");
    Value parts2[] = {three, V("(storage_range 9 1)")};
    CHECK(D(concat(parts2)) == "(data (storage_range 5 3) (storage_range 9 1))");
    Value parts3[] = {V("(sized 32 (storage 256 0 4))"), V("(sized 32 (storage 256 0 5))")};
    CHECK(D(concat(parts3)) == "(data (sized 32 (storage 256 0 4)) (sized 32 (storage 256 0 5)))");

    // reads of the memory such writes made, checked by execution
    Rng rng{777};
    int checked = 0;
    for (int round = 0; round < 300; ++round) {
        exec::SimpleHost host = random_host(rng);
        for (u64 slot = 0; slot < 48; ++slot) {
            Word256 w{};
            w.limb[0] = rng.next();
            w.limb[3] = rng.coin(2) ? rng.next() : 0;
            host.storage[Word256::of(slot)] = w;
        }
        SmallVec<Value, 16> lines;
        MemState st(true);
        const int nw = 1 + int(rng.below(5));
        for (int i = 0; i < nw; ++i) {
            const i64 at = 32 * i64(rng.below(8)) + (rng.coin(6) ? i64(rng.below(32)) : 0);
            const i64 words = i64(rng.below(5));
            Value value, range = R(at, 32 * words);
            switch (rng.below(4)) {
                case 0: value = mk(Op::STORAGE_RANGE, S(i64(rng.below(40))), S(words)); break;
                case 1:
                    range = R(at, 32);
                    value = mk(Op::SIZED, S(32), mk(Op::STORAGE, S(256), S(0), S(i64(rng.below(40)))));
                    break;
                case 2:
                    range = R(at, 32);
                    value = mk(Op::CALLDATALOAD, S(i64(4 + 32 * rng.below(12))));
                    break;
                default: value = mk(Op::STORAGE_RANGE, alg::add(S(i64(rng.below(30))), n), S(words)); break;
            }
            Value line = mk(Op::SETMEM, range, value);
            lines.push_back(line);
            st.write(range, value);
            const i64 roff = rng.coin(2) ? 32 * i64(rng.below(9)) : i64(rng.below(288));
            const i64 rlen = rng.coin(2) ? 32 * i64(rng.below(5)) : i64(rng.below(100));
            const Value rr = R(roff, rlen);
            std::optional<Value> got = st.read(rr);
            if (!got) continue;
            Value prefix = mk_trace(lines.span());
            auto want = returned(prefix, mk(Op::MEM, rr), host);
            auto have = returned(prefix, *got, host);
            INFO("trace: " << dump_trace(prefix) << "\nread: " << D(rr) << "\nfilled: " << D(*got));
            REQUIRE(want.has_value());
            REQUIRE(have.has_value());
            CHECK(*want == *have);
            ++checked;
        }
    }
    MESSAGE("reads of the storage's words checked by execution: " << checked);
    CHECK(checked > 300);
}

TEST_CASE("mem: python splits_mem") {
    Fixture fx;
    // known (66, 32) = a, then a write at (65, 32): its last byte left
    {
        MemState st;
        st.write(R(66, 32), V("tmp1"));
        st.write(R(65, 32), V("tmp2"));
        CHECK(D(st.read(R(97, 1))) == "(sized 1 (mask_shl 8 0 0 tmp1))");
        CHECK(D(st.read(R(65, 32))) == "(sized 32 tmp2)");
        CHECK(D(st.read(R(96, 2))) == "(data (sized 1 (mask_shl 8 0 0 tmp2)) (sized 1 (mask_shl 8 0 0 tmp1)))");
    }
    {
        MemState st;
        st.write(R(64, 32), V("tmp1"));
        st.write(R(65, 30), V("tmp2"));
        CHECK(D(st.read(R(64, 1))) == "(sized 1 (mask_shl 8 248 -248 tmp1))");
        CHECK(D(st.read(R(95, 1))) == "(sized 1 (mask_shl 8 0 0 tmp1))");
        CHECK(D(st.read(R(64, 32))) ==
              "(data (sized 1 (mask_shl 8 248 -248 tmp1)) (sized 30 tmp2) (sized 1 (mask_shl 8 0 0 tmp1)))");
    }
    {
        // a write at a place not known: nothing known after it
        MemState st;
        st.write(R(64, 32), V("tmp1"));
        st.write(make_range(V("tmp9"), S(32)), V("tmp2"));
        CHECK(!st.read(R(64, 32)));
        CHECK(st.pieces().size() == 1);
        CHECK(D(st.read(make_range(V("tmp9"), S(32)))) == "(sized 32 tmp2)");
    }
    {
        // a length not known: what's before it stays
        MemState st;
        st.write(R(64, 32), V("tmp1"));
        st.write(make_range(S(65), V("(calldataload 4)")), V("(calldata_bytes 0 (calldataload 4))"));
        CHECK(D(st.read(R(64, 1))) == "(sized 1 (mask_shl 8 248 -248 tmp1))");
        CHECK(D(st.read(R(64, 2))) == "(data (sized 1 (mask_shl 8 248 -248 tmp1)) (mem (range 65 1)))");
    }
    {
        // a copy whose source is overwritten afterwards
        MemState st;
        st.write(R(0, 32), V("tmp1"));
        st.write(R(64, 32), V("(mem (range 0 32))"));
        st.write(R(0, 32), V("tmp2"));
        CHECK(D(st.read(R(64, 32))) == "(sized 32 tmp1)");
        st.write(R(128, 32), V("(mem (range 200 32))"));
        CHECK(D(st.read(R(128, 32))) == "(mem (range 200 32))");
        st.write(R(210, 1), V("tmp3"));
        CHECK(!st.read(R(128, 32)));
    }
    {
        // fresh memory: zeroes
        MemState st(true);
        st.write(R(64, 32), V("tmp1"));
        CHECK(D(st.read(R(32, 64))) == "(data (sized 32 0) (sized 32 tmp1))");
        st.write(make_range(V("tmp5"), S(32)), V("tmp2"));
        CHECK(!st.read(R(32, 64)));
    }
    {
        // fresh memory: the places written merged, a copy of zeroes
        MemState st(true);
        st.write(R(0, 32), V("tmp1"));
        st.write(R(64, 32), V("tmp2"));
        st.write(R(32, 32), V("(mem (range 200 32))"));
        CHECK(D(st.read(R(32, 32))) == "(sized 32 0)");
        CHECK(D(st.read(R(96, 64))) == "(sized 64 0)");
        CHECK(D(st.read(R(90, 10))) == "(data (sized 6 (mask_shl 48 0 0 tmp2)) (sized 4 0))");
        // where paths meet: written on either, not fresh there
        MemState a(true), b(true);
        a.write(R(0, 32), V("tmp1"));
        b.write(R(32, 32), V("tmp2"));
        a.meet(b);
        CHECK(!a.read(R(0, 64)));
        CHECK(D(a.read(R(64, 32))) == "(sized 32 0)");
        // a write at a place the fresh memory can't place
        a.write(make_range(V("(calldataload 4)"), S(32)), V("tmp3"));
        CHECK(!a.read(R(64, 32)));
    }
    {
        // the facts' and variables' forgetting
        MemState st;
        st.write(R(0, 32), V("(storage 256 0 1)"));
        st.write(R(32, 32), V("tmp4"));
        st.forget_flags(F_STORAGE);
        CHECK(!st.read(R(0, 32)));
        CHECK(st.read(R(32, 32)));
        st.forget_name(V("tmp4"));
        CHECK(!st.read(R(32, 32)));
    }
    {
        // where paths meet
        MemState a, b;
        a.write(R(0, 32), V("tmp1"));
        a.write(R(32, 32), V("tmp2"));
        b.write(R(0, 32), V("tmp1"));
        b.write(R(32, 32), V("tmp3"));
        a.meet(b);
        CHECK(a.read(R(0, 32)));
        CHECK(!a.read(R(32, 32)));
    }
}

TEST_CASE("mem: a read held by a variable (MemState::alias)") {
    Fixture fx;
    const Value fmp = V("(mem (range 64 32))");
    {
        // tmp1 = mem[64]; mem[mem[64]] = x (the write may overwrite mem[64]
        // itself: nothing places it): the piece is at tmp1, where the write
        // was - a read at tmp1 finds it; at mem[64] nothing is known
        MemState st;
        st.alias(V("tmp1"), fmp);
        st.write(make_range(fmp, S(32)), V("tmp2"));
        CHECK(D(st.read(make_range(V("tmp1"), S(4)))) == "(sized 4 (mask_shl 32 224 -224 tmp2))");
        CHECK(!st.read(make_range(fmp, S(32))));
        // the alias is gone with the write that may change mem[64]: a second
        // write at mem[64] isn't at tmp1
        st.write(make_range(fmp, S(32)), V("tmp3"));
        CHECK(D(st.read(make_range(V("tmp1"), S(32)))).find("tmp2") == std::string::npos);
    }
    {
        // a piece at mem[64] + 36, written where mem[64] >= 128 (it can't
        // change the word), then the word written from itself (an
        // allocation): the word is tmp1 + 100, the piece kept as at
        // tmp1 + 36 (tmp1 >= 128: past the word)
        const alg::Facts f = alg::Facts{}.with_floor(u64(64), S(128)).with_floor(V("tmp1"), S(128));
        MemState st(false, &f);
        st.write(make_range(V("(add 36 (mem (range 64 32)))"), S(32)), V("tmp2"));
        st.alias(V("tmp1"), fmp);
        st.write(R(64, 32), V("(add 100 (mem (range 64 32)))"));
        CHECK(D(st.read(R(64, 32))) == "(sized 32 (add 100 tmp1))");
        CHECK(D(st.read(make_range(V("(add 36 tmp1)"), S(32)))) == "(sized 32 tmp2)");
        // without the alias: both go with the word's write
        MemState s2(false, &f);
        s2.write(make_range(V("(add 36 (mem (range 64 32)))"), S(32)), V("tmp2"));
        s2.write(R(64, 32), V("(add 100 (mem (range 64 32)))"));
        CHECK(!s2.read(make_range(V("(add 36 tmp1)"), S(32))));
        CHECK(!s2.read(R(64, 32)));
    }
    {
        // the name set again: the pieces in its terms go
        MemState st;
        st.alias(V("tmp1"), fmp);
        st.write(make_range(fmp, S(32)), V("tmp2"));
        st.forget_name(V("tmp1"));
        CHECK(!st.read(make_range(V("tmp1"), S(32))));
        // and an alias reading a name set again goes
        st.alias(V("tmp3"), V("(mem (range tmp4 32))"));
        st.forget_name(V("tmp4"));
        st.write(make_range(V("(mem (range tmp4 32))"), S(32)), V("tmp2"));
        CHECK(!st.read(make_range(V("tmp3"), S(32))));
    }
    {
        // where paths meet: the aliases both have
        MemState a, b;
        a.alias(V("tmp1"), fmp);
        b.alias(V("tmp1"), fmp);
        MemState c(a);
        a.meet(b);
        a.write(make_range(fmp, S(32)), V("tmp2"));
        CHECK(a.read(make_range(V("tmp1"), S(32))));
        MemState d;
        c.meet(d);
        c.write(make_range(fmp, S(32)), V("tmp2"));
        CHECK(!c.read(make_range(V("tmp1"), S(32))));
    }
}

// Random writes then a read, run by the machine as they are and with the
// read assembled: the same bytes.
TEST_CASE("mem: fills agree with execution") {
    Fixture fx;
    Rng rng{12345};
    const Value base = V("(mask_shl 8 0 0 (calldataload 4))");  // below 256
    auto addr = [&](i64 off) { return rng.coin(3) ? alg::add(base, S(off)) : S(off); };
    auto word = [&]() -> Value {
        switch (rng.below(7)) {
            case 0: return mk_int(i64(rng.next() >> 2));
            case 1: return alg::mask(160, 0, 0, V("caller"));
            case 2: return alg::mask(i64(8 * (1 + rng.below(32))), i64(8 * rng.below(4)), 0,
                                     mk(Op::CALLDATALOAD, S(i64(4 + 32 * rng.below(12)))));
            case 3: return alg::bor(alg::mask(32, 0, 224, mk_int(i64(rng.next() >> 32))),
                                    alg::mask(160, 0, 0, mk(Op::CALLDATALOAD, S(36))));
            default: return mk(Op::CALLDATALOAD, S(i64(4 + 32 * rng.below(12))));
        }
    };
    int checked = 0, assembled = 0;
    for (int round = 0; round < 400; ++round) {
        exec::SimpleHost host = random_host(rng);
        SmallVec<Value, 16> lines;
        SmallVec<MemWrite, 16> writes;
        MemState st(rng.coin(2));
        const bool fresh = st.fresh();
        const int nw = 1 + int(rng.below(7));
        for (int i = 0; i < nw; ++i) {
            const i64 off = i64(rng.below(160));
            i64 len = rng.coin(4) ? 32 : i64(1 + rng.below(48));
            if (rng.coin(20)) len = 0;
            Value range = make_range(addr(off), S(len));
            Value value;
            switch (rng.below(8)) {
                case 0: value = word(); break;  // a word: its low len bytes
                case 1: value = mk(Op::MEM, make_range(addr(i64(rng.below(160))), S(len))); break;
                case 2: value = mk(Op::CALLDATA_BYTES, S(i64(rng.below(300))), S(len)); break;
                case 3: value = mk(Op::CODE_BYTES, S(i64(rng.below(220))), S(len)); break;
                case 4: {
                    std::vector<u8> bytes(static_cast<usize>(len), u8(0));
                    for (u8& c : bytes) c = u8(rng.next());
                    value = len > 32 ? mk_bytes(bytes) : mk(Op::SIZED, S(len), mk_int_be(bytes));
                    break;
                }
                case 5:
                    if (len >= 2) {
                        i64 k = 1 + i64(rng.below(u64(len - 1)));
                        value = mk(Op::DATA, mk(Op::SIZED, S(k), word()), mk(Op::SIZED, S(len - k), word()));
                        break;
                    }
                    [[fallthrough]];
                default: value = mk(Op::SIZED, S(len), word()); break;
            }
            Value line = mk(Op::SETMEM, range, value);
            lines.push_back(line);
            writes.push_back(as_write(line));
            st.write(range, value);
            // a read after each write
            const i64 roff = i64(rng.below(200));
            const i64 rlen = rng.coin(3) ? 32 : i64(rng.below(64));
            Value rr = make_range(addr(roff), S(rlen));
            std::optional<Value> got = st.read(rr);
            Value prefix = mk_trace(lines.span());
            if (got) {
                ++assembled;
                auto want = returned(prefix, mk(Op::MEM, rr), host);
                auto have = returned(prefix, *got, host);
                INFO("trace: " << dump_trace(prefix) << "\nread: " << D(rr) << "\nfilled: " << D(*got)
                               << "\nfresh: " << fresh);
                REQUIRE(want.has_value());
                REQUIRE(have.has_value());
                CHECK(*want == *have);
                ++checked;
                if (rlen <= 32) {
                    if (auto w = as_word(*got)) {
                        auto ww = returned(prefix, mk(Op::SIZED, S(32), mk(Op::MEM, rr)), host);
                        auto hw = returned(prefix, mk(Op::SIZED, S(32), *w), host);
                        INFO("as a word: " << D(*w));
                        REQUIRE(ww.has_value());
                        REQUIRE(hw.has_value());
                        CHECK(*ww == *hw);
                    }
                }
            }
        }
        // fill: the same as the state's read (no fresh memory)
        if (!fresh) {
            Value rr = make_range(addr(i64(rng.below(200))), S(32));
            auto a = fill(rr, writes.span());
            auto b = st.read(rr);
            CHECK(D(a) == D(b));
        }
    }
    MESSAGE("fills checked by execution: " << checked << " (assembled " << assembled << ")");
    CHECK(checked > 300);
}

TEST_CASE("mem: review 2026-11-02 F4 - slice_parts gives up on a part that may end before the slice starts") {
    Fixture fx;
    // A 72-byte string: the 40 bytes of memory at 200 in two parts cut at a
    // length w1 (a copy of a dynamic length then the rest), then a calldata
    // word. The ranges know w1 below 64 only; every execution the string is
    // made for has w1 <= 40 (the second part's width is 40 - w1).
    const Value w1 = alg::mask(6, 0, 0, V("(calldataload 4)"));
    const Value e1 = mk(Op::MEM, make_range(S(200), w1));
    const Value e2 = mk(Op::MEM, make_range(alg::add(S(200), w1), alg::sub(S(40), w1)));
    const Value e3 = V("(sized 32 (calldataload 36))");
    const Value d = mk(Op::DATA, e1, e2, e3);
    REQUIRE(D(width_of(d)) == "72");
    // the bytes [40, 72) are e3's. Whether the first part ends before 40 isn't
    // decided (w1 <= 40 asks the ranges), so its slice [40, w1) is a slice of
    // a negative length whenever w1 < 40: no answer (or e3), never a slice
    const auto s = slice(d, S(40), S(72));
    INFO("slice: ", D(s));
    CHECK((!s || *s == e3));
    // the same through a state: the string written at 300, its last word read
    MemState st(false);
    st.write(make_range(S(300), S(72)), d);
    const auto r = st.read(make_range(S(340), S(32)));
    CHECK((!r || *r == e3 || *r == mk(Op::MEM, make_range(S(340), S(32)))));
    // by execution, with w1 = 10: what the read is, what slice_parts gave before
    // the guard (DATA(MEM(RANGE(240, w1 - 40)), e3): a MEM of 2^256 - 30 bytes)
    Rng rng{777};
    exec::SimpleHost host = random_host(rng);
    host.calldata[4 + 31] = 10;
    const Value old = mk(Op::DATA, mk(Op::MEM, make_range(S(240), alg::sub(w1, S(40)))), e3);
    const Value prefix = mk_trace({V("(setmem (range 200 40) (calldata_bytes 100 40))"), mk(Op::SETMEM, make_range(S(300), S(72)), d)});
    const auto want = returned(prefix, mk(Op::MEM, make_range(S(340), S(32))), host);
    REQUIRE(want.has_value());
    CHECK(*want == std::vector<u8>(host.calldata.begin() + 36, host.calldata.begin() + 68));
    const auto before = returned(prefix, old, host);
    CHECK((!before || *before != *want));
    if (s) CHECK(returned(prefix, *s, host) == want);
    if (r) CHECK(returned(prefix, *r, host) == want);
}

TEST_CASE("mem: split_word") {
    Fixture fx;
    auto f = split_word(alg::bor(alg::mask(32, 0, 224, V("tmp1")), alg::mask(160, 0, 0, V("caller"))));
    REQUIRE(f);
    REQUIRE(f->size() == 3);
    CHECK(((*f)[0].off == 0 && (*f)[0].size == 160 && D((*f)[0].value) == "(mask_shl 160 0 0 caller)"));
    CHECK(((*f)[1].off == 160 && (*f)[1].size == 64 && (*f)[1].value == S(0)));
    CHECK(((*f)[2].off == 224 && (*f)[2].size == 32 && D((*f)[2].value) == "(mask_shl 32 0 0 tmp1)"));
    CHECK(!split_word(V("tmp1")));
    CHECK(split_word(V("caller"))->size() == 2);  // (160 bits, then zeroes)
    CHECK(!split_word(alg::bor(V("tmp1"), V("tmp2"))));
    // an address is 160 bits, a read of 4 bytes 32
    auto g = split_word(alg::bor(alg::mask(32, 0, 224, V("tmp1")), V("caller")));
    REQUIRE(g);
    CHECK(((*g)[0].size == 160 && D((*g)[0].value) == "caller"));
    auto h = split_word(alg::bor(alg::mask(32, 0, 224, V("tmp1")), V("(mem (range 64 4))")));
    REQUIRE(h);
    CHECK(((*h)[0].size == 32 && D((*h)[0].value) == "(mem (range 64 4))"));

    // the fields recompose to the word, for any value of what it's made of
    Rng rng{31337};
    int checked = 0;
    for (int round = 0; round < 300; ++round) {
        SmallVec<Value, 6> terms;
        i64 pos = 0;
        while (pos < 256) {
            i64 size = 1 + i64(rng.below(u64(std::min<i64>(80, 256 - pos))));
            Value src = mk(Op::CALLDATALOAD, S(i64(32 * rng.below(6))));
            switch (rng.below(5)) {
                case 0: {
                    const i64 o = i64(rng.below(16));
                    terms.push_back(alg::mask(size, o, pos - o, src));
                    break;
                }
                case 1: terms.push_back(alg::mask(size, 0, pos, alg::to_bool(src))); break;
                case 2: terms.push_back(alg::mask(size, 0, pos, mk_int(i64(rng.next() >> 3)))); break;
                case 3: terms.push_back(alg::mask(size, pos, 0, mk(Op::STORAGE, S(256), S(0), S(1)))); break;
                default: break;
            }
            pos += size + i64(rng.below(24));
        }
        if (terms.empty()) continue;
        Value w = alg::bor(terms.span());
        auto fields = split_word(w);
        if (!fields) continue;
        SmallVec<Value, 8> parts;
        u32 at = 0;
        for (const Field& fl : *fields) {
            CHECK(fl.off == at);
            at += fl.size;
            parts.push_back(alg::mask(fl.size, 0, fl.off, fl.value));
        }
        CHECK(at == 256);
        Value back = alg::bor(parts.span());
        for (u64 seed = 1; seed <= 4; ++seed) {
            StorageEnv env(seed * 7919 + u64(round));
            alg::Evaluator ev(env);
            INFO("word: " << D(w) << "\nrecomposed: " << D(back));
            CHECK(ev(w) == ev(back));
        }
        ++checked;
    }
    CHECK(checked > 150);
}

TEST_CASE("mem: split_setmem agrees with execution") {
    Fixture fx;
    Value line = mk(Op::SETMEM, R(64, 32),
                    mk(Op::SIZED, S(32),
                       alg::bor(alg::mask(32, 0, 224, S(0xa9059cbb)), alg::mask(160, 0, 0, V("(calldataload 4)")))));
    auto parts = split_setmem(line);
    CHECK(parts.size() == 3);
    CHECK(D(parts[0]) == "(setmem (range 76 20) (sized 20 (mask_shl 160 0 0 (calldataload 4))))");
    CHECK(D(parts[1]) == "(setmem (range 68 8) (sized 8 0))");
    CHECK(D(parts[2]) == "(setmem (range 64 4) (sized 4 2835717307))");
    // not an OR: as it is
    CHECK(split_setmem(mk(Op::SETMEM, R(64, 32), V("(sized 32 caller)"))).size() == 1);

    Rng rng{777};
    int checked = 0;
    for (int round = 0; round < 200; ++round) {
        exec::SimpleHost host = random_host(rng);
        SmallVec<Value, 4> terms;
        i64 pos = 0;
        while (pos < 256) {
            i64 size = 1 + i64(rng.below(u64(std::min<i64>(96, 256 - pos))));
            if (!rng.coin(3)) {
                Value src = rng.coin(4) ? V("(mem (range 64 32))") : mk(Op::CALLDATALOAD, S(i64(4 + 32 * rng.below(12))));
                Value t = rng.coin(5) ? alg::to_bool(src) : alg::mask(size, i64(rng.below(8)), pos - 0, src);
                if (rng.coin(5)) t = alg::mask(size, 0, pos, src);
                terms.push_back(t);
            }
            pos += size + i64(rng.below(16));
        }
        if (terms.size() < 2) continue;
        Value v = alg::bor(terms.span());
        const i64 n = rng.coin(3) ? 32 : i64(1 + rng.below(32));
        Value l = mk(Op::SETMEM, R(64, n), mk(Op::SIZED, S(n), v));
        Value pre = mk(Op::SETMEM, R(64, 32), mk(Op::SIZED, S(32), mk(Op::CALLDATALOAD, S(100))));
        auto split = split_setmem(l);
        SmallVec<Value, 8> a{pre, l}, b{pre};
        for (Value x : split) b.push_back(x);
        auto want = returned(mk_trace(a.span()), V("(mem (range 0 160))"), host);
        auto have = returned(mk_trace(b.span()), V("(mem (range 0 160))"), host);
        INFO("line: " << D(l) << "\nsplit: " << DV(split.span()));
        REQUIRE(want.has_value());
        REQUIRE(have.has_value());
        CHECK(*want == *have);
        ++checked;
    }
    CHECK(checked > 100);
}

TEST_CASE("mem: split_store agrees with execution") {
    Fixture fx;
    Value slot = S(3);
    Value stor = mk(Op::STORAGE, S(256), S(0), slot);
    // a field set, the other bits kept
    Value keep = alg::bor(alg::mask(160, 0, 0, V("caller")), alg::mask(96, 160, 0, stor));
    auto parts = split_store(mk(Op::STORE, S(256), S(0), slot, keep));
    CHECK(DV(parts.span()) == "[(store 160 0 3 (mask_shl 160 0 0 caller))]");
    // the slot's bits outside a mask cleared
    auto cleared = split_store(mk(Op::STORE, S(256), S(0), slot, alg::mask(64, 32, 0, stor)));
    CHECK(DV(cleared.span()) == "[(store 32 0 3 0) (store 160 96 3 0)]");
    // (r12) an address kept as `bytes`: its 20 at the top, twice as many in the
    // last byte - one value; with another number there, a struct's two fields
    const Value who = alg::mask(160, 0, 96, V("caller"));
    const Value bytes = mk(Op::STORE, S(256), S(0), slot, alg::bor(who, S(40)));
    CHECK(DV(split_store(bytes).span()) == DV(std::span<const Value>(&bytes, 1)));
    for (const i64 n : {38, 41, 1, 0x4000})
        CHECK(split_store(mk(Op::STORE, S(256), S(0), slot, alg::bor(who, S(n)))).size() > 1);

    Rng rng{4242};
    int checked = 0;
    for (int round = 0; round < 200; ++round) {
        exec::SimpleHost host = random_host(rng);
        Word256 init{};
        for (u64& l : init.limb) l = rng.next();
        host.storage[Word256::of(3)] = init;
        SmallVec<Value, 4> terms;
        i64 pos = 0;
        while (pos < 256) {
            i64 size = 1 + i64(rng.below(u64(std::min<i64>(96, 256 - pos))));
            switch (rng.below(4)) {
                case 0: terms.push_back(alg::mask(size, pos, 0, stor)); break;
                case 1: terms.push_back(alg::mask(size, 0, pos, mk(Op::CALLDATALOAD, S(i64(4 + 32 * rng.below(12)))))); break;
                case 2: terms.push_back(alg::mask(size, 0, pos, alg::to_bool(V("(calldataload 36)")))); break;
                default: break;
            }
            pos += size + i64(rng.below(16));
        }
        if (terms.size() < 2) continue;
        Value l = mk(Op::STORE, S(256), S(0), slot, alg::bor(terms.span()));
        auto split = split_store(l);
        exec::SimpleHost h1 = host, h2 = host;
        SmallVec<Value, 1> a{l};
        auto o1 = run(mk_trace(a.span()), h1);
        auto o2 = run(mk_trace(split.span()), h2);
        INFO("line: " << D(l) << "\nsplit: " << DV(split.span()));
        CHECK(o1.status == o2.status);
        CHECK(h1.storage == h2.storage);
        ++checked;
    }
    CHECK(checked > 100);
}

TEST_CASE("mem: byte_field_store") {
    Fixture fx;
    Value slot = V("(sha3 (sized 32 7))");
    Value stor = mk(Op::STORAGE, S(256), S(0), slot);
    Value k = alg::mask(5, 0, 0, V("(calldataload 4)"));  // a byte index below 32
    Value p = alg::exp(S(256), k);
    Value v = alg::mask(8, 0, 0, V("(calldataload 36)"));
    Value val = alg::bor(alg::mul(v, p), alg::band(alg::bnot(alg::mul(S(255), p)), stor));
    Value line = mk(Op::STORE, S(256), S(0), slot, val);
    INFO("line: " << D(line));
    auto r = byte_field_store(line);
    REQUIRE(r);
    CHECK(D(*r) == D(mk(Op::STORE, S(8), alg::mul(S(8), k), slot, v)));

    Rng rng{99};
    for (int round = 0; round < 50; ++round) {
        exec::SimpleHost host = random_host(rng);
        Word256 init{};
        for (u64& l : init.limb) l = rng.next();
        host.storage[exec::keccak256(std::vector<u8>{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                     0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7})] = init;
        exec::SimpleHost h1 = host, h2 = host;
        SmallVec<Value, 1> a{line}, b{*r};
        auto o1 = run(mk_trace(a.span()), h1);
        auto o2 = run(mk_trace(b.span()), h2);
        CHECK(o1.status == o2.status);
        CHECK(h1.storage == h2.storage);
    }
}

// The bytes algebra on random bytes expressions, by execution: a slice is
// those bytes, sized / resize_bytes / concat / as_word are what SIZED / DATA
// / the read as a word are.
TEST_CASE("mem: bytes algebra agrees with execution") {
    Fixture fx;
    Rng rng{2024};
    auto word = [&]() -> Value {
        switch (rng.below(5)) {
            case 0: return mk_int(i64(rng.next() >> 2));
            case 1: return alg::mask(160, 0, 0, V("caller"));
            case 2: return alg::mask(i64(8 * (1 + rng.below(32))), i64(8 * rng.below(4)), 0,
                                     mk(Op::CALLDATALOAD, S(i64(4 + 32 * rng.below(12)))));
            default: return mk(Op::CALLDATALOAD, S(i64(4 + 32 * rng.below(12))));
        }
    };
    // a bytes expression of known width
    auto gen = [&](auto&& self, int depth) -> Value {
        const i64 n = 1 + i64(rng.below(rng.coin(4) ? 80 : 33));
        switch (depth > 2 ? rng.below(5) : rng.below(7)) {
            case 0: return mk(Op::SIZED, S(n), word());
            case 1: return mk(Op::MEM, R(i64(rng.below(100)), n));
            case 2: return mk(Op::CALLDATA_BYTES, S(i64(rng.below(400))), S(n));
            case 3: {
                std::vector<u8> bytes(static_cast<usize>(n), u8(0));
                for (u8& c : bytes) c = u8(rng.next());
                return n > 32 ? mk_bytes(bytes) : mk(Op::SIZED, S(n), mk_int_be(bytes));
            }
            case 4: return mk(Op::CODE_BYTES, S(i64(rng.below(220))), S(n));
            case 5: {
                SmallVec<Value, 4> parts;
                const int k = 1 + int(rng.below(3));
                for (int i = 0; i < k; ++i) parts.push_back(self(self, depth + 1));
                return mk(Op::DATA, parts.span());
            }
            default: return mk(Op::SIZED, S(n), self(self, depth + 1));
        }
    };
    // memory with something in it
    const Value pre = mk_trace({mk(Op::SETMEM, R(0, 64), V("(calldata_bytes 4 64)")),
                                mk(Op::SETMEM, R(64, 64), V("(calldata_bytes 100 64)"))});
    int checked = 0, sliced = 0, worded = 0;
    for (int round = 0; round < 600; ++round) {
        exec::SimpleHost host = random_host(rng);
        Value b = gen(gen, 0);
        auto bytes = returned(pre, b, host);
        REQUIRE(bytes.has_value());
        const auto w = width_u64(b);
        REQUIRE(w.has_value());
        CHECK(bytes->size() == *w);
        INFO("b: " << D(b));
        // slices
        for (int k = 0; k < 3; ++k) {
            const i64 lo = i64(rng.below(*w + 1)), hi = lo + i64(rng.below(*w - u64(lo) + 1));
            auto s = slice(b, S(lo), S(hi));
            if (!s) continue;
            ++sliced;
            auto got = returned(pre, *s, host);
            INFO("slice [" << lo << ", " << hi << "): " << D(*s));
            REQUIRE(got.has_value());
            CHECK(*got == std::vector<u8>(bytes->begin() + lo, bytes->begin() + hi));
        }
        // sized / resize_bytes: what SIZED(n, b) is
        const i64 n = i64(rng.below(*w + 40));
        Value raw = mk(Op::SIZED, S(n), b);
        Value norm = sized(n, b);
        auto want = returned(pre, raw, host);
        auto have = returned(pre, norm, host);
        INFO("sized " << n << ": " << D(norm));
        REQUIRE(want.has_value());
        REQUIRE(have.has_value());
        CHECK(*want == *have);
        if (auto r = resize_bytes(b, S(n))) {
            auto hr = returned(pre, *r, host);
            INFO("resize_bytes: " << D(*r));
            REQUIRE(hr.has_value());
            CHECK(*want == *hr);
        }
        // concat of it and another one: DATA of both
        Value c = gen(gen, 1);
        Value both[] = {b, c};
        auto wd = returned(pre, mk(Op::DATA, both[0], both[1]), host);
        auto hd = returned(pre, concat(both), host);
        INFO("concat: " << D(concat(both)));
        REQUIRE(wd.has_value());
        REQUIRE(hd.has_value());
        CHECK(*wd == *hd);
        // as a word
        if (*w <= 32) {
            if (auto x = as_word(b)) {
                ++worded;
                auto ww = returned(pre, mk(Op::SIZED, S(32), b), host);
                auto hw = returned(pre, mk(Op::SIZED, S(32), *x), host);
                INFO("as_word: " << D(*x));
                REQUIRE(ww.has_value());
                REQUIRE(hw.has_value());
                CHECK(*ww == *hw);
            }
        }
        ++checked;
    }
    MESSAGE("bytes algebra checked: " << checked << " (slices " << sliced << ", words " << worded << ")");
    CHECK(sliced > 600);
}
