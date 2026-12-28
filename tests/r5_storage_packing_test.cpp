// Round 5, package 09 (storage: packed slots): the packed storage the review
// of tranche 2 found unsplit - a packed array's elements read and written as
// masks and shifts of the slot (c00683's uint32[]), a field updated in place
// written as whole-slot arithmetic (c00634's `- 2^128 * x`), a flag or-ed into
// a field (c00943), a constant cut at its zero bytes (c00929), a struct's word
// read as an array's `.length` (c00799) - each form checked by execution: the
// trace machine runs the line as the bytecode made it and as split, on storage
// and calldata of random words, and the storage must agree; and the storage
// analysis' layout and forms, the rewritten traces run against the raw ones.
#include <doctest/doctest.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "mem/memory.hpp"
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

Value S(i64 x) { return Value::small(x); }
Value add_of(std::initializer_list<Value> xs) { return alg::add(std::span<const Value>(xs.begin(), xs.size())); }
Value or_of(std::initializer_list<Value> xs) { return alg::bor(std::span<const Value>(xs.begin(), xs.size())); }
std::string D(Value v) { return v.nil() ? std::string("NIL") : dump(v); }
std::string DV(std::span<const Value> vs) {
    std::string s = "[";
    for (Value v : vs) s += (s.size() > 1 ? " " : "") + dump(v);
    return s + "]";
}

// splitmix64
struct Rng {
    u64 s;
    u64 next() {
        u64 z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    u64 below(u64 n) { return next() % n; }
};

// every slot a random word (small ones in odd worlds: carries, zero fields),
// the calldata random words (small ones too)
class World final : public exec::SimpleHost {
public:
    explicit World(u64 seed) : seed_(seed) {
        Rng rng{seed * 7919 + 1};
        calldata = {0, 0, 0, 1};
        for (int i = 0; i < 6; ++i) {
            Word256 w;
            for (u64& l : w.limb) l = rng.next();
            if (seed % 3 == 1) w = Word256::of(rng.below(64));
            u8 b[32];
            w.to_be(b);
            calldata.insert(calldata.end(), b, b + 32);
        }
        call_env.caller = Word256{{0xaaaabbbbccccddddull + seed, 0x1111, 0x22, 0}};
    }
    Word256 initial(const Word256& slot) override {
        u8 buf[32];
        slot.to_be(buf);
        Word256 h = exec::keccak256(std::span<const u8>(buf, 32));
        h.limb[0] ^= seed_;
        if (seed_ % 4 == 2) h.limb[3] = h.limb[2] = 0;
        return h;
    }

private:
    u64 seed_;
};

std::vector<FunctionInfo> one_function(Value trace) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    fn.selector = 1;
    fn.entry.selector = 1;
    fn.trace = trace;
    return {fn};
}

// the storage two hosts end with, slot by slot (their initial words where unwritten)
bool same_storage(exec::SimpleHost& a, exec::SimpleHost& b) {
    for (const auto* h : {&a, &b})
        for (const auto& [slot, value] : h->storage) {
            (void)value;
            if (a.sload(slot) != b.sload(slot)) return false;
        }
    return true;
}

// the lines `before` and `after` (each ended by STOP) do the same to the
// storage, in worlds of every kind
void same_stores(std::span<const Value> before, std::span<const Value> after) {
    auto program = [](std::span<const Value> lines) {
        SmallVec<Value, 8> ls;
        for (Value l : lines) ls.push_back(l);
        ls.push_back(mk(Op::STOP));
        return one_function(mk_trace(ls.span()));
    };
    const std::vector<FunctionInfo> f0 = program(before), f1 = program(after);
    exec::Program p0, p1;
    p0.functions = f0;
    p1.functions = f1;
    exec::Machine m0(p0), m1(p1);
    for (u64 seed = 0; seed < 24; ++seed) {
        World w0(seed), w1(seed);
        const exec::Outcome o0 = m0.run(w0, f0[0]);
        const exec::Outcome o1 = m1.run(w1, f1[0]);
        INFO("seed ", seed, ": ", DV(before), " / ", DV(after), " / ", o0.note, " / ", o1.note);
        CHECK(o0.status == exec::Status::Stop);
        CHECK(o0.status == o1.status);
        CHECK(same_storage(w0, w1));
    }
}

void same_stores(Value before, std::span<const Value> after) {
    const Value one[1] = {before};
    same_stores(std::span<const Value>(one, 1), after);
}

// uint32[] at 10: element j's word at keccak(10) + j / 8, its bits at
// 32 * (j % 8) - j below 32 (a field of the calldata), the words random
Value element_slot(Value j) { return alg::add(V("(sha3 (sized 32 10))"), alg::mask(253, 3, -3, j)); }
Value element_byte(Value j) { return alg::mask(3, 0, 2, j); }  // 4 * (j % 8)
Value element_read(Value j) {
    const Value o = alg::mask(3, 0, 5, j);
    return alg::mask(S(32), o, alg::mul(S(-1), o), mk(Op::STORAGE, S(256), S(0), element_slot(j)));
}

}  // namespace

TEST_CASE("r5 packing: a field at an offset computed at runtime moved to the bit 0 has the field's bits at most") {
    Fixture fx;
    const Value i = alg::mask(5, 0, 0, V("(calldataload 4)"));
    const Value off = alg::mask(3, 0, 5, i);  // 32 * (i % 8)
    const Value word = V("(storage 256 0 (sha3 (sized 32 10)))");
    CHECK(alg::max_bits(alg::mask(S(32), off, alg::mul(S(-1), off), word)) == 32);
    CHECK(alg::max_bits(alg::mask(S(8), off, alg::mul(S(-1), off), word)) == 8);
    // not moved to the bit 0: no bound
    CHECK(alg::max_bits(alg::mask(S(32), off, S(0), word)) == 256);
    CHECK(alg::max_bits(alg::mask(S(32), off, off, word)) == 256);
    // every offset - in the word, past it, below 0, past +-4096 (read as
    // +-4096) - leaves no bit above the field's size
    Rng rng{17};
    for (int k = 0; k < 2000; ++k) {
        Word256 x, o;
        for (u64& l : x.limb) l = rng.next();
        switch (k % 5) {
            case 0: o = Word256::of(rng.below(256)); break;
            case 1: o = Word256::of(256 + rng.below(5000)); break;
            case 2: o = pan::sub(Word256{}, Word256::of(1 + rng.below(300))); break;
            case 3: o = pan::sub(Word256{}, Word256::of(4000 + rng.below(9000))); break;
            default:
                for (u64& l : o.limb) l = rng.next();
        }
        const u64 size = 1 + rng.below(256);
        const Word256 r = alg::mask_shl_word(Word256::of(size), o, pan::sub(Word256{}, o), x);
        INFO("size ", size, " off ", o.limb[0]);
        CHECK(!(size < 256 && !pan::shr(Word256::of(size), r).is_zero()));
    }
}

TEST_CASE("r5 packing: an element of a packed array moved or cleared at a byte computed at runtime - a store of the element") {
    Fixture fx;
    const Value i = alg::mask(5, 0, 0, V("(calldataload 4)")), j = alg::mask(5, 0, 0, V("(calldataload 36)"));
    const Value stor = mk(Op::STORAGE, S(256), S(0), element_slot(i));
    const Value p = alg::exp(S(256), element_byte(i));
    const Value keep = alg::band(alg::bnot(alg::mul(S(0xffffffff), p)), stor);
    // arr[i] = arr[j]: the element read at a runtime offset, put at another
    const Value moved = mk(Op::STORE, S(256), S(0), element_slot(i), alg::bor(alg::mul(p, element_read(j)), keep));
    // arr.pop() / delete arr[i]: the element's bits cleared, the others kept
    const Value cleared = mk(Op::STORE, S(256), S(0), element_slot(i), keep);
    const auto m = mem::byte_field_store(moved);
    REQUIRE(m);
    CHECK(D(*m) == D(mk(Op::STORE, S(32), alg::mul(S(8), element_byte(i)), element_slot(i), element_read(j))));
    const auto c = mem::byte_field_store(cleared);
    REQUIRE(c);
    CHECK(D(*c) == D(mk(Op::STORE, S(32), alg::mul(S(8), element_byte(i)), element_slot(i), S(0))));
    // split_store takes them so
    CHECK(DV(mem::split_store(moved).span()) == DV(std::span<const Value>(&*m, 1)));
    CHECK(DV(mem::split_store(cleared).span()) == DV(std::span<const Value>(&*c, 1)));
    same_stores(moved, std::span<const Value>(&*m, 1));
    same_stores(cleared, std::span<const Value>(&*c, 1));
    // a mask past the word at some byte: not an element's (the bits past 256 lost)
    const Value wide = alg::exp(S(256), alg::mask(5, 0, 0, V("(calldataload 4)")));
    CHECK(!mem::byte_field_store(mk(Op::STORE, S(256), S(0), S(3),
                                    alg::band(alg::bnot(alg::mul(S(0xffffffff), wide)), V("(storage 256 0 3)")))));
}

TEST_CASE("r5 packing: whole-slot writes of fields updated in place, of flags or-ed into a field - stores of the fields") {
    Fixture fx;
    const Value slot = S(207);
    const Value stor = mk(Op::STORAGE, S(256), S(0), slot);
    const Value x = V("(calldataload 4)"), y = V("(calldataload 36)");
    // totalValueInLp -= x, the high uint128: (hi - x) << 128 | lo, the shift
    // distributed over the difference (c00634)
    const Value sub_hi =
        mk(Op::STORE, S(256), S(0), slot,
           alg::bor(alg::add(alg::mul(alg::sub(S(0), EvmInt::pow2(128).value()), x), alg::mask(128, 128, 0, stor)),
                    alg::mask(128, 0, 0, stor)));
    auto a = mem::split_store(sub_hi);
    CHECK(DV(a.span()) ==
          DV(std::span<const Value>(
              std::vector<Value>{mk(Op::STORE, S(128), S(128), slot, alg::add(alg::mask(128, 128, -128, stor), alg::mul(S(-1), x)))})));
    same_stores(sub_hi, a.span());
    // x * y - 3 added to the uint80 at 176, the low 176 bits kept
    const Value add_top = mk(Op::STORE, S(256), S(0), slot,
                             alg::bor(add_of({alg::mul(EvmInt::pow2(176).value(), alg::mul(x, y)), alg::mask(80, 176, 0, stor),
                                               alg::mul(S(-3), EvmInt::pow2(176).value())}),
                                      alg::mask(176, 0, 0, stor)));
    auto b = mem::split_store(add_top);
    REQUIRE(b.size() == 1);
    CHECK(b[0][0] == S(80));
    CHECK(b[0][1] == S(176));
    same_stores(add_top, b.span());
    // flags |= 8 in the byte at 240, the bits around kept (c00943)
    const Value flag = mk(Op::STORE, S(256), S(0), S(4),
                          or_of({alg::mask(16, 240, 0, V("(storage 256 0 4)")), alg::mask(240, 0, 0, V("(storage 256 0 4)")),
                                    alg::mul(S(8), EvmInt::pow2(240).value())}));
    auto c = mem::split_store(flag);
    CHECK(DV(c.span()) == DV(std::span<const Value>(std::vector<Value>{mk(
                              Op::STORE, S(8), S(240), S(4), alg::bor(alg::mask(8, 240, -240, V("(storage 256 0 4)")), S(8)))})));
    same_stores(flag, c.span());
    // the same with a field written beside the flag (the byte at 232)
    const Value flag2 = mk(Op::STORE, S(256), S(0), S(4),
                           or_of({alg::mask(16, 240, 0, V("(storage 256 0 4)")), alg::mask(8, 0, 232, y),
                                     alg::mask(232, 0, 0, V("(storage 256 0 4)")), alg::mul(S(4), EvmInt::pow2(240).value())}));
    auto d = mem::split_store(flag2);
    CHECK(d.size() == 2);
    same_stores(flag2, d.span());
    // the slot written as it is (every field its own bits): the word read
    // stored back - one line, no field written
    const Value same = mk(Op::STORE, S(256), S(0), slot, alg::bor(alg::mask(128, 0, 0, stor), alg::mask(128, 128, 0, stor)));
    const Value back = mk(Op::STORE, S(256), S(0), slot, stor);
    CHECK(DV(mem::split_store(same).span()) == DV(std::span<const Value>(&back, 1)));
    CHECK(DV(mem::split_store(back).span()) == DV(std::span<const Value>(&back, 1)));
    same_stores(same, std::span<const Value>(&back, 1));
    // two terms' bits or-ed: not split
    const Value two = mk(Op::STORE, S(256), S(0), slot, alg::bor(alg::mask(128, 128, 0, stor), alg::mask(136, 0, 120, x)));
    CHECK(DV(mem::split_store(two).span()) == DV(std::span<const Value>(&two, 1)));
    // memory words keep their split (a constant over a field: none)
    CHECK(!mem::split_word(alg::bor(alg::mask(16, 240, 0, x), alg::mul(S(8), EvmInt::pow2(240).value()))));
}

TEST_CASE("r5 packing: random whole-slot writes - kept fields, sums of shifted terms, constants over fields - split as they run") {
    Fixture fx;
    const Value slot = S(9);
    const Value stor = mk(Op::STORAGE, S(256), S(0), slot);
    Rng rng{4243};
    int split = 0, checked = 0;
    for (int round = 0; round < 400; ++round) {
        SmallVec<Value, 8> terms;
        i64 pos = 0;
        while (pos < 256) {
            const i64 size = 8 * (1 + i64(rng.below(u64(std::min<i64>(12, (256 - pos) / 8)))));
            if (pos + size > 256) break;
            const Value cd = mk(Op::CALLDATALOAD, S(i64(4 + 32 * rng.below(6))));
            switch (rng.below(6)) {
                case 0:
                case 1: terms.push_back(alg::mask(size, pos, 0, stor)); break;  // kept
                case 2: terms.push_back(alg::mask(size, 0, pos, cd)); break;    // written
                case 3:
                    // updated in place up to the word's end: (f + d) << pos, distributed
                    if (pos > 0) {
                        terms.push_back(add_of({alg::mask(256 - pos, pos, 0, stor),
                                            alg::mul(EvmInt::pow2(u64(pos)).value(), alg::mul(S(i64(rng.below(9)) - 4), cd))}));
                        pos = 256;
                        continue;
                    }
                    break;
                case 4: {
                    // a constant somewhere in this field, the field kept
                    terms.push_back(alg::mask(size, pos, 0, stor));
                    const u64 bit = u64(pos) + rng.below(u64(size));
                    terms.push_back(EvmInt::pow2(bit).value());
                    break;
                }
                default: break;
            }
            pos += size;
        }
        if (terms.size() < 2) continue;
        const Value l = mk(Op::STORE, S(256), S(0), slot, alg::bor(terms.span()));
        if (!l[3].is(Op::OR)) continue;
        const auto s = mem::split_store(l);
        if (!(s.size() == 1 && s[0] == l)) ++split;
        same_stores(l, s.span());
        ++checked;
    }
    CHECK(checked > 200);
    CHECK(split > 100);
}

namespace {

// the storage analysis of some functions, and the runs of the rewritten
// traces against the raw ones (the same ends, the same storage)
struct Analysed {
    std::vector<FunctionInfo> before, after;
    std::shared_ptr<const StorageLayout> layout;
};

Analysed analyse(std::vector<std::pair<u32, Value>> fns) {
    Analysed a;
    for (const auto& [sel, trace] : fns) {
        FunctionInfo f;
        f.kind = FunctionInfo::Kind::Selector;
        f.selector = sel;
        f.entry.selector = sel;
        f.trace = trace;
        a.before.push_back(f);
    }
    a.after = a.before;
    ContractShared shared;
    std::vector<FunctionInfo> internals;
    a.layout = storage::analyse(a.after, internals, shared);
    return a;
}

void same_runs(const Analysed& a) {
    for (usize i = 0; i < a.before.size(); ++i) {
        exec::Program p0, p1;
        p0.functions = a.before;
        p1.functions = a.after;
        p1.layout = a.layout.get();
        exec::Machine m0(p0), m1(p1);
        for (u64 seed = 0; seed < 12; ++seed) {
            World w0(seed), w1(seed);
            const u32 sel = a.before[i].selector;
            for (auto* w : {&w0, &w1}) w->calldata[0] = u8(sel >> 24), w->calldata[1] = u8(sel >> 16), w->calldata[2] = u8(sel >> 8), w->calldata[3] = u8(sel);
            const exec::Outcome o0 = m0.run(w0, a.before[i]);
            const exec::Outcome o1 = m1.run(w1, a.after[i]);
            INFO("function ", i, " seed ", seed, ": ", dump(a.after[i].trace), " / ", o0.note, " / ", o1.note);
            CHECK(o1.status != exec::Status::Bug);
            CHECK(o0.status == o1.status);
            CHECK(o0.data == o1.data);
            CHECK(same_storage(w0, w1));
        }
    }
}

bool has(Value v, Value part) {
    if (v == part) return true;
    for (Value c : v.children())
        if (has(c, part)) return true;
    return false;
}

const StorageVar* var_at(const StorageLayout& l, u64 slot, u16 off = 0) {
    for (const StorageVar& v : l.vars)
        if (v.slot == Word256::of(slot) && v.off == off) return &v;
    return nullptr;
}

}  // namespace

TEST_CASE("r5 packing: a packed array whose slots are also read and written whole - an array of its elements (c00683)") {
    Fixture fx;
    const Value i = alg::mask(5, 0, 0, V("(calldataload 4)"));
    const Value j = alg::mask(5, 0, 0, V("(calldataload 36)"));
    const Value t = alg::mask(2, 0, 0, V("(calldataload 68)"));
    std::vector<std::pair<u32, Value>> fns{
        // creditPositions[i], its index checked against the length
        {0x01010101, mk_trace({mk(Op::IF, alg::cmp(Op::LT, i, V("(storage 256 0 10)")),
                                  mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), element_read(i)))}),
                                  mk_trace({mk(Op::REVERT, None)}))})},
        // creditPositions[i] = x (at a runtime offset), creditPositions[j] cleared
        {0x02020202, mk_trace({mk(Op::STORE, S(32), alg::mask(3, 0, 5, i), element_slot(i), V("(mask_shl 32 0 0 (calldataload 100))")),
                               mk(Op::STORE, S(32), alg::mask(3, 0, 5, j), element_slot(j), S(0)), mk(Op::STOP)})},
        // the array copied as words (a getter's loop: whole words of its slots)
        {0x03030303, mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), mk(Op::STORAGE, S(256), S(0), alg::add(V("(sha3 (sized 32 10))"), t))))})},
        // a whole word of its slots written (a store no split made an element's)
        {0x04040404, mk_trace({mk(Op::STORE, S(256), S(0), alg::add(V("(sha3 (sized 32 10))"), t), V("(calldataload 100)")), mk(Op::STOP)})},
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    const StorageVar* v = var_at(l, 10);
    REQUIRE(v);
    const StorageType& T = l.types[v->type];
    CHECK(T.kind == StorageType::Kind::Array);
    CHECK(l.types[T.elem].kind == StorageType::Kind::Value);
    CHECK(l.types[T.elem].width == 32);
    CHECK(l.packed_width(T.elem) == 32);
    // the elements as elements, the words those of its data (r12: `stor10.words[t]`; raw before)
    const Value sv = mk(Op::SV, Value::name(NameKind::STORVAR, u32(v - l.vars.data())));
    CHECK(has(a.after[0].trace, mk(Op::ST, S(32), mk(Op::SI, sv, i), S(32))));
    CHECK(has(a.after[1].trace, mk(Op::SET, mk(Op::ST, S(32), mk(Op::SI, sv, i), S(32)), V("(mask_shl 32 0 0 (calldataload 100))"))));
    CHECK(has(a.after[1].trace, mk(Op::SET, mk(Op::ST, S(32), mk(Op::SI, sv, j), S(32)), S(0))));
    CHECK(has(a.after[2].trace, mk(Op::ST, S(256), mk(Op::SW, sv, t), S(256))));
    same_runs(a);

    // without an element at a runtime offset, the words keep the array of words
    std::vector<std::pair<u32, Value>> words{
        {0x01010101, mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), V("(storage 32 32 (sha3 (sized 32 10)))")))})},
        fns[2],
        fns[3],
    };
    const Analysed b = analyse(words);
    const StorageVar* w = var_at(*b.layout, 10);
    REQUIRE(w);
    CHECK(b.layout->packed_width(b.layout->types[w->type].elem) == 256);
    same_runs(b);
}

TEST_CASE("r5 packing: an array's slot written at bits past the bit 0 is a word of fields - .field_0, not .length (c00799)") {
    Fixture fx;
    const Value i = alg::mask(8, 0, 0, V("(calldataload 4)"));
    std::vector<std::pair<u32, Value>> fns{
        // two uint16 fields in the word at 5 (startIndex, endIndex) - the
        // word at 5 is also an array's length: its data at keccak(5) + i
        {0x01010101, mk_trace({mk(Op::RETURN, mk(Op::DATA, mk(Op::SIZED, S(32), V("(storage 16 0 5)")),
                                                  mk(Op::SIZED, S(32), V("(storage 16 16 5)"))))})},
        {0x02020202, mk_trace({mk(Op::STORE, S(16), S(0), S(5), V("(mask_shl 16 0 0 (calldataload 36))")),
                               mk(Op::STORE, S(16), S(16), S(5), V("(mask_shl 16 0 0 (calldataload 68))")), mk(Op::STOP)})},
        {0x03030303, mk_trace({mk(Op::IF, alg::cmp(Op::LT, i, V("(storage 256 0 5)")),
                                  mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), mk(Op::STORAGE, S(256), S(0),
                                                                                   alg::add(V("(sha3 (sized 32 5))"), i))))}),
                                  mk_trace({mk(Op::REVERT, None)}))})},
        // a true array at 6 whose length is also read as uint96 - and read
        // at the bit 128 (no write there: a length still)
        {0x04040404, mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), V("(storage 96 0 6)")))})},
        {0x05050505, mk_trace({mk(Op::IF, alg::cmp(Op::LT, i, V("(storage 256 0 6)")),
                                  mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), mk(Op::STORAGE, S(256), S(0),
                                                                                   alg::add(V("(sha3 (sized 32 6))"), i))))}),
                                  mk_trace({mk(Op::REVERT, None)}))})},
        {0x06060606, mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), V("(storage 128 128 6)")))})},
    };
    const Analysed a = analyse(fns);
    const StorageLayout& l = *a.layout;
    const StorageVar* v5 = var_at(l, 5);
    const StorageVar* v6 = var_at(l, 6);
    REQUIRE(v5);
    REQUIRE(v6);
    CHECK(l.types[v5->type].kind == StorageType::Kind::Array);
    CHECK(l.types[v5->type].fields);
    CHECK(l.types[v6->type].kind == StorageType::Kind::Array);
    CHECK(!l.types[v6->type].fields);
    const Value s5 = mk(Op::SV, Value::name(NameKind::STORVAR, u32(v5 - l.vars.data())));
    const Value s6 = mk(Op::SV, Value::name(NameKind::STORVAR, u32(v6 - l.vars.data())));
    CHECK(has(a.after[0].trace, mk(Op::ST, S(16), mk(Op::SF, s5, S(0)), S(256))));
    CHECK(has(a.after[0].trace, mk(Op::ST, S(16), mk(Op::SF, s5, S(16)), S(240))));
    CHECK(!has(a.after[0].trace, mk(Op::SL, s5)));
    CHECK(has(a.after[1].trace, mk(Op::ST, S(16), mk(Op::SF, s5, S(0)), S(256))));
    CHECK(has(a.after[2].trace, mk(Op::ST, S(256), mk(Op::SL, s5), S(256))));
    CHECK(has(a.after[3].trace, mk(Op::ST, S(96), mk(Op::SL, s6), S(256))));
    same_runs(a);
}

TEST_CASE("r5 packing: a constant cut at its zero bytes, under a key of 32 bytes, regrouped by the fields the word keys show (c00929)") {
    Fixture fx;
    // a mapping of structs at 20: uint32 fields at 32 and 64 of the first
    // word, written under the word key `caller`; under the same key written
    // as 32 bytes (12 zero bytes and an address read from memory), the two
    // set to 10^6 by one store the split cut at the constant's zero byte
    const Value bytes_key = V("(sha3 (sized 12 0) (mem (range 140 20)) (sized 32 20))");
    std::vector<std::pair<u32, Value>> fns{
        {0x01010101, mk_trace({mk(Op::STORE, S(32), S(32), V("(sha3 (sized 32 caller) (sized 32 20))"), V("(mask_shl 32 0 0 (calldataload 4))")),
                               mk(Op::STORE, S(32), S(64), V("(sha3 (sized 32 caller) (sized 32 20))"), V("(mask_shl 32 0 0 (calldataload 36))")),
                               mk(Op::STOP)})},
        {0x02020202, mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), V("(storage 32 64 (sha3 (sized 32 caller) (sized 32 20)))")))})},
        {0x03030303, mk_trace({mk(Op::SETMEM, mem::make_range(S(128), S(32)), mk(Op::SIZED, S(32), V("caller"))),
                               mk(Op::STORE, S(56), S(32), bytes_key, mk_uint(1000000ull * ((1ull << 32) + 1))),
                               mk(Op::STORE, S(8), S(88), bytes_key, S(0)), mk(Op::STOP)})},
    };
    const Analysed a = analyse(fns);
    INFO(dump(a.after[2].trace));
    // the store of the two fields: each 10^6, as wide as the fields are
    bool f32 = false, f64 = false, cut = false;
    std::function<void(Value)> walk = [&](Value x) {
        if (x.is(Op::SET, 2) && x[0].is(Op::ST, 3)) {
            const Value size = x[0][0], at = x[0][1];
            if (size == S(32) && x[1] == S(1000000) && at.is(Op::SF, 2)) {
                if (at[1] == S(32)) f32 = true;
                if (at[1] == S(64)) f64 = true;
            }
            if (size == S(56) || size == S(8)) cut = true;
        }
        for (Value c : x.children()) walk(c);
    };
    walk(a.after[2].trace);
    CHECK(f32);
    CHECK(f64);
    CHECK(!cut);
    same_runs(a);
}

TEST_CASE("r5 packing: a struct's mapping at member 0 or its members - the kind most lines read, however their words' bits were split (c00943)") {
    Fixture fx;
    // mapping(k => struct { mapping(j => uint8) m; uint256 a; uint256 b... })
    // at 13: the words of member 1 read under two keys, the entries of m
    // under three - the members' words read as three fields each, or whole
    auto member = [](Value k) { return alg::add(S(1), mk(Op::SHA3, mk(Op::SIZED, S(32), k), V("(sized 32 13)"))); };
    auto entry = [](Value k, Value j) {
        return mk(Op::SHA3, mk(Op::SIZED, S(32), j), mk(Op::SIZED, S(32), mk(Op::SHA3, mk(Op::SIZED, S(32), k), V("(sized 32 13)"))));
    };
    const Value a = V("(calldataload 4)"), b = V("caller"), j1 = V("(calldataload 36)"), j2 = V("(calldataload 68)");
    auto program = [&](bool fields) {
        std::vector<std::pair<u32, Value>> fns;
        u32 sel = 0x01010101;
        for (Value k : {a, b}) {
            if (fields)
                fns.push_back({sel, mk_trace({mk(Op::RETURN, mk(Op::DATA, mk(Op::SIZED, S(32), mk(Op::STORAGE, S(96), S(0), member(k))),
                                                                mk(Op::SIZED, S(32), mk(Op::STORAGE, S(96), S(96), member(k))),
                                                                mk(Op::SIZED, S(32), mk(Op::STORAGE, S(64), S(192), member(k)))))})});
            else
                fns.push_back({sel, mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), mk(Op::STORAGE, S(256), S(0), member(k))))})});
            sel += 0x01010101;
        }
        for (Value j : {j1, j2})
            for (Value k : {a, b}) {
                if (k == b && j == j2) continue;
                fns.push_back({sel, mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), mk(Op::STORAGE, S(8), S(0), entry(k, j))))})});
                sel += 0x01010101;
            }
        return fns;
    };
    const Analysed split = analyse(program(true)), whole = analyse(program(false));
    const StorageVar* v1 = var_at(*split.layout, 13);
    const StorageVar* v2 = var_at(*whole.layout, 13);
    REQUIRE(v1);
    REQUIRE(v2);
    // 2 lines read the members' words, 3 the entries': a mapping of mappings
    // both ways (counting the accesses, the members' read as three fields
    // made it a struct: 6 to 3)
    const StorageType& t1 = split.layout->types[v1->type];
    const StorageType& t2 = whole.layout->types[v2->type];
    CHECK(t1.kind == StorageType::Kind::Mapping);
    CHECK(split.layout->types[t1.elem].kind == StorageType::Kind::Mapping);
    CHECK(t2.kind == StorageType::Kind::Mapping);
    CHECK(whole.layout->types[t2.elem].kind == StorageType::Kind::Mapping);
    same_runs(split);
    same_runs(whole);
}

TEST_CASE("r5 packing: a word a variable holds whose uses all take one element of it - the variable is the element (c00683's swap)") {
    Fixture fx;
    const Value i = alg::mask(5, 0, 0, V("(calldataload 4)")), j = alg::mask(5, 0, 0, V("(calldataload 36)"));
    const Value oi = alg::mask(3, 0, 5, i), oj = alg::mask(3, 0, 5, j);
    const Value w = Value::name(NameKind::TMP, 19);
    const Value t = alg::mask(2, 0, 0, V("(calldataload 68)"));
    const Value moved = alg::mask(S(32), oi, alg::mul(S(-1), oi), w);
    std::vector<std::pair<u32, Value>> fns{
        // _19 = the word of arr[i]; arr[i] = arr[j]; arr[j] = arr[i] as it was; return it
        {0x01010101, mk_trace({mk(Op::SETVAR, w, mk(Op::STORAGE, S(256), S(0), element_slot(i))),
                               mk(Op::STORE, S(32), oi, element_slot(i), element_read(j)),
                               mk(Op::STORE, S(32), oj, element_slot(j), moved),
                               mk(Op::RETURN, mk(Op::SIZED, S(32), moved))})},
        // a word held whole and used whole: no element
        {0x02020202, mk_trace({mk(Op::SETVAR, w, mk(Op::STORAGE, S(256), S(0), alg::add(V("(sha3 (sized 32 10))"), t))),
                               mk(Op::RETURN, mk(Op::SIZED, S(32), w))})},
    };
    const Analysed a = analyse(fns);
    const StorageVar* v = var_at(*a.layout, 10);
    REQUIRE(v);
    const Value sv = mk(Op::SV, Value::name(NameKind::STORVAR, u32(v - a.layout->vars.data())));
    INFO(dump(a.after[0].trace));
    CHECK(has(a.after[0].trace, mk(Op::SETVAR, w, mk(Op::ST, S(32), mk(Op::SI, sv, i), S(32)))));
    CHECK(has(a.after[0].trace, mk(Op::SET, mk(Op::ST, S(32), mk(Op::SI, sv, j), S(32)), w)));
    CHECK(has(a.after[0].trace, mk(Op::RETURN, mk(Op::SIZED, S(32), w))));
    CHECK(has(a.after[1].trace, mk(Op::SETVAR, w, mk(Op::ST, S(256), mk(Op::SW, sv, t), S(256)))));
    same_runs(a);
}

TEST_CASE("r5 packing: a value written narrower than its field, the zero byte after it - one field where a read reads them as one (c00817)") {
    Fixture fx;
    // struct { uint192 value; uint64 validAt; } at 17: value written as a
    // uint184 (the split cuts the zero byte off), read as the uint192
    std::vector<std::pair<u32, Value>> fns{
        {0x01010101, mk_trace({mk(Op::STORE, S(184), S(0), S(17), V("(mask_shl 184 0 0 (calldataload 4))")),
                               mk(Op::STORE, S(8), S(184), S(17), S(0)),
                               mk(Op::STORE, S(64), S(192), S(17), V("(mask_shl 64 0 0 timestamp)")), mk(Op::STOP)})},
        {0x02020202, mk_trace({mk(Op::RETURN, mk(Op::DATA, mk(Op::SIZED, S(32), V("(storage 192 0 17)")),
                                                  mk(Op::SIZED, S(32), V("(storage 64 192 17)"))))})},
    };
    const Analysed a = analyse(fns);
    const StorageVar* v0 = var_at(*a.layout, 17, 0);
    const StorageVar* v1 = var_at(*a.layout, 17, 192);
    REQUIRE(v0);
    REQUIRE(v1);
    CHECK(a.layout->types[v0->type].width == 192);
    CHECK(a.layout->types[v1->type].width == 64);
    CHECK(!var_at(*a.layout, 17, 184));
    const Value s0 = mk(Op::SV, Value::name(NameKind::STORVAR, u32(v0 - a.layout->vars.data())));
    INFO(dump(a.after[0].trace));
    CHECK(has(a.after[0].trace, mk(Op::SET, mk(Op::ST, S(192), s0, S(192)), V("(mask_shl 184 0 0 (calldataload 4))"))));
    CHECK(has(a.after[1].trace, mk(Op::ST, S(192), s0, S(192))));
    same_runs(a);
}

TEST_CASE("r5 packing: a number written over several whole fields - a store of each field (c00733's clear, UniswapV3's initialize)") {
    Fixture fx;
    std::vector<std::pair<u32, Value>> fns{
        {0x01010101, mk_trace({mk(Op::STORE, S(128), S(0), S(4), V("(mask_shl 128 0 0 (calldataload 4))")),
                               mk(Op::STORE, S(128), S(128), S(4), V("(mask_shl 128 0 0 (calldataload 36))")), mk(Op::STOP)})},
        {0x02020202, mk_trace({mk(Op::STORE, S(256), S(0), S(4), mk_uint((7ull << 48) | 5)), mk(Op::STOP)})},
        {0x03030303, mk_trace({mk(Op::STORE, S(256), S(0), S(4), S(0)), mk(Op::STOP)})},
    };
    const Analysed a = analyse(fns);
    const StorageVar* v0 = var_at(*a.layout, 4, 0);
    const StorageVar* v1 = var_at(*a.layout, 4, 128);
    REQUIRE(v0);
    REQUIRE(v1);
    const Value s0 = mk(Op::SV, Value::name(NameKind::STORVAR, u32(v0 - a.layout->vars.data())));
    const Value s1 = mk(Op::SV, Value::name(NameKind::STORVAR, u32(v1 - a.layout->vars.data())));
    INFO(dump(a.after[1].trace));
    CHECK(has(a.after[1].trace, mk(Op::SET, mk(Op::ST, S(128), s0, S(128)), mk_uint((7ull << 48) | 5))));
    CHECK(has(a.after[1].trace, mk(Op::SET, mk(Op::ST, S(128), s1, S(128)), S(0))));
    CHECK(has(a.after[2].trace, mk(Op::SET, mk(Op::ST, S(128), s0, S(128)), S(0))));
    CHECK(has(a.after[2].trace, mk(Op::SET, mk(Op::ST, S(128), s1, S(128)), S(0))));
    same_runs(a);
}

TEST_CASE("r5 packing: a set - an array at member 0, a mapping at member 1 - its array, however many lines read the mapping") {
    Fixture fx;
    // mapping(k => {bytes32[] values; mapping(bytes32 => uint256) positions})
    // at 3: under a struct, the mapping at member 1 prints raw as the array
    // does - the array's lines weigh, not the member's
    const Value k = V("(calldataload 4)"), i = alg::mask(8, 0, 0, V("(calldataload 36)")), v = V("(calldataload 68)");
    const Value base = mk(Op::SHA3, mk(Op::SIZED, S(32), k), V("(sized 32 3)"));
    const Value length = mk(Op::STORAGE, S(256), S(0), base);
    const Value value = mk(Op::STORAGE, S(256), S(0), alg::add(mk(Op::SHA3, mk(Op::SIZED, S(32), base)), i));
    const Value position = mk(Op::STORAGE, S(256), S(0), mk(Op::SHA3, mk(Op::SIZED, S(32), v), mk(Op::SIZED, S(32), alg::add(S(1), base))));
    std::vector<std::pair<u32, Value>> fns{
        {0x01010101, mk_trace({mk(Op::IF, alg::cmp(Op::LT, i, length), mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), value))}),
                                  mk_trace({mk(Op::REVERT, None)}))})},
        {0x02020202, mk_trace({mk(Op::RETURN, mk(Op::SIZED, S(32), position))})},
        {0x03030303, mk_trace({mk(Op::IF, position, mk_trace({mk(Op::STOP)}), mk_trace({mk(Op::REVERT, None)}))})},
        {0x04040404, mk_trace({mk(Op::STORE, S(256), S(0), mk(Op::SHA3, mk(Op::SIZED, S(32), v), mk(Op::SIZED, S(32), alg::add(S(1), base))), S(0)),
                               mk(Op::STOP)})},
    };
    const Analysed a = analyse(fns);
    const StorageVar* s = var_at(*a.layout, 3);
    REQUIRE(s);
    const StorageType& T = a.layout->types[s->type];
    CHECK(T.kind == StorageType::Kind::Mapping);
    CHECK(a.layout->types[T.elem].kind == StorageType::Kind::Array);
    same_runs(a);
}

TEST_CASE("r5 packing: a struct's bytes at member 0 - the lines reading its length weigh for the bytes (c00681)") {
    Fixture fx;
    // mapping(k => struct { bytes b; uint32 t; }) at 5: b's word read as a
    // bytes' length (its bit 0, the length above it) on three lines, its data
    // on one, t on three lines - or on six: the bytes, then a struct
    const Value k = V("(calldataload 4)");
    const Value base = mk(Op::SHA3, mk(Op::SIZED, S(32), k), V("(sized 32 5)"));
    auto read = [](i64 size, i64 off, Value slot) { return mk(Op::SIZED, S(32), mk(Op::STORAGE, S(size), S(off), slot)); };
    auto program = [&](u32 members) {
        std::vector<std::pair<u32, Value>> fns{
            {0x01010101, mk_trace({mk(Op::IF, mk(Op::STORAGE, S(1), S(0), base), mk_trace({mk(Op::RETURN, read(255, 1, base))}),
                                      mk_trace({mk(Op::RETURN, read(7, 1, base))}))})},
            {0x02020202, mk_trace({mk(Op::RETURN, read(256, 0, mk(Op::SHA3, mk(Op::SIZED, S(32), base))))})},
        };
        for (u32 i = 0; i < members; ++i)
            fns.push_back({0x03030303u + i * 0x01010101u, mk_trace({mk(Op::RETURN, read(32, 0, alg::add(S(1), base)))})});
        return fns;
    };
    const Analysed a = analyse(program(3)), b = analyse(program(6));
    const StorageVar* va = var_at(*a.layout, 5);
    const StorageVar* vb = var_at(*b.layout, 5);
    REQUIRE(va);
    REQUIRE(vb);
    const StorageType& ta = a.layout->types[va->type];
    const StorageType& tb = b.layout->types[vb->type];
    CHECK(ta.kind == StorageType::Kind::Mapping);
    CHECK(a.layout->types[ta.elem].kind == StorageType::Kind::Bytes);
    CHECK(tb.kind == StorageType::Kind::Mapping);
    CHECK(b.layout->types[tb.elem].kind == StorageType::Kind::Struct);
    same_runs(a);
    same_runs(b);
}
