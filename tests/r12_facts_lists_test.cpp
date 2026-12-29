// The facts of a path as two lists, the floors (alg::FactKind::Floor) apart
// from the rest (algebra/facts.hpp; review round 12, package 1): whatever is
// done to them, they are what two plain lists changed the same way are; the
// conditions of one with the floors of another cost nothing; and their
// identity is the same where their facts are, in the same order, and not
// else - what every memo keyed by it relies on.
#include <algorithm>
#include <vector>

#include "algebra/facts.hpp"
#include "simplify/floor.hpp"
#include "r8_support.hpp"

using namespace pan;
using namespace r8;
using alg::Fact, alg::FactKind, alg::Facts;

namespace {

// the same facts as plain lists, the oldest first
struct Plain {
    std::vector<Fact> rest, floors;

    static void erase(std::vector<Fact>& v, auto&& gone) { std::erase_if(v, gone); }
    void with_cond(Value c) { rest.push_back(Fact{FactKind::Cond, c, {}, alg::iszero(c)}); }
    void with_bits(Value x, i64 n) { rest.push_back(Fact{FactKind::VarBits, x, Value::small(n), {}}); }
    void without_floor(Value key) {
        erase(floors, [&](const Fact& f) { return f.a == key; });
    }
    void with_floor(Value key, Value floor) {
        const auto same = std::find_if(floors.begin(), floors.end(), [&](const Fact& f) { return f.a == key; });
        if (same != floors.end() && same->b == floor) return;  // (where it is)
        without_floor(key);
        if (!floor.nil() && floor != Value::small(0)) floors.push_back(Fact{FactKind::Floor, key, floor, {}});
    }
    void forget_flags(u8 flags) {
        erase(rest, [&](const Fact& f) { return f.a.has_flags(flags); });
        erase(floors, [&](const Fact& f) { return f.b.has_flags(flags); });
    }
};

std::vector<Fact> facts_of(const Facts& f) {
    SmallVec<Fact, 32> v;
    f.to_vector(v);
    return {v.begin(), v.end()};
}

bool same_facts(const Facts& f, const Plain& p) {
    std::vector<Fact> all = p.rest;
    all.insert(all.end(), p.floors.begin(), p.floors.end());
    return facts_of(f) == all;
}

}  // namespace

TEST_CASE("r12 facts: two lists changed as two plain lists are") {
    Fixture fx;
    const std::vector<Value> conds{V("(lt (calldataload 4) 100)"), V("(lt tmp1 (mem (range 64 32)))"), V("(eq (storage 256 0 1) tmp2)"),
                                   V("(iszero tmp3)"), V("(le tmp2 1000)"), V("(lt (mem (range tmp1 32)) 4096)"), V("(lt tmp3 (calldataload 36))")};
    const std::vector<Value> keys{V("64"), V("0"), V("tmp1"), V("tmp2"), V("tmp3"), V("(mem (range tmp1 32))")};
    const std::vector<Value> floors{V("128"), V("160"), V("tmp4"), V("(add 32 tmp4)"), V("(mem (range 64 32))"), V("(add 96 (storage 256 0 2))"), V("0"), Value()};
    u64 s = 7;
    const auto next = [&](usize n) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return usize((s >> 33) % n);
    };
    // (a few of them kept, each changed further from one of the others)
    std::vector<std::pair<Facts, Plain>> all(12);
    usize longest = 0;
    for (int step = 0; step < 6000; ++step) {
        auto [f, p] = all[next(all.size())];
        switch (next(9)) {
            case 0:
            case 1: {
                const Value c = conds[next(conds.size())];
                f = f.with(c, true);
                p.with_cond(c);
                break;
            }
            case 2:
            case 3:
            case 4: {
                const Value k = keys[next(keys.size())], v = floors[next(floors.size())];
                f = f.with_floor(k, v);
                p.with_floor(k, v);
                break;
            }
            case 5: {
                const Value k = keys[next(keys.size())];
                f = f.without_floor(k);
                p.without_floor(k);
                break;
            }
            case 6: {
                const u8 flags = next(2) ? F_MEM : F_STORAGE;
                f = f.forget_flags(flags);
                p.forget_flags(flags);
                break;
            }
            case 7: {
                // (the conditions of one with the floors of another)
                const auto& [of, op] = all[next(all.size())];
                f = f.with_floors_of(of);
                p.floors = op.floors;
                REQUIRE(f.without_floors().size() == p.rest.size());
                break;
            }
            default: {
                const Value c = conds[next(conds.size())];
                f = f.kept_if([&](const Fact& x) { return x.a != c && x.a != keys[2]; });
                Plain::erase(p.rest, [&](const Fact& x) { return x.a == c || x.a == keys[2]; });
                Plain::erase(p.floors, [&](const Fact& x) { return x.a == keys[2]; });
                break;
            }
        }
        if (p.rest.size() > 12) f = Facts{}, p = Plain{};
        REQUIRE(same_facts(f, p));
        CHECK(f.size() == p.rest.size() + p.floors.size());
        CHECK(f.empty() == (f.size() == 0));
        CHECK(f.any_floor() == !p.floors.empty());
        CHECK(f.floors_only() == (p.rest.empty() && !p.floors.empty()));
        for (const Value k : keys) {
            const auto at = std::find_if(p.floors.begin(), p.floors.end(), [&](const Fact& x) { return x.a == k; });
            CHECK(f.floor_of(k) == (at == p.floors.end() ? Value() : at->b));
        }
        // (the bounds of the conditions with them)
        usize bounds = 0;
        f.each_bound([&](Value, Value, Value) { ++bounds; });
        CHECK(f.any_bound() == (bounds > 0));
        // (the same facts made again are those facts; others aren't)
        const std::vector<Fact> v = facts_of(f);
        const Facts again = Facts::from(std::span<const Fact>(v));
        CHECK(again == f);
        CHECK(again.identity() == f.identity());
        for (const auto& [of, op] : all) {
            const bool same = facts_of(of) == v;
            CHECK((of.identity() == f.identity()) == same);
            CHECK((of == f) == same);
        }
        CHECK((f.identity() == 0) == f.empty());
        longest = std::max(longest, v.size());
        all[next(all.size())] = {f, p};
    }
    CHECK(longest > 10);
}

// A write of memory at a known place: the floors of the words it may change
// go, and those made of what memory held; the others and the conditions stay,
// what is written is known.
TEST_CASE("r12 facts: a write takes the floors it may change and no other") {
    Fixture fx;
    const Facts f = Facts{}.with_fresh().with(V("(lt tmp1 100)"), true).with_floor(64, V("128")).with_floor(V("tmp1"), V("160"))
                        .with_floor(0, V("32")).with_floor(V("tmp2"), V("(add 32 (mem (range 64 32)))"));
    const Facts r = f.write_memory(V("64"), V("32"), V("256"));
    CHECK(r.floor_of(V("0")) == V("32"));
    CHECK(r.floor_of(V("tmp1")) == V("160"));
    CHECK(r.floor_of(V("64")).nil());
    CHECK(r.read_memory(V("64")) == V("256"));
    CHECK(r.is_known(V("(lt tmp1 100)")) == Tri::True);
    CHECK(f.without_memory() == Facts{}.with(V("(lt tmp1 100)"), true));
}

// What a line leaves (simplify/floor.hpp kept_conditions): the conditions it
// may not change, whatever the floors beside them - which stay.
TEST_CASE("r12 facts: the conditions a line leaves, with the floors there") {
    Fixture fx;
    const Value line = V("(setmem (range 64 32) (sized 32 256))");
    const Facts conds = Facts{}.with(V("(lt (mem (range 64 32)) 4096)"), true).with(V("(lt tmp1 100)"), true);
    const Facts kept = Facts{}.with(V("(lt tmp1 100)"), true);
    const Facts one = conds.with_floor(64, V("128")), two = conds.with_floor(V("tmp1"), V("160"));
    CHECK(simplify::kept_conditions(conds, line) == kept);
    CHECK(simplify::kept_conditions(one, line) == kept.with_floor(64, V("128")));
    CHECK(simplify::kept_conditions(two, line) == kept.with_floor(V("tmp1"), V("160")));
    CHECK(simplify::floors_from(kept, two) == kept.with_floor(V("tmp1"), V("160")));
    CHECK(simplify::floors_from(two, conds) == conds);
}
