// (r12) The rows of words a loop writes: see rows.hpp.
#include "simplify/rows.hpp"

#include <optional>

#include "algebra/construct.hpp"
#include "algebra/linear.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/smallvec.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"
#include "simplify/effects.hpp"
#include "simplify/filled.hpp"
#include "simplify/internal.hpp"

namespace pan::simplify {

namespace {

constexpr usize kMaxRows = 32;   // (the writes of an iteration)
constexpr i64 kMaxBy = 1 << 16;  // (the bytes a place moves by)

// The lines of the path of a loop's body that goes on to its CONTINUE, through
// the checks on the way: its writes of memory in their order, the names set on
// the way read as what they were set to - one set to what memory holds, or by a
// line that isn't a SETVAR, stays itself: a name of the loop, nothing before it.
struct Iteration {
    Value id;
    struct Write {
        Value range, value;
    };
    SmallVec<Write, 16> writes;
    SmallVec<Value, 8> names, values;

    Value at(Value e) const { return names.empty() ? e : substitute(e, names.span(), values.span()); }

    bool follow(Value list) {
        for (u32 depth = 0; depth < 256 && list.is_list(); ++depth) {
            Value on;
            for (u32 i = 0; i < list.size(); ++i) {
                poll();
                const Value x = list[i];
                const bool last = i + 1 == list.size();
                if (x.is(Op::SETVAR, 2)) {
                    const Value v = at(x[1]);
                    set(x[0], v.has_flags(F_MEM | F_MSIZE) ? Value() : v);
                    continue;
                }
                if (x.is(Op::SETMEM, 2)) {
                    if (!x[0].is(Op::RANGE, 2) || writes.size() >= kMaxRows) return false;
                    writes.push_back({at(x[0]), at(x[1])});
                    continue;
                }
                if (x.is(Op::CONTINUE, 2) && x[0] == id) return last && !writes.empty();
                if (last && (x.is(Op::IF, 3) || x.is(Op::MERGED_IF, 3))) {
                    const bool t = ends(x[1]) && !continues(x[1], id), e = ends(x[2]) && !continues(x[2], id);
                    if (t != e) {
                        on = t ? x[2] : x[1];
                        break;
                    }
                }
                // (any other line: it writes no memory, and goes on)
                const EffectSummary& s = summary(x);
                if ((s.writes & S_MEM) || continues(x, id) || ends(x) || (s.writes_any & S_VARS)) return false;
                if (!s.var_writes.nil())
                    for (Value n : s.var_writes.args()) set(n, Value());
            }
            if (on.nil()) return false;
            list = on;
        }
        return false;
    }

private:
    // (v NIL: whatever the line sets it to)
    void set(Value name, Value v) {
        for (usize i = 0; i < names.size(); ++i)
            if (names[i] == name) {
                values[i] = v.nil() ? name : v;
                return;
            }
        if (v.nil()) return;
        names.push_back(name);
        values.push_back(v);
    }
};

// e reads nothing the loop sets or changes
bool of_before(Value e, const loops::LoopSummary& ls) {
    const EffectSummary& s = summary(e);
    if ((s.reads_any & S_VARS) || changes(ls.effects, s)) return false;
    if (!ls.written.nil() && !s.var_reads.nil())
        for (Value n : ls.written.args())
            for (Value x : s.var_reads.args())
                if (x == n) return false;
    return true;
}

}  // namespace

bool apart(const Row& r, const Row& w, Value trips, const alg::Facts* facts) {
    const auto hull = [&](const Row& x) {
        return mem::make_range(x.start, x.by > 0 ? alg::mul(Value::small(x.by), trips) : Value::small(x.len));
    };
    if (mem::overlaps(hull(r), hull(w), facts) == Tri::False) return true;
    const auto place = [&](const Row& x) {
        return x.by > 0 ? alg::add(x.start, alg::mul(Value::small(x.by), mem::row_index())) : x.start;
    };
    return (r.by > 0 && mem::beside_rows(r.start, r.by, r.len, place(w), w.len, facts)) ||
           (w.by > 0 && mem::beside_rows(w.start, w.by, w.len, place(r), r.len, facts));
}

bool rows_of(Value loop, const alg::Facts* facts, Rows& out) {
    if (!loop.is(Op::WHILE, 4) || !loop[1].is_list() || !loop[3].is_list()) return false;
    const loops::LoopSummary& ls = loops::summary(loop);
    if (ls.breaks || ls.continues_outer || !ls.ind || !(ls.cont_effects.writes & S_MEM) || !ls.stepped.is_list()) return false;
    Iteration it;
    it.id = loop[2];
    if (!it.follow(loop[1])) return false;
    // (each variable of the loop as its start and the number of the iteration)
    SmallVec<Value, 8> from, to;
    const Value k = mem::row_index();
    {
        const Value starts = loop[3], stepped = ls.stepped;
        for (Value n : stepped.args()) {
            const std::optional<i64> by = moved_by(loop, n);
            if (!by) continue;
            for (Value x : starts.args())
                if (x.is(Op::SETVAR, 2) && x[0] == n) {
                    from.push_back(n);
                    to.push_back(alg::add(x[1], alg::mul(Value::small(*by), k)));
                }
        }
    }
    std::vector<Row> rows;
    bool moves = false;
    for (const Iteration::Write& w : it.writes) {
        const Value range = substitute(w.range, from.span(), to.span());
        if (!range.is(Op::RANGE, 2) || range.has_flags(F_MEM | F_MSIZE) || !range[1].is_small() || range[1].small_val() <= 0 ||
            range[1].small_val() > kMaxBy || !of_before(range, ls))
            return false;
        const alg::Linear l = alg::linear(range[0]);
        const Value c = l.coeff_of(k);
        if (!c.is_small() || c.small_val() < 0 || c.small_val() > kMaxBy) return false;
        Row r{alg::sub(range[0], alg::mul(c, k)), c.small_val(), range[1].small_val(), Value()};
        if (mem::reads_row_index(r.start) || (r.by > 0 && r.len > r.by)) return false;
        const Value bytes = mem::sized(range[1], substitute(w.value, from.span(), to.span()));
        if (!bytes.has_flags(F_MEM | F_MSIZE) && of_before(bytes, ls)) r.bytes = bytes;
        moves = moves || r.by > 0;
        // (the place of an earlier line of the iteration: written over)
        std::erase_if(rows, [&](const Row& x) { return x.start == r.start && x.by == r.by && x.len == r.len; });
        rows.push_back(r);
    }
    if (!moves) return false;
    const Value trips = loops::trips_under(loop, facts);
    if (trips.nil() || trips.has_flags(F_MEM | F_MSIZE) || !of_before(trips, ls)) return false;
    for (usize i = 0; i < rows.size(); ++i)
        for (usize j = 0; j < i; ++j)
            if ((rows[i].by > 0 || rows[j].by > 0) && !apart(rows[i], rows[j], trips, facts)) return false;
    out.trips = trips;
    out.writes = std::move(rows);
    return true;
}

}  // namespace pan::simplify
