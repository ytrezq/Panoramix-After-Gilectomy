// The folder (python folder.py, asm folder.s): a trace's paths folded back
// into the display form - shared beginnings and endings once,
// if-without-else where a branch ends, the ifs whose branches begin alike
// with those lines above them (when they don't change what the condition
// reads: lot 7's effect summaries).
//
//   as_paths     the trace unfolded into its branchless paths: an IF that
//                is a trace's last line splits the path (its condition, or
//                its negation, an item of each); an IF followed by more lines
//                (its branches join again) folded on its own, kept as one
//                opaque MERGED_IF item
//   fold_paths   the paths of a level share a beginning and an end: taken
//                off all of them at once, the rest grouped by their first
//                item (a condition or its negation) into an or of two
//                alternatives, recursively - on stretches (start, trim) of the
//                paths, not copies (python's n^3 for n nested ifs is n^2)
//   flatten, cleanup_ors, make_ifs, merge_ifs, fold_aux: python's
//
// The items of a path are Values (hash-consed on the fold's context: equal
// items are equal words): a line; a condition LIST[0|1, cond] (1: its
// negation); an or LIST[2, LIST(alternative), LIST(alternative)] or,
// one-sided, LIST[3, LIST(alternative)].
//
// What it makes is equivalent to the trace (the same effects for every
// input, ir.md 4): a fold that can't (python's asserts) throws FoldFail
// and the trace is left as it is.
#include <algorithm>
#include <array>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/evmint.hpp"
#include "mem/memory.hpp"
#include "output/fold.hpp"
#include "output/print.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::output::detail {

namespace {

// python's asserts and its failures in fold_or: the fold isn't made
struct FoldFail {};

constexpr i64 TAG_COND = 0, TAG_NEG = 1, TAG_OR2 = 2, TAG_OR1 = 3;

// a path on the fold's budget (its memory counted: FOLD_LIMIT)
using Path = std::pmr::vector<Value>;
std::pmr::memory_resource* res() { return cx().budget.resource(); }
template <class It>
Path path_of(It b, It e)
{
    return Path(b, e, res());
}

bool is_small(Value v, i64 x) noexcept { return v.is_small() && v.small_val() == x; }

// ---- items ----
bool is_cond(Value it) noexcept
{
    return it.is_list() && !it.is_trace() && it.size() == 2 && (is_small(it[0], TAG_COND) || is_small(it[0], TAG_NEG));
}
bool is_or(Value it) noexcept
{
    return it.is_list() && !it.is_trace() && it.size() >= 2 && (is_small(it[0], TAG_OR2) || is_small(it[0], TAG_OR1));
}
bool is_or2(Value it) noexcept { return it.is_list() && !it.is_trace() && it.size() == 3 && is_small(it[0], TAG_OR2); }
bool is_or1(Value it) noexcept { return it.is_list() && !it.is_trace() && it.size() == 2 && is_small(it[0], TAG_OR1); }

// a condition as an item: its base (no BOOL, no ISZERO of it) and polarity
Value cond_item(Value c, bool neg)
{
    for (;;) {
        if (c.is(Op::BOOL, 1)) {
            c = c[0];
            continue;
        }
        if (c.is(Op::ISZERO, 1)) {
            c = c[0];
            neg = !neg;
            continue;
        }
        break;
    }
    return mk_list({Value::small(neg ? TAG_NEG : TAG_COND), c});
}
// the condition an item tests (python's line[1][0] as an if's condition)
Value cond_value(Value it)
{
    if (!is_cond(it))
        throw FoldFail{};
    return is_small(it[0], TAG_NEG) ? alg::iszero(it[1]) : it[1];
}
bool complementary(Value a, Value b) noexcept { return is_cond(a) && is_cond(b) && a[1] == b[1] && a[0] != b[0]; }

Value mk_or2(std::span<const Value> a, std::span<const Value> b)
{
    return mk_list({Value::small(TAG_OR2), mk_list(a), mk_list(b)});
}
Value mk_or1(std::span<const Value> a) { return mk_list({Value::small(TAG_OR1), mk_list(a)}); }
std::span<const Value> alt(Value orv, u32 k) { return orv[1 + k].args(); }

// python's TERMINATING (ends_exec's)
bool terminating(Value l) noexcept
{
    switch (l.op()) {
        case Op::RETURN:
        case Op::STOP:
        case Op::SELFDESTRUCT:
        case Op::INVALID:
        case Op::REVERT:
        case Op::CONTINUE:
        case Op::UNDEFINED:
        case Op::LEAVE:
            return true;
        default:
            return false;
    }
}

bool one_sided(Value l) noexcept { return l.is(Op::IF, 3) && (!l[2].is_list() || l[2].size() == 0); }

Value if_line(Value cond, std::span<const Value> t, std::span<const Value> f)
{
    return mk(Op::IF, cond, mk_trace(t), mk_trace(f));
}

// a line that ends the run and prints as one line wherever it's copied: a
// stop, an invalid, a revert of a Panic or of a custom error without params,
// a return of data no memory holds
// (not an aborted path, nor a revert or return of memory, nor an Error the
// printer may show word by word)
bool prints_whole(Value l) noexcept
{
    if (!l.is_expr())
        return false;
    switch (l.op()) {
        case Op::STOP:
        case Op::INVALID:
            return true;
        case Op::RETURN:
            return !(simplify::summary(l).reads & simplify::S_MEM);
        case Op::REVERT: {
            if (l.size() != 1 || (simplify::summary(l).reads & simplify::S_MEM))
                return false;
            const Value d = l[0];
            // (a custom error without params; a Panic)
            if (d.is(Op::SIZED, 2) && is_small(d[0], 4) && d[1].is_int())
                return true;
            if (d.is(Op::DATA, 2) && d[0].is(Op::SIZED, 2) && is_small(d[0][0], 4) && is_small(d[0][1], 0x4e487b71))
                return true;
            // (a custom error of up to three params, each a variable or a
            // number: TimelockController's `revert with 0x5ead8eb5, _12, 4`,
            // its id named once the guards' copies of its hash are one)
            // (not an Error(string): the printer may show it word by word)
            if (!d.is(Op::DATA) || d.size() < 2 || d.size() > 4 || !d[0].is(Op::SIZED, 2) || !is_small(d[0][0], 4) ||
                !d[0][1].is_int() || is_small(d[0][1], 0x08c379a0))
                return false;
            for (u32 k = 1; k < d.size(); ++k) {
                const Value p = d[k].is(Op::SIZED, 2) && is_small(d[k][0], 32) ? d[k][1] : d[k];
                if (!(p.is_int() || p.is_name()))
                    return false;
            }
            return true;
        }
        default:
            return false;
    }
}

// a return of the word 0 (python's ("return", 0))
bool return_zero(Value l) noexcept
{
    if (!l.is(Op::RETURN, 1))
        return false;
    Value d = l[0];
    if (d.is(Op::DATA, 1))
        d = d[0];
    return d.is(Op::SIZED, 2) && is_small(d[0], 32) && is_small(d[1], 0);
}

// does v read the gas left or the memory's size (python changes_read: any
// line changes them)
bool reads_gas_or_msize(Value v, std::vector<u64>& seen)
{
    if (v.is_leaf())
        return v.op() == Op::GAS || v.op() == Op::MSIZE;
    if (v.is_name(NameKind::MSIZE_VAR))
        return true;
    if (!v.is_expr() && !v.is_list())
        return false;
    if (!(v.flags() & (F_STATE | F_MSIZE)))
        return false;
    if (std::find(seen.begin(), seen.end(), v.raw()) != seen.end())
        return false;
    seen.push_back(v.raw());
    check_stack();
    for (const Value a : v.args())
        if (reads_gas_or_msize(a, seen))
            return true;
    return false;
}
bool reads_gas_or_msize(Value v)
{
    std::vector<u64> seen;
    return reads_gas_or_msize(v, seen);
}

}  // namespace

// ---- the folder ---------------------------------------------------------------------------

class Folder {
public:
    Value fold(Value trace);

private:
    void as_paths(Value trace, Path& path, std::pmr::vector<Path>& out);
    Path fold_stretches(std::vector<const Path*> paths, usize start, usize trim);
    std::pair<Value, Path> fold_or_stretches(std::vector<const Path*> sides, usize start, usize trim);
    std::optional<std::pair<usize, usize>> split_stretches(const std::vector<const Path*>& a_sides,
                                                           const std::vector<const Path*>& b_sides, const Path& shortest,
                                                           const Path& longest, usize start, usize trim);
    Path flatten(std::span<const Value> path);
    Path try_merge(Path one, Path two);
    bool ends_exec(std::span<const Value> path);
    Path cleanup_ors(std::span<const Value> path);
    std::vector<Value> make_ifs(std::span<const Value> path);
    std::vector<Value> merge_ifs(std::span<const Value> path);
    std::pair<std::vector<Value>, std::pair<std::vector<Value>, std::vector<Value>>> try_merge_ifs(
        Value cond, std::span<const Value> t, std::span<const Value> f);
    std::vector<Value> fold_aux(std::span<const Value> trace);
    void join_if(Value cond, std::vector<Value> t, std::vector<Value> f, std::vector<Value>& out);
    bool changes_read(Value line, Value cond);
    std::vector<Value> guard_tails(std::vector<Value> lines);
    std::vector<Value> lighter_guards(std::vector<Value> lines);
    bool end_guard(std::vector<Value>& lines);
    Value exit_guards(Value body);
    void set_through(std::vector<Value>& skip) const;

public:
    // the lines of the function that read each variable
    void count_readers(Value trace);

private:
    // the id of the loop whose body is being folded (nil: no loop's)
    Value loop_;
    std::unordered_map<u64, u32> readers_;
};

// python's fold: the trace itself when it can't
Value Folder::fold(Value trace)
{
    check_stack();
    if (!trace.is_trace())
        return trace;
    try {
        std::pmr::vector<Path> paths(res());
        {
            Path path(res());
            as_paths(trace, path, paths);
        }
        // meta_fold_paths
        std::vector<const Path*> for_merge;
        for (const Path& p : paths)
            if (!p.empty())
                for_merge.push_back(&p);
        Path output = fold_stretches(for_merge, 0, 0);
        paths.clear();
        output = flatten(output);
        output = cleanup_ors(output);
        std::vector<Value> lines = make_ifs(output);
        lines = merge_ifs(lines);
        lines = fold_aux(lines);
        lines = guard_tails(std::move(lines));
        lines = lighter_guards(std::move(lines));
        return mk_trace(std::span<const Value>(lines.data(), lines.size()));
    } catch (const FoldFail&) {
        return trace;  // (python: "folder failed in a function", the trace unfolded)
    }
}

// the trace's branchless paths, path the items before it (restored on return);
// an IF followed by more lines folded on its own
void Folder::as_paths(Value trace, Path& path, std::pmr::vector<Path>& out)
{
    check_stack();
    const usize base = path.size();
    const u32 n = trace.size();
    for (u32 i = 0; i < n; ++i) {
        poll();
        const Value line = trace[i];
        if (line.is(Op::IF, 3)) {
            if (i + 1 < n) {
                // the branches merge again and the trace goes on after the if:
                // each branch folded on its own, the if a single item
                path.push_back(mk(Op::MERGED_IF, line[0], fold(line[1]), fold(line[2])));
                continue;
            }
            const usize at = path.size();
            path.push_back(cond_item(line[0], false));
            as_paths(line[1], path, out);
            path.resize(at);
            path.push_back(cond_item(line[0], true));
            as_paths(line[2], path, out);
            path.resize(base);
            return;
        }
        path.push_back(line);
    }
    out.push_back(path);
    path.resize(base);
}

// the statements of v (a line, an item of a path), those of its branches and
// loops with it, up to cap
u32 statements(Value v, u32 cap)
{
    if (cap == 0)
        return 0;
    u32 n = v.is_expr() ? 1 : 0;
    if (!(v.is_trace() || (v.is_expr() && (v.is(Op::IF) || v.is(Op::MERGED_IF) || v.is(Op::WHILE)))))
        return n;
    check_stack();
    for (const Value a : v.args())
        if (n < cap && (a.is_trace() || (v.is_trace() && a.is_expr())))
            n += statements(a, cap - n);
    return n;
}

// (r12, not python's) Of the longest paths, as many items each, the one that
// prints the most is the last - the one that goes on after the guards the
// others make (main_last): an if whose branches join again is one item
// whatever it holds, and a line of memory fewer in the path that goes on (the
// word it read known: a variable) made it as long as the failure's three
// lines before it, which then went on after it, the rest of the function
// nested under each check's negation (c00669's borrow, five levels deeper).
void heaviest_last(std::vector<const Path*>& paths)
{
    const usize n = paths.size();
    constexpr u32 cap = 1000;
    auto weight = [&](const Path* p) {
        u32 w = 0;
        for (const Value x : *p)
            if (w < cap)
                w += statements(x, cap - w);
        return w;
    };
    usize best = n - 1;
    u32 most = 0;
    for (usize k = n; k-- > 0 && paths[k]->size() == paths[n - 1]->size();) {
        const u32 w = weight(paths[k]);
        if (w > most) {
            most = w;
            best = k;
        }
    }
    if (best != n - 1)
        std::rotate(paths.begin() + i64(best), paths.begin() + i64(best) + 1, paths.end());
}

// (not python's) The longest of the paths sorted by length - the last: the
// side of an or holding it is the second, the one printed after the guard
// the other side makes - is one that returns rather than one that fails
// when they are as long: `if 66 != len: revert ...` then the main path to
// its return, not `if 66 == len: ... return` nested and the failure left as
// the side that goes on, where the failures of the shorter paths join it -
// each guard of 0x031's getSignerAddress one level deeper, all of it under
// `if _signature.length:` (round 7: the memory pass reading ecrecover's
// output made its branch as short as the length's revert). A path's end is
// its trace's last line (the same for all where they share their end).
void main_last(std::vector<const Path*>& paths)
{
    if (paths.size() < 2)
        return;
    heaviest_last(paths);
    auto ends = [](const Path* p, bool fail) {
        if (p->empty())
            return false;
        const Value l = p->back();
        return fail ? l.is(Op::REVERT) || l.is(Op::INVALID) : l.is(Op::RETURN) || l.is(Op::STOP);
    };
    const usize n = paths.size();
    if (!ends(paths[n - 1], true))
        return;
    for (usize k = n - 1; k-- > 0 && paths[k]->size() == paths[n - 1]->size();)
        if (ends(paths[k], false)) {
            std::rotate(paths.begin() + i64(k), paths.begin() + i64(k) + 1, paths.end());
            return;
        }
}

// python's _fold_stretches: fold_path_lists of [path[start : len(path) - trim] for path in paths]
Path Folder::fold_stretches(std::vector<const Path*> paths, usize start, usize trim)
{
    check_stack();
    poll();
    if (paths.empty())
        return Path(res());
    if (paths.size() == 1) {
        const Path& p = *paths[0];
        return path_of(p.begin() + i64(start), p.end() - i64(trim));
    }
    std::stable_sort(paths.begin(), paths.end(), [](const Path* a, const Path* b) { return a->size() > b->size(); });
    // the lines all the paths begin with, as the first (the longest) does,
    // and those they all end with - all of it at most
    const Path& first = *paths[0];
    const usize f_end = first.size() - trim;
    usize begin = 0;
    while (begin < f_end - start &&
           std::all_of(paths.begin(), paths.end(), [&](const Path* p) {
               return p->size() - trim - start > begin && (*p)[start + begin] == first[start + begin];
           }))
        ++begin;
    usize end = 0;
    while (end < f_end - start && std::all_of(paths.begin(), paths.end(), [&](const Path* p) {
               return p->size() - trim - start > end && (*p)[p->size() - trim - 1 - end] == first[f_end - 1 - end];
           }))
        ++end;
    Path output = path_of(first.begin() + i64(start), first.begin() + i64(start + begin));
    const Path ending = path_of(first.begin() + i64(f_end - end), first.begin() + i64(f_end));
    // the paths without them (those too short for both, without the
    // beginning, aren't in the or - none is, from as_paths: a condition item
    // is shared by no path taking the other side at every if of its
    // condition, so the beginning and the ending hold lines only, and two
    // paths or more of a level each hold a condition item between them;
    // review 2026-11-02, 15-output1 F1)
    start += begin;
    if (end > 0) {
        std::vector<const Path*> kept;
        for (const Path* p : paths)
            if (p->size() - trim - start >= end)
                kept.push_back(p);
        paths = std::move(kept);
        trim += end;
    }
    std::stable_sort(paths.begin(), paths.end(), [](const Path* a, const Path* b) { return a->size() < b->size(); });
    main_last(paths);
    auto [ors, rest] = fold_or_stretches(paths, start, trim);
    if (!ors.nil())
        output.push_back(ors);
    output.insert(output.end(), rest.begin(), rest.end());
    output.insert(output.end(), ending.begin(), ending.end());
    return output;
}

// python's _fold_or_stretches: the or of the sides' stretches (sorted by
// length), and what's left folded
std::pair<Value, Path> Folder::fold_or_stretches(std::vector<const Path*> sides, usize start, usize trim)
{
    if (sides.empty())
        return {Value(), Path(res())};
    if (sides.size() == 1) {
        // (python's fold_or fails on one side: here, the side itself)
        const Path& p = *sides[0];
        return {Value(), path_of(p.begin() + i64(start), p.end() - i64(trim))};
    }
    if (sides[0]->size() - trim == start)
        throw FoldFail{};  // (an empty side: python's fold_or fails)
    const Path& longest = *sides.back();
    const Value l0 = longest[start];
    usize i = 0;
    while ((*sides[i])[start] == l0) {
        ++i;
        if (i == sides.size())
            throw FoldFail{};  // (they all begin alike: fold_or fails)
    }
    const Path& shortest = *sides[i];
    const Value s0 = shortest[start];
    for (const Path* s : sides)
        if ((*s)[start] != l0 && (*s)[start] != s0)
            throw FoldFail{};  // (another first line: fold_or fails)
    // the sides beginning with the shortest's first line, and the others, with the longest's
    std::vector<const Path*> a_sides, b_sides;
    for (const Path* s : sides)
        ((*s)[start] == s0 ? a_sides : b_sides).push_back(s);
    if (2 * a_sides.size() == sides.size()) {
        if (const auto best = split_stretches(a_sides, b_sides, shortest, longest, start, trim)) {
            const auto [idx1, idx2] = *best;
            // python's or_op(shortest[start:start+idx1], longest[start:start+idx2]): sorted by length
            std::span<const Value> sa(shortest.data() + start, idx1), lb(longest.data() + start, idx2);
            const Value ors = sa.size() <= lb.size() ? mk_or2(sa, lb) : mk_or2(lb, sa);
            return {ors, fold_stretches(a_sides, start + idx1, trim)};
        }
    }
    // cut the first line, merge the remaining paths if possible
    Path s1 = fold_stretches(a_sides, start + 1, trim);
    Path s2 = fold_stretches(b_sides, start + 1, trim);
    s1.insert(s1.begin(), s0);
    s2.insert(s2.begin(), l0);
    return {mk_or2(s1, s2), Path(res())};
}

// python's _split_stretches: the first pair (idx1 lines of the shortest,
// idx2 of the longest) that splits the or in two - the sides beginning
// with those lines all of them, as many of each, with the same rest after
// them
std::optional<std::pair<usize, usize>> Folder::split_stretches(const std::vector<const Path*>& a_sides,
                                                                const std::vector<const Path*>& b_sides,
                                                                const Path& shortest, const Path& longest, usize start,
                                                                usize trim)
{
    const i64 s_len = i64(shortest.size() - trim - start);
    const i64 l_len = i64(longest.size() - trim - start);
    const i64 d = i64(b_sides[0]->size()) - i64(a_sides[0]->size());
    for (usize k = 0; k < a_sides.size(); ++k)
        if (i64(b_sides[k]->size()) - i64(a_sides[k]->size()) != d)
            return std::nullopt;
    i64 hi_a = 0;
    while (hi_a < s_len && std::all_of(a_sides.begin(), a_sides.end(), [&](const Path* a) {
               return i64(a->size() - trim - start) > hi_a && (*a)[start + usize(hi_a)] == shortest[start + usize(hi_a)];
           }))
        ++hi_a;
    i64 hi_b = 0;
    while (hi_b < l_len && std::all_of(b_sides.begin(), b_sides.end(), [&](const Path* b) {
               return i64(b->size() - trim - start) > hi_b && (*b)[start + usize(hi_b)] == longest[start + usize(hi_b)];
           }))
        ++hi_b;
    i64 lo = std::max<i64>(1, 1 - d);
    const i64 hi = std::min({hi_a, s_len - 1, l_len - 1 - d, hi_b - d});
    for (usize k = 0; k < a_sides.size(); ++k) {
        poll();
        if (lo > hi)
            return std::nullopt;
        const Path& a = *a_sides[k];
        const Path& b = *b_sides[k];
        const i64 a_end = i64(a.size() - trim), b_end = i64(b.size() - trim);
        // (the lines past lo end alike, or lo is past it)
        const i64 n = std::min(a_end - i64(start) - lo, b_end - i64(start));
        i64 i = 0;
        while (i < n && a[usize(a_end - 1 - i)] == b[usize(b_end - 1 - i)])
            ++i;
        if (i < a_end - i64(start) - lo)
            lo = a_end - i64(start) - i;
    }
    if (lo > hi)
        return std::nullopt;
    return std::pair<usize, usize>{usize(lo), usize(lo + d)};
}

// python's ends_exec: every subpath ends the execution (the last line)
bool Folder::ends_exec(std::span<const Value> path)
{
    check_stack();
    if (path.empty())
        return false;
    const Value line = path.back();
    if (terminating(line))
        return true;
    if (is_or2(line))
        return ends_exec(alt(line, 0)) && ends_exec(alt(line, 1));
    return false;
}

// python's flatten: if-else into if where a branch ends the execution
Path Folder::flatten(std::span<const Value> path)
{
    check_stack();
    Path res(detail::res());
    for (const Value line : path) {
        poll();
        if (!is_or(line)) {
            res.push_back(line);
            continue;
        }
        if (!is_or2(line))
            throw FoldFail{};  // (only if-else at this stage)
        const auto a = alt(line, 0), b = alt(line, 1);
        if (a.size() == 1 && b.size() == 1)
            continue;  // (both paths, folded, the same: the if is nothing)
        if (ends_exec(a)) {
            Path m = try_merge(flatten(a), flatten(b));
            res.insert(res.end(), m.begin(), m.end());
        } else {
            const Path fa = flatten(a), fb = flatten(b);
            res.push_back(mk_or2(fa, fb));
        }
    }
    return res;
}

// python's try_merge: the lines both end with after the or
Path Folder::try_merge(Path one, Path two)
{
    const Path& shorter = one.size() > two.size() ? two : one;
    usize idx = 1;
    while (idx <= one.size() && idx <= two.size() && one[one.size() - idx] == two[two.size() - idx] &&
           idx < shorter.size())
        ++idx;
    --idx;
    // (the line after a one-sided or is the guard of what follows it, that
    // cleanup_ors skips: it stays with its or)
    auto guard_before = [&](const Path& x) {
        return x.size() >= idx + 1 && is_or1(x[x.size() - idx - 1]);
    };
    while (idx > 0 && (guard_before(one) || guard_before(two)))
        --idx;
    // (not python's: an ending that is only the line that ends the run, or
    // two lines that leave a side nothing but its condition, isn't taken off
    // when that line prints whole in each branch (prints_whole: a stop, a
    // Panic...): the branch that ends stays a guard and the other one's
    // lines follow it, not nested under the negated condition with the
    // ending after them - a revert or a stop the guards share with the main
    // path became, guard by guard, one line at the end of the function, the
    // main path several levels deep: c00152's Panic(17), c00124's custom
    // error, c00284's `if not stor4910:`. A longer ending stays shared
    // (python's `if c: x = 1 else: x = 2` before the lines both end with),
    // and an aborted path, a revert of memory the branches wrote: each copy
    // would print raw.)
    if (idx > 0 && idx <= 2 && idx <= one.size() && prints_whole(one.back()) &&
        (idx == 1 || one.size() - idx <= 1 || two.size() - idx <= 1))
        idx = 0;
    Path res(detail::res());
    if (idx > 0) {
        res.push_back(mk_or2(std::span<const Value>(one.data(), one.size() - idx),
                             std::span<const Value>(two.data(), two.size() - idx)));
        res.insert(res.end(), one.end() - i64(idx), one.end());
    } else {
        res.push_back(mk_or1(one));
        res.insert(res.end(), two.begin(), two.end());
    }
    return res;
}

// python's cleanup_ors: the guards (the negated condition after a one-sided
// or, an else's) dropped
Path Folder::cleanup_ors(std::span<const Value> path)
{
    check_stack();
    Path ret(res());
    for (usize idx = 0; idx < path.size(); ++idx) {
        poll();
        const Value line = path[idx];
        if (!is_or(line)) {
            ret.push_back(line);
            continue;
        }
        if (is_or1(line)) {
            // clean up the inside, skip the next line in the main path (its guard)
            const auto a = alt(line, 0);
            if (a.empty() || idx + 1 >= path.size() || !complementary(a[0], path[idx + 1]))
                throw FoldFail{};
            ret.push_back(mk_or1(cleanup_ors(a)));
            ++idx;
            continue;
        }
        const auto a = alt(line, 0), b = alt(line, 1);
        if (a.empty() || b.empty() || !complementary(a[0], b[0]))
            throw FoldFail{};
        if (a.size() == 1) {
            ret.push_back(mk_or1(cleanup_ors(b)));
        } else {
            const Path ca = cleanup_ors(a), cb = cleanup_ors(b.subspan(1));
            ret.push_back(mk_or2(ca, cb));
        }
    }
    return ret;
}

// python's make_ifs: the ors as ifs (their conditions the first items)
std::vector<Value> Folder::make_ifs(std::span<const Value> path)
{
    check_stack();
    std::vector<Value> ret;
    for (const Value line : path) {
        poll();
        if (!is_or(line)) {
            if (is_cond(line))
                throw FoldFail{};  // (a condition left out of an if)
            ret.push_back(line);
            continue;
        }
        const auto a = alt(line, 0);
        if (a.empty())
            throw FoldFail{};
        const Value cond = cond_value(a[0]);
        const std::vector<Value> t = make_ifs(a.subspan(1));
        if (is_or1(line)) {
            ret.push_back(if_line(cond, t, {}));
        } else {
            const std::vector<Value> f = make_ifs(alt(line, 1));
            ret.push_back(if_line(cond, t, f));
        }
    }
    return ret;
}

// python's changes_read: whether the line may change what cond reads
bool Folder::changes_read(Value line, Value cond)
{
    // (the gas left, the size of the memory: any line may change them)
    if (reads_gas_or_msize(cond))
        return true;
    const simplify::EffectSummary& l = simplify::summary(line);
    const simplify::EffectSummary& c = simplify::summary(cond);
    // A call's results: the IR's are numbered (call 2 changes nothing
    // call_success 1 reads), the text's ext_call.success, return_data...
    // are the last call's - and snapshot_call_results gave them variables
    // on the unfolded trace. A line making a call (an internal function may)
    // doesn't go above a condition reading one: python's changes_read, its
    // STATE_SYMBOLS (review 2026-11-02, 15-output1 F3).
    if ((l.writes & simplify::S_CALLRES) && (c.reads & simplify::S_CALLRES))
        return true;
    // (and a line reading msize doesn't go above a condition whose read of
    // memory may grow it)
    if ((l.reads & simplify::S_MSIZE) && (c.reads & simplify::S_MEM))
        return true;
    return simplify::affects(line, cond);
}

// python's try_merge_ifs: the lines both branches begin with go before the
// if - before its condition is evaluated: up to one that may change what it reads
std::pair<std::vector<Value>, std::pair<std::vector<Value>, std::vector<Value>>> Folder::try_merge_ifs(
    Value cond, std::span<const Value> t, std::span<const Value> f)
{
    usize idx = 0;
    while (idx < std::min(t.size(), f.size()) && t[idx] == f[idx] && !changes_read(t[idx], cond))
        ++idx;
    return {std::vector<Value>(t.begin(), t.begin() + i64(idx)),
            {std::vector<Value>(t.begin() + i64(idx), t.end()), std::vector<Value>(f.begin() + i64(idx), f.end())}};
}

// python's merge_ifs: if-else sections with the same beginnings, the if moved down
std::vector<Value> Folder::merge_ifs(std::span<const Value> path)
{
    check_stack();
    std::vector<Value> ret;
    for (usize idx = 0; idx < path.size(); ++idx) {
        poll();
        const Value line = path[idx];
        if (!line.is(Op::IF, 3)) {
            ret.push_back(line);
            continue;
        }
        const Value cond = line[0];
        if (one_sided(line)) {
            const std::vector<Value> t = merge_ifs(line[1].args());
            const std::vector<Value> f = merge_ifs(path.subspan(idx + 1));
            if (t.empty() || !terminating(t.back())) {
                // what follows the if runs after its body too: it's not an
                // else, nothing of the two is the same code
                ret.push_back(if_line(cond, t, {}));
                ret.insert(ret.end(), f.begin(), f.end());
                break;
            }
            auto [lines, merged] = try_merge_ifs(cond, t, f);
            ret.insert(ret.end(), lines.begin(), lines.end());
            ret.push_back(if_line(cond, merged.first, {}));
            ret.insert(ret.end(), merged.second.begin(), merged.second.end());
            break;
        }
        const std::vector<Value> t = merge_ifs(line[1].args());
        const std::vector<Value> f = merge_ifs(line[2].args());
        auto [lines, merged] = try_merge_ifs(cond, t, f);
        ret.insert(ret.end(), lines.begin(), lines.end());
        ret.push_back(if_line(cond, merged.first, merged.second));
    }
    return ret;
}

// python's join_if (its branches through fold_aux already)
void Folder::join_if(Value cond, std::vector<Value> t, std::vector<Value> f, std::vector<Value>& out)
{
    if (t.empty() && f.empty())
        return;
    if (t.empty()) {
        cond = alg::iszero(cond);
        t = std::move(f);
        f.clear();
    }
    if (f.empty()) {
        out.push_back(if_line(cond, t, {}));
        return;
    }
    if (terminating(t.back()) && !f[0].is(Op::INVALID) && !f[0].is(Op::REVERT)) {
        out.push_back(if_line(cond, t, {}));
        out.insert(out.end(), f.begin(), f.end());
        return;
    }
    out.push_back(if_line(cond, t, f));
}

// python's fold_aux: the last-minute rules (the merged ifs back to ifs, the
// bodies of the loops folded)
std::vector<Value> Folder::fold_aux(std::span<const Value> trace)
{
    check_stack();
    std::vector<Value> out;
    for (usize idx = 0; idx < trace.size(); ++idx) {
        poll();
        const Value line = trace[idx];
        if (line.is(Op::WHILE, 4)) {
            const Value outer = loop_;
            loop_ = line[2];
            const Value body = exit_guards(fold(line[1]));
            loop_ = outer;
            out.push_back(body == line[1] ? line : mk(Op::WHILE, line[0], body, line[2], line[3]));
            continue;
        }
        if (line.is(Op::MERGED_IF, 3)) {
            // the branches are folded already
            auto [lines, merged] = try_merge_ifs(line[0], line[1].args(), line[2].args());
            out.insert(out.end(), lines.begin(), lines.end());
            join_if(line[0], std::move(merged.first), std::move(merged.second), out);
            continue;
        }
        if (line.is(Op::IF, 3)) {
            const Value cond = line[0];
            if (one_sided(line)) {
                std::vector<Value> t(line[1].begin(), line[1].end());
                const std::span<const Value> rest = trace.subspan(idx + 1);
                if (!rest.empty() &&
                    ((rest.size() == 1 && (return_zero(rest[0]) || (rest[0].is(Op::REVERT, 1) && rest[0][0].is_none()))) ||
                     rest[0].is(Op::INVALID))) {
                    if (t.empty() || !terminating(t.back()))
                        t.push_back(rest[0]);
                    t = fold_aux(t);
                    out.push_back(if_line(cond, t, rest));
                    return out;
                }
                t = fold_aux(t);
                if (!t.empty())  // (an if of nothing: nothing)
                    out.push_back(if_line(cond, t, {}));
                continue;
            }
            std::vector<Value> t = fold_aux(line[1].args()), f = fold_aux(line[2].args());
            join_if(cond, std::move(t), std::move(f), out);
            continue;
        }
        out.push_back(line);
    }
    return out;
}

namespace {

// An iteration's end taken as a guard (guard_tails): a tail of kTailLines
// printed lines at most, its `continue` one of them, where the lines it
// un-nests are kGuardRatio times the tail's or more - the characters the
// copy adds are no more than those the lines un-nested lose (four each),
// and no function prints longer or deeper for it.
constexpr usize kTailLines = 5;
constexpr usize kGuardRatio = 8;
// (r12) A failure several checks end in, kDeepChecks nested or more: each a
// guard with its copy (short_failure: at most this many nodes)
constexpr u32 kDeepChecks = 3, kShortFailure = 24;

// the nodes of v, up to cap
u32 nodes_of(Value v, u32 cap)
{
    if (cap == 0)
        return 0;
    u32 n = 1;
    if (v.is_expr() || v.is_list())
        for (const Value a : v.args())
            if (n < cap)
                n += nodes_of(a, cap - n);
    return n;
}

// The run's end taken as a guard (end_guard): a tail of this many printed
// lines at most, where the lines it un-nests are this many or more - a page of
// them (r12: twice as many while the writes of memory nothing reads were among
// the lines counted here, which the text dropped after): as many characters
// less as the tail's copy adds, four a line, about (c00820's delegateByType,
// 56 lines past `if to == from: stop`; the branch a wallet's retry takes, `if
// approved: stop`, c00950: 60); 21 for a tail that is the end alone,
// `return _13`, the copy one short line
constexpr usize kEndLines = 3;
constexpr usize kEndNested = 32, kEndNestedAlone = 21;

// about the lines a line prints (an if and its branches, a loop and its
// body, a continue and the variables it sets, a call and its gas and args)
usize printed_lines(std::span<const Value> lines);
usize printed_lines(Value l)
{
    check_stack();
    if (!l.is_expr())
        return 1;
    switch (l.op()) {
        case Op::IF:
            if (l.size() == 3)
                return 1 + printed_lines(l[1].args()) + (l[2].is_list() && l[2].size() ? 1 + printed_lines(l[2].args()) : 0);
            return 1;
        case Op::WHILE:
            if (l.size() == 4)
                return 1 + printed_lines(l[1].args()) + (l[3].is_list() ? l[3].size() : 0);
            return 1;
        case Op::CONTINUE: {
            // (a variable that keeps its value prints no line)
            const Value sets = l.size() == 2 ? l[1] : Value();
            usize n = 1;
            if (sets.is_list())
                for (const Value x : sets.args())
                    n += !(x.is(Op::SETVAR, 2) && x[0] == x[1]);
            return n;
        }
        case Op::CALL:
        case Op::CALLCODE:
        case Op::DELEGATECALL:
        case Op::STATICCALL:
            return 3;
        default:
            return 1;
    }
}
usize printed_lines(std::span<const Value> lines)
{
    usize n = 0;
    for (const Value l : lines)
        n += printed_lines(l);
    return n;
}

// whether the run may go on past the block's last line (not: it ends the
// run or the iteration, or it is an if-else neither branch of which goes on)
bool goes_on(std::span<const Value> lines)
{
    check_stack();
    if (lines.empty())
        return true;
    const Value l = lines.back();
    if (terminating(l))
        return false;
    if (l.is(Op::IF, 3) && l[1].is_list() && l[2].is_list() && l[1].size() && l[2].size())
        return goes_on(l[1].args()) || goes_on(l[2].args());
    return true;
}

// a line that prints as one line and opens no block: an assignment
bool assignment(Value l) noexcept
{
    return l.is(Op::SETVAR, 2) || l.is(Op::SETMEM, 2) || l.is(Op::STORE, 4) || l.is(Op::SET, 2);
}
// (r12) one that says nothing of the memory
bool plain_assignment(Value l)
{
    return assignment(l) && !l.is(Op::SETMEM, 2) && !(simplify::summary(l).reads & simplify::S_MEM);
}

// (r12) a failure whose message the text says whole, in a word or two: a
// revert of data made of no memory, no expression of any size
bool short_failure(Value l) noexcept
{
    if (!l.is(Op::REVERT, 1) || l[0].is_none() || l.has_flags(F_MEM))
        return false;
    return nodes_of(l[0], kShortFailure) < kShortFailure;
}

// (r12) how many checks nest from s on, each the last line of the one before,
// a path that fails one going on past them all
u32 checks_deep(Value s) noexcept
{
    u32 n = 0;
    while (one_sided(s) && s[1].is_list() && s[1].size() && goes_on(s[1].args())) {
        ++n;
        s = s[1].args().back();
    }
    return n;
}

// (r12) s an if-else: as many as nest at the end of the deeper of its arms (or
// of theirs)
u32 arms_deep(Value s) noexcept
{
    check_stack();
    if (!s.is(Op::IF, 3) || !s[1].is_list() || !s[2].is_list() || !s[1].size() || !s[2].size())
        return 0;
    u32 n = 0;
    for (const u32 k : {1u, 2u})
        if (goes_on(s[k].args()))
            n = std::max({n, checks_deep(s[k].args().back()), arms_deep(s[k].args().back())});
    return n;
}

}  // namespace

// (guard_tails' second form) the block's end made a guard's: true where it is
bool Folder::end_guard(std::vector<Value>& lines)
{
    const usize n = lines.size();
    if (n < 2 || !prints_whole(lines[n - 1]))
        return false;
    usize at = n - 1, tail = 1;
    while (at > 0 && plain_assignment(lines[at - 1]) && tail <= kEndLines) {
        --at;
        ++tail;
    }
    if (at == 0 || tail > kEndLines)
        return false;
    const Value s = lines[at - 1];
    if (!s.is(Op::IF, 3) || !s[1].is_list() || !s[2].is_list())
        return false;
    const bool second = printed_lines(s[2].args()) > printed_lines(s[1].args());
    const std::span<const Value> body = s[second ? 2 : 1].args(), other = s[second ? 1 : 2].args();
    const bool brief = tail <= 2 && nodes_of(lines[n - 1], kShortFailure) < kShortFailure;
    if (printed_lines(body) < (brief && tail == 1 ? kEndNestedAlone : kEndNested) || !goes_on(body) || !goes_on(other))
        return false;
    std::vector<Value> guard(other.begin(), other.end()), out(lines.begin(), lines.begin() + i64(at - 1));
    guard.insert(guard.end(), lines.begin() + i64(at), lines.end());
    out.push_back(if_line(second ? s[0] : alg::iszero(s[0]), guard, {}));
    out.insert(out.end(), body.begin(), body.end());
    out.insert(out.end(), lines.begin() + i64(at), lines.end());
    lines = std::move(out);
    return true;
}

// (r12) for each variable, how many lines of the trace read it (a loop's test
// and what its variables start with: a line; a block: its lines)
void Folder::count_readers(Value trace)
{
    std::unordered_set<u64> met;  // (of the line at hand)
    auto reads = [&](auto&& self, Value v) -> void {
        check_stack();
        if (v.is_name()) {
            if (met.insert(v.raw()).second)
                ++readers_[v.raw()];
            return;
        }
        if (v.is_trace()) {
            count_readers(v);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !met.insert(v.raw()).second)
            return;
        for (u32 k = v.is(Op::SETVAR, 2) ? 1 : 0; k < v.size(); ++k)
            self(self, v[k]);
    };
    for (const Value l : trace.is_list() ? trace.args() : std::span<const Value>()) {
        poll();
        met.clear();
        reads(reads, l);
    }
}

// (r12) The lines of an iteration that skips on: `_30 = _27` (the variable the
// two sides of the if give a value each), then `continue` with `_27 = _30` - what
// the continue says alone, `_27` left as it is, where no other line reads `_30`:
// the other side sets it before the only line that does.
void Folder::set_through(std::vector<Value>& skip) const
{
    for (usize k = 0; k + 1 < skip.size();) {
        const Value set = skip[k++], last = skip.back();
        if (!set.is(Op::SETVAR, 2) || !set[0].is_name() || !(set[1].is_name() || set[1].is_int()))
            continue;
        const auto it = readers_.find(set[0].raw());
        if (it == readers_.end() || it->second != 1 || !last.is(Op::CONTINUE, 2) || !last[1].is_list())
            continue;
        // (between the two, neither set again)
        bool stays = true;
        for (usize j = k; j + 1 < skip.size() && stays; ++j)
            stays = !(skip[j].is(Op::SETVAR, 2) && (skip[j][0] == set[0] || skip[j][0] == set[1]));
        std::vector<Value> sets(last[1].begin(), last[1].end());
        bool read = false;
        for (Value& x : sets)
            if (x.is(Op::SETVAR, 2) && x[1] == set[0]) {
                x = mk(Op::SETVAR, x[0], set[1]);
                read = true;
            }
        // (in a value the continue computes: it stays)
        const auto mentions = [&](auto&& self, Value v) -> bool {
            check_stack();
            return v == set[0] || ((v.is_expr() || v.is_list()) && v.has_flags(F_VAR) &&
                                   std::any_of(v.begin(), v.end(), [&](Value a) { return self(self, a); }));
        };
        if (!stays || !read || std::any_of(sets.begin(), sets.end(), [&](Value x) { return mentions(mentions, x); }))
            continue;
        skip.back() = mk(Op::CONTINUE, last[0], mk_list(std::span<const Value>(sets.data(), sets.size()), ListKind(last[1].node()->op)));
        skip.erase(skip.begin() + i64(--k));
    }
}

// (not python's) The guards of an iteration's end. Where a block of a
// loop's body ends
//
//     if c:
//         B            (long: the rest of the iteration)
//     T                (a few assignments, the loop's `continue`)
//
// - the paths that skip B and the one through it end alike, and the
// folder took that ending off both (fold_stretches, try_merge: python's) -
// it is made
//
//     if not c:
//         T
//     B
//     T
//
// : the skip is a guard, and B, the iteration's main path, is one level
// up - guard after guard where B ends the same way (an `if c2: B2` before
// T). The same lines run in the same order on each path: with c, B then T;
// without, T - whose last line ends the iteration, so nothing follows the
// guard's copy. (aave311 SupplyLogic's reserves loop: two skips before 150
// lines, each `if not ...: <the counter's increment>; continue` in the text
// before the memory pass made the three endings alike.)
//
// (r12) - and where the paths that skip B set a variable of theirs before T,
// `if c: B else: A`, A assignments: `if not c: A; T`, then B, T.
//
// Only the loop's own continue (the copy prints no label, as the original),
// a tail of assignments (kTailLines: each copy prints as the original, one
// line), a B that goes on to T and is long enough (kGuardRatio).
//
// (r12) - and where T is a failure that several checks end in, each nested in
// the one before (`if a: if b: if c: ...` before `revert with 'not a
// receiver'`: the decoding of a revert's reason, five checks deep): `if not
// a: revert ...`, then what follows it, one level up - the checks the code
// makes, as it prints them where the failures differ. Where both arms of an if
// end in the failure, one of them in such checks, it ends each of them.
//
// (r12) And the run's end (end_guard): where a block ends
//
//     if c: A          (the lines of a failure, say)
//     else: B          (pages of them: the function goes on there)
//     T                (`stor0 = 1; return 9`: the end of both)
//
// , `if c: A; T`, then B and T one level up - whichever side is the longer, A
// empty or not. The folder shares the ends of its last path, the longest one: a
// function whose longest path ended as an early failure does had each of its
// early failures nest all of what follows it (c00728's redeem, 13 levels).
std::vector<Value> Folder::guard_tails(std::vector<Value> lines)
{
    check_stack();
    while (end_guard(lines)) poll();
    bool failing = false;  // (in such a chain of checks)
    for (;;) {
        poll();
        const usize n = lines.size();
        if (n >= 2 && short_failure(lines[n - 1]) && checks_deep(lines[n - 2]) >= (failing ? 1 : kDeepChecks)) {
            const Value s = lines[n - 2], end = lines[n - 1];
            lines.resize(n - 2);
            lines.push_back(if_line(alg::iszero(s[0]), std::span<const Value>(&end, 1), {}));
            lines.insert(lines.end(), s[1].args().begin(), s[1].args().end());
            lines.push_back(end);
            failing = true;
            continue;
        }
        // (the two arms of an if end in it, one of them in such checks: each
        // with its copy, then the arm's own guards - below)
        if (n >= 2 && short_failure(lines[n - 1]) && arms_deep(lines[n - 2]) >= kDeepChecks) {
            const Value s = lines[n - 2], end = lines[n - 1];
            std::vector<Value> arm[2];
            for (const u32 k : {1u, 2u}) {
                arm[k - 1].assign(s[k].begin(), s[k].end());
                if (goes_on(s[k].args()))
                    arm[k - 1].push_back(end);
            }
            lines.resize(n - 2);
            lines.push_back(if_line(s[0], arm[0], arm[1]));
            break;
        }
        if (loop_.nil() || n < 2 || !lines[n - 1].is(Op::CONTINUE, 2) || lines[n - 1][0] != loop_)
            break;
        // the tail: the assignments before the continue, then the if
        usize at = n - 1;
        usize tail = printed_lines(lines[n - 1]);
        while (at > 0 && assignment(lines[at - 1]) && tail <= kTailLines) {
            --at;
            ++tail;
        }
        if (at == 0 || tail > kTailLines)
            break;
        const Value s = lines[at - 1];
        if (!s.is(Op::IF, 3) || !s[1].is_list() || s[1].size() == 0)
            break;
        // (r12: the other side a few assignments before the tail - a
        // variable that skips on by its own step, `_20 = _20 + 128` -, theirs
        // before the guard's copy)
        const auto sets_only = [](Value side) {
            return side.is_list() && std::all_of(side.args().begin(), side.args().end(), assignment);
        };
        const bool swap = !one_sided(s) && sets_only(s[1]) && !(sets_only(s[2]) && s[2].size() < s[1].size());
        if (!one_sided(s) && !swap && !sets_only(s[2]))
            break;
        const auto body = s[swap ? 2 : 1].args();
        const auto side = swap ? s[1].args() : one_sided(s) ? std::span<const Value>() : s[2].args();
        std::vector<Value> skip(side.begin(), side.end());
        skip.insert(skip.end(), lines.begin() + i64(at), lines.end());
        if (!side.empty())
            set_through(skip);
        tail = printed_lines(std::span<const Value>(skip.data(), skip.size()));
        if (tail > kTailLines || !goes_on(body) || printed_lines(body) < kGuardRatio * tail)
            break;
        std::vector<Value> out(lines.begin(), lines.begin() + i64(at - 1));
        out.push_back(if_line(swap ? s[0] : alg::iszero(s[0]), skip, {}));
        out.insert(out.end(), body.begin(), body.end());
        out.insert(out.end(), lines.begin() + i64(at), lines.end());
        lines = std::move(out);
    }
    // the blocks in it (a loop's body: folded on its own, done)
    for (Value& l : lines) {
        if (!l.is(Op::IF, 3) || !l[1].is_list() || !l[2].is_list())
            continue;
        std::vector<Value> t = guard_tails(std::vector<Value>(l[1].begin(), l[1].end()));
        std::vector<Value> f = guard_tails(std::vector<Value>(l[2].begin(), l[2].end()));
        const Value nl = if_line(l[0], t, f);
        if (nl != l)
            l = nl;
    }
    return lines;
}

// (r12) The guards of a loop's exit. Where a loop's body ends without a
// `continue` - the loop is left there -
//
//     if c: A
//     else: B          (long: the rest of the iteration)
//     T                (a few assignments: what the loop leaves in variables)
//
// , T ends each of the two: `if c: A; T`, else `B; T`. The if is the body's
// last line then, both its branches leave the loop, and the printer prints the
// break each ends with and the longer one level up - `while True: if s >= 1:
// ...; _11 = 512; break`, then the iteration's lines -, as an iteration's end is
// a guard (guard_tails: the same lengths). The same lines on each path.
Value Folder::exit_guards(Value body)
{
    if (!body.is_list())
        return body;
    check_stack();
    std::vector<Value> lines(body.begin(), body.end());
    const usize n = lines.size();
    usize at = n, tail = 1;  // (the break)
    while (at > 0 && assignment(lines[at - 1]) && tail <= kTailLines) {
        --at;
        ++tail;
    }
    if (at == 0 || at == n || tail > kTailLines)
        return body;
    const Value s = lines[at - 1];
    if (!s.is(Op::IF, 3) || !s[1].is_list() || !s[2].is_list() || !goes_on(s[1].args()) || !goes_on(s[2].args()))
        return body;
    const bool second = printed_lines(s[2].args()) > printed_lines(s[1].args());
    const Value longer = s[second ? 2 : 1], other = s[second ? 1 : 2];
    if (printed_lines(longer.args()) < kGuardRatio * tail)
        return body;
    std::vector<Value> guard(other.begin(), other.end()), rest(longer.begin(), longer.end());
    guard.insert(guard.end(), lines.begin() + i64(at), lines.end());
    rest.insert(rest.end(), lines.begin() + i64(at), lines.end());
    const Value on = exit_guards(mk_trace(std::span<const Value>(rest.data(), rest.size())));
    lines.resize(at - 1);
    lines.push_back(if_line(second ? s[0] : alg::iszero(s[0]), guard, on.args()));
    return mk_trace(std::span<const Value>(lines.data(), lines.size()));
}

namespace {

// how many levels the block's lines go in
usize levels(std::span<const Value> lines)
{
    check_stack();
    usize n = 0;
    for (const Value l : lines) {
        if (l.is(Op::IF, 3))
            for (const Value b : {l[1], l[2]})
                if (b.is_list() && b.size())
                    n = std::max(n, 1 + levels(b.args()));
        if (l.is(Op::WHILE, 4) && l[1].is_list())
            n = std::max(n, 1 + levels(l[1].args()));
    }
    return n;
}

}  // namespace

// (r12, not python's) The guard is the lighter side. Where a block ends
//
//     if c:
//         A            (ends the run, or the iteration)
//     B                (the rest of the block: ends it too)
//
// both sides end, and either may be the guard: the folder took for one the
// side whose longest path has the fewest lines, a loop one line however long
// it is, so a function whose main path is one loop had that path under the
// `if` (c00139's redeemAllowed: 190 lines nested, the 45 of the other side
// after them, once the memory writes that made its path the longer are gone).
// Where A prints kLighter times the lines of B or more, and B goes no deeper,
// B is the guard:
//
//     if not c:
//         B
//     A
//
// : the same lines on each path, fewer of them nested, none deeper.
std::vector<Value> Folder::lighter_guards(std::vector<Value> lines)
{
    check_stack();
    constexpr usize kLighter = 2;
    for (Value& l : lines) {
        if (!l.is(Op::IF, 3) || !l[1].is_list() || !l[2].is_list())
            continue;
        const std::vector<Value> t = lighter_guards(std::vector<Value>(l[1].begin(), l[1].end()));
        const std::vector<Value> f = lighter_guards(std::vector<Value>(l[2].begin(), l[2].end()));
        const Value nl = if_line(l[0], t, f);
        if (nl != l)
            l = nl;
    }
    if (goes_on(lines))
        return lines;
    // (from the last guard up: the rest of the block after each, as it is by then)
    for (usize i = lines.size() - 1; i-- > 0;) {
        poll();
        const Value l = lines[i];
        if (!one_sided(l) || !l[1].is_list() || goes_on(l[1].args()))
            continue;
        const auto a = l[1].args();
        const std::span<const Value> b(lines.data() + i + 1, lines.size() - i - 1);
        const usize heavy = printed_lines(a);
        if (heavy < kLighter * b.size() || heavy < kLighter * printed_lines(b) || levels(b) > levels(a))
            continue;
        std::vector<Value> out(lines.begin(), lines.begin() + i64(i));
        out.push_back(if_line(alg::iszero(l[0]), b, {}));
        out.insert(out.end(), a.begin(), a.end());
        lines = std::move(out);
    }
    return lines;
}

namespace {

// (r12, not python's) What lines one after the other write to words next to
// each other, a line each. Zeroes - an object's fields, given their first value -
//
//     mem[_32] = 0
//     mem[_32 + 32] = 0
//     ...
//     mem[_32 + 1440] = 0
//
// are one line, `mem[_32 len 1472] = 0`: every line of the run writes zeroes, so
// their order is nothing and what they write is the bytes they write together,
// each stretch of these a line where the first of its lines was (c00641's
// getUserPositions: 45 lines, then 22, then 22). A word copied, then the next one
// to the next place - a struct's fields, from what a call returned, from the
// calldata, from another struct -
//
//     mem[_48 + 288] = mem[_71 + 160]
//     mem[_48 + 320] = mem[_71 + 192]
//     ...
//
// are the copy of these bytes, `mem[_48 + 288 len 320] = mem[_71 + 160 len 320]
// # word by word`: from memory each word is read once those before it are written
// (WORDWISE: that very order), said so unless the two places are a number apart
// that keeps them so. Of the calldata, of what a call returned, each word is at
// its own offset, `_param1 + 36 + 32 k` mod 2^256: the bytes of the range unless
// one of these sums wraps - said word by word unless what the offset is made of,
// and the tests before the line, tell that none does. No place reads memory: one
// that does may be moved by the line before.
struct Zeroes {
    Value at;  // where they start
    i64 n;     // how many
};
bool place(Value v) noexcept { return !v.has_flags(F_MEM | F_MSIZE); }
// how far a is past b, below 0 where it is before it; nullopt where that is no
// number, or one past 2^32
std::optional<i64> apart(Value a, Value b)
{
    const Value d = alg::sub(a, b);
    if (!d.is_int())
        return std::nullopt;
    const Value n = EvmInt(d).to_signed().value();
    constexpr i64 kFar = i64(1) << 32;
    return n.is_small() && n.small_val() <= kFar && n.small_val() >= -kFar ? std::optional<i64>(n.small_val()) : std::nullopt;
}
std::optional<Zeroes> zeroes_written(Value l)
{
    if (!l.is(Op::SETMEM, 2) || !l[0].is(Op::RANGE, 2) || !place(l[0]) || !l[0][1].is_small())
        return std::nullopt;
    const Value v = l[1].is(Op::SIZED, 2) ? l[1][1] : l[1];
    const i64 n = l[0][1].small_val();
    if (!is_small(v, 0) || n <= 0 || n > (i64(1) << 32))
        return std::nullopt;
    return Zeroes{l[0][0], n};
}
// the lines from i on that write zeroes, a line for each stretch; where the next
// one is
usize join_zeroes(Value trace, usize i, const Zeroes& first, std::vector<Value>& out)
{
    struct Part {
        i64 from, to;
        usize line;  // (the first of its lines)
    };
    std::vector<Part> parts{{0, first.n, i}};
    usize end = i + 1;
    for (; end < trace.size(); ++end) {
        const std::optional<Zeroes> z = zeroes_written(trace[u32(end)]);
        if (!z)
            break;
        const std::optional<i64> d = apart(z->at, first.at);
        if (!d)
            break;
        parts.push_back({*d, *d + z->n, end});
    }
    std::sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.from < b.from; });
    std::vector<Part> whole;
    for (const Part& p : parts) {
        if (!whole.empty() && p.from <= whole.back().to) {
            whole.back().to = std::max(whole.back().to, p.to);
            whole.back().line = std::min(whole.back().line, p.line);
        } else {
            whole.push_back(p);
        }
    }
    if (whole.size() == parts.size()) {
        for (usize k = i; k < end; ++k)
            out.push_back(trace[u32(k)]);
        return end;
    }
    std::sort(whole.begin(), whole.end(), [](const Part& a, const Part& b) { return a.line < b.line; });
    for (const Part& p : whole) {
        const Value n = Value::small(p.to - p.from);
        out.push_back(mk(Op::SETMEM, mk(Op::RANGE, alg::add(first.at, Value::small(p.from)), n), mk(Op::SIZED, n, Value::small(0))));
        cx().pcs.inherit(out.back(), trace[u32(p.line)]);
    }
    return end;
}

struct WordCopied {
    Op source;  // MEM, CALLDATALOAD, RETURNDATA_BYTES
    Value call; // (RETURNDATA_BYTES' call)
    Value to, from;
};
std::optional<WordCopied> word_copied(Value l)
{
    if (!l.is(Op::SETMEM, 2) || !l[0].is(Op::RANGE, 2) || !is_small(l[0][1], 32) || !place(l[0]))
        return std::nullopt;
    const Value v = l[1].is(Op::SIZED, 2) && is_small(l[1][0], 32) ? l[1][1] : l[1];
    if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && is_small(v[0][1], 32) && place(v[0]))
        return WordCopied{Op::MEM, Value(), l[0][0], v[0][0]};
    if (v.is(Op::CALLDATALOAD, 1) && place(v))
        return WordCopied{Op::CALLDATALOAD, Value(), l[0][0], v[0]};
    if (v.is(Op::RETURNDATA_BYTES, 3) && is_small(v[2], 32) && place(v))
        return WordCopied{Op::RETURNDATA_BYTES, v[0], l[0][0], v[1]};
    return std::nullopt;
}
// what a test before a line may tell of an offset: it bounds a word, and only a
// line that sets a variable, or a call, may change what it reads
constexpr u32 kNamed = simplify::S_VARS | simplify::S_CALLRES;
bool bounds_words(Value test)
{
    return !(simplify::summary(test).reads & ~(kNamed | simplify::S_CALLDATA | simplify::S_CTX)) &&
           alg::Facts().with(test, true).any_bound();
}
// q + by is no further than a word goes, whatever q is where the tests hold
bool offset_fits(Value q, i64 by, std::span<const Value> tests)
{
    const auto fits = [&](const alg::Facts* facts) {
        const alg::Range r = alg::range(q, alg::Top::Word, facts);
        return r.lo.sign() >= 0 && r.hi + EvmInt(by) <= word_max();
    };
    if (fits(nullptr))
        return true;
    alg::Facts facts;
    for (const Value t : tests)
        facts = facts.with(t, true);
    return facts.any_bound() && fits(&facts);
}
// the lines from i on that copy a word each, the next one to the next place, one
// line; where the next one is
usize join_words(Value trace, usize i, const WordCopied& first, std::span<const Value> tests, std::vector<Value>& out)
{
    usize end = i + 1;
    for (; end < trace.size(); ++end) {
        const std::optional<WordCopied> w = word_copied(trace[u32(end)]);
        const i64 at = 32 * i64(end - i);
        if (!w || w->source != first.source || w->call != first.call || !is_small(alg::sub(w->to, first.to), at) ||
            !is_small(alg::sub(w->from, first.from), at))
            break;
    }
    if (end == i + 1) {
        out.push_back(trace[u32(i)]);
        return end;
    }
    const i64 bytes = 32 * i64(end - i);
    const Value n = Value::small(bytes);
    Value v;
    if (first.source == Op::CALLDATALOAD) {
        v = mk(Op::CALLDATA_BYTES, first.from, n);
    } else if (first.source == Op::RETURNDATA_BYTES) {
        v = mk(Op::RETURNDATA_BYTES, first.call, first.from, n);
    } else {
        v = mk(Op::MEM, mk(Op::RANGE, first.from, n));
        const std::optional<i64> d = apart(first.to, first.from);
        if (!d || (*d > 0 && *d < bytes))
            v = mk(Op::WORDWISE, v, first.to, Value::small(1));
    }
    if (first.source != Op::MEM && !offset_fits(first.from, bytes - 32, tests))
        v = mk(Op::WORDWISE, v, first.to, Value::small(1));
    out.push_back(mk(Op::SETMEM, mk(Op::RANGE, first.to, n), v));
    cx().pcs.inherit(out.back(), trace[u32(i)]);
    return end;
}

// Words of any value written side by side - what a call takes, its function first,
// what a hash is of, a struct -
//
//     mem[_5] = 0x7d9d607400000000000000000000000000000000000000000000000000000000
//     mem[_5 + 4] = nodeAddress
//     mem[_5 + 36] = _param1
//     mem[_5 + 68] = bool(_17)
//
// are the data they make, `mem[_5 len 100] = Bytes(4, 0x7d9d6074), nodeAddress,
// _param1, bool(_17)`, as long as the line isn't: the lines write what no line of
// them changes (nothing memory says, nor the gas left), so they are what they were
// written at once. A word another line reads by itself, `mem[_5 + 36]`, keeps its
// line - who looks for what that is finds it -; a text its length or a line of
// its own: the printer knows it by its length.
class Data {
public:
    explicit Data(Value trace) { reads(trace); }
    // the lines from i on that are one: how many (1: none), the line in made
    usize lines(Value trace, usize i, usize depth, Value& made) const
    {
        std::optional<Word> w = word(trace[u32(i)]);
        if (!w)
            return 1;
        const Value from = w->at;
        SmallVec<Value, 16> parts;
        i64 bytes = 0;
        u64 width = 2 + 4 * depth + 16 + shown(from);
        usize k = i;
        if (const Value h = head(trace, i); !h.nil()) {
            parts.push_back(h);
            bytes = 4;
            width += 22;
            k = i + 1;
        }
        while (k < trace.size()) {
            if (k > i && (run_from(trace, k) >= kRun || !head(trace, k).nil()))
                break;
            const std::optional<Unit> u = unit(trace, k, from, bytes);
            if (!u || width + u->width > kDataWidth)
                break;
            for (const Value p : u->parts)
                parts.push_back(p);
            bytes += u->bytes;
            width += u->width;
            k += u->lines;
        }
        if (k < i + 2)
            return 1;
        made = mk(Op::SETMEM, mk(Op::RANGE, from, Value::small(bytes)), mk(Op::DATA, parts.span()));
        cx().pcs.inherit(made, trace[u32(i)]);
        return k - i;
    }
    // how many lines from i on write zeroes, or copy, word after word
    static usize run_from(Value trace, usize i)
    {
        usize k = i + 1;
        if (const auto z = zeroes_written(trace[u32(i)])) {
            i64 at = z->n;
            for (; k < trace.size(); ++k) {
                const auto y = zeroes_written(trace[u32(k)]);
                if (!y || !is_small(alg::sub(y->at, z->at), at))
                    break;
                at += y->n;
            }
        } else if (const auto c = word_copied(trace[u32(i)])) {
            for (; k < trace.size(); ++k) {
                const auto d = word_copied(trace[u32(k)]);
                const i64 at = 32 * i64(k - i);
                if (!d || d->source != c->source || d->call != c->call || !is_small(alg::sub(d->to, c->to), at) ||
                    !is_small(alg::sub(d->from, c->from), at))
                    break;
            }
        }
        return k - i;
    }
    static constexpr usize kRun = 3;  // (as many zeroes, words copied, are a line of their own)

private:
    static constexpr u64 kDataWidth = 120;  // (about the characters of a line, its indent with it)
    struct Word {
        Value at, bytes, v;
    };
    struct Unit {
        SmallVec<Value, 4> parts;
        i64 bytes = 0;
        u64 width = 0;
        usize lines = 1;
    };
    // the line writes a word no other line reads by itself
    std::optional<Word> word(Value l) const
    {
        if (!l.is(Op::SETMEM, 2) || !l[0].is(Op::RANGE, 2) || !is_small(l[0][1], 32) || !place(l[0]) || read_.contains(l[0][0].raw()))
            return std::nullopt;
        const Value b = l[1];
        if (b.nil() || b.is_none() || b.is_bytes() || b.has_flags(F_MEM | F_MSIZE) || (simplify::summary(b).reads & simplify::S_GAS))
            return std::nullopt;
        if (b.is(Op::SIZED, 2))
            return is_small(b[0], 32) && !mem::is_bytes(b[1]) ? std::optional<Word>({l[0][0], b, b[1]}) : std::nullopt;
        if (mem::is_bytes(b)) {
            const auto n = mem::width_u64(b);
            return n && *n == 32 && !b.is(Op::DATA) && !b.is(Op::ARR) ? std::optional<Word>({l[0][0], b, b}) : std::nullopt;
        }
        return Word{l[0][0], mk(Op::SIZED, Value::small(32), b), b};
    }
    // what the line i leaves of the number it writes where the next line writes a
    // word from its fifth byte on - a function's 4 bytes, then its first argument -:
    // its first four; NIL where it isn't one that has no other, or no such line
    Value head(Value trace, usize i) const
    {
        const std::optional<Word> w = word(trace[u32(i)]);
        if (!w || !w->v.is_int() || is_small(w->v, 0) || !is_small(alg::mask(224, 0, 0, w->v), 0) || i + 1 >= trace.size())
            return Value();
        const std::optional<Word> n = word(trace[u32(i + 1)]);
        return n && is_small(alg::sub(n->at, w->at), 4) ? mk(Op::SIZED, Value::small(4), alg::mask(32, 224, -224, w->v)) : Value();
    }
    // the first bytes of a word that is a text and zeroes: how many (0: no text)
    static usize text_bytes(Value v)
    {
        if (!v.is_int())
            return 0;
        std::array<u8, 32> b;
        EvmInt(v).to_be32(b.data());
        usize n = 0;
        while (n < 32 && b[n])
            ++n;
        if (n == 0 || n == 4 || std::any_of(b.begin() + i64(n), b.end(), [](u8 x) { return x != 0; }))
            return 0;
        return pretty_text(std::span<const u8>(b).first(n), true) ? n : 0;
    }
    static u64 shown(Value v) { return simplify::shown_width(std::span<const Value>(&v, 1)); }
    // what the line k writes `at` bytes past `from`: a word; a text with its
    // length before it, all of its words
    std::optional<Unit> unit(Value trace, usize k, Value from, i64 at) const
    {
        const std::optional<Word> w = word(trace[u32(k)]);
        if (!w || !is_small(alg::sub(w->at, from), at) || text_bytes(w->v))
            return std::nullopt;
        Unit u;
        u.parts.push_back(w->bytes);
        u.bytes = 32;
        u.width = shown(w->v) + 2;
        if (k + 1 >= trace.size() || !w->v.is_small() || w->v.small_val() <= 0 || w->v.small_val() > 1024)
            return u;
        const usize len = usize(w->v.small_val()), words = (len + 31) / 32;
        std::vector<u8> text;
        SmallVec<Value, 4> said;
        for (usize i = 0; i < words && k + 1 + i < trace.size(); ++i) {
            const std::optional<Word> t = word(trace[u32(k + 1 + i)]);
            if (!t || !t->v.is_int() || !is_small(alg::sub(t->at, from), at + 32 + 32 * i64(i)))
                break;
            const usize n = text.size();
            text.resize(n + 32);
            EvmInt(t->v).to_be32(text.data() + n);
            said.push_back(t->bytes);
        }
        if (text.size() == 32 * words && std::none_of(text.begin() + i64(len), text.end(), [](u8 x) { return x != 0; }) &&
            pretty_text(std::span<const u8>(text).first(len), true)) {
            for (const Value b : said)
                u.parts.push_back(b);
            u.bytes += 32 * i64(words);
            u.width += len + 4 + (len % 32 ? 14 : 0);
            u.lines += words;
            return u;
        }
        // (a text that isn't all there: its length stays the line before it)
        const Value next = trace[u32(k + 1)];
        if (next.is(Op::SETMEM, 2) && next[0].is(Op::RANGE, 2) && is_small(alg::sub(next[0][0], w->at), 32) &&
            text_bytes(next[1].is(Op::SIZED, 2) ? next[1][1] : next[1]) == std::min<usize>(len, 32))
            return std::nullopt;
        return u;
    }
    // the places the lines of the trace read a word at
    void reads(Value v)
    {
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_MEM) || !seen_.insert(v.raw()).second)
            return;
        check_stack();
        poll();
        if (v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && is_small(v[0][1], 32))
            read_.insert(v[0][0].raw());
        for (Value a : v.args())
            reads(a);
    }
    std::unordered_set<u64> seen_, read_;
};

// tests: the tests before the trace that bound a word (bounds_words), each still so:
// no line since may change what it reads
Value joined_writes(Value trace, const Data& data, usize depth, std::vector<Value> tests)
{
    if (!trace.is_trace())
        return trace;
    check_stack();
    std::vector<Value> out;
    bool changed = false;
    const auto forget = [&](Value l) {
        if (!tests.empty() && simplify::summary(l).writes & kNamed)
            std::erase_if(tests, [&](Value t) { return simplify::affects(l, t); });
    };
    const auto with = [&](Value test) {
        std::vector<Value> r = tests;
        if (bounds_words(test))
            r.push_back(test);
        return r;
    };
    for (usize i = 0; i < trace.size();) {
        poll();
        Value l = trace[u32(i)];
        const usize from = i;
        Value made;
        const usize run = l.is(Op::SETMEM, 2) ? Data::run_from(trace, i) : 0, n = run && run < Data::kRun ? data.lines(trace, i, depth, made) : 1;
        if (n > std::max<usize>(run, 1)) {
            out.push_back(made);
            i += n;
        } else if (const std::optional<Zeroes> z = zeroes_written(l)) {
            i = join_zeroes(trace, i, *z, out);
        } else if (const std::optional<WordCopied> w = word_copied(l)) {
            i = join_words(trace, i, *w, tests, out);
        } else {
            ++i;
            if (l.is_expr()) {
                if (l.is(Op::WHILE))  // (a turn starts with what the ones before it leave)
                    forget(l);
                else if (l.is(Op::LABEL))
                    tests.clear();
                SmallVec<Value, 4> args;
                bool deeper = false;
                for (Value a : l.args()) {
                    const bool then = l.is(Op::IF, 3) && args.size() == 1, other = l.is(Op::IF, 3) && args.size() == 2;
                    const bool turn = l.is(Op::WHILE, 4) && args.size() == 1;
                    args.push_back(!a.is_trace()   ? a
                                   : then || turn  ? joined_writes(a, data, depth + 1, with(l[0]))
                                   : other         ? joined_writes(a, data, depth + 1, with(alg::iszero(l[0])))
                                                   : joined_writes(a, data, depth + 1, tests));
                    deeper |= args.back() != a;
                }
                if (deeper) {
                    const Value r = mk_like(l, args.span());
                    cx().pcs.inherit(r, l);
                    l = r;
                    changed = true;
                }
            }
            out.push_back(l);
        }
        for (usize k = from; k < i; ++k)
            forget(trace[u32(k)]);
        // what holds after a test that goes on one way alone
        if (l.is(Op::REQUIRE) || l.is(Op::ASSERT))
            tests = with(l[0]);
        else if (l.is(Op::IF, 3) && l[1].is_list() && l[2].is_list() && goes_on(l[1].args()) != goes_on(l[2].args()))
            tests = with(goes_on(l[1].args()) ? l[0] : alg::iszero(l[0]));
    }
    return changed || out.size() != trace.size() ? mk_trace(std::span<const Value>(out.data(), out.size())) : trace;
}

}  // namespace

Value fold_trace(Value trace)
{
    Folder f;
    f.count_readers(trace);
    const Value folded = f.fold(trace);
    return joined_writes(folded, Data(folded), 0, {});
}

}  // namespace pan::output::detail
