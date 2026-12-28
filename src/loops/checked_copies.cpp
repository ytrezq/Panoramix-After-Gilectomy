// (r12) A loop that checks each element it copies is the loop of its checks,
// then the copy (internal.hpp checked_copy).
//
//   while idx < n:                              while idx < n:
//       require cd[s] == address(cd[s])             require cd[s] == address(cd[s])
//       mem[t] = address(cd[s])           ->        idx, s = idx + 1, s + 32
//       idx, s, t = idx + 1, s + 32, t + 32     mem[t0 len 32 * n] = call.data[s0 len 32 * n]
//
// What a decoder makes of an `address[]`: left a loop, the array is raw memory
// in all that reads it, a call's arguments, a hash, an event.
//
// Proof. The body is one write of memory (the line W), checks - each an if one
// branch of which fails, reading no memory -, variables set to values, and
// the CONTINUE at its end: no line leaves the loop but its test and a check
// that fails, none has another effect. Suppose no iteration reads a byte of
// what W writes at any of them but W itself. Then the checks, the variables,
// the test and the steps are at each iteration what they are in the loop
// without W, which makes the same iterations: it fails at the same check with
// the same data (the memory it leaves is thrown away with the run), or ends by
// the test with the same variables. In that case the writes of W, moved after
// it, are made in the same order at the same places; what they read is what
// they read before (the elements: to_setmem's proof, that no iteration reads
// a word an earlier one wrote). The write of an element under a mask the
// iteration's check says changes nothing is the write of the element.
#include <algorithm>
#include <optional>
#include <span>

#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "loops/internal.hpp"
#include "mem/memory.hpp"

namespace pan::loops::detail {

namespace {

constexpr u32 kMaxLines = 24;  // (of a body looked at)

Value word_of(Value x) { return x.is(Op::SIZED, 2) && x[0] == Value::small(32) ? x[1] : x; }

// the first word of the calldata or of memory e reads, not under another
Value element_of(Value e) {
    if (e.is(Op::CALLDATALOAD, 1) || (e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2) && e[0][1] == Value::small(32))) return e;
    if (!e.is_expr()) return Value();
    check_stack();
    for (Value a : e.args())
        if (const Value x = element_of(a); !x.nil()) return x;
    return Value();
}

}  // namespace

std::optional<CheckedCopy> checked_copy(Value w) {
    if (!w.is(Op::WHILE, 4) || !w[1].is_list() || !w[3].is_list() || w.has_flags(F_MSIZE)) return std::nullopt;
    SmallVec<Value, 8> vars;
    setvar_names(w[3], vars);
    SmallVec<Value, 16> lines;          // the body's without the write, in a row
    SmallVec<NamePair, 8> given;        // the variables the body sets, and to what
    const auto as_given = [&](Value e) {
        Subst s;
        for (const NamePair& p : given) s.add(p.name, p.value);
        return given.empty() ? e : s(e);
    };
    alg::Facts known;  // what the checks say
    Value write, range, value, cont;
    bool checks = false;
    Value body = w[1];
    for (u32 i = 0; i < body.size(); ++i) {
        poll();
        if (lines.size() > kMaxLines) return std::nullopt;
        const Value l = body[i];
        const bool last = i + 1 == body.size();
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            const auto stops = [](Value arm) { return fails(arm) && !(simplify::summary(arm).reads & simplify::S_MEM); };
            const bool a = stops(l[1]), b = stops(l[2]);
            if (a == b) return std::nullopt;
            const Value rest = l[a ? 2 : 1];
            if (!rest.is_list() || (rest.size() != 0 && !last)) return std::nullopt;
            // (one after the write says as much of the element: the run goes on
            // past every check of every iteration, or its memory is lost)
            known = known.with(as_given(l[0]), !a);
            checks = true;
            if (rest.size() == 0) {
                lines.push_back(l);
                continue;
            }
            // (the rest of the body in the branch that goes on)
            const Value none = mk_trace(std::span<const Value>());
            const Value c = mk_like(l, std::span<const Value>({l[0], a ? l[1] : none, a ? none : l[2]}));
            cx().pcs.inherit(c, l);
            lines.push_back(c);
            body = rest;
            i = u32(-1);
            continue;
        }
        if (l.is(Op::SETVAR, 2)) {
            for (Value v : vars)
                if (v == l[0]) return std::nullopt;
            for (const NamePair& p : given)
                if (p.name == l[0]) return std::nullopt;
            const Value x = as_given(l[1]);
            given.push_back(NamePair{l[0], x});
            lines.push_back(l);
            continue;
        }
        if (l.is(Op::SETMEM, 2)) {
            if (!write.nil() || !l[0].is(Op::RANGE, 2) || l[0][1] != Value::small(32)) return std::nullopt;
            write = l;
            range = as_given(l[0]);
            value = as_given(word_of(l[1]));
            continue;
        }
        if (!l.is(Op::CONTINUE, 2) || l[0] != w[2] || !last) return std::nullopt;
        cont = l;
        lines.push_back(l);
    }
    if (write.nil() || cont.nil() || !checks) return std::nullopt;
    // the element as it is, where the checks say the mask is nothing
    // (the comparison either way round)
    const auto same = [&](Value a, Value b) { return known.is_known(alg::cmp(Op::EQ, a, b)) == Tri::True || known.is_known(alg::cmp(Op::EQ, b, a)) == Tri::True; };
    if (const Value x = element_of(value); !x.nil() && x != value && same(value, x)) value = x;
    // the write alone at each iteration, by the loop's own variables
    const Value steps = as_given(cont[1]);
    if (steps != cont[1] && steps.has_flags(F_MEM)) return std::nullopt;
    for (const NamePair& p : given)
        for (Value e : {w[0], w[3], range, value, steps})
            if (reads_name(e, p.name)) return std::nullopt;
    const Value set = mk(Op::SETMEM, range, mem::sized(Value::small(32), value));
    cx().pcs.inherit(set, write);
    const Value on = mk(Op::CONTINUE, w[2], steps);
    cx().pcs.inherit(on, cont);
    const Value first = mk(Op::WHILE, w[0], mk_trace(lines.span()), w[2], w[3]);
    cx().pcs.inherit(first, w);
    const Value second = mk(Op::WHILE, w[0], mk_trace(std::span<const Value>({set, on})), w[2], w[3]);
    cx().pcs.inherit(second, w);
    return CheckedCopy{first, second};
}

Value without_idle(Value loop, std::span<const Value> finals, SmallVec<Value, 8>& after) {
    const Value body = loop[1], steps = body[body.size() - 1][1], starts = loop[3];
    const auto idle = [&](Value v) {
        if (reads_name(loop[0], v)) return false;
        for (u32 i = 0; i + 1 < body.size(); ++i)
            if (reads_name(body[i], v)) return false;
        for (Value x : steps.args())
            if (x[0] != v && reads_name(x[1], v)) return false;
        return std::any_of(finals.begin(), finals.end(), [&](Value x) { return x.is(Op::SETVAR, 2) && x[0] == v; });
    };
    SmallVec<Value, 8> kept, on;
    for (Value x : starts.args()) {
        if (!x.is(Op::SETVAR, 2)) return loop;
        if (idle(x[0])) {
            for (Value f : finals)
                if (f.is(Op::SETVAR, 2) && f[0] == x[0]) after.push_back(f);
        } else {
            kept.push_back(x);
        }
    }
    if (after.empty()) return loop;
    for (Value x : steps.args())
        if (std::none_of(after.begin(), after.end(), [&](Value f) { return f[0] == x[0]; })) on.push_back(x);
    SmallVec<Value, 16> lines(body.args());
    const Value next = mk(Op::CONTINUE, loop[2], mk_like(steps, on.span()));
    cx().pcs.inherit(next, body[body.size() - 1]);
    lines.back() = next;
    const Value r = mk(Op::WHILE, loop[0], mk_trace(lines.span()), loop[2], mk_like(loop[3], kept.span()));
    cx().pcs.inherit(r, loop);
    return r;
}

bool reads_apart(Value loop, Value range, const alg::Facts* facts) {
    const LoopSummary& s = summary(loop);
    if (s.mem_reads_any) return false;
    if (s.mem_reads.nil()) return true;
    for (Value r : s.mem_reads.args())
        if (mem::overlaps(r, range, facts) != Tri::False) return false;
    return true;
}

}  // namespace pan::loops::detail
