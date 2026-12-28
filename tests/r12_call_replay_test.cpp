// Round 12, package 9 (T5): a call's data left memory is read again from the
// writes of its path replayed with its conditions (mems.cpp called_data) -
// from those that may reach it only, the memory they read themselves
// included: a function's thousands of writes replayed before each of its
// calls was 40% of c00564's execute. Random traces of writes at places the
// floors leave open, each run by the trace machine before and after the
// memory pass; and one where the write that decides is not the data's own.
#include "r8_support.hpp"

#include <random>
#include <string>

#include "simplify/simplify.hpp"

using namespace pan;
using namespace r8;

namespace {

// a world of small words in the calldata: the places meet or don't
struct Places final : exec::SimpleHost {
    explicit Places(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 4; i < calldata.size(); ++i) calldata[i] = (i - 4) % 32 == 31 ? u8(mix(seed * 1315423911u + i) % 160) : 0;
        call_answer = exec::CallResult{true, std::vector<u8>(64, u8(seed))};
    }
};
bool same_places(Value t, Value u) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (u64 s = 0; s < 40; ++s) {
        Places w1{s}, w2{s};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug || a.status != b.status || a.data != b.data ||
            w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}
Value memory_pass(const std::string& text) {
    const Value t = V(text);
    const Vars vars(t);
    const Value u = simplify::cleanup_mems(t);
    CHECK_MESSAGE(same_places(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

const std::string kP = "(mask_shl 251 5 0 (add 31 (calldataload 36)))";  // ceil32(cd[36])
std::string at(int k, bool far) { return far ? "(add " + std::to_string(k) + " " + kP + ")" : std::to_string(k); }
std::string word(const std::string& place) { return "(mem (range " + place + " 32))"; }
std::string write(const std::string& place, const std::string& v) { return " (setmem (range " + place + " 32) (sized 32 " + v + "))"; }

}  // namespace

TEST_CASE("r12 call replay: a word copied, its source written again after the copy") {
    Fixture fx;
    // `if cd[36] > 64: revert`; mem[512] = cd[4]; mem[1024 + p] = mem[600 +
    // p] (a place no write is known at); mem[640] = cd[68], which may be
    // that word; a call of mem[1024 + p]: the copy isn't mem[600 + p] any more
    const std::string checks = "{(if (gt (calldataload 36) 64) {(revert None)} {})";
    const std::string text = checks + write("512", "(calldataload 4)") + write(at(1024, true), word(at(600, true))) + write("640", "(calldataload 68)") +
                             " (call 1 gas 0xdead 0 None (mem (range " + at(1024, true) + " 32))) (stop)}";
    const Value u = memory_pass(text);
    CHECK_FALSE(count_op(find_line(u, Op::CALL), Op::CALLDATALOAD) > 1);
}

TEST_CASE("r12 call replay: random writes, copies and calls read what they read") {
    Fixture fx;
    std::mt19937_64 rng(12);
    for (int round = 0; round < 250; ++round) {
        std::string t = "{(if (gt (calldataload 36) 96) {(revert None)} {})";
        const auto place = [&] { return at(256 + 32 * int(rng() % 8), rng() % 2); };
        const u64 n = 4 + rng() % 12;
        for (u64 i = 0; i < n; ++i) {
            const std::string v = rng() % 3 ? "(calldataload " + std::to_string(4 + 32 * (rng() % 6)) + ")" : word(place());
            t += write(place(), v);
            if (rng() % 5 == 0) t += " (call " + std::to_string(i + 1) + " gas 0xdead 0 None (mem (range " + place() + " 64)))";
        }
        t += " (call 99 gas 0xdead 0 None (mem (range " + place() + " 96))) (return (mem (range " + place() + " 32)))}";
        (void)memory_pass(t);
    }
}
