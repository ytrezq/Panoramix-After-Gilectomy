// Round 12: two places compared by how far their bases are apart (algebra
// apart, mem/memory.cpp by_bases) - what the ranges say of each pair, whatever
// the numbers of bytes past the bases -, two ranges by their ends, and what is
// remembered of the tests a path makes (algebra/entail.cpp).
#include "r8_support.hpp"

#include <span>

#include "algebra/compare.hpp"
#include "algebra/entail.hpp"
#include "algebra/facts.hpp"
#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

// places: words of buffers, lengths, sums of them (tmp1, tmp2, tmp3 any words;
// tmp5 is one of a few numbers, tmp6 a place past tmp1)
const char* const kBases[] = {
    "tmp1",
    "tmp2",
    "tmp5",
    "tmp6",
    "(mem (range 64 32))",
    "(add tmp1 tmp2)",
    "(add tmp1 (mul 32 tmp3))",
    "(add tmp1 (mul 64 tmp3))",
    "(add tmp1 (mask_shl 251 5 0 (add 31 tmp3)))",
    "(add tmp1 tmp3)",
    "(mul 32 tmp3)",
    "(mask_shl 251 5 0 (add 31 tmp3))",
    "(add tmp6 (mul 32 tmp5))",
    "(calldataload 4)",
    "(add tmp1 (calldataload 4))",
    "(min tmp1 tmp2)",
    "(add tmp1 (min tmp3 32))",
    "(add tmp1 (mul -1 tmp3))",
    "(returndatasize 1)",
    "0",
};

void few_variables() {
    const std::pair<Value, Value> values[] = {
        {V("tmp5"), V("96")}, {V("tmp5"), V("160")}, {V("tmp6"), V("(add 128 tmp1)")}};
    alg::set_variables(values, {});
}

Tri by_apart(const alg::Apart& d, i64 more, bool strict) {
    const i64 lo = d.lo + more, hi = d.hi + more;
    if (strict ? lo > 0 : lo >= 0) return Tri::True;
    return (strict ? hi <= 0 : hi < 0) ? Tri::False : Tri::None;
}

}  // namespace

// The difference of the bases is all the ranges have to say of two places: le and
// lt answer for each pair of numbers past them what it says. (A base that isn't
// steady - a word the contract is given, a difference, a MIN - is asked as it is.)
TEST_CASE("r12 places: how far two bases are apart is the order of every place past them") {
    Fixture fx;
    for (const bool sets : {false, true}) {
        if (sets) few_variables();
        u32 yes = 0, no = 0, open = 0, steady = 0;
        const i64 far = i64(1) << 40;
        const i64 bytes[] = {0, 1, 4, 31, 32, 33, 64, 96, 128, 160, 164, 1 << 20, far};
        for (const char* x : kBases)
            for (const char* y : kBases) {
                const Value a = V(x), b = V(y);
                const auto based = [](Value v) { return v == Value::small(0) || alg::steady(v, alg::Top::Memory); };
                if (a == b || !based(a) || !based(b)) continue;
                ++steady;
                const alg::Apart d = alg::apart(a, b, alg::Top::Memory), back = alg::apart(b, a, alg::Top::Memory);
                CHECK(d.lo <= d.hi);
                CHECK(back.lo == -d.hi);
                CHECK(back.hi == -d.lo);
                for (const i64 k : bytes)
                    for (const i64 m : bytes) {
                        const Value p = alg::add(a, Value::small(k)), q = alg::add(b, Value::small(m));
                        for (const bool strict : {false, true}) {
                            const Tri want = strict ? alg::lt(p, q, alg::Top::Memory) : alg::le(p, q, alg::Top::Memory);
                            const Tri got = by_apart(d, m - k, strict);
                            INFO(x << " + " << k << (strict ? " < " : " <= ") << y << " + " << m);
                            CHECK(got == want);
                            ++(got == Tri::True ? yes : got == Tri::False ? no : open);
                        }
                    }
            }
        CHECK(steady > 100);
        CHECK(yes > 500);
        CHECK(no > 500);
        CHECK(open > 500);
    }
    // (and what isn't steady isn't said to be)
    CHECK(!alg::steady(V("(min tmp1 tmp2)"), alg::Top::Memory));
    CHECK(!alg::steady(V("(calldataload 4)"), alg::Top::Memory));
    CHECK(!alg::steady(V("(add tmp1 (mul -1 tmp3))"), alg::Top::Memory));
}

// Two ranges, with the floors of their words and without: what is said of them is so
// in every world the floors let through, and what the numbers alone say is said.
TEST_CASE("r12 places: two ranges compared by their ends, with the floors in place") {
    Fixture fx;
    const auto R = [](const std::string& at, const std::string& len) { return mem::make_range(V(at), V(len)); };
    alg::Facts floors;
    floors = floors.with_floor(V("tmp1"), V("128")).with_floor(V("tmp2"), V("(add 96 tmp1 (mul 32 tmp3))"));
    floors = floors.with_floor(V("tmp4"), V("(add 64 tmp2)"));
    alg::Facts tests = floors.with_cond(V("(le tmp3 1000)")).with_cond(V("(lt tmp7 tmp3)"));
    const std::vector<std::string> starts = {"64", "128", "(add 32 tmp1)", "(add 64 tmp1)", "(add 96 tmp1)",
                                             "(add 32 tmp1 (mul 32 tmp3))", "(add 64 tmp1 (mul 32 tmp7))", "tmp2", "(add 4 tmp2)",
                                             "(add 32 tmp2)", "(add 36 tmp2)", "tmp4", "(add 32 tmp4)", "(add tmp4 (mul 32 tmp7))"};
    const std::vector<std::string> lens = {"0", "4", "32", "64", "68", "(mul 32 tmp3)", "tmp7", "(add 32 (mul 32 tmp3))"};
    std::vector<Value> ranges;
    for (const std::string& s : starts)
        for (const std::string& n : lens) ranges.push_back(R(s, n));
    // the worlds: the words, as the floors and the tests say of them
    struct Words {
        i64 v[8];
    };
    std::vector<Words> all;
    for (u64 seed = 1; seed <= 40; ++seed) {
        Words w{};
        const auto pick = [&](u64 k, u64 n) { return i64(mix(seed * 31 + k) % n); };
        w.v[3] = 1 + pick(3, seed % 3 ? 4 : 1000);
        w.v[7] = pick(7, u64(w.v[3]));
        w.v[1] = 128 + (seed % 2 ? 0 : pick(1, 5000));
        w.v[2] = w.v[1] + 96 + 32 * w.v[3] + (seed % 4 < 2 ? 0 : pick(2, 300));
        w.v[4] = w.v[2] + 64 + (seed % 5 ? 0 : pick(4, 300));
        all.push_back(w);
    }
    const Value names[] = {V("tmp1"), V("tmp2"), V("tmp3"), V("tmp4"), V("tmp7")};
    const int at[] = {1, 2, 3, 4, 7};
    // (each range's two ends in each world)
    std::vector<std::vector<std::pair<i64, i64>>> ends(ranges.size());
    for (usize r = 0; r < ranges.size(); ++r)
        for (const Words& w : all) {
            Value to[5];
            for (int k = 0; k < 5; ++k) to[k] = Value::small(w.v[at[k]]);
            const Value s = simplify::simplify_exp(simplify::substitute(ranges[r][0], names, to));
            const Value n = simplify::simplify_exp(simplify::substitute(ranges[r][1], names, to));
            REQUIRE(s.is_small());
            REQUIRE(n.is_small());
            ends[r].push_back({s.small_val(), s.small_val() + n.small_val()});
        }
    u32 said = 0;
    const alg::Facts none;
    for (const alg::Facts* f : {&none, static_cast<const alg::Facts*>(&floors), static_cast<const alg::Facts*>(&tests)}) {
        u32 decided = 0;
        for (usize i = 0; i < ranges.size(); ++i)
            for (usize j = 0; j < ranges.size(); ++j) {
                const Tri meet = mem::overlaps(ranges[i], ranges[j], f), holds = mem::contains(ranges[i], ranges[j], f);
                INFO(dump(ranges[i]) << " and " << dump(ranges[j]));
                for (usize w = 0; w < all.size(); ++w) {
                    const auto [a, b] = ends[i][w];
                    const auto [c, d] = ends[j][w];
                    const bool share = a < b && c < d && a < d && c < b, within = c >= d || (a <= c && d <= b);
                    if (meet != Tri::None) CHECK((meet == Tri::True) == share);
                    if (holds != Tri::None) CHECK((holds == Tri::True) == within);
                }
                decided += meet != Tri::None;
            }
        // (more with the floors than without, more with the tests than with them alone)
        CHECK(decided > said);
        said = decided;
    }
    // the numbers alone; by the floors of a chain; by a test
    CHECK(mem::overlaps(R("(add 32 tmp1)", "32"), R("(add 64 tmp1)", "32")) == Tri::False);
    CHECK(mem::overlaps(R("(add 32 tmp1)", "36"), R("(add 64 tmp1)", "32")) == Tri::True);
    CHECK(mem::overlaps(R("(add 32 tmp1)", "32"), R("(add 32 tmp2)", "32")) == Tri::None);
    CHECK(mem::overlaps(R("(add 64 tmp1)", "32"), R("tmp4", "32"), &floors) == Tri::False);
    CHECK(mem::overlaps(R("(add 32 tmp1)", "(add 64 (mul 32 tmp3))"), R("tmp4", "tmp7"), &floors) == Tri::False);
    CHECK(mem::overlaps(R("(add 64 tmp1 (mul 32 tmp7))", "32"), R("tmp2", "32"), &floors) == Tri::None);
    CHECK(mem::overlaps(R("(add 64 tmp1 (mul 32 tmp7))", "32"), R("tmp2", "32"), &tests) == Tri::False);
    CHECK(mem::contains(R("(add 32 tmp1)", "68"), R("(add 64 tmp1)", "36")) == Tri::True);
    CHECK(mem::contains(R("(add 32 tmp1)", "68"), R("(add 64 tmp1)", "37")) == Tri::False);
}

// What the tests of a path say is gathered once for the questions asked of one place,
// and the answers remembered: the same whatever was asked before them.
TEST_CASE("r12 places: the tests of a path answer alike whatever was asked before") {
    Fixture fx;
    const char* const words[] = {"tmp1",
                                 "(add 32 tmp1 tmp2)",
                                 "(add 353 tmp1 tmp2)",
                                 "(add 352 tmp1 tmp2)",
                                 "(add 64 tmp1 tmp2 (mul 32 tmp4))",
                                 "(add 32 tmp1 tmp2 (mul 32 tmp3))",
                                 "(add tmp1 (returndatasize 1))",
                                 "(add tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1))))",
                                 "(add 31 tmp1 (returndatasize 1))"};
    alg::Facts f;
    for (const char* t : {"(le tmp2 0xffffffffffffffff)", "(iszero (slt (add (returndatasize 1) (mul -1 tmp2)) 352))", "(le tmp3 0xffffffffffffffff)",
                          "(iszero (gt (add 32 tmp1 tmp2 (mul 32 tmp3)) (add tmp1 (returndatasize 1))))", "(lt tmp4 tmp3)"})
        f = f.with_cond(V(t));
    std::vector<std::pair<Value, Value>> asked;
    for (const char* a : words)
        for (const char* b : words) asked.push_back({V(a), V(b)});
    // each on its own
    std::vector<bool> alone;
    for (const auto& [a, b] : asked) {
        cx().clear_caches();
        alone.push_back(alg::follows_le(a, b, V("tmp1"), f));
    }
    CHECK(std::count(alone.begin(), alone.end(), true) > 12);
    CHECK(std::count(alone.begin(), alone.end(), false) > 12);
    // one after the other, forwards, backwards, and again (a floor among the facts says
    // nothing here)
    for (const bool back : {false, true}) {
        cx().clear_caches();
        for (u32 twice = 0; twice < 2; ++twice)
            for (usize k = 0; k < asked.size(); ++k) {
                const usize i = back ? asked.size() - 1 - k : k;
                const alg::Facts g = twice ? f.with_floor(V("tmp1"), V("128")) : f;
                CHECK(alg::follows_le(asked[i].first, asked[i].second, V("tmp1"), g) == alone[i]);
            }
    }
}
