// Round 12, package 2: the length of a fixed array that only loops of a number
// of turns read (src/storage/turns.cpp). c00159's name(): Vyper's copy of a
// string's slots - `i = 0; while True: .. stor[4 + i] ..; if i + 1 != 2: i = i +
// 1, continue; break` - whose counter was a word of memory, now a variable of
// the loop: the words from the slot 4 on are an array, and one of two words.
// Every case run by the trace machine, raw and rewritten, on storage worlds.
#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "output/print.hpp"
#include "storage/internal.hpp"
#include "storage/storage.hpp"

using namespace pan;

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

// a world of random storage words (small ones in odd worlds: a loop's
// counter ends) and calldata
class World final : public exec::SimpleHost {
public:
    World(u64 seed, u32 selector) : seed_(seed) {
        calldata = {u8(selector >> 24), u8(selector >> 16), u8(selector >> 8), u8(selector)};
        for (int i = 0; i < 4; ++i) {
            u8 w[32];
            Word256::of(0x1234567 * u64(i + 1) + seed).to_be(w);
            calldata.insert(calldata.end(), w, w + 32);
        }
        call_env.caller = Word256{{0xaaaabbbbccccddddull + seed, 0x1111, 0x22, 0}};
    }
    Word256 initial(const Word256& slot) override {
        u8 buf[32];
        slot.to_be(buf);
        Word256 h = exec::keccak256(std::span<const u8>(buf, 32));
        h.limb[0] ^= seed_;
        return seed_ & 1 ? Word256::of(h.limb[0] & 7) : h;
    }

private:
    u64 seed_;
};

bool same_effects(exec::SimpleHost& a, exec::SimpleHost& b) {
    auto events = [](const exec::SimpleHost& h) {
        std::vector<exec::SimpleHost::Effect> e;
        for (const auto& x : h.effects)
            if (!std::holds_alternative<exec::SimpleHost::Sstore>(x)) e.push_back(x);
        return e;
    };
    if (events(a) != events(b)) return false;
    for (const auto* h : {&a, &b})
        for (const auto& [slot, value] : h->storage) {
            (void)value;
            if (a.sload(slot) != b.sload(slot)) return false;
        }
    return true;
}

FunctionInfo fn(u32 selector, std::string_view trace) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = selector;
    f.entry.selector = selector;
    f.trace = V(trace);
    return f;
}

struct Analysed {
    std::vector<FunctionInfo> before, after;
    std::shared_ptr<const StorageLayout> layout;
};

Analysed analyse(std::vector<FunctionInfo> fns) {
    Analysed a;
    a.before = fns;
    a.after = fns;
    ContractShared shared;
    std::vector<FunctionInfo> internals;
    a.layout = storage::analyse(a.after, internals, shared);
    return a;
}

// every function, raw and rewritten, the same in 8 worlds
void same_runs(const Analysed& a) {
    REQUIRE(a.before.size() == a.after.size());
    for (usize i = 0; i < a.before.size(); ++i) {
        exec::Program p0, p1;
        p0.functions = a.before;
        p1.functions = a.after;
        p1.layout = a.layout.get();
        exec::Machine m0(p0), m1(p1);
        for (u64 seed = 0; seed < 8; ++seed) {
            World w0(seed, a.before[i].selector), w1(seed, a.before[i].selector);
            const exec::Outcome o0 = m0.run(w0, a.before[i]);
            const exec::Outcome o1 = m1.run(w1, a.after[i]);
            INFO("function ", i, " seed ", seed, ": ", dump(a.after[i].trace), " / ", o0.note, " / ", o1.note);
            CHECK(o1.status != exec::Status::Bug);
            CHECK(o0.status == o1.status);
            CHECK(o0.data == o1.data);
            CHECK(same_effects(w0, w1));
        }
    }
}

bool has(Value v, Value part) {
    if (v == part) return true;
    for (Value c : v.children())
        if (has(c, part)) return true;
    return false;
}

// the declarations, a line each
std::string declared(const StorageLayout& l) {
    output::detail::Out o(false);
    output::detail::storage_block(o, output::detail::contract_names(&l, nullptr, nullptr));
    return o.s;
}

// a loop that copies words of the storage from `slot` on into memory: what it
// starts with, its test, what it does before it leaves
std::string copy_loop(const std::string& first, const std::string& test, const std::string& step, const std::string& slot = "4") {
    return "(while " + test + " {(setmem (range (add 256 (mul 32 tmp1)) 32) (sized 32 (storage 256 0 (add " + slot + " tmp1)))) " + step +
           "} loopid1 {(setvar tmp1 " + first + ")})";
}
const std::string next = "(continue loopid1 {(setvar tmp1 (add 1 tmp1))})";
const std::string end = " (return (mem (range 256 160)))}";

std::string layout_of(const std::string& line, const std::string& before = "") {
    const Analysed a = analyse({fn(0x01010101, "{" + before + line + end)});
    same_runs(a);
    return declared(*a.layout);
}

}  // namespace

TEST_CASE("r12 storage turns: an array only a loop of a number of turns reads has as many words") {
    Fixture f;
    const std::string five = "def storage:\n  stor4 is uint256[5] at storage 4\n\n";
    const std::string none = "def storage:\n  stor4 is fixed array of uint256 at storage 4\n\n";
    // left by a test of the next index, whichever way it is written
    CHECK(layout_of(copy_loop("0", "1", "(if (eq 5 (add 1 tmp1)) {(break loopid1)} {" + next + "})")) == five);
    CHECK(layout_of(copy_loop("0", "1", "(if (iszero (eq (add 1 tmp1) 5)) {" + next + "} {(break loopid1)})")) == five);
    CHECK(layout_of(copy_loop("0", "1", "(if (lt (add 1 tmp1) 5) {" + next + "} {(break loopid1)})")) == five);
    CHECK(layout_of(copy_loop("0", "1", "(if (gt tmp1 3) {(break loopid1)} {" + next + "})")) == five);
    // by the loop's own test: below 5 in the body
    CHECK(layout_of(copy_loop("0", "(lt tmp1 5)", next)) == five);
    CHECK(layout_of(copy_loop("0", "(iszero (eq tmp1 5))", next)) == five);
    CHECK(layout_of(copy_loop("2", "(iszero (eq tmp1 5))", next)) == five);
    // a word read by its number, one of those of the loop
    CHECK(layout_of(copy_loop("0", "(lt tmp1 5)", next), "(setmem (range 0 32) (sized 32 (storage 256 0 4)))") == five);
}

TEST_CASE("r12 storage turns: no length where the loop's turns say none, or another line reads more") {
    Fixture f;
    const std::string none = "def storage:\n  stor4 is fixed array of uint256 at storage 4\n\n";
    // the length is a word of the storage's, of the calldata's
    CHECK(layout_of(copy_loop("0", "(lt tmp1 (and 7 (calldataload 4)))", next)) == none);
    // it starts past the end: 6, 7... are not 5
    CHECK(layout_of(copy_loop("6", "1", "(if (gt tmp1 7) {(break loopid1)} {(if (eq 5 tmp1) {(break loopid1)} {" + next + "})})")) !=
          "def storage:\n  stor4 is uint256[5] at storage 4\n\n");
    // the body moves the counter itself; a turn steps by two past an end of its own
    CHECK(layout_of(copy_loop("0", "(lt tmp1 5)", "(setvar tmp1 (add 1 tmp1)) (setmem (range 0 32) (sized 32 (storage 256 0 (add 4 tmp1)))) (continue "
                                             "loopid1 {})")) == none);
    // read once more past the loop, where the counter is 5
    CHECK(layout_of(copy_loop("0", "(lt tmp1 5)", next) + " (setmem (range 0 32) (sized 32 (storage 256 0 (add 4 tmp1))))") == none);
    // another loop goes on past them, to a word of the calldata
    CHECK(layout_of(copy_loop("0", "(lt tmp1 5)", next) + " " + copy_loop("0", "(lt tmp1 (and 7 (calldataload 4)))", next)) == none);
}

TEST_CASE("r12 storage turns: two loops over one array, the longest; the checks of the indexes first") {
    Fixture f;
    const std::string one = copy_loop("0", "(lt tmp1 2)", next), two = copy_loop("0", "(lt tmp1 5)", next);
    const Analysed a = analyse({fn(0x01010101, "{" + one + end), fn(0x02020202, "{" + two + end)});
    CHECK(declared(*a.layout) == "def storage:\n  stor4 is uint256[5] at storage 4\n\n");
    same_runs(a);
    // an index checked below 8: the array's length
    const Analysed b = analyse({fn(0x01010101, "{" + one + end),
                                fn(0x02020202, "{(if (lt (calldataload 4) 8) {(return (sized 32 (storage 256 0 (add 4 (calldataload 4)))))} {(revert (data))})}")});
    CHECK(declared(*b.layout) == "def storage:\n  stor4 is uint256[8] at storage 4\n\n");
    same_runs(b);
}
