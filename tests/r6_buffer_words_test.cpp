// Round 6, package 43: the words of buffers a line reads inside a memory
// place or hashes, named (simplify/vars.cpp, name_values' last pass:
// name_buffer_words). The rounds put a variable's value wherever the floors
// show its word unchanged; with the loops' floors made from the path's
// conditions too (floor.cpp loop_conditions) they show it in more places, and
// an ABI decoder's offsets printed as reads nested in each other, longer at
// each level - c00638's thirteen functions, `_225 = mem[_219 + mem[_219] +
// mem[_219 + mem[_219]]]` where `_221 = mem[_219]` and `_222 = mem[_219 +
// _221]` were read -, a mapping's key the code read from a struct as the raw
// bytes of memory (c00824, `stor8[concat(mem[_122 + 32])]`), a calldata
// offset's chain written out in every place of a buffer (c00965). Now such a
// word is the variable of the trace that holds it, or a name set before the
// line, in the lines that read it so; a word changed since, a slice's place,
// a line that reads no word so stay as they were.
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/order.hpp"
#include "exec/machine.hpp"
#include "simplify/simplify.hpp"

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

u64 mix(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

// t and u run the same on n worlds: their ends, their effects
bool same_runs(Value t, Value u, int n = 32) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

// the trace's variables installed in the algebra, as simplify_trace does
struct Vars {
    explicit Vars(Value trace) {
        std::vector<std::pair<Value, Value>> pairs;
        std::vector<Value> todo{trace};
        while (!todo.empty()) {
            Value v = todo.back();
            todo.pop_back();
            if (!(v.is_list() || v.is_expr())) continue;
            if (v.is(Op::SETVAR, 2)) {
                std::pair<Value, Value> p{v[0], v[1]};
                if (std::find(pairs.begin(), pairs.end(), p) == pairs.end()) pairs.push_back(p);
                continue;
            }
            if (v.is_expr() && !has(v.op(), LINE)) continue;
            for (Value x : v.children()) todo.push_back(x);
        }
        std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) {
            int c = compare(a.first, b.first);
            return c != 0 ? c < 0 : compare(a.second, b.second) < 0;
        });
        alg::set_variables(pairs, {});
    }
    ~Vars() { alg::clear_variables(); }
    Vars(const Vars&) = delete;
    Vars& operator=(const Vars&) = delete;
};

// name_values on the trace, checked by execution
Value named(const std::string& text) {
    Value t = V(text.c_str());
    Vars vars(t);
    Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// v reads the node n
bool reads(Value v, Value n) {
    if (v == n) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (reads(a, n)) return true;
    return false;
}
// v reads memory inside a read of memory's place
bool nested_read(Value v, bool in = false) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is(Op::MEM, 1)) return in || nested_read(v[0], true);
    for (Value a : v.args())
        if (nested_read(a, in)) return true;
    return false;
}
// the value the trace's SETVAR of `name` sets (NIL: none)
Value set_of(Value t, const char* name) {
    const Value n = V(name);
    for (Value l : t.args())
        if (l.is(Op::SETVAR, 2) && l[0] == n) return l[1];
    return Value();
}
// the line of the trace at index i past the lines that set a name made here
// (a variable of the trace's own: tmp1..tmp9; the names made are others)
std::vector<Value> kept_lines(Value t) {
    std::vector<Value> out;
    for (Value l : t.args()) {
        if (l.is(Op::SETVAR, 2) && l[0].is_name()) {
            bool own = false;
            for (const char* n : {"tmp1", "tmp2", "tmp3", "tmp4"}) own = own || l[0] == V(n);
            if (!own) continue;
        }
        out.push_back(l);
    }
    return out;
}
// the name the trace sets to v (NIL: none)
Value name_of(Value t, Value v) {
    for (Value l : t.args())
        if (l.is(Op::SETVAR, 2) && l[1] == v) return l[0];
    return Value();
}

// a place that isn't a constant: 512 past a byte of the calldata; the word
// there, and a byte written there (so that P + mem[P] stays small)
const std::string P = "(add 512 (mask_shl 8 0 0 (calldataload 4)))";
const std::string W = "(mem (range " + P + " 32))";
const std::string SETW = "(setmem (range " + P + " 32) (sized 32 (mask_shl 8 0 0 (calldataload 36))))";
// the word at P + mem[P] (a decoder's offset read at its head)
const std::string W2 = "(mem (range (add 512 (mask_shl 8 0 0 (calldataload 4)) " + W + ") 32))";

}  // namespace

TEST_CASE("r6 buffer words: a word read inside another read's place is the variable that holds it") {
    Fixture fx;
    // tmp1 = mem[P]; tmp2 = mem[P + mem[P]] -> mem[P + tmp1]; tmp3 =
    // mem[P + mem[P] + mem[P + mem[P]]] -> mem[P + tmp1 + tmp2] (c00638's
    // chain, its names as the code took them)
    const std::string W3 = "(mem (range (add 512 (mask_shl 8 0 0 (calldataload 4)) " + W + " (mask_shl 8 0 0 " + W2 +
                           ")) 32))";
    Value u = named("{" + SETW + " (setvar tmp1 " + W + ") (setvar tmp2 " + W2 + ") (setvar tmp3 " + W3 +
                    ") (return (data (sized 32 tmp1) (sized 32 tmp2) (sized 32 tmp3)))}");
    const Value v2 = set_of(u, "tmp2"), v3 = set_of(u, "tmp3");
    REQUIRE(!v2.nil());
    REQUIRE(!v3.nil());
    CHECK_MESSAGE(!nested_read(v2), dump_trace(u));
    CHECK_MESSAGE(reads(v2, V("tmp1")), dump_trace(u));
    CHECK_MESSAGE(!nested_read(v3), dump_trace(u));
    CHECK_MESSAGE(reads(v3, V("tmp1")), dump_trace(u));
    CHECK_MESSAGE(reads(v3, V("tmp2")), dump_trace(u));
    // (no name made: the trace's own variables hold the words)
    CHECK_MESSAGE(kept_lines(u).size() == u.size(), dump_trace(u));
}

TEST_CASE("r6 buffer words: a word hashed gets a name set before its first line, its keys the name") {
    Fixture fx;
    // two slots hashed from the word at P (a mapping's key the code read from
    // a struct, c00824's stor8[concat(mem[_122 + 32])]): one name for both
    Value u = named("{(setmem (range " + P + " 32) (sized 32 (calldataload 36)))"
                    " (store 256 0 (sha3 " + W + " (sized 32 8)) 1)"
                    " (store 256 0 (sha3 " + W + " (sized 32 9)) 2) (stop)}");
    const Value k = name_of(u, V(W.c_str()));
    REQUIRE_MESSAGE(!k.nil(), dump_trace(u));
    int stores = 0;
    for (Value l : u.args())
        if (l.is(Op::STORE, 4)) {
            ++stores;
            CHECK_MESSAGE(reads(l[2], k), dump_trace(u));
            CHECK_MESSAGE(!reads(l[2], V(W.c_str())), dump_trace(u));
        }
    CHECK(stores == 2);
    // one slot only: the name read once is put back, the line as it was
    u = named("{(setmem (range " + P + " 32) (sized 32 (calldataload 36)))"
              " (store 256 0 (sha3 " + W + " (sized 32 8)) 1) (stop)}");
    CHECK_MESSAGE(name_of(u, V(W.c_str())).nil(), dump_trace(u));
}

TEST_CASE("r6 buffer words: not past a write of the word, not a slice's place, not a line that reads none so") {
    Fixture fx;
    // the word written between tmp1 and the read in a place: tmp1 holds it
    // no more, the read stays
    Value u = named("{" + SETW + " (setvar tmp1 " + W + ") (setmem (range " + P +
                    " 32) (sized 32 (mask_shl 8 0 0 (calldataload 68)))) (setvar tmp2 " + W2 +
                    ") (return (data (sized 32 tmp1) (sized 32 tmp2)))}");
    CHECK_MESSAGE(nested_read(set_of(u, "tmp2")), dump_trace(u));
    CHECK_MESSAGE(!reads(set_of(u, "tmp2"), V("tmp1")), dump_trace(u));
    // a slice of a byte at the place the word gives, at the top of a word
    // (`mem[mem[t] len 1] << 248`, a form of its own): its line as it is,
    // before and after a line that names the word; a line that reads the
    // word as a value only (`mem[A] = mem[A] + 1`) reads the variable
    const std::string slice = "(setmem (range 2048 32) (sized 32 (mul " + std::string("452312848583266388373324160190187140051835877600158453279131187530910662656") +
                              " (mem (range " + W + " 1)))))";
    const std::string value = "(setmem (range 2080 32) (sized 32 (add 1 " + W + ")))";
    u = named("{" + SETW + " (setvar tmp1 " + W + ") " + slice + " (setvar tmp2 " + W2 + ") " + slice + " " + value +
              " (return (data (sized 32 tmp1) (sized 32 tmp2) (mem (range 2048 64))))}");
    // (round 8: the line that reads the word as a value reads the variable
    // that holds it - r8_memory_refs_test.cpp)
    const Value s = V(slice.c_str()), w = V("(setmem (range 2080 32) (sized 32 (add 1 tmp1)))");
    int slices = 0, values = 0;
    for (Value l : u.args()) {
        slices += l == s;
        values += l == w;
    }
    CHECK_MESSAGE(slices == 2, dump_trace(u));
    CHECK_MESSAGE(values == 1, dump_trace(u));
    CHECK_MESSAGE(!nested_read(set_of(u, "tmp2")), dump_trace(u));
}

TEST_CASE("r6 buffer words: a wide word of calldata in the places of a buffer gets a name (c00965)") {
    Fixture fx;
    // a calldata offset's chain read past the calldata's end (0: the places
    // stay small), printing wide, in the places of two writes
    const std::string C = "(calldataload (add 1048576 (mask_shl 8 0 0 (calldataload 4)) (mask_shl 8 0 0 (calldataload 5))"
                          " (mask_shl 8 0 0 (calldataload 6))))";
    Value u = named("{(setmem (range (add 1024 (mul 32 " + C + ")) 32) (sized 32 1))"
                    " (setmem (range (add 1056 (mul 32 " + C + ")) 32) (sized 32 2))"
                    " (return (mem (range 1024 64)))}");
    const Value k = name_of(u, V(C.c_str()));
    REQUIRE_MESSAGE(!k.nil(), dump_trace(u));
    int writes = 0;
    for (Value l : u.args())
        if (l.is(Op::SETMEM, 2)) {
            ++writes;
            CHECK_MESSAGE(reads(l[0], k), dump_trace(u));
        }
    CHECK(writes == 2);
    // a narrow one (`cd[_param1 + 4]`): as it is
    u = named("{(setmem (range (add 1024 (mul 32 (calldataload (add 1048576 (mask_shl 8 0 0 (calldataload 4)))))) 32)"
              " (sized 32 1)) (setmem (range (add 1056 (mul 32 (calldataload (add 1048576 (mask_shl 8 0 0 (calldataload"
              " 4)))))) 32) (sized 32 2)) (return (mem (range 1024 64)))}");
    CHECK_MESSAGE(name_of(u, V("(calldataload (add 1048576 (mask_shl 8 0 0 (calldataload 4))))")).nil(), dump_trace(u));
}
