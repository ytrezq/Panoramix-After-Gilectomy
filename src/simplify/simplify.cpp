// The simplifier's driver (python simplify_trace / _simplify_trace, asm
// simplify.s): the trace's variables installed in the algebra, the rounds of
// passes in python's order until nothing changes (or the step timeout), then
// the final passes.
#include "simplify/simplify.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/ranges.hpp"
#include "core/evmint.hpp"
#include "core/memo.hpp"
#include "core/budget.hpp"
#include "core/call_facts.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/order.hpp"
#include "core/platform.hpp"
#include "core/watchdog.hpp"
#include "evm/precompiles.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"
#include "mem/why.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"
#include "simplify/live.hpp"

namespace pan::simplify {

namespace {

thread_local SimplifyStats tl_stats;

// PANORAMIX_MEMWHY: why the text will still read memory (mem/why.hpp)
bool memory_report() {
    static const bool on = platform::env("PANORAMIX_MEMWHY") != nullptr;
    return on;
}

// times a pass into the thread's stats
template <class F>
Value timed(u32 bit_index, F&& f) {
    const i64 t0 = platform::monotonic_ns();
    Value r = f();
    tl_stats.ns[bit_index] += u64(platform::monotonic_ns() - t0);
    ++tl_stats.runs[bit_index];
    return r;
}

// python variable_values: every (name, value) a SETVAR sets anywhere
// (WHILE / CONTINUE / LABEL / GOTO setvars too), each pair once, in a
// deterministic order
std::vector<std::pair<Value, Value>> variable_values(Value trace) {
    std::vector<std::pair<Value, Value>> out;
    SmallVec<Value, 64> todo{trace};
    MemoSet<Value> seen;
    MemoSet<Key2> pairs;
    MemoSet<Value> volatile_names;  // (set otherwise than by a SETVAR)
    while (!todo.empty()) {
        poll();
        Value v = todo.back();
        todo.pop_back();
        if (!(v.is_list() || v.is_expr())) continue;
        if (v.is_expr() && !has(v.op(), LINE)) continue;
        if (!seen.add(v)) continue;
        // (variables set otherwise: by a precompile's call, an internal call)
        if (v.is(Op::PRECOMPILED, 4) && v[1].is_name()) volatile_names.add(v[1]);
        if (v.is(Op::INTERNAL, 3))
            if (Value results = v[2]; results.is_list())
                for (Value n : results.args()) volatile_names.add(n);
        if (v.is(Op::SETVAR, 2)) {
            if (pairs.add(Key2{v[0].raw(), v[1].raw()})) out.emplace_back(v[0], v[1]);
            continue;
        }
        for (Value x : v.children()) todo.push_back(x);
    }
    // (a variable also set by a precompile's or an internal call: values
    // not known, left out: any word)
    std::erase_if(out, [&](const auto& p) { return volatile_names.contains(p.first); });
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        int c = compare(a.first, b.first);
        return c != 0 ? c < 0 : compare(a.second, b.second) < 0;
    });
    return out;
}

// (r12) the calls of the trace to a precompile whose output has one size
// (evm/precompiles.hpp): (id, bytes) - alg::set_fixed_results
std::vector<std::pair<i64, i64>> fixed_outputs(Value trace) {
    std::vector<std::pair<i64, i64>> out;
    std::vector<Value> todo{trace};
    MemoSet<Value> seen;
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (!(v.is_list() || (v.is_expr() && has(v.op(), LINE))) || !seen.add(v)) continue;
        if (v.is(Op::PRECOMPILED, 4)) {
            if (v[0].is_small() && v[2].is_small() && v[2].small_val() >= 0)
                if (const i64 n = fixed_output(u64(v[2].small_val())); n >= 0) out.emplace_back(v[0].small_val(), n);
            continue;
        }
        for (Value x : v.children()) todo.push_back(x);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// (r12) The calls of a trace that run once at most: each made by no line of a
// loop, and by one line - or by lines of branches one of which runs. What
// such a call returned, RETURNDATA_BYTES(id, ...), is the same word wherever
// it is read (only past the call). None of a raw trace's (LABELs), nor
// where some line may make any call.
class SingleCalls {
public:
    explicit SingleCalls(Value trace) {
        if (!(summary(trace).writes & S_CALLRES)) return;
        const Runs r = of(trace);
        if (!known_) return;
        for (const auto& [id, n] : r)
            if (n == 1) once_.push_back(id);
    }
    bool contains(Value id) const {
        return id.is_small() && std::binary_search(once_.begin(), once_.end(), id.small_val());
    }

private:
    using Runs = std::vector<std::pair<i64, u32>>;  // (by id: the times it runs at most, 2 for more)
    static Runs merged(const Runs& a, const Runs& b, bool both) {
        Runs r;
        r.reserve(a.size() + b.size());
        for (usize i = 0, j = 0; i < a.size() || j < b.size();) {
            if (j == b.size() || (i < a.size() && a[i].first < b[j].first))
                r.push_back(a[i++]);
            else if (i == a.size() || b[j].first < a[i].first)
                r.push_back(b[j++]);
            else {
                r.emplace_back(a[i].first, both ? 2u : std::max(a[i].second, b[j].second));
                ++i;
                ++j;
            }
        }
        return r;
    }
    Runs of(Value t) {
        if (!known_ || !t.is_list() || !(summary(t).writes & S_CALLRES)) return {};
        if (const auto it = lists_.find(t.raw()); it != lists_.end()) return it->second;
        check_stack();
        Runs r;
        for (Value l : t.args()) {
            const EffectSummary& s = summary(l);
            if (l.is(Op::LABEL) || l.is(Op::LOOP_PATH) || ((s.writes_any & S_CALLRES) && !l.is(Op::IF) && !l.is(Op::MERGED_IF))) {
                known_ = false;
                return {};
            }
            if (!(s.writes & S_CALLRES)) continue;
            poll();
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                r = merged(r, merged(of(l[1]), of(l[2]), false), true);
                continue;
            }
            Runs made;
            for (Value id : s.call_writes.args()) made.emplace_back(id.small_val(), l.is(Op::WHILE) ? 2u : 1u);
            std::sort(made.begin(), made.end());
            r = merged(r, made, true);
        }
        return lists_.emplace(t.raw(), std::move(r)).first->second;
    }
    bool known_ = true;
    std::vector<i64> once_;
    std::unordered_map<u64, Runs> lists_;
};

// python small_words, made sound: the words the contract is given (what may
// make a memory position wrap: alg::unchecked), the same wherever they are
// (python immutable: made of the calldata, the call's context, variables
// set once to such; r12: of what a call that runs once returned), that a
// check bounds below 2^64 - an if one branch of
// which ends: `if len > 2^64 - 1: revert` - with
// no memory position of the trace reading them before it (where the check
// may not have passed yet: what the lines before it touch, the branch that
// ends included, the variables' values too). Every position they're in is
// then evaluated where they are below 2^64: the memory model takes them for
// words that small (ceil32(len) + k doesn't wrap). A variable set once:
// its value too (cleanup_vars puts it in its place). Not past a LABEL (a
// raw trace's loop).
// A check of a product by a constant, `if k * len > 2^64 - 1: revert`,
// bounds len where k * len can't wrap - by what the checks before it on
// the spine say of len (they hold wherever it is checked: the words are
// immutable), among them a checked multiplication's own test (`len and
// (k * len) / len != k`: once it fails, k * len < 2^256) - or by len's
// range (an address...).
class SmallWords {
public:
    explicit SmallWords(const std::vector<std::pair<Value, Value>>& values) : values_(values) {}
    std::vector<Value> run(Value trace) {
        // (the state the same all along: no store, no call that may change it)
        exact_ = alg::exact_memory();
        state_kept_ = exact_ && !(summary(trace).writes & (S_STORAGE | S_TRANSIENT));
        single_ = std::make_unique<SingleCalls>(trace);
        (void)spine(trace);
        return std::move(small_);
    }

private:
    // the lines every execution that goes on runs, in order; false where
    // nothing after runs
    bool spine(Value trace) {
        if (!trace.is_list()) return true;
        check_stack();
        for (Value l : trace.args()) {
            poll();
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                note(l[0]);
                // the branch that's gone: one that ends while the other goes
                // on - or, both ending (the rest of the trace in one of them),
                // the one that reverts: the check fails there; both
                // reverting (a function that always reverts: its result
                // reverted) or neither, the smaller one. Either is sound: the
                // gone one is noted before the bound, what's bounded holds
                // in the one followed
                const bool t_ends = ends(l[1]), e_ends = ends(l[2]);
                int gone = -1;  // 1: the true branch, 2: the false one
                if (t_ends != e_ends) {
                    gone = t_ends ? 1 : 2;
                } else if (t_ends) {
                    const bool t_rev = reverts(l[1]), e_rev = reverts(l[2]);
                    if (t_rev != e_rev) gone = t_rev ? 1 : 2;
                    else gone = exp_size(l[1], 256) <= exp_size(l[2], 256) ? 1 : 2;
                }
                if (gone < 0) {
                    note(l);
                    continue;
                }
                note(l[u32(gone)]);
                bound(gone == 1 ? alg::iszero(l[0]) : l[0]);
                if (!spine(l[gone == 1 ? 2u : 1u])) return false;
                if (t_ends && e_ends) return false;
                continue;
            }
            if (l.is(Op::LABEL)) return false;
            note(l);
            if (ends(l)) return false;
        }
        return true;
    }
    // every path of t reverts (or runs an invalid opcode)
    static bool reverts(Value t) {
        if (!t.is_list() || t.size() == 0) return false;
        Value last = t[t.size() - 1];
        if (last.is(Op::REVERT) || last.is(Op::INVALID)) return true;
        if (last.is(Op::IF, 3) || last.is(Op::MERGED_IF, 3)) return reverts(last[1]) && reverts(last[2]);
        return false;
    }
    // what holds from here on: the words it bounds below 2^64
    void bound(Value holds) {
        static const EvmInt top = EvmInt::pow2(64);
        if (const auto p = unwrapped_product(holds)) remember(p->y, floordiv(word_max(), p->k));
        for (const alg::CondBound& b : alg::cond_bounds(holds)) {
            Value x = b.x;
            EvmInt hi = b.range().hi;
            // k * y: y <= hi / k, where k * y can't wrap
            if (x.is(Op::MUL, 2) && x[0].is_int() && !x[1].is_int()) {
                const EvmInt k(x[0]);
                if (k.sign() <= 0 || !(k * hi_of(x[1]) <= word_max())) continue;
                x = x[1];
                hi = floordiv(hi, k);
            }
            remember(x, hi);
            if (!(hi < top)) continue;
            add(x);
            if (x.is_name()) {
                // (a variable set once: its value)
                Value v;
                u32 n = 0;
                for (const auto& [name, value] : values_)
                    if (name == x) {
                        v = value;
                        ++n;
                    }
                if (n == 1) add(v);
            }
        }
    }
    // k * y with y == 0 or (k * y) / y == k where cond holds - a checked
    // multiplication's test - can't wrap: were k y >= 2^256, (k y mod 2^256)
    // / y <= (k y - 2^256) / y < k (and y == 0 makes the division 0, not k)
    struct Product {
        EvmInt k;
        Value y;
    };
    static std::optional<Product> unwrapped_product(Value cond) {
        // (k == (k * y) / y)
        auto quotient = [](Value eq) -> std::optional<Product> {
            if (!eq.is(Op::EQ, 2)) return std::nullopt;
            for (int s = 0; s < 2; ++s) {
                const Value k = eq[s], d = eq[1 - s];
                if (!k.is_int() || !d.is(Op::DIV, 2) || !d[0].is(Op::MUL, 2) || d[0][0] != k) continue;
                const Value y = d[1];
                if (d[0][1] != y || y.is_int() || EvmInt(k).sign() <= 0) continue;
                return Product{EvmInt(k), y};
            }
            return std::nullopt;
        };
        // y != 0 (y itself as a truth value, or bool(y))
        auto nonzero = [](Value t, Value y) { return t == y || (t.is(Op::BOOL, 1) && t[0] == y); };
        // y == 0
        auto zero = [](Value t, Value y) { return t.is(Op::ISZERO, 1) && t[0] == y; };
        if (cond.is(Op::ISZERO, 1) && cond[0].is(Op::AND, 2)) {
            // not (y != 0 and not (k == (k * y) / y))
            const Value a = cond[0];
            for (int s = 0; s < 2; ++s)
                if (a[s].is(Op::ISZERO, 1))
                    if (const auto p = quotient(a[s][0]); p && nonzero(a[1 - s], p->y)) return p;
        }
        if (cond.is(Op::OR, 2)) {
            // y == 0 or k == (k * y) / y
            for (int s = 0; s < 2; ++s)
                if (const auto p = quotient(cond[s]); p && zero(cond[1 - s], p->y)) return p;
        }
        return std::nullopt;
    }
    // what the spine's checks so far say of an immutable word: the lowest
    // upper bound, with its range's
    EvmInt hi_of(Value x) {
        EvmInt hi = alg::range(x).hi;
        for (const auto& [y, h] : highs_)
            if (y == x && h < hi) hi = h;
        return hi;
    }
    void remember(Value x, const EvmInt& hi) {
        if (x.is_int() || !immutable(x, 0)) return;
        for (auto& [y, h] : highs_)
            if (y == x) {
                if (hi < h) h = hi;
                return;
            }
        highs_.emplace_back(x, hi);
    }
    void add(Value x) {
        if (x.is_int() || x.is(Op::ADD) || x.is(Op::MUL)) return;  // (a sum may be small only modulo 2^256)
        if (!alg::unchecked(x, exact_) || !immutable(x, 0) || seen_.contains(x)) return;
        for (Value y : small_)
            if (y == x) return;
        small_.push_back(x);
    }
    // x is the same word wherever it is: it reads the calldata, the call's
    // context, what calls that run once returned, and variables set once to
    // such words only
    bool immutable(Value x, u32 depth) {
        if (depth > 16) return false;
        if (x.is_name()) {
            if (x.is_name(NameKind::PARAM)) return true;
            Value v;
            u32 n = 0;
            for (const auto& [name, value] : values_)
                if (name == x) {
                    v = value;
                    ++n;
                }
            return n == 1 && immutable(v, depth + 1);
        }
        const EffectSummary& s = summary(x);
        const u32 kept = S_CALLDATA | S_CTX | S_VARS | S_CALLRES | (state_kept_ ? S_STORAGE | S_TRANSIENT : 0u);
        if (s.writes || s.control || (s.reads & ~kept) || (s.reads_any & (S_VARS | S_CALLRES))) return false;
        if (!s.call_reads.nil())
            for (Value id : s.call_reads.args())
                if (!single_->contains(id)) return false;
        if (!s.var_reads.nil())
            for (Value n : s.var_reads.args())
                if (!immutable(n, depth + 1)) return false;
        return true;
    }
    // the subterms of v's memory positions (its RANGEs, any depth; the
    // values of the variables in them) as seen
    void note(Value v) {
        if (!(v.is_expr() || v.is_list())) return;
        if (!noted_.add(v)) return;
        check_stack();
        if (v.is(Op::RANGE, 2)) {
            subterms(v);
            return;
        }
        for (Value a : v.args()) note(a);
    }
    void subterms(Value v) {
        if (!seen_.add(v)) return;
        check_stack();
        if (v.is_name()) {
            for (const auto& [name, value] : values_)
                if (name == v) subterms(value);
            return;
        }
        if (v.is_expr() || v.is_list())
            for (Value a : v.args()) subterms(a);
    }

    const std::vector<std::pair<Value, Value>>& values_;
    MemoSet<Value> noted_, seen_;
    std::vector<Value> small_;
    std::vector<std::pair<Value, EvmInt>> highs_;  // (remember)
    std::unique_ptr<SingleCalls> single_;
    bool exact_ = false;       // --exact-memory: the words of the state are unchecked too
    bool state_kept_ = false;
};

// the words of trace the contract is given that are small: by the checks every
// execution runs, and (r12) by those each position's own path runs
// (checked_words). values: the trace's (variable_values)
std::vector<Value> small_words(Value trace, const std::vector<std::pair<Value, Value>>& values) {
    std::vector<Value> small = SmallWords(values).run(trace);
    if (!alg::exact_memory())
        for (Value x : checked_words(trace, values, [once = SingleCalls(trace)](Value id) { return once.contains(id); }))
            if (std::find(small.begin(), small.end(), x) == small.end()) small.push_back(x);
    return small;
}

// The variables of the trace told to the algebra: what each is set to
// (values: variable_values'), and the small words
void tell_variables(Value trace, const std::vector<std::pair<Value, Value>>& values) {
    alg::set_variables(values, {});
    // (the small words: with the variables installed - unchecked reads them)
    if (const std::vector<Value> small = small_words(trace, values); !small.empty())
        alg::set_variables(values, small);
}

// (r12) which it knows, for the passes (run_flags)
void note_told(const std::vector<std::pair<Value, Value>>& values) {
    RunFlags& f = run_flags();
    f.installed_tmps.clear();
    f.unread_tmps.clear();
    for (const auto& [name, value] : values)
        if (name.is_name(NameKind::TMP)) {
            f.installed_tmps.push_back(name.name_id());
            if (value.has_flags(F_MEM)) f.unread_tmps.push_back(name.name_id());
        }
    for (std::vector<u32>* v : {&f.installed_tmps, &f.unread_tmps}) {
        std::sort(v->begin(), v->end());
        v->erase(std::unique(v->begin(), v->end()), v->end());
    }
}

// A part of the job's work it can do without: past half of the time the job has
// left, the next poll() throws Timeout - of this part (over), the job goes on
// without it. Its memory is the job's.
class Part {
public:
    Part() {
        const Budget* const job = Budget::current();
        const i64 end = job ? job->limits().deadline_ns : 0;
        if (end <= 0) return;
        const i64 now = platform::monotonic_ns();
        budget_.emplace(Budget::Limits{.memory = 0, .deadline_ns = now + (end - now) / 2, .stack_margin = job->limits().stack_margin});
        budget_->attach_thread();
        try {
            watch_.emplace(*budget_, budget_->limits().deadline_ns);
        } catch (const std::system_error&) {  // (no watchdog, for the job neither: the rounds' own limit)
        }
    }
    ~Part() {
        watch_.reset();
        if (budget_) budget_->detach_thread();
    }
    Part(const Part&) = delete;
    Part& operator=(const Part&) = delete;
    bool over() const noexcept { return budget_ && budget_->expired(); }

private:
    std::optional<Budget> budget_;
    std::optional<Watchdog::Watch> watch_;
};

class Driver {
public:
    // (told: the variables' values the algebra was given)
    Driver(const SimplifyOptions& o, ExplainHook* e, std::vector<std::pair<Value, Value>> told)
        : opts_(o), explain_(e), told_(std::move(told)) {
        i64 t = o.timeout_ns;
        if (t == 0) t = scaled_timeout(limits::WHILES_TIMEOUT_NS);
        deadline_ = t < 0 || t >= limits::NO_TIMEOUT_NS ? 0 : platform::monotonic_ns() + t;
    }

    // (r12) the last step, once the variables' values are forgotten: the names
    // that hand one value over, one name; what two arms end with, once
    static Value one_names(Value trace) {
        return kept(trace, [](Value t) { return share_ends(coalesce_names(t), true); });
    }

    Value run(Value trace) {
        (void)new_inputs(trace);
        // (r12: what a pointer of the function is at least, once nothing changes
        // without it any more - read_further)
        run_flags().least_values = false;
        trace = rounds(trace, (opts_.passes & P_MEMS) != 0);
        if ((opts_.passes & P_LOOPS) && !timed_out()) trace = unrolled(trace);
        return (opts_.passes & P_MEMS) && !timed_out() ? read_further(trace) : ended(trace);
    }

private:
    // what comes after the rounds
    Value ended(Value trace) {
        if ((opts_.passes & P_MEMS) && !timed_out()) trace = unread_dropped(trace);
        return finish(trace);
    }

    // the rounds of passes, until one changes nothing (first: the ones after
    // which the writes nothing reads go - more rounds then: what is done once
    // nothing changes any more is done with them, unsettled_)
    Value rounds(Value trace, bool first = false) {
        const u32 p = opts_.passes;
        auto on = [&](u32 bit) { return (p & bit) != 0; };
        unsettled_ = false;
        const loops::RewriteOptions lo{opts_.dubious, {}, false};
        u32 whole = 0;  // (the times divided() changed something)
        told_last_ = false;
        for (u32 round = 0; round < opts_.max_rounds && !timed_out(); ++round) {
            const Value old = trace;
            if (round > 0) retell(trace);
            if (on(P_EXPS)) trace = step(pass(0, 0, trace, simplify_exps), ExplainStage::SimplifyExpressions);
            // (once the writes nothing reads are gone, until neither changes. Not
            // before: while the memory pass finds what the words are, a field of
            // one is read of the word it finds, `address(return_data[0])` -
            // simplified first it is a read of its bytes, `return_data[12 len 20]`)
            const bool settle = run_flags().exact_writes;
            if (settle)
                trace = settled(trace, ExplainStage::CleanupVariables);
            else if (on(P_VARS))
                trace = step(pass(1, 1, trace, cleanup_vars), ExplainStage::CleanupVariables);
            // (r12: a copy with its first element, its last partial word - before
            // the lines after it read it in two pieces)
            if (on(P_LOOPS))
                trace = step(pass(12, 9, trace, [](Value t) { return loops::joined_copies(t, !run_flags().msize); }), ExplainStage::ConvertLoopsToSetmems);
            if (on(P_MEMS)) {
                const Value in = trace;
                trace = step(pass(2, 2, trace, cleanup_mems), ExplainStage::CleanupMems);
                if (trace != in) renew_small_words(trace);
            }
            if (on(P_PRECOMPILED)) trace = step(pass(3, 3, trace, precompiled_results), ExplainStage::PrecompiledResults);
            if (on(P_MIN_IFS)) trace = step(pass(4, 4, trace, min_ifs), ExplainStage::Minimums);
            if (on(P_SPLIT)) trace = step(pass(5, 5, trace, split_lines), ExplainStage::SplitSetmemsStorages);
            // (a loop's word the memory pass gave a variable, beside the code's
            // own copy of it: one)
            if (on(P_VARS)) trace = kept(trace, [](Value t) { return constant_names(merge_loop_twins(t)); });
            trace = settled(trace, ExplainStage::CleanupVars, settle ? 3 : 1);
            trace = step(kept(trace, cleanup_mul_1), ExplainStage::SimplifyExpressions);
            if (on(P_LENGTH))
                trace = step(pass(6, 6, trace, replace_bytes_or_string_length), ExplainStage::ReplaceStorageWithLength);
            if (on(P_CONDS)) trace = step(pass(7, 7, share_ends(trace), cleanup_conds), ExplainStage::CleanupUnusedIfs);
            if (on(P_LOOPS)) {
                trace = step(pass(8, 9, trace,
                                  [&](Value t) {
                                      // (the entry lines: through compactions, run_flags()'s)
                                      loops::RewriteOptions with = lo;
                                      with.entry_lines = run_flags().entry_lines;
                                      with.called = run_flags().called;
                                      return loops::loops_to_setmems(t, with);
                                  }),
                             ExplainStage::ConvertLoopsToSetmems);
                trace = step(pass(9, 9, trace, loops::propagate_storage_in_loops), ExplainStage::MoveLoopIndexes);
                // (a `while True` whose exit test is now its first line)
                trace = step(pass(10, 9, trace, [](Value t) { return loops::head_tests(t); }), ExplainStage::MoveLoopIndexes);
                // (r12: a test held in a flag, back at the loop's head)
                trace = step(pass(11, 9, trace, loops::flag_tests), ExplainStage::MoveLoopIndexes);
            }
            if (trace == old) {
                // (r12: by the values of a round before the last changes: once
                // more, by the trace's own - with the rounds that follow, where
                // some do)
                if (!first && retell(trace, true)) continue;
                // (r12: what the rounds left, a whole product divided by hand
                // read for its quotient - then the rounds again, without the
                // steps nothing reads)
                if (whole >= 3 || !on(P_PRODUCTS)) break;
                ++whole;
                trace = divided(trace);
                if (trace == old) break;
                if (first) {
                    unsettled_ = true;
                    break;
                }
            }
            look_again(trace);
            trace = maybe_compact(trace);
        }
        return trace;
    }

    // A second form of the trace, the code's as the first is: what make makes of
    // it, taken (true) where better says so of what the two cost their reader.
    // Else all is as it was: the trace, the names the memory pass keeps, the
    // words known small.
    template <class Make, class Better>
    bool second(Value& trace, Make&& make, Better&& better) {
        const std::vector<u32> names = run_flags().kept_tmps;
        ExplainHook* const explain = std::exchange(explain_, nullptr);
        kept_.push_back({trace, alg::small_words()});
        Value v;
        try {
            v = make();
        } catch (const LimitExceeded&) {
            // (the memory or the depth the second trace took: the first stays,
            // and what comes after it has the room the second took)
            (void)maybe_compact(kept_.back().trace);
        }
        trace = kept_.back().trace;
        const std::vector<Value> small = std::move(kept_.back().small);
        kept_.pop_back();
        explain_ = explain;
        if (!v.nil() && v != trace) {
            Reading reading;
            if (better(reading.of(trace), reading.of(v))) {
                trace = v;
                return true;
            }
        }
        run_flags().kept_tmps = names;
        // (the values and the small words of the first form again, not by the
        // second's lines and checks - look_again adds to the words only)
        retold_ = 0;
        retell(trace);
        if (alg::small_words().size() != small.size()) {
            alg::set_small_words(small);
            forget_last();
        }
        return false;
    }

    // (r12) The whole products divided by hand read for their quotients
    // (products.cpp), then the steps nothing reads any more gone; once these are
    // the two ways to a quotient are the same lines, their test with them:
    // again, until there is none (three times at most).
    Value divided(Value trace) {
        for (int k = 0; k < 3; ++k) {
            const Value t = kept(trace, whole_products);
            if (t == trace) break;
            trace = settled(t, ExplainStage::CleanupVariables);
            if (opts_.passes & P_CONDS) trace = step(pass(7, 7, trace, cleanup_conds), ExplainStage::CleanupUnusedIfs);
        }
        return trace;
    }

    // (r12) The variables, then the expressions their values were put in, until
    // these don't change (so many times at most: the next round goes on): the
    // passes after them - the memory's, the conditions', the loops' - are
    // most of a round's time, and one of them run on expressions yet to be
    // simplified is run once more, for nothing, on the simplified ones.
    Value settled(Value trace, ExplainStage vars, int times = 3) {
        for (int k = 0; k < times; ++k) {
            if (opts_.passes & P_VARS) trace = step(pass(1, 1, trace, cleanup_vars), vars);
            const Value was = trace;
            if (opts_.passes & P_EXPS) trace = step(pass(0, 0, trace, simplify_exps), ExplainStage::SimplifyExpressions);
            if (trace == was) break;
        }
        return trace;
    }

    // (r12) The loops of a few trips as their iterations one after the other
    // (loops/unroll.cpp): where the memory they write gets known, the calls,
    // hashes and reverts that read it are decoded and its writes dropped;
    // where it doesn't, the loop said it in fewer references to it. Both
    // traces are the code's: the rounds are run on the second too, and it is
    // kept where its text has no more lines nor more raw memory in them, and
    // less of one.
    Value unrolled(Value trace) {
        // (the entry lines: through compactions, run_flags()'s)
        const auto unroll = [&] {
            const loops::RewriteOptions with{opts_.dubious, run_flags().entry_lines, true, false, run_flags().called};
            return timed(9, [&] { return kept(trace, [&](Value t) { return loops::loops_to_setmems(t, with); }); });
        };
        Value u = unroll();
        if (u == trace) return trace;
        if (unsettled_) {
            // (the two compared with nothing left to do in the first)
            trace = rounds(trace);
            u = unroll();
            if (u == trace) return trace;
        }
        // (the values its own lines give the variables, retell)
        const auto its_rounds = [&] {
            retold_ = 0;
            retell(u);
            return rounds(u);
        };
        const bool taken = second(trace, its_rounds, [](const Reading::Cost& was, const Reading::Cost& is) {
            return is.lines <= was.lines && is.memory <= was.memory && (is.lines != was.lines || is.memory != was.memory);
        });
        return taken ? step(trace, ExplainStage::ConvertLoopsToSetmems) : trace;
    }

    // (r12) Where memory is left at the end, the rounds go on from where nothing
    // changed any more with what every pointer of the function is at least
    // (bounds.hpp: proven of the whole trace, where the floors of a path know
    // nothing of a pointer loaded from memory): the writes through such pointers
    // stop hiding what lies below them. Not from the first round on: a word read
    // early as the long sum of lengths it is, or as a word of what a call
    // returned, is no longer the shape the rounds know a call's function, a
    // string, a loop's copy by, where they had read it by themselves; asked last,
    // it answers for what they left. The trace so made is the code's as well: it
    // is the function's where it has fewer lines and references to memory, none
    // more of memory, and costs its reader less, the places it has as sums
    // counted; no data more that only memory says, no array of it less.
    Value read_further(Value trace) {
        kept_.push_back({trace, alg::small_words()});
        const RunFlags flags = run_flags();
        Value text = ended(trace);
        const First first = std::move(kept_.back());
        kept_.pop_back();
        if (timed_out() || !((summary(text).reads | summary(text).writes) & S_MEM)) return text;
        // (all as it was where the rounds had ended: the entry lines aside,
        // where a compaction moved them)
        const Value entry = run_flags().entry_lines;
        run_flags() = flags;
        run_flags().entry_lines = entry;
        retold_ = 0;
        retell(first.trace);  // (the variables' values too)
        alg::set_small_words(first.small);
        forget_last();
        run_flags().least_values = true;
        const bool taken = second(text,
                                  [&]() -> Value {
                                      const Part part;
                                      try {
                                          if (!least_known(first.trace)) return Value();
                                          const Value t = timed(2, [&] { return kept(first.trace, cleanup_mems); });
                                          if (t == first.trace) return Value();
                                          const Value r = rounds(t, true);
                                          return ended((opts_.passes & P_LOOPS) && !timed_out() ? unrolled(r) : r);
                                      } catch (const Timeout&) {
                                          if (!part.over()) throw;
                                          return Value();  // (the function has a text)
                                      }
                                  },
                                  [](const Reading::Cost& was, const Reading::Cost& is) {
                                      // (an array fewer: with a line that handed one on)
                                      return is.memory <= was.memory && is.lines + is.memory < was.lines + was.memory && is.raw <= was.raw &&
                                             is.arrays + was.handed >= was.arrays + is.handed && is.all() < was.all();
                                  });
        if (taken && memory_report()) mem::why_taken();
        // (what comes after has the room it would have without this one)
        text = maybe_compact(text);
        return taken ? step(text, ExplainStage::NicerNames) : text;
    }

    // what a trace's text costs its reader, about: its lines, the places of
    // memory they read or write (an if's branches both, whatever the folder
    // will share of them); and (r12) the characters they print, how deep they
    // are, those that hand bytes on - calls, events, returns -, how many of
    // these hand memory on as it is (raw), the arrays they are read as
    struct Reading {
        struct Cost {
            u64 lines = 0, memory = 0, width = 0, depth = 0, handed = 0, raw = 0, arrays = 0;
            // (in characters: a line, a reference to memory as forty of them,
            // a line one level deeper as half a line more)
            u64 all() const { return 40 * (lines + memory) + width + 20 * depth; }
            // the lines of a block of this one
            void block(const Cost& c, bool deeper) {
                lines += c.lines;
                memory += c.memory;
                width += c.width;
                depth += c.depth + (deeper ? c.lines : 0);
                handed += c.handed;
                raw += c.raw;
                arrays += c.arrays;
            }
        };
        Cost of(Value t) {
            Cost c;
            if (!t.is_list()) return c;
            check_stack();
            if (const auto it = lists.find(t.raw()); it != lists.end()) return it->second;
            for (Value l : t.args()) {
                poll();
                ++c.lines;
                if (!l.is_expr()) continue;
                switch (l.op()) {
                    case Op::IF: {
                        const Cost a = of(l[1]), b = of(l[2]);
                        // (the side that ends is a guard, the other goes on where
                        // the if is - the longer of the two where both end)
                        const bool a_ends = a.lines && ends(l[1]), b_ends = b.lines && ends(l[2]);
                        const bool a_on = b_ends && (!a_ends || a.lines > b.lines), b_on = a_ends && !a_on;
                        c.lines += a.lines && b.lines ? 1 : 0;
                        c.block(a, !a_on);
                        c.block(b, !b_on);
                        c.memory += reads(l[0]);
                        c.width += shown_width(l.args().first(1));
                        break;
                    }
                    case Op::WHILE: {
                        // (its variables' starts a line each, as their steps)
                        c.block(of(l[1]), true);
                        c.lines += l[3].size();
                        c.memory += reads(l[0]) + reads(l[3]);
                        const Value shown[] = {l[0], l[3]};
                        c.width += shown_width(shown);
                        break;
                    }
                    case Op::CONTINUE:
                        c.lines += l[1].size();
                        c.memory += reads(l[1]);
                        c.width += shown_width(l.args().subspan(1));
                        break;
                    case Op::SETMEM: ++c.memory; [[fallthrough]];
                    default:
                        for (Value a : l.args()) c.memory += reads(a);
                        c.width += shown_width(l.args());
                        handed(l, c);
                        break;
                }
            }
            lists.emplace(t.raw(), c);
            return c;
        }

    private:
        // the bytes a line hands on: a call whose function memory says, or a
        // return's, a revert's or an event's data that is a stretch of memory, no
        // one's words; the arrays the data is
        static void handed(Value l, Cost& c) {
            const auto stretch = [](Value v) {
                return v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && !(v[0][1].is_small() && v[0][1].small_val() <= 32);
            };
            switch (l.op()) {
                case Op::CALL:
                case Op::CALLCODE:
                case Op::STATICCALL:
                case Op::DELEGATECALL: {
                    if (l.size() < 2) return;
                    const Value name = l[l.size() - 2], data = l[l.size() - 1];
                    if (name.has_flags(F_MEM) || (data.has_flags(F_MEM) && !(name.is(Op::SIZED, 2) && name[1].is_int()))) ++c.raw;
                    break;
                }
                case Op::RETURN:
                case Op::REVERT:
                case Op::LOG0:
                case Op::LOG1:
                case Op::LOG2:
                case Op::LOG3:
                case Op::LOG4:
                    if (std::any_of(l.args().begin(), l.args().end(), stretch)) ++c.raw;
                    break;
                default: return;
            }
            ++c.handed;
            for (Value a : l.args()) c.arrays += arrays(a);
        }
        static u64 arrays(Value e) {
            if (!e.is(Op::DATA) && !e.is(Op::ARR)) return 0;
            check_stack();
            u64 n = e.is(Op::ARR) ? 1 : 0;
            for (Value a : e.args()) n += arrays(a);
            return n;
        }
        u64 reads(Value e) {
            if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_MEM)) return 0;
            if (const auto it = nodes.find(e.raw()); it != nodes.end()) return it->second;
            check_stack();
            u64 n = e.is(Op::MEM) ? 1 : 0;
            for (Value a : e.args()) n += reads(a);
            nodes.emplace(e.raw(), n);
            return n;
        }
        std::unordered_map<u64, Cost> lists;
        std::unordered_map<u64, u64> nodes;
    };

    // (r12) The writes of memory nothing reads, found exactly (deadwrites.cpp),
    // once nothing changes any more; then the rounds again. Not before: while
    // the rounds find what the memory holds, a write nobody reads still keeps
    // apart what is before it and what is after - the free pointer's word moved
    // twice, `mem[64] = _1 + 100; mem[64] = _1 + 164`: with the first gone, a
    // variable of a place past it reads as the word again up to the second, and
    // its relation to _1 is lost. The backward walk of the rounds that follow
    // is the exact one: what they find leaves other writes unread, chains of
    // them - each move of the pointer read by the next -, which the quick walk
    // takes apart one a round.
    Value unread_dropped(Value trace) {
        const Value t = step(timed(2, [&] { return kept(trace, drop_unread_writes); }), ExplainStage::CleanupMems);
        if (t == trace && !unsettled_) return trace;
        run_flags().unread_gone = true;
        const ExactWrites exact;
        last_[2] = Last{};  // (cleanup_mems is another function now)
        return rounds(t);
    }

    Value finish(Value trace) {
        const u32 p = opts_.passes;
        auto on = [&](u32 bit) { return (p & bit) != 0; };
        if (!opts_.final_passes || !on(P_FINAL)) return trace;
        // the final passes (python: they would break the rounds); on the
        // rounds' last trace they are what that round made (pass())
        const i64 f0 = platform::monotonic_ns();
        if (!timed_out()) {
            if (on(P_MEMS)) {
                for (int k = 0; k < 3; ++k) trace = pass(2, 2, trace, cleanup_mems);
                // (r8: the hashes of memory read back from their words, two
                // lines or more: folded into the words' reads - one more
                // walk, where the trace writes such a word)
                if (writes_memory_hashes(trace)) {
                    struct Fold {
                        Fold() { run_flags().fold_hashes = true; }
                        ~Fold() { run_flags().fold_hashes = false; }
                    } fold;
                    trace = timed(2, [&] { return kept(trace, cleanup_mems); });
                }
                // (mem/why.hpp: one more walk, for its report only)
                if (memory_report()) {
                    struct Report {
                        std::vector<u32> kept = run_flags().kept_tmps;
                        Report() { mem::why_flags().on = run_flags().exact_writes = true; }
                        ~Report() {
                            mem::why_flags().on = run_flags().exact_writes = false;
                            run_flags().kept_tmps = std::move(kept);
                        }
                    } report;
                    mem::why_trace(run_flags().least_values);
                    (void)kept(trace, cleanup_mems);
                    (void)kept(trace, [&](Value t) { return loops::loops_to_setmems(t, loops::RewriteOptions{false, run_flags().entry_lines, false, false, run_flags().called}); });
                }
            }
            if (on(P_EXPS)) trace = pass(0, 0, trace, simplify_exps);
            if (on(P_VARS)) trace = pass(1, 1, kept(trace, name_slot_keys), cleanup_vars);
        }
        struct Final {
            i64 f0;
            ~Final() { tl_stats.ns[8] += u64(platform::monotonic_ns() - f0); }
        } final_time{f0};
        trace = kept(trace, max_to_add);
        trace = kept(trace, postprocess_exps);
        trace = step(trace, ExplainStage::Heuristics);
        if (on(P_PRECOMPILED)) trace = kept(trace, precompiled_results);
        if (on(P_CONDS)) trace = step(kept(trace, cleanup_conds), ExplainStage::FinalCleanup);
        if (on(P_LOOPS)) trace = kept(trace, [](Value t) { return loops::head_tests(t); });
        trace = kept(trace, fix_storages);
        if (on(P_CONDS)) trace = step(kept(trace, cleanup_conds), ExplainStage::CleaningStorages);
        if (on(P_MEMS)) trace = kept(trace, copies_from_sources);
        if (on(P_VARS)) trace = kept(kept(trace, whole_stores), [&](Value t) { return name_values(t, on(P_CONDS)); });
        if (on(P_MEMS)) trace = kept(kept(trace, held_reads), given_offsets);
        if (on(P_VARS)) trace = kept(trace, copies_out);
        trace = kept(trace, readability);
        trace = step(kept(trace, cleanup_mul_1), ExplainStage::NicerNames);
        if (on(P_CONDS)) trace = kept(trace, cleanup_conds);
        // (r12: the arrays of encoded data once more: a length spelled two ways
        // when they were read, a word of memory and the word of the call's data
        // it holds, reads one way now - c00822)
        trace = kept(trace, postprocess_exps);
        // (r12: the loops' last forms, the text's alone - no pass after them
        // reads what the lines know: their tests at their heads, the copies
        // still loops a line each)
        if (on(P_LOOPS) && !timed_out()) {
            // (what the variables are, told again where loops are left: a length
            // that was a word of memory in the rounds is the call's data now, by
            // the copy it is in, and the check in front of the loop bounds it)
            told_last_ = false;
            if (trace.has_flags(F_LOOPCTL)) (void)retell(trace, true);
            const Value forms = kept(trace, [](Value t) { return loops::head_tests(loops::turned_back(loops::equal_variables(t)), true); });
            // (what a loop's test says where it ends: a line there asking it again goes)
            trace = forms != trace && on(P_CONDS) ? kept(forms, cleanup_conds) : forms;
            // (and the copies made lines there: what goes round one says it again)
            const loops::RewriteOptions last{opts_.dubious, run_flags().entry_lines, false, true, run_flags().called};
            const Value lines = kept(trace, [&](Value t) { return loops::loops_to_setmems(t, last); });
            trace = lines != trace && on(P_CONDS) ? kept(lines, cleanup_conds) : lines;
        }
        // (a word named for two lines, one of them a check that a pass above
        // decided)
        if (on(P_VARS)) trace = kept(trace, put_back_words);
        return trace;
    }

private:
    // (r12) The small words again, of the trace the memory pass made: a check
    // of a word read from memory (`if mem[p] > 2^64 - 1: revert`) is one of
    // what was copied there now - of the calldata, of what a call returned -,
    // which is unchecked otherwise. (Those of before stay so: words of the
    // calldata, the same everywhere, that passed their check before any
    // position read them.)
    void renew_small_words(Value trace) {
        if (alg::add_small_words(small_words(trace, variable_values(trace)))) forget_last();
    }

    Value step(Value trace, ExplainStage s) {
        if (explain_) explain_->stage(s, trace);
        return trace;
    }
    // A pass run on the trace (timed into stats index `stat`), or what it
    // made the last time when its input is that trace again: during a run a
    // pass is a function of its input (the algebra's variables and the
    // run's flags are fixed, its caches only remember), so a round that
    // changes nothing and the final passes after it don't redo the work.
    // (ExactWrites aside: after it, what the exact walk left.)
    // (slot: the pass; the Values forgotten when the context compacts.)
    template <class F>
    Value pass(u32 slot, u32 stat, Value trace, F&& f) {
        Last& l = last_[slot];
        if (!l.in.nil() && l.in == trace) return l.out;
        Value r = timed(stat, [&] { return kept(trace, f); });
        l.in = trace;
        l.out = r;
        return r;
    }
    // (r12) The variables' values as the round before left them, told to the
    // algebra again where they changed: a read of memory resolved - `_3 =
    // mem[_1 + 4]` is a call's first word, checked below 2^64 further on: a
    // small word -, the variables the memory pass made - a pointer 288 on one
    // path and 192 on the other: between the two, wherever it is read. What
    // the passes made of their inputs with the other values is forgotten, so
    // the last round, which changes nothing, decides everything with what its
    // trace says; kRetells times at most (each forgets the caches) - and once
    // more where the rounds end with others than those told (last): a length
    // checked in a form the trace had only after the last time was no small word
    // there, and the loop that copies as many bytes stayed one.
    bool retell(Value trace, bool last = false) {
        if ((last ? told_last_ : retold_ >= kRetells) || !(opts_.passes & P_RETELL)) return false;
        std::vector<std::pair<Value, Value>> values = variable_values(trace);
        if (values == told_) return false;
        told_ = std::move(values);
        if (last) told_last_ = true;
        else ++retold_;
        tell_variables(trace, told_);
        note_told(told_);
        forget_last();
        return true;
    }
    static constexpr u32 kRetells = 4;
    // What the pass f makes of the trace, or the trace as it was where an
    // expression f makes is past one of the algebra's caps (SizeLimit: a sum
    // of too many terms, masks nested too deep): the trace is less simplified,
    // not wrong - as past the rounds' deadline -, where the function was lost
    // whole for one expression of one of its paths. (Not the job's own limits:
    // its memory, its stack, its time.)
    template <class F>
    static Value kept(Value trace, F&& f) {
        try {
            return f(trace);
        } catch (const SizeLimit&) {
            ++tl_stats.capped;
            return trace;
        }
    }
    bool timed_out() const { return deadline_ != 0 && platform::monotonic_ns() > deadline_; }
    // (r12) The rounds bring words of the calldata to the trace, a word of a
    // copy of it read back as the word it is: the length of a string in a
    // `bytes` argument, checked before it is allocated. Those the checks bound
    // are looked for again then, on the trace as it is (the ones known stay:
    // the lines changed by equivalences only) - else the free pointer moved
    // past that string was anywhere from the round that knew its length on.
    // The passes' last results, made without them, are forgotten.
    void look_again(Value trace) {
        if (new_inputs(trace)) renew_small_words(trace);
    }
    // whether trace has a word the contract is given that it hadn't before
    // (by its content: the same past a compaction)
    bool new_inputs(Value trace) {
        const usize before = inputs_.size();
        MemoSet<Value> seen;
        const auto walk = [&](const auto& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_CALLDATA | F_STATE) || !seen.add(v)) return;
            check_stack();
            poll();
            if (v.is(Op::CALLDATALOAD, 1) || v.is(Op::RETURNDATA_BYTES)) inputs_.insert(v.hash());
            for (Value a : v.args()) self(self, a);
        };
        walk(walk, trace);
        return inputs_.size() != before;
    }
    // (every Value the run holds is among the roots or in a state that
    // imports it: the trace, the caller's roots, the run's flags' entry lines,
    // the traces second() keeps meanwhile)
    Value maybe_compact(Value trace) {
        if (!opts_.compact) return trace;
        Context& c = cx();
        const usize threshold =
            opts_.compact_threshold ? opts_.compact_threshold : compact_threshold(c.budget.limits().memory);
        if (c.usage() <= threshold) return trace;
        std::vector<Value> roots;
        const auto each = [&](auto&& f) {
            f(trace);
            for (Value& v : opts_.compact_roots) f(v);
            for (First& k : kept_) {
                f(k.trace);
                for (Value& v : k.small) f(v);
            }
        };
        each([&](Value& v) { roots.push_back(v); });
        c.compact(roots);
        usize at = 0;
        each([&](Value& v) { v = roots[at++]; });
        forget_last();  // (freed)
        told_.clear();
        return trace;
    }

    struct Last {
        Value in, out;
    };
    SimplifyOptions opts_;
    ExplainHook* explain_;
    i64 deadline_ = 0;
    std::unordered_set<u64> inputs_;  // (new_inputs)
    bool unsettled_ = false;          // (rounds': the trace changed since the last one)
    // (second's: the trace as the rounds left it, its small words - one in
    // another: the loops of a second trace unrolled)
    struct First {
        Value trace;
        std::vector<Value> small;
    };
    std::vector<First> kept_;
    static constexpr usize kSlots = 13;
    std::array<Last, kSlots> last_;
    void forget_last() { last_.fill(Last{}); }
    std::vector<std::pair<Value, Value>> told_;
    u32 retold_ = 0;
    bool told_last_ = false;  // (the values told where the rounds at hand ended)
};

}  // namespace

namespace {

// the trace's variables and small words in the algebra, for a scope
struct Installed {
    std::vector<std::pair<Value, Value>> values;
    explicit Installed(Value trace) : values(variable_values(trace)) {
        alg::set_fixed_results(fixed_outputs(trace));
        tell_variables(trace, values);
    }
    ~Installed() {
        alg::set_fixed_results({});
        alg::clear_variables();
    }
    Installed(const Installed&) = delete;
    Installed& operator=(const Installed&) = delete;
};

}  // namespace

namespace {

// What becomes in the lines t of the bytes w, written before them (floors: those
// before t, moved to where it goes on): one of them perhaps read while they are
// there; no path that goes on past t has them left; one may have. Decided
// going down from their write, by the floors alone: no further than where they
// are written over.
enum class Bytes : u8 { Read, Gone, Left };

Bytes bytes_through(Value t, alg::Facts& floors, Value w) {
    if (!t.is_list()) return Bytes::Read;
    check_stack();
    const auto read = [&](Value v, const alg::Facts& f) {
        const EffectSummary& s = summary(v);
        if (!(s.reads & S_MEM)) return false;
        if ((s.reads_any & S_MEM) || s.mem_reads.nil()) return true;
        const std::span<const Value> places = s.mem_reads.args();
        return std::any_of(places.begin(), places.end(), [&](Value r) { return mem::overlaps(r, w, &f) != Tri::False; });
    };
    for (Value l : t.args()) {
        poll();
        if (!l.is_expr()) return Bytes::Read;
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                if (read(l[0], floors)) return Bytes::Read;
                alg::Facts then = floors, other = floors;
                const Bytes a = bytes_through(l[1], then, w);
                if (a == Bytes::Read) return a;
                const Bytes b = bytes_through(l[2], other, w);
                if (b == Bytes::Read) return b;
                if (a == Bytes::Gone && b == Bytes::Gone) return Bytes::Gone;
                // (on the paths that have them)
                floors = a == Bytes::Gone ? other : b == Bytes::Gone ? then : floor_join(alg::Facts{}, floors, then, other);
                break;
            }
            case Op::WHILE: {
                // (at its head at every iteration: left there by the ones
                // before, or not)
                const alg::Facts head = floor_loop(floors, l);
                alg::Facts in = head;
                if (read(l[3], floors) || read(l[0], head) || bytes_through(l[1], in, w) == Bytes::Read) return Bytes::Read;
                floors = head;
                break;
            }
            case Op::LABEL:
            case Op::GOTO:
            case Op::LOOP_PATH: return Bytes::Read;  // (paths to and from elsewhere)
            default: {
                if (read(l, floors) || (summary(l).control & C_UNDEFINED)) return Bytes::Read;
                if (ends(l) || (l.is(Op::SETMEM, 2) && mem::contains(l[0], w, &floors) == Tri::True)) return Bytes::Gone;
                floors = floor_pointer(floor_transfer(floors, l), floors, l);
                break;
            }
        }
    }
    return Bytes::Left;
}

}  // namespace

Value entry_writes_read(Value entry_lines, Value trace) {
    if (!entry_lines.is_list() || !trace.is_list() || !(summary(entry_lines).writes & S_MEM)) return mk_list({});
    if (!((summary(trace).reads | summary(entry_lines).reads) & S_MEM)) return mk_list({});
    const Installed installed(trace);
    const FloorScope scope(trace);
    // (the trace of a text: its own unread writes are gone)
    struct Gone {
        const bool was = std::exchange(run_flags().unread_gone, true);
        ~Gone() { run_flags().unread_gone = was; }
    } gone;
    // (the floors before each of the lines)
    std::vector<alg::Facts> floors{alg::Facts{}};
    for (Value l : entry_lines.args()) floors.push_back(floor_walk(floors.back(), l));
    // (what they write is what is asked of the trace: one that isn't a write
    // at a place, all of memory. Nothing is where the way down from each
    // meets no read of it: most traces read none)
    SmallVec<Value, 8> written;
    bool unread = true;
    for (u32 i = 0; i < entry_lines.size(); ++i) {
        const Value l = entry_lines[i];
        if (!(summary(l).writes & S_MEM)) continue;
        written.push_back(l.is(Op::SETMEM, 2) ? l[0] : Value());
        if (!unread) continue;
        unread = l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2);
        if (!unread) continue;
        alg::Facts f = floors[i + 1];
        Bytes left = bytes_through(mk_list(entry_lines.args().subspan(i + 1)), f, l[0]);
        if (left == Bytes::Left) left = bytes_through(trace, f = floors.back(), l[0]);
        unread = left != Bytes::Read;
    }
    if (unread) return mk_list({});
    LiveMemory live = live_before(trace, floors.back(), written.span());
    std::vector<Value> read;
    for (u32 i = entry_lines.size(); i-- > 0;) {
        const Value l = entry_lines[i];
        const alg::Facts through = floors_through(floors[i], l);
        const Known known{&through, nullptr, {}};
        live.before(l, known);
        if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2)) {
            if (!live.meets(l[0], known)) continue;
            read.push_back(l);
            live.overwrite(l[0]);
        }
        live.reads(l, known);
    }
    std::reverse(read.begin(), read.end());
    return mk_list(std::span<const Value>(read));
}

Value simplify_trace(Value trace, const SimplifyOptions& opts, ExplainHook* explain) {
    if (!trace.is_list()) return trace;
    // (before the variables' values are installed: the threaded paths no
    // longer set the values the tests after their joins read)
    if (opts.passes & P_THREAD) trace = thread_failures(trace, opts.entry_lines);
    std::optional<Installed> installed{std::in_place, trace};
    note_told(installed->values);
    RunFlags& f = run_flags();
    f.msize = trace.has_flags(F_MSIZE) || (opts.entry_lines.is_list() && opts.entry_lines.has_flags(F_MSIZE));
    f.dubious = opts.dubious;
    f.entry_lines = opts.entry_lines;
    f.fresh = opts.fresh_memory;
    f.loops = (opts.passes & P_LOOPS) != 0;
    f.called = opts.called;
    struct Reset {
        ~Reset() { run_flags() = RunFlags{}; }
    } reset;
    SimplifyOptions o = opts;
    o.entry_lines = Value();  // (run_flags() holds them, through compactions)
    Driver d(o, explain, std::move(installed->values));
    trace = d.run(trace);
    installed.reset();
    if (opts.final_passes && (opts.passes & P_FINAL)) trace = Driver::one_names(trace);
    return trace;
}

SimplifyStats& simplify_stats() noexcept { return tl_stats; }

void simplify_function(FunctionInfo& fn, const SimplifyOptions& opts, ExplainHook* explain) {
    SimplifyOptions o = opts;
    o.entry_lines = fn.entry.entry_lines;
    o.fresh_memory = fn.kind != FunctionInfo::Kind::Internal;
    if (fn.kind == FunctionInfo::Kind::Internal && cx().shared) o.called = cx().shared->calls_of(fn.entry_pc);
    fn.trace = simplify_trace(fn.trace, o, explain);
}

void simplify_stage(const std::vector<FunctionInfo>& in, std::vector<FunctionInfo>& out, const SimplifyOptions& opts) {
    out = in;
    for (FunctionInfo& f : out) {
        if (f.problem || f.trace.nil()) continue;
        try {
            simplify_function(f, opts);
        } catch (const Error&) {
            f.trace = Value();
            f.problem = 0;
        }
    }
}

}  // namespace pan::simplify
