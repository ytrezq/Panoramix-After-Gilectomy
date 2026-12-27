// The memory pass' report (mem/why.hpp): what took from a state what it knew
// of some bytes, noted while the report is on and only then, deciding nothing.
#include <doctest/doctest.h>

#include <memory>
#include <optional>

#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/value.hpp"
#include "mem/memory.hpp"
#include "mem/why.hpp"

using namespace pan;
using mem::Loss;

namespace {

Value num(i64 n) { return Value::small(n); }
Value rng(Value p, i64 n) { return mem::make_range(p, num(n)); }
Value tmp(u32 k) { return Value::name(NameKind::TMP, k); }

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

struct On {
    On() { mem::why_flags().on = true; }
    ~On() { mem::why_flags() = mem::WhyFlags{}; }
};

const mem::Lost* last(const mem::MemState& st, Value range, bool& whole) { return st.lost().last(range, nullptr, whole); }

}  // namespace

TEST_CASE_FIXTURE(Fixture, "memwhy: the cause of each loss, the last one first")
{
    On on;
    bool whole = false;
    mem::MemState st;
    const Value w = rng(num(128), 32), p = rng(tmp(1), 32);
    st.write(w, num(5));
    CHECK(last(st, w, whole) == nullptr);
    // a write through a pointer nothing places: it may overlap the word
    st.write(p, num(7));
    REQUIRE(last(st, w, whole) != nullptr);
    CHECK(last(st, w, whole)->why == Loss::Overlap);
    CHECK(last(st, w, whole)->by == p);
    CHECK(whole);
    CHECK_FALSE(st.read_word(w).has_value());
    // a part of it asked for: the word's loss
    CHECK(last(st, rng(num(140), 20), whole)->why == Loss::Overlap);
    CHECK(whole);
    // the variable of a place set again; everything forgotten
    st.write(p, num(9));
    st.forget_name(tmp(1));
    CHECK(last(st, p, whole)->why == Loss::Name);
    st.write(w, num(6));
    st.clear();
    CHECK(last(st, w, whole)->why == Loss::Clear);
}

TEST_CASE_FIXTURE(Fixture, "memwhy: two paths meeting, a value each or one path only")
{
    On on;
    bool whole = false;
    mem::MemState a;
    a.write(rng(num(0), 32), num(1));
    mem::MemState b = a;
    a.write(rng(num(64), 32), num(160));
    b.write(rng(num(64), 32), num(192));
    b.write(rng(num(96), 32), num(3));
    a.meet(b);
    CHECK(last(a, rng(num(64), 32), whole)->why == Loss::JoinValues);
    CHECK(last(a, rng(num(96), 32), whole)->why == Loss::JoinPath);
    CHECK(last(a, rng(num(0), 32), whole) == nullptr);
    CHECK(a.read_word(rng(num(0), 32)).has_value());
}

TEST_CASE_FIXTURE(Fixture, "memwhy: off, nothing is noted and nothing is decided otherwise")
{
    auto run = [] {
        mem::MemState st;
        st.write(rng(num(128), 32), num(5));
        st.write(rng(num(160), 32), num(6));
        st.write(rng(tmp(1), 32), num(7));
        st.write(rng(num(224), 32), num(8));
        return st;
    };
    const mem::MemState off = run();
    bool whole = false;
    CHECK(last(off, rng(num(128), 32), whole) == nullptr);
    On on;
    const mem::MemState with = run();
    REQUIRE(off.pieces().size() == with.pieces().size());
    for (usize i = 0; i < off.pieces().size(); ++i) {
        CHECK(off.pieces()[i].range == with.pieces()[i].range);
        CHECK(off.pieces()[i].value == with.pieces()[i].value);
    }
}

TEST_CASE_FIXTURE(Fixture, "memwhy: a log joined with the losses after the two paths parted, once")
{
    On on;
    mem::LossLog a;
    a.add(rng(num(0), 32), num(1), Value(), Loss::Clear);
    mem::LossLog b = a;
    b.add(rng(num(32), 32), num(2), Value(), Loss::State);
    a.join(b);
    bool whole = false;
    CHECK(a.last(rng(num(0), 32), nullptr, whole)->why == Loss::Clear);
    CHECK(a.last(rng(num(32), 32), nullptr, whole)->why == Loss::State);
    // some of the bytes only
    CHECK(a.last(rng(num(40), 64), nullptr, whole)->why == Loss::State);
    CHECK_FALSE(whole);
}
