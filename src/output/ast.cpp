// The ast of a function (python Contract.make_ast): its entry checks and
// trace (its call results given variables where the text would take them
// for others'), lot 7's short_circuits, the folder - on a context and budget of its
// own (the asm's fold_isolated: FOLD_LIMIT; past it, the trace unfolded) -
// the result imported into the caller's context; the Folded stage of a
// contract, the functions on threads (the asm's fold_many).
#include <mutex>
#include <optional>
#include <system_error>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/jobs.hpp"
#include "core/platform.hpp"
#include "core/watchdog.hpp"
#include "output/fold.hpp"
#include "loops/loops.hpp"
#include "output/output.hpp"
#include "simplify/simplify.hpp"

namespace pan::output {

namespace {

// a budget attached to the calling thread for a scope (they nest)
class Attach {
public:
    explicit Attach(Budget& b) : b_(b) { b_.attach_thread(); }
    ~Attach() { b_.detach_thread(); }
    Attach(const Attach&) = delete;
    Attach& operator=(const Attach&) = delete;

private:
    Budget& b_;
};

// the ast on cx() (no isolation): the entry's checks (EntryCondition::
// entry_lines' IFs: a dispatcher's check whose other branch halts) and the
// SETMEMs the body may read, then the body (python's apply_entry: what the
// function's text runs); its calls' results kept where the text would take
// them for another call's - and a variable that copies the one that holds
// such a result, read as it (r12: `_268 = _9`, a word of a call's results
// named for the lines that read it in full, before those lines said `_9`);
// lot 7's short_circuits; the folder (its failures
// leave the trace unfolded); the ifs of branches the same but for their
// calls' ids gone; the paths cut ending where they are cut; a word of memory
// that the lines two branches shared read, one line once folded, read in it
Value ast_here(Value trace, Value entry_lines, const AstOptions& opts)
{
    Value t = opts.entry_checks ? detail::with_entry(entry_lines, trace) : trace;
    if (const Value held = detail::snapshot_call_results(t); held != t) t = simplify::merge_copies(held);
    if (opts.short_circuits) {
        t = simplify::short_circuits(t);
        // (a `while True` whose exit tests they made SETVARs between: one
        // test, the loop's head - c00753's `while a and b`)
        t = loops::head_tests(t);
    }
    if (opts.fold) {
        t = detail::one_unfinished(t);
        const Value unfolded = t;
        t = detail::fold_trace(t);
        t = detail::merge_same_branches(t);
        t = detail::abort_guards(t);
        // (r12: a word of memory the naming named for two paths whose lines
        // are one now, read once: in the line that reads it - `_1 = mem[64]`,
        // then `mem[64] = _1 + 96` in both arms of an if)
        t = detail::word_inline(t, unfolded, TraceContext{});
    }
    return t;
}

// fn's ast made on a context and budget of its own, imported into `into`
// (under lock when given): the trace unfolded (but its entry checks) when
// the fold's memory limit is reached
Value isolated_ast(const FunctionInfo& fn, Context& into, std::mutex* lock, const AstOptions& opts,
                   const ContractShared* shared)
{
    auto import_into = [&](auto&& make) {
        std::unique_lock<std::mutex> guard;
        if (lock)
            guard = std::unique_lock<std::mutex>(*lock);
        // (on this thread for the import: a budget of no limit, the caller's
        // context - what a fold made is bounded by its own limit)
        Budget imp_budget{Budget::Limits{}};
        Attach attach(imp_budget);
        ContextScope scope(into);
        return make();
    };
    // the ast of o, made under the function's limits (a budget and a context
    // of its own) and imported; nullopt when they don't suffice
    auto attempt = [&](const AstOptions& o) -> std::optional<Value> {
        try {
            Budget budget{Budget::Limits{.memory = o.fold_limit, .deadline_ns = o.deadline_ns}};
            Attach attach(budget);
            std::optional<Watchdog::Watch> watch;
            if (o.deadline_ns)
                try {
                    watch.emplace(budget, o.deadline_ns);
                } catch (const std::system_error&) {  // (no watchdog: the deadline checked between functions)
                }
            std::unique_ptr<Context> ctx = Context::create(budget, shared);
            Value ast;
            {
                ContextScope scope(*ctx);
                Importer imp;
                const Value trace = imp(fn.trace);
                const Value entry = imp(fn.entry.entry_lines);
                ast = ast_here(trace, entry, o);
            }
            return import_into([&] {
                Importer imp;
                return imp(ast);
            });
        } catch (const MemoryLimit&) {
        } catch (const SizeLimit&) {
        } catch (const DepthLimit&) {
        } catch (const std::bad_alloc&) {
        }
        return std::nullopt;
    };
    if (const std::optional<Value> ast = attempt(opts))
        return *ast;
    // (python: past FOLD_LIMIT, unfolded) - the passes but the fold, under
    // the same limits (review 2026-11-02, 15-output1 F2: they ran again
    // with no memory cap, no deadline, under the lock)
    AstOptions o = opts;
    o.fold = false;
    o.short_circuits = false;
    if (const std::optional<Value> ast = attempt(o))
        return *ast;
    // past them even so: the trace as it is, but its entry checks
    return import_into([&] { return opts.entry_checks ? detail::with_entry(fn.entry.entry_lines, fn.trace) : fn.trace; });
}

}  // namespace

Value fold(Value trace) { return detail::fold_trace(trace); }

Value inline_gas_reads(Value trace) { return detail::gas_inline(trace); }

Value inline_word_reads(Value trace, Value before, const TraceContext& ctx)
{
    return detail::word_inline(trace, before, ctx);
}

Value inline_word_reads(Value trace, Value before) { return detail::word_inline(trace, before, TraceContext{}); }

Value make_ast(const FunctionInfo& fn, const AstOptions& opts)
{
    if (!fn.trace.is_trace())
        return fn.trace;
    return isolated_ast(fn, cx(), nullptr, opts, cx().shared);
}

void ast_stage(std::span<const FunctionInfo> in, std::vector<FunctionInfo>& out, const AstStageOptions& opts)
{
    out.assign(in.begin(), in.end());
    if (in.empty())
        return;
    Context& into = cx();
    AstOptions ao = opts.ast;
    if (opts.deadline_ns && (!ao.deadline_ns || opts.deadline_ns < ao.deadline_ns))
        ao.deadline_ns = opts.deadline_ns;
    const ContractShared* shared = opts.shared ? opts.shared : into.shared;
    std::mutex lock;
    std::vector<std::optional<Value>> asts(in.size());
    std::vector<std::exception_ptr> errors(in.size());
    parallel_for(in.size(), opts.threads ? opts.threads : 1, [&](usize i) {
        const FunctionInfo& f = in[i];
        if (f.problem || !f.trace.is_trace())
            return;
        try {
            asts[i] = isolated_ast(f, into, &lock, ao, shared);
        } catch (...) {
            errors[i] = std::current_exception();  // (a Timeout: the stage's, rethrown below)
        }
    });
    for (usize i = 0; i < in.size(); ++i) {
        if (errors[i]) {
            try {
                std::rethrow_exception(errors[i]);
            } catch (const Abort&) {
                throw;
            } catch (const std::bad_alloc&) {
                throw;
            } catch (...) {  // (an Error: the function's trace stays unfolded)
            }
        }
        if (asts[i])
            out[i].trace = *asts[i];
    }
    if (opts.deadline_ns && platform::monotonic_ns() > opts.deadline_ns)
        throw Timeout("the post-processing and the text took more than 3 minutes");
}

}  // namespace pan::output
