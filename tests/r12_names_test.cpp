// Round 12, T32: the names of the signature database, shown only where the
// code agrees with them (the database keeps one signature a selector, of 4
// bytes, for 1.5 million of them: some are another function's).
//  - A call's name where the constants of its data can be what the name's
//    params encode as: c00058 passes a proxy its creation code, whose first
//    4 bytes, 0x60806040, are the selector of atInversebrah(int248,uint48[],
//    ...) - an int248 of 0x5261..., an array at an offset past 2^64.
//  - A function's own where the size of the calldata it asks first is the
//    one of the head of the name's params (15,539 of 15,542 functions of the
//    readability corpora; the 3 others are collisions: c00165's
//    betaNftIdCurrent, c00470's updatenftgardenPercentage).
//  - A getter that reads nothing of its calldata named after a function of
//    params, in a contract that asks the size of the calldata in every
//    function of params: c00042's, c00484's render(...), epochEndDate().
#include <doctest/doctest.h>

#include <format>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "analysis/signature.hpp"
#include "analysis/traits.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "output/print.hpp"
#include "r12_sigdb_util.hpp"

using namespace pan;
using namespace pan::output;
using r12::MiniDb;
using r12::selector_of;
namespace od = pan::output::detail;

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

const sigdb::Database* names_db() {
    static const MiniDb m(r12::dump_line("atInversebrah", {"int248", "uint48[]", "uint32", "bytes20[]", "bytes30[]"}) +
                          r12::dump_line("transfer", {"address", "uint256"}) + r12::dump_line("pay", {"uint256[2]", "bool", "bytes4"}) +
                          r12::dump_line("setDelta", {"int24"}) + r12::dump_line("store", {"bytes"}) + r12::dump_line("render", {"address", "uint8", "uint256"}) +
                          r12::dump_line("updatenftgardenPercentage", {"uint256"}) + r12::dump_line("total", {}));
    return m.db.get();
}

std::string P(const std::string& trace) {
    const TraceContext c{nullptr, names_db(), false, nullptr, nullptr};
    return print_trace(V(trace), c);
}

std::string sel(std::string_view signature) { return std::format("(sized 4 {:#010x})", selector_of(signature)); }

FunctionInfo fn_of(u32 selector, std::string_view body) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = selector;
    f.entry.selector = selector;
    f.entry.checks = mk_list({});
    f.entry.entry_lines = V("{}");
    f.trace = V(body);
    return f;
}

}  // namespace

TEST_CASE("r12 names: a creation's code is no call of atInversebrah (c00058)") {
    Fixture f;
    REQUIRE(selector_of("atInversebrah(int248,uint48[],uint32,bytes20[],bytes30[])") == 0x60806040);
    // the code after its first 4 bytes, its arguments after it
    const std::string code = "0x52610284803803806100148161016e565b9283398101604082820312610156578151916001600160a01b0383169081840361"
                             "0156576020810151906001600160401b038211610156570182601f82011215610156578051906001600160401b0382116101"
                             "5a5761007c601f8301601f191660200161016e565b93828552602083830101116101565781";
    const std::string n = std::to_string((code.size() - 2) / 2);
    const std::string t = P("{(call 1 (gas 1) 0x1234 0 (sized 4 0x60806040) (data (sized " + n + " " + code +
                            ") (sized 32 caller) (sized 32 64) (sized 32 tmp1)))}");
    INFO(t);
    CHECK(t.starts_with("  call 0x1234.unknown60806040(?) with:"));
    // (its own call, the constants its params': named)
    const std::string own = P("{(call 1 (gas 1) 0x1234 0 (sized 4 0x60806040) (data (sized 32 tmp1) (sized 32 160) (sized 32 7)"
                              " (sized 32 192) (sized 32 224) (sized 32 0) (sized 32 0) (sized 32 0)))}");
    CHECK(own.starts_with("  call 0x1234.atInversebrah(int248 a, uint48[] b, uint32 c, bytes20[] d, bytes30[] e) with:"));
}

TEST_CASE("r12 names: a constant no encoding of the param has there - refused; one that has, computed ones - named") {
    Fixture f;
    auto call = [&](std::string_view signature, const std::string& data) {
        return P("{(call 1 (gas 1) 0x1234 0 " + sel(signature) + " " + data + ")}");
    };
    const std::string high = "0x8000000000000000000000000000000000000000000000000000000000000000";
    const std::string transfer = "transfer(address,uint256)";
    CHECK(call(transfer, "(data (sized 32 0xffffffffffffffffffffffffffffffffffffffff) (sized 32 " + high + "))")
              .starts_with("  call 0x1234.transfer(address a, uint256 b) with:"));
    CHECK(call(transfer, "(data (sized 32 0x10000000000000000000000000000000000000000) (sized 32 1))").starts_with("  call 0x1234.unknown"));
    CHECK(call(transfer, "(data (sized 32 tmp1) (sized 32 " + high + "))").starts_with("  call 0x1234.transfer("));
    // (the address put together of parts: each byte of it known or none)
    CHECK(call(transfer, "(data (sized 12 0) (sized 20 7) (sized 32 1))").starts_with("  call 0x1234.transfer("));
    CHECK(call(transfer, "(data (sized 11 0) (sized 21 " + std::string("0x10000000000000000000000000000000000000000") +
                             ") (sized 32 1))").starts_with("  call 0x1234.unknown"));
    CHECK(call(transfer, "(data (sized 12 tmp1) (sized 20 7) (sized 32 1))").starts_with("  call 0x1234.transfer("));
    // a static array's words, a bool, a bytes4
    const std::string pay = "pay(uint256[2],bool,bytes4)";
    const std::string b4 = "0x1234567800000000000000000000000000000000000000000000000000000000";
    CHECK(call(pay, "(data (sized 32 " + high + ") (sized 32 7) (sized 32 1) (sized 32 " + b4 + "))").starts_with("  call 0x1234.pay("));
    CHECK(call(pay, "(data (sized 32 1) (sized 32 7) (sized 32 2) (sized 32 " + b4 + "))").starts_with("  call 0x1234.unknown"));
    CHECK(call(pay, "(data (sized 32 1) (sized 32 7) (sized 32 1) (sized 32 0x12345678))").starts_with("  call 0x1234.unknown"));
    // a signed number: its sign in every bit above its width
    const std::string delta = "setDelta(int24)", ff = "0x" + std::string(56, 'f');
    CHECK(call(delta, "(sized 32 8388607)").starts_with("  call 0x1234.setDelta("));
    CHECK(call(delta, "(sized 32 8388608)").starts_with("  call 0x1234.unknown"));
    CHECK(call(delta, "(sized 32 " + ff + "ff800000)").starts_with("  call 0x1234.setDelta("));
    CHECK(call(delta, "(sized 32 " + ff + "ff7fffff)").starts_with("  call 0x1234.unknown"));
    // a dynamic param's offset (its tail may be anywhere: past the data, before it)
    CHECK(call("store(bytes)", "(data (sized 32 32) (sized 32 0))").starts_with("  call 0x1234.store("));
    CHECK(call("store(bytes)", "(data (sized 32 0xffffffffffffffff) (sized 32 0))").starts_with("  call 0x1234.store("));
    CHECK(call("store(bytes)", "(data (sized 32 0x10000000000000000) (sized 32 0))").starts_with("  call 0x1234.unknown"));
}

TEST_CASE("r12 names: the size of the calldata a function asks before anything else") {
    Fixture f;
    auto least = [](std::string_view t) {
        const auto n = traits::calldata_least(V(t));
        return n ? i64(*n) : -1;
    };
    CHECK(least("{(if (slt (add -4 calldatasize) 64) {(revert None)} {(stop)})}") == 68);
    CHECK(least("{(if (sge (add -4 calldatasize) 64) {(stop)} {(revert None)})}") == 68);
    CHECK(least("{(if (iszero (slt (add -4 calldatasize) 64)) {(stop)} {(revert None)})}") == 68);
    CHECK(least("{(if (lt calldatasize 36) {(revert None)} {(stop)})}") == 36);
    CHECK(least("{(if (gt 36 calldatasize) {(revert None)} {(stop)})}") == 36);
    CHECK(least("{(if (gt calldatasize 35) {(stop)} {(revert None)})}") == 36);
    CHECK(least("{(if (le calldatasize 35) {(revert None)} {(stop)})}") == 36);
    // past the call's value, a write of memory
    CHECK(least("{(setmem (range 64 32) (sized 32 128)) (if callvalue {(revert None)} {(if (slt (add -4 calldatasize) 32) {(revert"
                " None)} {(stop)})})}") == 36);
    // no test, another one first, one that both sides go on from, one of a
    // computed size, an upper bound
    CHECK(least("{(stop)}") == -1);
    CHECK(least("{(if (eq caller 5) {(revert None)} {(if (lt calldatasize 36) {(revert None)} {(stop)})})}") == -1);
    CHECK(least("{(if (lt calldatasize 36) {(store 256 0 1 1) (revert None)} {(stop)})}") == -1);
    CHECK(least("{(if (lt calldatasize tmp1) {(revert None)} {(stop)})}") == -1);
    CHECK(least("{(if (gt calldatasize 36) {(revert None)} {(stop)})}") == -1);
}

TEST_CASE("r12 names: a function's name where it asks the size of its params (c00470)") {
    Fixture f;
    const u32 one = selector_of("updatenftgardenPercentage(uint256)");
    auto analysed = [&](std::string_view body) {
        FunctionInfo g = fn_of(one, body);
        ContractShared shared;
        shared.db = names_db();
        traits::analyse_function(g, shared);
        return g;
    };
    const std::string rest = " (store 256 0 5 (calldataload 4)) (stop)";
    const FunctionInfo own = analysed("{(if (slt (add -4 calldatasize) 32) {(revert None)} {" + rest + "})}");
    CHECK(own.name_known);
    CHECK(!own.name_unfit);
    CHECK(own.params.size() == 1);
    // (four words asked: estimatePaybackPerfectInOneToken(address,uint256,uint256,uint256)'s)
    const FunctionInfo other = analysed("{(if (slt (add -4 calldatasize) 128) {(revert None)} {" + rest + "})}");
    CHECK(!other.name_known);
    CHECK(other.name_unfit);
    // no size asked: nothing refuted
    const FunctionInfo none = analysed("{" + rest + "}");
    CHECK(none.name_known);
    CHECK(!none.name_unfit);
}

TEST_CASE("r12 names: a getter named after a function of params (c00042's render)") {
    Fixture f;
    const u32 render = selector_of("render(address,uint8,uint256)"), transfer = selector_of("transfer(address,uint256)"),
              total = selector_of("total()");
    const std::string get = "{(return (sized 32 (storage 64 0 9)))}";
    const std::string asked = "{(if (slt (add -4 calldatasize) 64) {(revert None)} {(store 256 0 param0 param1) (stop)})}";
    auto unfit = [&](std::vector<FunctionInfo> fns) {
        traits::refuse_unread_signatures(fns, names_db());
        std::string s;
        for (const FunctionInfo& g : fns) s += g.name_unfit ? '1' : '0';
        return s;
    };
    CHECK(unfit({fn_of(render, get), fn_of(transfer, asked), fn_of(total, get)}) == "100");
    // (a contract that asks no size: a compiler of before 2018, a getter's
    // unread params - nothing to go by)
    CHECK(unfit({fn_of(render, get), fn_of(total, get)}) == "00");
    CHECK(unfit({fn_of(render, get), fn_of(transfer, "{(store 256 0 param0 param1) (stop)}"), fn_of(total, get)}) == "000");
    // (a function that reads its params or their size: its own)
    CHECK(unfit({fn_of(render, "{(return (sized 32 (storage 64 0 param0)))}"), fn_of(transfer, asked)}) == "00");
    CHECK(unfit({fn_of(render, "{(return (sized 32 calldatasize))}"), fn_of(transfer, asked)}) == "00");
}
