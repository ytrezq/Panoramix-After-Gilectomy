// Round 12: what the texts have of a string of the storage the code copies to
// memory (mem::kStorageStrings; the rule and what it must not take for one:
// r12_storage_strings_test.cpp).
//
// `bytes memory x = stored; keccak256(x)`: the newer compilers decode the
// length twice, each time in the two arms of the test of its low bit - two
// names for one word, its check asked twice -, then copy the bytes by it. The
// texts had `_2 = X.length`, `_3 = X.length`, `sha3(mem[160 len _2])` (a second
// name 804 times in 132 texts of the two corpora, 223 hashes, 124 arguments):
// one length, one check, `sha3(X[all])`.
//
// Each case run by the trace machine before and after, on strings of 0 to 100
// bytes with what the slots hold past them, and on words no string has.
#include "r8_support.hpp"
#include "r12_storage_util.hpp"

#include "simplify/internal.hpp"

using namespace pan;
using r8::find_line;
using r8::Fixture;
using r8::has_op;
using r8::mix;
using r8::show;

namespace {

// the bytes kept at slot 7: its word, those of its data
constexpr u64 kKinds = 14;
struct Strings final : exec::SimpleHost {
    explicit Strings(u64 seed) : seed_(seed), slot_(Word256::of(7)) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
    Word256 initial(const Word256& slot) override {
        u8 b[32];
        slot.to_be(b);
        u64 h = seed_ + 1;
        for (u8 x : b) h = mix(h ^ x);
        Word256 w{{h, mix(h), mix(h + 1), mix(h + 2)}};
        if (slot != slot_) return w;
        static constexpr u64 kLengths[] = {0, 1, 5, 30, 31, 32, 33, 63, 64, 95, 100};
        const u64 k = seed_ % kKinds;
        if (k < std::size(kLengths)) {
            const u64 n = kLengths[k];
            if (n > 31) return Word256::of(2 * n + 1);
            // (what is past them: zeroes, or not)
            if (seed_ / kKinds % 2) w = n ? pan::shl(Word256::of(256 - 8 * n), pan::shr(Word256::of(256 - 8 * n), w)) : Word256{};
            w.limb[0] = (w.limb[0] & ~u64(0xff)) | (2 * n);
            return w;
        }
        // (no string's: a long one of 5, a short one of 40, of 127)
        if (k == std::size(kLengths)) return Word256::of(2 * 5 + 1);
        w.limb[0] = (w.limb[0] & ~u64(0xff)) | (k == std::size(kLengths) + 1 ? 80 : 254);
        return w;
    }

private:
    u64 seed_;
    Word256 slot_;
};

bool same_strings(Value t, Value u) {
    const FunctionInfo fn = r12_storage::fn(0x01010101, "{(stop)}");
    exec::Program p;
    exec::Machine m(p);
    for (u64 s = 0; s < 8 * kKinds; ++s) {
        Strings w1{s}, w2{s};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("string " << s % kKinds << " of world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

Value simplified(const std::string& text) {
    const Value t = V(text);
    const Value u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_strings(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// v = the length of the string at 7, by the two arms; the check of it
std::string length(const std::string& v) {
    return "(if (storage 1 0 7) {(setvar " + v + " (storage 255 1 7))} {(setvar " + v + " (storage 7 1 7))})"
           " (if (eq (storage 1 0 7) (lt " + v + " 32)) {(revert None)} {}) ";
}
const std::string kData = "(sha3 (sized 32 7))", kShort = "(mul 256 (storage 248 8 7))";
std::string words(const std::string& v) { return "(mask_shl 251 5 -5 (add 31 " + v + "))"; }
std::string rounded(const std::string& v) { return "(mask_shl 251 5 0 (add 31 " + v + "))"; }
// the string copied to p: solc's own code (`if n: if n > 31: a loop's words else: the
// slot's`), or its newer back end's (by the bit of the word, a word where it is empty too)
std::string copied(const std::string& p, const std::string& v) {
    return "(if " + v + " {(if (lt 31 " + v + ") {(setmem (range " + p + " (add 32 (mask_shl 251 5 0 (add -1 " + v + ")))) (storage_range " + kData +
           " (add 1 (mask_shl 251 5 -5 (add -1 " + v + ")))))} {(setmem (range " + p + " 32) " + kShort + ")})} {}) ";
}
std::string encoded(const std::string& p, const std::string& v, const std::string& end) {
    return "(if (storage 1 0 7) {(setmem (range " + p + " " + rounded(v) + ") (storage_range " + kData + " " + words(v) + ")) (setvar " + end +
           " (add " + p + " " + v + "))} {(setmem (range " + p + " 32) " + kShort + ") (setvar " + end + " (add " + p + " " + v + "))}) ";
}

}  // namespace

TEST_CASE("r12 strings text: a length decoded by two arms is one expression, its check asked once") {
    Fixture fx;
    const Value u = simplified("{" + length("tmp1") + "(setmem (range 128 32) tmp1) " + length("tmp2") +
                               "(return (data (sized 32 tmp1) (sized 32 tmp2) (mem (range 128 32))))}");
    usize checks = 0;
    for (Value l : u.args()) checks += l.is(Op::IF);
    CHECK_MESSAGE(checks == 1, dump_trace(u));
    CHECK_MESSAGE(has_op(find_line(u, Op::RETURN), Op::LENGTH), dump_trace(u));
    // (a store between: the word may be another)
    const Value v = simplified("{" + length("tmp1") + "(store 256 0 7 param0) " + length("tmp2") + "(return (data (sized 32 tmp1) (sized 32 tmp2)))}");
    checks = 0;
    for (Value l : v.args()) checks += l.is(Op::IF);
    CHECK_MESSAGE(checks == 2, dump_trace(v));
}

TEST_CASE("r12 strings text: the words of a string whole, what the slots hold past its bytes with them") {
    Fixture fx;
    // (a call's data made from the storage at once, c01075's: no text says its padding is zeroes)
    const Value u = simplified("{" + length("tmp1") + encoded("160", "tmp1", "tmp3") + "(return (sized 32 (sha3 (mem (range 160 " + rounded("tmp1") + ")))))}");
    CHECK_MESSAGE(has_op(u, Op::MEM), dump_trace(u));
    // ... its bytes alone, up to the end each arm sets
    const Value v = simplified("{" + length("tmp1") + encoded("160", "tmp1", "tmp3") + "(return (sized 32 (sha3 (mem (range 160 (add -160 tmp3))))))}");
    CHECK_MESSAGE(has_op(v, Op::SALL), dump_trace(v));
    CHECK_MESSAGE(!has_op(v, Op::MEM), dump_trace(v));
    // at a place that is no constant, after its length
    const std::string at = "(add 160 (mask_shl 8 0 0 param0))";
    const Value w = simplified("{" + length("tmp1") + "(setmem (range (add 128 (mask_shl 8 0 0 param0)) 32) tmp1) " + copied(at, "tmp1") +
                               "(return (sized 32 (sha3 (mem (range (add 128 (mask_shl 8 0 0 param0)) 32)) (mem (range " + at + " tmp1)))))}");
    CHECK_MESSAGE(has_op(w, Op::SALL), dump_trace(w));
    CHECK_MESSAGE(!has_op(w, Op::MEM), dump_trace(w));
}

TEST_CASE("r12 strings text: the text has the variable, name[all]") {
    r12_storage::Fixture f;
    // a mapping's string (c01096's trustedRemoteLookup), the slot of its hash
    const std::string slot = "(sha3 (sized 32 (mask_shl 16 0 0 param0)) (sized 32 9))";
    auto at = [&](std::string t) {
        for (usize i = 0; (i = t.find(" 7)", i)) != std::string::npos; i += slot.size() + 2) t.replace(i, 3, " " + slot + ")");
        return t;
    };
    std::vector<FunctionInfo> fns{
        r12_storage::fn(0x01010101, at("{" + length("tmp1") + "(setmem (range 128 32) tmp1) " + length("tmp2") + copied("160", "tmp2") +
                                       "(return (sized 32 (sha3 (mem (range 160 tmp1)))))}")),
        r12_storage::fn(0x02020202, at("{" + length("tmp1") + "(return (sized 32 tmp1))}")),
    };
    for (FunctionInfo& g : fns) g.trace = simplify::simplify_trace(g.trace);
    const r12_storage::Analysed a = r12_storage::analyse(fns);
    INFO(r12_storage::text(a, 0), r12_storage::storage_text(*a.layout));
    CHECK(r12_storage::text(a, 0).find("return sha3(stor9[uint16(_param1)][all])\n") != std::string::npos);
    CHECK(r12_storage::text(a, 0).find("mem[") == std::string::npos);
    CHECK(r12_storage::storage_text(*a.layout).find("stor9 is mapping of bytes at storage 9") != std::string::npos);
    r12_storage::same_runs(a);
}
