// Round 6, package 34: a condition of hashes of constant bytes is decided by
// their values (simplify/conds.cpp hashes_valued). Review c00985 computes its
// ERC-7201 bases at run time, `keccak256(abi.encode(uint256(keccak256(id)) -
// 1)) & ~0xff` with a checked `- 1`: the hash of the string the code stores
// is a known word, never 0, and the check `h - 1 > h` never fails - but kept,
// lot 8 made it `SafeMath.sub(sha3('ondo.issuer.storage'), 1)` in each of the
// slots that read the base, 12 characters each (redeem 4 -> 6 long lines).
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
namespace S = pan::simplify;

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

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8((seed * 2654435761u + i * 40503u) >> 7);
        call_env.caller = Word256::of(0x1234);
    }
};

bool same_runs(Value t, Value u, int n = 16) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        exec::Outcome a = m.run(w1, fn, t);
        exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value conds(const std::string& text) {
    Value t = V(text.c_str());
    Value u = S::cleanup_conds(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

usize ifs_of(Value v) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is(Op::IF) ? 1 : 0;
    for (Value a : v.args()) n += ifs_of(a);
    return n;
}

// the ERC-7201 base of the namespace id: (keccak(id) - 1) hashed, its low byte
// cleared, the subtraction checked (Panic(0x11) where keccak(id) == 0)
std::string checked_base(const std::string& h) {
    return "(if (gt (add -1 " + h + ") " + h + ") {(revert None)} {}) (store 256 0 (and (sha3 (sized 32 (add -1 " + h +
           "))) " + "0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff00) 7) (stop)";
}

}  // namespace

TEST_CASE("r6 hashes: a check of the hash of constant bytes is decided by its value (c00985's namespace bases)") {
    Fixture fx;
    SUBCASE("keccak('ondo.issuer.storage') - 1 doesn't underflow: no check left") {
        Value u = conds("{" + checked_base("(sha3 b\"ondo.issuer.storage\")") + "}");
        CHECK_MESSAGE(ifs_of(u) == 0, dump_trace(u));
    }
    SUBCASE("the hash of a word and of words made of numbers: decided too") {
        Value u = conds("{" + checked_base("(sha3 (sized 32 5) (sized 32 0x1234))") + "}");
        CHECK_MESSAGE(ifs_of(u) == 0, dump_trace(u));
        u = conds("{(if (eq (sha3 (sized 32 5)) 0x036b6384b5eca791c62761152d0c79bb0604c104a5fb6f4eb0703f3154bb3db0) "
                  "{(store 256 0 1 1)} {(store 256 0 1 2)}) (stop)}");
        CHECK_MESSAGE(ifs_of(u) == 0, dump_trace(u));
        CHECK_MESSAGE(u[0] == V("(store 256 0 1 1)"), dump_trace(u));
    }
    SUBCASE("a hash of what the call gives is no constant: the check stays") {
        Value u = conds("{" + checked_base("(sha3 (sized 32 (calldataload 4)))") + "}");
        CHECK_MESSAGE(ifs_of(u) == 1, dump_trace(u));
    }
    SUBCASE("a condition with another read: the hash's value alone decides nothing") {
        Value u = conds("{(if (gt (sha3 b\"ondo.issuer.storage\") (calldataload 4)) {(revert None)} {}) (stop)}");
        CHECK_MESSAGE(ifs_of(u) == 1, dump_trace(u));
    }
}
