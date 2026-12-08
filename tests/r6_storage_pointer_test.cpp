// Round 6, package 32: a storage pointer the function is reached with - a
// library's `ReserveData storage reserve` param, a mapping passed by its
// slot, a loop stepping from a slot the calldata gives, the caller's address
// as the base of a region (c00964) - used as a slot: p + k. The storage
// analysis read k + p as the element p of a fixed array at slot k (paths.cpp:
// "a slot computed from a param: the element of an array at 0"): `def
// storage` declared arrays the contract hasn't at slots 0..8
// (aave311_FlashLoanLogic's stor0..stor8, BorrowLogic's `stor0 is fixed array
// of mapping of struct of 10 slots`). The place p points at it is: its
// accesses printed from the pointer - stor[p + k], a mapping at the pointer
// stor[p][key] (an element of a place of no type, hashed key first),
// stor[p][key].field_N - and nothing declared at k. Every case run by the
// trace machine, raw and rewritten, on storage worlds (the same ends, the
// same writes); the forms' text run by text_check's interpreter.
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
#include "output/output.hpp"
#include "storage/storage.hpp"
#include "validate/text_check.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"

#include "validate_test_util.hpp"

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

// a world of random storage words (small ones in odd worlds) and calldata of
// four words - small ones: slots, counts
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

// a function of four params, the calldata's words (param0 .. param3)
FunctionInfo fn(u32 selector, std::string_view trace) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = selector;
    f.entry.selector = selector;
    for (u32 k = 0; k < 4; ++k) {
        ParamInfo p;
        p.calldata_offset = 4 + 32 * k;
        f.params.push_back(p);
    }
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
            CHECK(o0.status != exec::Status::Bug);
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

bool has_op(Value v, Op op) {
    if (v.is(op)) return true;
    for (Value c : v.children())
        if (has_op(c, op)) return true;
    return false;
}

}  // namespace

TEST_CASE("r6 storage pointer: a struct at a pointer param - its members from the pointer, no array at their offsets") {
    Fixture f;
    // aave311_FlashLoanLogic's executeFlashLoanSimple(ReserveData storage
    // reserve, ..): the reserve's slot is param0, its members at param0 + k -
    // the configuration's bits, liquidityIndex / currentLiquidityRate (two
    // uint128 of slot 1), lastUpdateTimestamp (40 bits at the bit 128 of
    // slot 3), aTokenAddress (slot 4), accruedToTreasury (slot 8). The head
    // declared `stor0 .. stor8 is fixed array of ... at storage 0 .. 8` and
    // printed stor4[_param1], stor1[_param1].field_128
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(return (data (sized 32 (storage 256 0 param0)) (sized 32 (storage 128 0 (add 1 param0)))"
           " (sized 32 (storage 128 128 (add 1 param0))) (sized 32 (storage 160 0 (add 4 param0)))"
           " (sized 32 (storage 40 128 (add 3 param0)))))}"),
        fn(0x02020202,
           "{(store 128 0 (add 8 param0) (calldataload 36)) (store 40 128 (add 3 param0) timestamp)"
           " (store 1 60 param0 1) (stop)}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace), " / ", dump(a.after[1].trace));
    // nothing declared: no variable at 0 .. 8
    CHECK(a.layout->vars.empty());
    // the members as the slots they are, from the pointer
    CHECK(has(a.after[0].trace, V("(st 256 (sr param0) 256)")));
    CHECK(has(a.after[0].trace, V("(st 128 (sr (add 1 param0)) 256)")));
    CHECK(has(a.after[0].trace, V("(st 128 (sf (sr (add 1 param0)) 128) 128)")));
    CHECK(has(a.after[0].trace, V("(st 160 (sr (add 4 param0)) 256)")));
    CHECK(has(a.after[0].trace, V("(st 40 (sf (sr (add 3 param0)) 128) 128)")));
    CHECK(has(a.after[1].trace, V("(set (st 128 (sr (add 8 param0)) 256) (calldataload 36))")));
    CHECK(has(a.after[1].trace, V("(set (st 40 (sf (sr (add 3 param0)) 128) 128) timestamp)")));
    for (const FunctionInfo& fi : a.after) CHECK(!has_op(fi.trace, Op::SV));
    same_runs(a);
}

TEST_CASE("r6 storage pointer: mappings passed by their slot - stor[p][key], the members of their elements") {
    Fixture f;
    // executeFlashLoan(reservesData, reservesList, ..) / EModeLogic: the
    // mappings are params - reservesList[i] at keccak(i . param1),
    // reservesData[asset] at keccak(asset . param0), its members at + k, a
    // mapping of mappings at param1 + 2. The head: `stor0 is fixed array of
    // mapping of struct of 10 slots at storage 0`, stor0[_param1][asset]
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(setvar tmp1 (storage 160 0 (sha3 (sized 32 (calldataload 68)) (sized 32 param1))))"
           " (return (data (sized 32 (storage 160 0 (add 4 (sha3 (sized 32 tmp1) (sized 32 param0)))))"
           " (sized 32 (storage 40 128 (add 3 (sha3 (sized 32 caller) (sized 32 param0)))))"
           " (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 100)) (sized 32 (sha3 (sized 32 caller)"
           " (sized 32 (add 2 param1)))))))))}"),
        fn(0x02020202, "{(store 8 0 (sha3 (sized 32 caller) (sized 32 param0)) (calldataload 100)) (stop)}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace), " / ", dump(a.after[1].trace));
    CHECK(a.layout->vars.empty());
    CHECK(has(a.after[0].trace, V("(st 160 (si (sr param1) (calldataload 68)) 256)")));
    // aTokenAddress, member 4: .field_1024
    CHECK(has(a.after[0].trace, V("(st 160 (sf (si (sr param0) tmp1) 1024) 256)")));
    // member 3's bits 128 on: .field_896
    CHECK(has(a.after[0].trace, V("(st 40 (sf (si (sr param0) caller) 896) 128)")));
    CHECK(has(a.after[0].trace, V("(st 256 (si (si (sr (add 2 param1)) caller) (calldataload 100)) 256)")));
    CHECK(has(a.after[1].trace, V("(set (st 8 (si (sr param0) caller) 256) (calldataload 100))")));
    same_runs(a);
}

TEST_CASE("r6 storage pointer: a loop stepping from a slot the calldata gives, a slot read from the calldata") {
    Fixture f;
    // uniswa410_Loadable's extsload(slot), extsload(start, n), extsload(slots):
    // sload(param0), sload(start + i) through a variable stepping from the
    // param, sload(slots[i]) - the head's `stor0 / stor1 is fixed array of
    // uint256 at storage 0 / 1`
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 256 0 param0)))}"),
        fn(0x02020202,
           "{(while (lt loop2 (mask_shl 3 0 0 (calldataload 36))) {(store 256 0 (add 1 loop1) loop2)"
           " (continue loopid1 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add 1 loop2))})}"
           " loopid1 {(setvar loop1 param0) (setvar loop2 0)}) (stop)}"),
        fn(0x03030303, "{(return (sized 32 (storage 256 0 (calldataload 68))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[1].trace));
    CHECK(a.layout->vars.empty());
    CHECK(has(a.after[0].trace, V("(st 256 (sr param0) 256)")));
    CHECK(has(a.after[1].trace, V("(set (st 256 (sr (add 1 loop1)) 256) loop2)")));
    CHECK(has(a.after[2].trace, V("(st 256 (sr (calldataload 68)) 256)")));
    same_runs(a);
}

TEST_CASE("r6 storage pointer: the caller's address as the base of a region - no arrays at the offsets") {
    Fixture f;
    // c00964 (MultiFlowPump): the reserves of the well msg.sender at the slot
    // caller << 96, two regions after it at + 32 and + 64 read at an offset
    // the code computes - the head's `stor32 / stor64 is fixed array of
    // uint256 at storage 32 / 64`
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(return (data (sized 32 (storage 128 0 (add 32 (mul 79228162514264337593543950336 caller))))"
           " (sized 32 (storage 128 128 (add 64 (mul 79228162514264337593543950336 caller) (mask_shl 3 0 0 (calldataload 4)))))"
           " (sized 32 (storage 8 248 (mul 79228162514264337593543950336 caller)))))}"),
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[0].trace));
    CHECK(a.layout->vars.empty());
    CHECK(!has_op(a.after[0].trace, Op::SV));
    same_runs(a);
}

TEST_CASE("r6 storage pointer: what is no pointer the function is given stays as it was") {
    Fixture f;
    // an index the code checks (the fixed array at 10), a param as a key (the
    // mapping at 3), a variable at 0 beside a pointer's access, a pointer
    // stepping from a hash (an array's data: no input)
    std::vector<FunctionInfo> fns{
        fn(0x01010101,
           "{(if (lt param0 4) {(return (sized 32 (storage 256 0 (add 10 param0))))} {(revert None)})}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 param0) (sized 32 3)))))}"),
        fn(0x03030303, "{(return (data (sized 32 (storage 256 0 0)) (sized 32 (storage 256 0 (add 1 param1)))))}"),
    };
    const Analysed a = analyse(fns);
    bool fixed10 = false, mapping3 = false, value0 = false, at1 = false;
    for (const StorageVar& v : a.layout->vars) {
        const StorageType& t = a.layout->types[v.type];
        if (v.slot == Word256::of(10)) fixed10 = t.kind == StorageType::Kind::Fixed && t.length == std::optional<u64>(4);
        if (v.slot == Word256::of(3)) mapping3 = t.kind == StorageType::Kind::Mapping;
        if (v.slot == Word256::of(0)) value0 = t.kind == StorageType::Kind::Value;
        if (v.slot == Word256::of(1)) at1 = true;
    }
    CHECK(fixed10);
    CHECK(mapping3);
    CHECK(value0);
    CHECK(!at1);
    CHECK(has(a.after[2].trace, V("(st 256 (sr (add 1 param1)) 256)")));
    same_runs(a);
}

TEST_CASE("r6 storage pointer: an element of a place of no type - the machine, the printer and the text agree") {
    Fixture f;
    // the forms written by hand against the raw accesses: stor[p][caller] =
    // 7, uint8(stor[p][cd[36]].field_520) read, stor[p + 1][caller][cd[68]]
    std::vector<FunctionInfo> raw{
        fn(0x01010101,
           "{(store 256 0 (sha3 (sized 32 caller) (sized 32 param0)) 7)"
           " (return (data (sized 32 (storage 8 8 (add 2 (sha3 (sized 32 (calldataload 36)) (sized 32 param0)))))"
           " (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 68)) (sized 32 (sha3 (sized 32 caller)"
           " (sized 32 (add 1 param0)))))))))}"),
    };
    std::vector<FunctionInfo> forms{
        fn(0x01010101,
           "{(set (st 256 (si (sr param0) caller) 256) 7)"
           " (return (data (sized 32 (st 8 (sf (si (sr param0) (calldataload 36)) 520) 248))"
           " (sized 32 (st 256 (si (si (sr (add 1 param0)) caller) (calldataload 68)) 256))))}"),
    };
    Analysed a;
    a.before = raw;
    a.after = forms;
    a.layout = std::make_shared<const StorageLayout>();
    same_runs(a);
    // printed from the pointer: stor[_param1][caller].field_1024
    const output::TraceContext c{&forms[0], nullptr, false, a.layout.get(), nullptr};
    CHECK(output::print_exp(V("(st 160 (sf (si (sr param0) caller) 1024) 256)"), c) ==
          "address(stor[_param1][caller].field_1024)");
    CHECK(output::print_exp(V("(st 256 (si (sr (add 3 param0)) param1) 256)"), c) == "stor[_param1 + 3][_param2]");
    // the text: an index of stor[s] (or of a member of it) hashes key first
    using namespace validate;
    using namespace validate::text;
    Program program = parse(
        "def set(uint256 p, uint256 v): # not payable\n"
        "  stor[p][caller] = v\n"
        "  uint8(stor[p + 3][v].field_520) = 5\n"
        "  stor[p][caller].field_768[v] = 9\n"
        "\n"
        "def get(uint256 p): # not payable\n"
        "  return stor[p][caller], uint8(stor[p + 3][7].field_520)\n");
    for (const auto& e : program.errors) MESSAGE(e);
    CHECK(program.errors.empty());
    Interpreter interp(program);
    SeededWorld world{WorldConfig{.random = false}};
    State state{world, world.contract_address(), Bytes{0x00}};
    CallContext cc;
    cc.caller = world.actors().front();
    cc.origin = cc.caller;
    auto call = [&](std::string_view sig, std::initializer_list<Word> args) {
        const auto sel = selector_of(sig);
        cc.calldata.clear();
        for (int i = 3; i >= 0; --i) cc.calldata.push_back(static_cast<std::uint8_t>(sel >> (8 * i)));
        for (const auto& w : args) append_word(cc.calldata, w);
        return interp.run(state, cc);
    };
    auto words = [](std::initializer_list<Word> ws) {
        Bytes out;
        for (const auto& w : ws) append_word(out, w);
        return out;
    };
    const Word p = 0x5000, v = 7;
    const auto set = call("set(uint256,uint256)", {p, v});
    CHECK(set.end.status == Status::stop);
    const Word e0 = keccak256(words({cc.caller, p}));
    CHECK(set.storage_diff.at(e0) == v);
    const Word e3 = keccak256(words({v, p + 3}));
    CHECK(set.storage_diff.at(e3 + 2) == Word{5} << 8);  // bit 520: slot 2, bit 8
    CHECK(set.storage_diff.at(keccak256(words({v, e0 + 3}))) == 9);
    const auto get = call("get(uint256)", {p});
    CHECK(get.end.status == Status::return_);
    CHECK(get.end.data == words({v, 5}));
}
