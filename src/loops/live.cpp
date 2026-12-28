// What a loop leaves to the lines after it (round 12): the variables that
// some line reads, on a path from the loop's end, before that path sets them
// again (internal.hpp Live). Loops share their variables' names - one counter
// serves them all, each loop sets it anew -, so a name read somewhere in the
// function says nothing of the value this loop leaves in it.
//
// The usual walk: each list from its last line back, the names read after a
// line carried over it - those it sets taken out, those it reads put in -, a
// branch's list and what follows its if, a loop's body until its head's names
// change no more (a CONTINUE goes there, a path that falls off the body to
// the lines after the loop). A line whose jump isn't known reads everything.
#include "loops/internal.hpp"

#include <algorithm>
#include <iterator>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "simplify/effects.hpp"

namespace pan::loops::detail {

namespace {

bool before(Value a, Value b) noexcept { return a.raw() < b.raw(); }

}  // namespace

void Live::Names::add(Value n) {
    const auto it = std::lower_bound(of.begin(), of.end(), n, before);
    if (it == of.end() || *it != n) of.insert(it, n);
}

void Live::Names::add(const Names& o) {
    any |= o.any;
    if (o.of.empty()) return;
    std::vector<Value> both;
    both.reserve(of.size() + o.of.size());
    std::set_union(of.begin(), of.end(), o.of.begin(), o.of.end(), std::back_inserter(both), before);
    of = std::move(both);
}

// the names v reads (an expression, a line that holds no list of lines)
void Live::Names::add_reads(Value v) {
    const simplify::EffectSummary& s = simplify::summary(v);
    if (!(s.reads & simplify::S_VARS)) return;
    if (s.reads_any & simplify::S_VARS) any = true;
    if (!s.var_reads.nil())
        for (Value n : s.var_reads.args()) add(n);
}

void Live::Names::set(Value setvars) {
    for (Value l : setvars.args())
        if (l.is(Op::SETVAR, 2)) std::erase(of, l[0]);
    for (Value l : setvars.args())
        if (l.is(Op::SETVAR, 2)) add_reads(l[1]);
        else any = true;
}

Live::Live(Value trace) { list(trace, Names{}); }

Live::Names Live::list(Value t, const Names& out) {
    Names in = out, past = out;
    if (!t.is_list()) return in;
    check_stack();
    for (u32 i = t.size(); i-- > 0;) {
        poll();
        const Value l = t[i];
        if (l.is(Op::WHILE, 4)) {
            after_[l.raw()].add(in);
            later_[l.raw()].add(past);
        }
        past = in;
        in = line(l, in);
    }
    return in;
}

Live::Names Live::line(Value l, const Names& out) {
    Names in;
    if (!l.is_expr()) return out;
    switch (l.op()) {
        case Op::SETVAR: {
            in = out;
            in.set(mk_list({l}));
            return in;
        }
        case Op::IF:
        case Op::MERGED_IF:
            in = list(l[1], out);
            in.add(list(l[2], out));
            in.add_reads(l[0]);
            return in;
        case Op::WHILE: {
            const u64 id = l[2].raw();
            open_.push_back(id);
            for (;;) {
                Names head = list(l[1], out);
                head.add(out);
                head.add_reads(l[0]);
                Names& was = heads_[id];
                head.add(was);
                if (head == was) break;
                was = std::move(head);
            }
            open_.pop_back();
            in = heads_[id];
            if (l[3].is_list()) in.set(l[3]);
            else in.any = true;
            return in;
        }
        case Op::CONTINUE:
            if (l.size() != 2 || !l[1].is_list() || std::find(open_.begin(), open_.end(), l[0].raw()) == open_.end()) {
                in.any = true;
                return in;
            }
            in = heads_[l[0].raw()];
            in.set(l[1]);
            return in;
        default: break;
    }
    const simplify::EffectSummary& s = simplify::summary(l);
    if (s.control & simplify::C_JUMPS) in.any = true;
    else if (!s.always_ends()) in = out;
    in.add_reads(l);
    return in;
}

bool Live::reads(const std::unordered_map<u64, Names>& m, Value loop, Value name) {
    const auto it = m.find(loop.raw());
    return it == m.end() || it->second.any || std::binary_search(it->second.of.begin(), it->second.of.end(), name, before);
}

}  // namespace pan::loops::detail
