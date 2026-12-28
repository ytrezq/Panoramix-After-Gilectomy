// Round 12: the getters of a bytes/string, checked by running them
// (storage/getters.cpp). The worlds of the check have a contract with an
// address, a caller and a block, all 0 in some of them only: a function that
// returns its bytes when `this.address` is 0 and calls another contract when it
// isn't (c00606's name() and symbol(), a wrapper's) is no getter; and what the
// run does besides - a slot written - is compared with what it returns.
#include "r12_loops_support.hpp"
#include "storage/getters.hpp"

using namespace r12;

TEST_CASE("r12 getters: the bytes of a slot, whatever the contract's address, the caller, the block") {
    Fixture f;
    const Value key = V("(loc 3)");
    const std::string tail = "(return (data (arr (storage 256 0 (length (loc 3))) (sall (sr (loc 3))))))";
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    fn.selector = 0x06fdde03;
    auto found = [&](const std::string& t) {
        storage::detail::BytesTail check(fn, {}, nullptr);
        return check.find(V(t.c_str()), key);
    };
    // the tail alone, or after variables nothing reads
    CHECK(found("{" + tail + "}") == V(("{" + tail + "}").c_str()));
    CHECK(found("{(setvar tmp1 address) " + tail + "}") == V(("{" + tail + "}").c_str()));
    // another end where a word of the call isn't 0
    for (const char* word : {"address", "caller", "origin", "coinbase", "timestamp", "number", "gasprice", "chainid", "basefee"}) {
        CAPTURE(word);
        const std::string t = "{(if " + std::string(word) + " {(return (data (sized 32 1)))} {" + tail + "})}";
        CHECK(found(t) == V(t.c_str()));
        // (and one the text shows with no `if` of its own around the bytes)
        const Value u = found("{(if " + std::string(word) + " {(setvar tmp1 1)} {(setvar tmp1 0)}) (if tmp1 {(revert None)} {}) " + tail + "}");
        CHECK(!u.nil());
        CHECK(has_op(u, Op::REVERT));
    }
    // a slot it writes first: kept
    const Value w = found("{(store 256 0 9 1) " + tail + "}");
    CHECK(!w.nil());
    CHECK(count_op(w, Op::STORE) == 1);
}
