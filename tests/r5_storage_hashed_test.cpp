// Round 5, package 07: the slots a compiler hashed in advance - keccak(c . p)
// folded into a constant, c a constant of the contract and p a slot it
// names - read as the element c of the mapping at p (storage/hashed.cpp),
// the same variable as the mapping's other accesses (the review's c00847
// `stor9F87` = poolIds[WETH], c00774's ten `storXXXX` = hasRole[ROLE],
// c00951's `storE7BF` = `stor204[1]`); the rewritten traces run as the raw
// ones.
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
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

Word256 keccak(std::initializer_list<Word256> words) {
    std::vector<u8> buf;
    for (const Word256& w : words) {
        u8 b[32];
        w.to_be(b);
        buf.insert(buf.end(), b, b + 32);
    }
    return exec::keccak256(buf);
}

std::string hex(const Word256& w) {
    static const char* d = "0123456789abcdef";
    u8 b[32];
    w.to_be(b);
    std::string s = "0x";
    for (u8 x : b) {
        s += d[x >> 4];
        s += d[x & 15];
    }
    return s;
}

Word256 word(std::string_view h) {
    std::vector<u8> b;
    for (usize i = 2; i + 1 < h.size(); i += 2) {
        auto v = [](char c) { return u8(c <= '9' ? c - '0' : c - 'a' + 10); };
        b.push_back(u8(v(h[i]) << 4 | v(h[i + 1])));
    }
    return Word256::from_be(b);
}

// random storage words, calldata words from the seed
class World final : public exec::SimpleHost {
public:
    World(u64 seed, u32 selector) : seed_(seed) {
        calldata = {u8(selector >> 24), u8(selector >> 16), u8(selector >> 8), u8(selector)};
        for (u64 i = 0; i < 4; ++i) {
            u8 w[32];
            Word256{{hash_mix(seed * 31 + i), hash_mix(i), 0, 0}}.to_be(w);
            calldata.insert(calldata.end(), w, w + 32);
        }
        call_env.caller = Word256{{0xaaaabbbbccccddddull + seed, 0x1111, 0x22, 0}};
    }
    Word256 initial(const Word256& slot) override {
        u8 buf[32];
        slot.to_be(buf);
        Word256 h = exec::keccak256(std::span<const u8>(buf, 32));
        h.limb[0] ^= seed_;
        return h;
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

FunctionInfo fn(u32 selector, const std::string& trace) {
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

Analysed analyse(std::vector<FunctionInfo> fns, std::span<const u8> code = {}) {
    Analysed a;
    a.before = fns;
    a.after = fns;
    ContractShared shared;
    shared.code = code;
    std::vector<FunctionInfo> internals;
    a.layout = storage::analyse(a.after, internals, shared);
    return a;
}

// every function, raw and rewritten, the same in 6 worlds
void same_runs(const Analysed& a) {
    for (usize i = 0; i < a.before.size(); ++i) {
        exec::Program p0, p1;
        p0.functions = a.before;
        p1.functions = a.after;
        p1.layout = a.layout.get();
        exec::Machine m0(p0), m1(p1);
        for (u64 seed = 0; seed < 6; ++seed) {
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

// the slots of the layout's variables
bool var_at(const StorageLayout& l, const Word256& slot) {
    for (const StorageVar& v : l.vars)
        if (v.slot == slot) return true;
    return false;
}

const Word256 WETH = word("0x7ceb23fd6bc0add59e62ac25578270cff1b9f619");
// OpenZeppelin's AccessControl namespace (ERC-7201): the roles' mapping at its base
const Word256 ROLES = word("0x02dd7bc7dec4dceedda775e58dd541e08a116c6c53815c0bd028192f7b626800");
const Word256 ROLE = word("0xc23292b191d95d2a7dd94fc6436eb44338fda9e1307d9394fd27c28157c1b33c");

}  // namespace

TEST_CASE("r5 storage hashed: the contract's own table - keccak(key . slot), keccak(slot), a member's offset") {
    Fixture f;
    using storage::detail::OwnHashes;
    const Word256 s70 = Word256::of(70), big = word("0x52c63247e1f47db19d5ce0460030c497f067ca4cebf71ba98eeadabe20bace03");
    const Word256 t1 = keccak({WETH, s70}), t2 = add(keccak({ROLE, ROLES}), Word256::of(1)),
                  t3 = add(keccak({big}), Word256::of(5)), far = add(keccak({WETH, s70}), Word256::of(65536)),
                  vy = keccak({s70, WETH}), none = word("0x9f87a4216483719c1b95fcb67154cb8d225be5628205d3014abd2d784453661d");
    const std::vector<Word256> keys{Word256::of(1), WETH, ROLE}, slots{s70, ROLES}, data{big, s70};
    const OwnHashes sol({t1, t2, t3, far, vy, none}, keys, slots, data);
    CHECK(sol.size() == 4);
    auto h = sol.find(t1);
    REQUIRE(h);
    CHECK(h->slot == s70);
    CHECK(h->key == std::optional<Word256>(WETH));
    CHECK(h->delta == 0);
    CHECK(!h->slot_first);
    h = sol.find(t2);
    REQUIRE(h);
    CHECK(h->slot == ROLES);
    CHECK(h->key == std::optional<Word256>(ROLE));
    CHECK(h->delta == 1);
    h = sol.find(t3);
    REQUIRE(h);
    CHECK(h->slot == big);
    CHECK(!h->key);
    CHECK(h->delta == 5);
    // 2^16 past a hash, a hash of no pair: none
    CHECK(!sol.find(far));
    CHECK(!sol.find(none));
    // the other order, keccak(slot . key) (Vyper's, Solady's): found as such - each hash is read in its own order
    h = sol.find(vy);
    REQUIRE(h);
    CHECK(h->slot == s70);
    CHECK(h->key == std::optional<Word256>(WETH));
    CHECK(h->slot_first);
    // a slot the contract reads or writes itself holds no mapping: keccak(0 . K) is the key 0 of a mapping
    // at K (c00943: the owner at slot 0), not the key K of one at slot 0 - not found slot first there
    const Word256 zero = Word256::of(0), K = keccak({Word256::of(1), Word256::of(13)});
    const Word256 z = keccak({zero, K});
    const std::vector<Word256> zslots{zero, Word256::of(13)}, zkeys{Word256::of(1), K}, none_plain, plain{zero};
    CHECK(OwnHashes({z}, zkeys, zslots, zslots, {}, none_plain).find(z));
    CHECK(!OwnHashes({z}, zkeys, zslots, zslots, {}, plain).find(z));
}

TEST_CASE("r5 storage hashed: a slot hashed in advance is the mapping's element - one variable, run the same") {
    Fixture f;
    const Word256 t70 = keccak({WETH, Word256::of(70)}), t71 = keccak({WETH, Word256::of(71)}),
                  t72 = add(keccak({WETH, Word256::of(72)}), Word256::of(1)), tr = keccak({ROLE, ROLES}),
                  t204 = keccak({Word256::of(1), Word256::of(204)});
    const std::string key4 = "(sized 32 (mask_shl 160 0 0 (calldataload 4)))", key36 = "(sized 32 (calldataload 36))";
    std::vector<FunctionInfo> fns{
        // a mapping at 70 (past the table's 64 slots), its key a param...
        fn(0x01010101, "{(return (sized 32 (storage 256 0 (sha3 " + key4 + " (sized 32 70)))))}"),
        // ... and at the constant WETH, hashed in advance; WETH a constant of the code
        fn(0x02020202, "{(store 256 0 " + hex(t70) + " (calldataload 4)) (stop)}"),
        fn(0x03030303, "{(return (sized 32 " + hex(WETH) + "))}"),
        // a mapping of mappings at 71: its element WETH hashed in advance, the next key at runtime
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 " + key36 + " (sized 32 (sha3 " + key4 + " (sized 32 71)))))))}"),
        fn(0x05050505, "{(store 256 0 (sha3 (sized 32 caller) (sized 32 " + hex(t71) + ")) 1) (stop)}"),
        // a mapping of structs at 72: the member 1 of the element WETH
        fn(0x06060606, "{(return (data (sized 32 (storage 256 0 (sha3 " + key4 + " (sized 32 72)))) (sized 32 (storage 256 0 "
                       "(add 1 (sha3 " + key4 + " (sized 32 72)))))))}"),
        fn(0x07070707, "{(return (sized 32 (storage 256 0 " + hex(t72) + ")))}"),
        // the roles of a namespace (c00774): hasRole(role, account), and a role
        // checked at its slot hashed in advance - the role in the revert's data
        fn(0x91d14854, "{(return (sized 32 (storage 8 0 (sha3 " + key36 + " (sized 32 (sha3 (sized 32 (calldataload 4)) (sized 32 " +
                           hex(ROLES) + ")))))))}"),
        fn(0x08080808, "{(if (storage 8 0 (sha3 (sized 32 caller) (sized 32 " + hex(tr) + "))) {(stop)} {(revert (data (sized 32 "
                       "caller) (sized 32 " + hex(ROLE) + ")))})}"),
        // keccak(1 . 204) read as a whole, the same slot written at runtime (c00951)
        fn(0x09090909, "{(if (storage 256 0 " + hex(t204) + ") {(revert None)} {(store 256 0 (sha3 (sized 32 1) (sized 32 204)) "
                       "(calldataload 4)) (stop)})}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    // no variable at a hash: the mappings only
    for (const Word256& t : {t70, t71, t72, tr, t204}) CHECK(!var_at(l, t));
    for (const u64 s : {70, 71, 72, 204}) CHECK(var_at(l, Word256::of(s)));
    CHECK(var_at(l, ROLES));
    REQUIRE(l.vars.size() == 5);
    // vars by slot: 70, 71, 72, 204, the roles
    const Value weth = WETH.to_value();
    CHECK(has(a.after[1].trace, mk(Op::SET, mk(Op::ST, Value::small(256), mk(Op::SI, V("(sv stor0)"), weth), Value::small(256)),
                                   V("(calldataload 4)"))));
    CHECK(has(a.after[4].trace, mk(Op::ST, Value::small(256), mk(Op::SI, mk(Op::SI, V("(sv stor1)"), weth), V("caller")),
                                   Value::small(256))));
    CHECK(has(a.after[6].trace, V("(sf (si (sv stor2) " + hex(WETH) + ") 256)")));
    CHECK(has(a.after[8].trace, mk(Op::SI, mk(Op::SI, V("(sv stor4)"), ROLE.to_value()), V("caller"))));
    CHECK(has(a.after[9].trace, V("(si (sv stor3) 1)")));
    same_runs(a);
}

TEST_CASE("r5 storage hashed: the data of an array at a slot past 2^32, and a key among the code's PUSH constants") {
    Fixture f;
    // an array at a namespace's member (a constant slot): its length, its
    // element 3 and element i at its data hashed in advance
    const Word256 ns = word("0x52c63247e1f47db19d5ce0460030c497f067ca4cebf71ba98eeadabe20bace03"), d = keccak({ns});
    // a mapping at 80 whose key is a constant only the code pushes (PUSH20 WETH)
    const Word256 t80 = keccak({WETH, Word256::of(80)});
    std::vector<u8> code{0x73};
    {
        u8 b[32];
        WETH.to_be(b);
        code.insert(code.end(), b + 12, b + 32);
        code.push_back(0x00);
    }
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 256 0 " + hex(ns) + ")))}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 " + hex(add(d, Word256::of(3))) + ")))}"),
        fn(0x03030303, "{(if (lt (calldataload 4) (storage 256 0 " + hex(ns) + ")) {(return (sized 32 (storage 256 0 (add " +
                           hex(d) + " (calldataload 4)))))} {(revert None)})}"),
        fn(0x04040404, "{(return (sized 32 (storage 256 0 (sha3 (sized 32 (calldataload 4)) (sized 32 80)))))}"),
        fn(0x05050505, "{(store 256 0 " + hex(t80) + " 7) (stop)}"),
    };
    const Analysed a = analyse(fns, code);
    const StorageLayout& l = *a.layout;
    CHECK(!var_at(l, d));
    CHECK(!var_at(l, add(d, Word256::of(3))));
    CHECK(!var_at(l, t80));
    REQUIRE(l.vars.size() == 2);
    // vars: 80, then the array at ns
    CHECK(l.types[l.vars[1].type].kind == StorageType::Kind::Array);
    CHECK(has(a.after[1].trace, V("(si (sv stor1) 3)")));
    CHECK(has(a.after[2].trace, V("(si (sv stor1) (calldataload 4))")));
    CHECK(has(a.after[4].trace, mk(Op::SI, V("(sv stor0)"), WETH.to_value())));
    same_runs(a);
    // without the code, WETH is no constant of the contract: the slot stays itself
    const Analysed b = analyse(fns);
    CHECK(var_at(*b.layout, t80));
    same_runs(b);
    // (r12) a constant the code keeps past its end and copies to memory (c01060's
    // role ids): CODECOPY(0, 8, 32), the key at 8 - no key at an offset nothing copies
    std::vector<u8> data{0x60, 0x20, 0x60, 0x08, 0x60, 0x00, 0x39, 0x00};
    data.resize(40);
    WETH.to_be(data.data() + 8);
    const Analysed c = analyse(fns, data);
    CHECK(!var_at(*c.layout, t80));
    same_runs(c);
    data[6] = 0x50;  // (POP)
    CHECK(var_at(*analyse(fns, data).layout, t80));
}

TEST_CASE("r5 storage hashed: an element a member of which holds a mapping - the mapping's, every member") {
    Fixture f;
    // c00945 (and the role sets of AccessControlEnumerable): a mapping of
    // structs at 9, its element at a constant address hashed in advance -
    // the member 0's fields read and written there, the member 1 a mapping
    // read at runtime keys through the constant plus 1: stor9[addr], and
    // stor9[addr].field_256[key] (round 12: a struct's type has its members
    // that are mappings; the element stayed the slots it is, member 0 too,
    // while no form read a mapping through a member)
    const Word256 addr = word("0xffffffffffffffffffffffffffffffffffffffff"), t9 = keccak({addr, Word256::of(9)}),
                  t9m = add(t9, Word256::of(1)), t9w = keccak({WETH, Word256::of(9)});
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (data (sized 32 (storage 8 0 (sha3 (sized 32 (calldataload 4)) (sized 32 9)))) (sized 32 " +
                           hex(addr) + ") (sized 32 " + hex(WETH) + ")))}"),
        fn(0x02020202, "{(store 8 0 " + hex(t9) + " 1) (store 8 8 " + hex(t9) + " 0) (stop)}"),
        fn(0x03030303, "{(return (sized 32 (storage 8 8 " + hex(t9) + ")))}"),
        fn(0x04040404, "{(if (storage 8 0 (sha3 (sized 32 (calldataload 4)) (sized 32 " + hex(t9m) + "))) {(revert None)} {(store "
                       "8 0 (sha3 (sized 32 (calldataload 4)) (sized 32 " + hex(t9m) + ")) 1) (stop)})}"),
        fn(0x05050505, "{(store 8 0 " + hex(t9w) + " 1) (stop)}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    CHECK(!var_at(l, t9));
    CHECK(!var_at(l, t9m));
    CHECK(!var_at(l, t9w));
    CHECK(has(a.after[2].trace, mk(Op::SF, mk(Op::SI, V("(sv stor0)"), addr.to_value()), Value::small(8))));
    CHECK(has(a.after[3].trace, mk(Op::SI, mk(Op::SF, mk(Op::SI, V("(sv stor0)"), addr.to_value()), Value::small(256)), V("(calldataload 4)"))));
    CHECK(has(a.after[4].trace, mk(Op::SI, V("(sv stor0)"), WETH.to_value())));
    same_runs(a);
}

TEST_CASE("r5 storage hashed: an array at an element hashed in advance, its data too, stays its slots") {
    Fixture f;
    // AccessControlEnumerable's member list of a constant role (the npm
    // corpus' repo_Contract471): the set's array at keccak(ROLE . base), its
    // length read there and its words at keccak of that (both folded); the
    // roles' mapping of arrays at base read at runtime keys. Read as
    // m[ROLE].length, the 32 bytes of the key would print at every read of
    // the length (an ABI encoding's lines repeat it): the slot stays itself
    const Word256 base = word("0xc1f6fe24621ce81ec5827caf0253cadb74709b061630e6b55e82371705932000"),
                  e = keccak({ROLE, base}), d = keccak({e});
    std::vector<FunctionInfo> fns{
        fn(0x01010101, "{(return (sized 32 (storage 256 0 (add (calldataload 36) (sha3 (sized 32 (sha3 (sized 32 (calldataload "
                       "4)) (sized 32 " + hex(base) + "))))))))}"),
        fn(0x02020202, "{(return (sized 32 (storage 256 0 " + hex(e) + ")))}"),
        fn(0x03030303, "{(if (lt (calldataload 4) (storage 256 0 " + hex(e) + ")) {(return (sized 32 (storage 256 0 (add " + hex(d) +
                           " (calldataload 4)))))} {(revert None)})}"),
        fn(0x04040404, "{(return (sized 32 " + hex(ROLE) + "))}"),
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    CHECK(var_at(l, base));
    CHECK(var_at(l, e));
    CHECK(!has(a.after[1].trace, ROLE.to_value()));
    CHECK(!has(a.after[2].trace, ROLE.to_value()));
    same_runs(a);
}
