// Whether the signature the database gives a selector is a function's own
// (signature.hpp).
#include "analysis/signature.hpp"

#include "analysis/traits.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "sigdb.hpp"

namespace pan::traits {

namespace {

// a branch that only fails, whatever memory it writes first
bool only_fails(Value t) {
    if (!t.is_trace() || t.size() == 0) return false;
    for (u32 i = 0; i + 1 < t.size(); ++i)
        if (!t[i].is(Op::SETMEM) && !t[i].is(Op::SETVAR)) return false;
    const Value last = t[t.size() - 1];
    return last.is(Op::REVERT) || last.is(Op::INVALID);
}

// x as calldatasize + k
std::optional<i64> size_plus(Value x) {
    if (x.is_leaf() && x.op() == Op::CALLDATASIZE) return 0;
    if (x.is(Op::ADD, 2) && x[0].is_small() && x[1].is_leaf() && x[1].op() == Op::CALLDATASIZE) return x[0].small_val();
    return std::nullopt;
}

// the least calldatasize where the comparison is what `holds` says
std::optional<u64> least_of(Value cond, bool holds) {
    while (cond.is(Op::ISZERO, 1)) {
        cond = cond[0];
        holds = !holds;
    }
    if (!cond.is_expr() || cond.size() != 2) return std::nullopt;
    // (as x < c or x <= c, x the size plus a constant)
    bool less = false, equal = false, x_first = true;
    switch (cond.op()) {
        case Op::LT:
        case Op::SLT: less = true; break;
        case Op::LE:
        case Op::SLE: less = equal = true; break;
        case Op::GT:
        case Op::SGT: break;
        case Op::GE:
        case Op::SGE: equal = true; break;
        default: return std::nullopt;
    }
    std::optional<i64> k = size_plus(cond[0]);
    Value c = cond[1];
    if (!k) {
        k = size_plus(cond[1]);
        c = cond[0];
        x_first = false;
    }
    if (!k || !c.is_small()) return std::nullopt;
    if (!x_first) less = !less;   // (c < x: x > c)
    if (less == holds) return std::nullopt;   // (an upper bound of the size)
    // x < c fails: x >= c; x <= c fails: x >= c + 1; x > c holds: x >= c + 1
    const bool past = less ? equal : !equal;
    const i64 at = c.small_val() + (past ? 1 : 0) - *k;
    if (at < 0) return std::nullopt;
    return u64(at);
}

bool reads_calldata(Value v, Memo<Value, u8>& seen) {
    check_stack();
    if (v.is_name(NameKind::PARAM)) return true;
    if (v.is_leaf()) return v.op() == Op::CALLDATASIZE;
    if (!(v.is_expr() || v.is_list()) || v.is(Op::ASM) || !seen.add(v)) return false;
    poll();
    if (v.is(Op::CALLDATALOAD) || v.is(Op::CALLDATA_BYTES)) return true;
    for (Value c : v.children())
        if (reads_calldata(c, seen)) return true;
    return false;
}

}  // namespace

std::optional<u64> calldata_least(Value body) {
    while (body.is_trace()) {
        Value next;
        for (Value l : body.args()) {
            poll();
            if (l.is(Op::SETMEM) || l.is(Op::SETVAR) || l.is(Op::ASM)) continue;
            if (!l.is(Op::IF, 3)) return std::nullopt;
            const bool then_fails = only_fails(l[1]), else_fails = only_fails(l[2]);
            if (then_fails == else_fails) return std::nullopt;
            if (const auto n = least_of(l[0], else_fails)) return n;
            // (the call's value asked first: the next test)
            Value v = l[0];
            while (v.is(Op::ISZERO, 1)) v = v[0];
            if (!(v.is_leaf() && v.op() == Op::CALLVALUE)) return std::nullopt;
            const Value goes_on = then_fails ? l[2] : l[1];
            if (goes_on.size() > 0) {
                next = goes_on;
                break;
            }
        }
        if (next.nil()) return std::nullopt;
        body = next;
    }
    return std::nullopt;
}

u64 head_bytes(const sigdb::Entry& entry) { return 32 * u64(abi_params(entry).size()); }

bool signature_fits(Value body, const sigdb::Entry& entry) {
    const std::optional<u64> n = calldata_least(body);
    return !n || *n == 4 + head_bytes(entry);
}

void refuse_unread_signatures(std::span<FunctionInfo> functions, const sigdb::Database* db) {
    if (!db) return;
    std::vector<FunctionInfo*> unread;
    usize asked = 0;
    for (FunctionInfo& f : functions) {
        if (f.kind != FunctionInfo::Kind::Selector || f.name_unfit || f.problem || !f.trace.is_trace()) continue;
        const auto e = db->function(f.selector);
        if (!e || !e->known() || head_bytes(*e) == 0) continue;
        poll();
        if (calldata_least(f.trace)) {
            ++asked;
            continue;
        }
        Memo<Value, u8> seen;
        if (reads_calldata(f.trace, seen)) return;  // (one of params that asks no size: nothing to go by)
        unread.push_back(&f);
    }
    if (asked == 0) return;
    for (FunctionInfo* f : unread) {
        f->name_unfit = true;
        f->name_known = false;
        f->params.clear();
    }
}

}  // namespace pan::traits
