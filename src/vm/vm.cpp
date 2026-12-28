// The symbolic VM's entry points: run_function (python decompiler.py's VM
// runs: a function from its entry, an internal function apart) and the
// encoding of the VM's entry state kept in EntryCondition::vm_state.
#include "vm/vm.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <span>

#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/memo.hpp"
#include "core/platform.hpp"
#include "vm/entry.hpp"
#include "vm/vm_impl.hpp"

namespace pan::vm {

namespace {

Value opt(Value v) { return v.nil() ? Value::none() : v; }
Value unopt(Value v) { return v.is_none() ? Value() : v; }

// a path of the trace stops at a jump to a value it doesn't know, at a read
// of the data of a call it doesn't know (not one the exploration didn't finish)
bool stops(Value trace, MemoSet<Value>& seen) {
    if (!trace.is_list() || !seen.add(trace)) return false;
    check_stack();
    for (Value l : trace.args()) {
        poll();
        if (l.is(Op::UNDEFINED) && !(l[0].is_small() && l[0].small_val() == i64(UndefinedReason::UNFINISHED))) return true;
        if (l.is(Op::IF, 3) && (stops(l[1], seen) || stops(l[2], seen))) return true;
    }
    return false;
}

// the copied lines worth another exploration, the lines fewer worth another
// text
constexpr u64 kFewCopied = 3;

}  // namespace

u64 printed_lines(Value trace) {
    Memo<Value, u64> memo;
    const auto count = [&](auto&& self, Value t) -> u64 {
        if (const u64* m = memo.find(t)) return *m;
        check_stack();
        u64 n = 0;
        for (Value l : t.args()) {
            poll();
            if (!l.is(Op::SETVAR) && !l.is(Op::SETMEM) && !l.is(Op::ASM)) ++n;
            if (l.is(Op::IF, 3)) n += self(self, l[1]) + self(self, l[2]);
        }
        memo.put(t, n);
        return n;
    };
    return trace.is_list() ? count(count, trace) : 0;
}

Value encode_state(Value stack, const Facts& known) {
    SmallVec<Fact, 32> v;
    known.to_vector(v);
    SmallVec<Value, 32> facts;
    for (const Fact& f : v) {
        Value c = f.kind == FactKind::Cond ? Value::none() : opt(f.c);  // (a condition's c: a cache)
        facts.push_back(mk_list({Value::small(i64(f.kind)), opt(f.a), opt(f.b), c}));
    }
    return mk_list({stack, mk_list(facts.span())});
}

bool decode_state(Value state, Value& stack, Facts& known) {
    if (!state.is_list() || state.size() != 2 || !state[0].is_list() || !state[1].is_list()) return false;
    stack = state[0];
    SmallVec<Fact, 32> v;
    const Value facts = state[1];
    for (Value f : facts.args()) {
        if (!f.is_list() || f.size() != 4 || !f[0].is_small()) return false;
        i64 k = f[0].small_val();
        if (k < i64(FactKind::Cond) || k > i64(FactKind::VarBits)) return false;
        v.push_back(Fact{FactKind(k), unopt(f[1]), unopt(f[2]), unopt(f[3])});
    }
    known = Facts();
    for (const Fact& f : v) known = known.with(f);  // (a condition gets its cache back)
    return true;
}

i64 vm_deadline(i64 timeout_ns, i64 base_ns) {
    i64 t = timeout_ns ? timeout_ns : scaled_timeout(base_ns);
    if (t <= 0 || t >= limits::NO_TIMEOUT_NS) return 0;
    return platform::monotonic_ns() + t;
}

VmResult run_function(const ContractShared& contract, const FunctionInfo& fn, const VmOptions& opts) {
    if (!contract.map) throw Unsupported("vm: no code map");
    RunSetup s;
    s.verbose = opts.verbose;
    s.explain = opts.explain;
    s.max_nodes = opts.max_nodes;
    s.deadline_ns = vm_deadline(opts.timeout_ns, limits::VM_TIMEOUT_NS);
    if (opts.known_internals) s.internal = *opts.known_internals;
    const CodeMap& map = *contract.map;

    if (fn.kind == FunctionInfo::Kind::Internal) {
        // its params where its calls push them, above the address it
        // returns to; nothing known of the memory nor of what ran before
        u32 nargs = u32(fn.params.size());
        bool known = false;
        for (const InternalEntry& e : s.internal)
            if (e.entry == fn.entry_pc) {
                nargs = e.nargs;
                known = true;
            }
        if (!known) s.internal.push_back(InternalEntry{fn.entry_pc, nargs, 0, 0});
        SmallVec<Value, 16> stack{kReturnAddress};
        for (u32 k = 0; k < nargs; ++k) stack.push_back(Value::name(NameKind::PARAM, k));
        s.start = fn.entry_pc;
        s.stack = mk_list(stack.span());
        s.inside = true;
        s.given = s.stack;
    } else {
        // the function's body, from where the dispatcher jumps (past its
        // JUMPDEST, as python does)
        u32 start = fn.entry_pc;
        if (start > 1 && map.is_jumpdest(start)) start += 1;
        s.start = start;
        s.stack_below = fn.entry.stack_below;
        Value stack;
        Facts known;
        if (!fn.entry.vm_state.nil() && decode_state(fn.entry.vm_state, stack, known)) {
            s.stack = stack;
            s.known = known;
        } else {
            // the entry isn't known (the dispatcher couldn't be read: the
            // code from its start): nothing assumed of the memory - at the
            // code's first instruction it is the EVM's, zeroes, and no call
            // has returned data; anywhere else nothing is known
            s.stack = mk_list({});
            if (start == 0) s.known = Facts().with_fresh().with_rdzero();
        }
        s.given = mk_list({fn.entry.vm_state.nil() ? Value::none() : fn.entry.vm_state,
                           fn.entry.entry_lines.nil() ? Value::none() : fn.entry.entry_lines});
    }

    // (of the last exploration)
    bool narrow = false, crowded = false;
    u64 copied = 0;
    std::optional<InternalEntry> called;
    std::vector<u32> kept_in;  // (calls_apart's)
    bool parts = opts.part;
    std::vector<InternalEntry> starts;  // (the functions found it was explored again for)
    auto explore = [&](RunSetup setup) {
        setup.internal.insert(setup.internal.end(), starts.begin(), starts.end());
        auto run = std::make_unique<Vm>(contract, setup);
        run->explore();
        while (run->explore_again()) {  // (setup.again times at most)
            --setup.again;
            starts.push_back(*run->explore_again());
            setup.internal.push_back(starts.back());
            run.reset();
            run = std::make_unique<Vm>(contract, setup);
            run->explore();
        }
        Vm& vm = *run;
        VmResult r;
        r.trace = vm.make_trace();
        r.calls = vm.calls_of(r.trace);
        r.loops = vm.loops();
        r.found_internals = starts;
        r.found_internals.insert(r.found_internals.end(), vm.found().begin(), vm.found().end());
        r.complete = vm.complete();
        r.nodes = vm.node_count();
        r.frame = vm.self_frame();
        narrow = vm.stopped_narrow();
        copied = vm.copied_lines();
        crowded = vm.crowded();
        called = opts.apart && (crowded || parts) ? vm.most_called(r.complete ? kApartShare : kApartCut) : std::nullopt;
        return r;
    };
    // The code's calls too many to follow each at each of its places: the
    // function the most nodes are in made one of its own (Vm::most_called:
    // a call of it a line, INTERNAL, as a recursive one's; its text made
    // apart, found_internals), then the next, while one takes a good share
    // of the nodes; none when the exploration doesn't finish with kApart of
    // them. Not one the code goes on from by what a line of its call doesn't
    // say: a result it jumps to, the return data of a call made in it.
    const auto calls_apart = [&]() -> std::optional<VmResult> {
        parts = true;
        const usize had = starts.size();
        std::optional<VmResult> whole;
        for (u32 n = 0; n < kApart && called; ++n) {
            const usize at = starts.size();
            starts.push_back(*called);
            RunSetup again = s;
            again.kept_in = kept_in;
            again.joins = true;
            again.max_nodes = kNarrowNodes;
            again.rounds = again.max_nodes / limits::VM_ROUND_STEPS;
            try {
                VmResult r = explore(again);
                if (MemoSet<Value> seen; stops(r.trace, seen)) {
                    kept_in.push_back(starts[at].entry);
                    starts.resize(at);
                    // (the next one of the exploration before)
                    again.kept_in = kept_in;
                    explore(again);
                    continue;
                }
                if (r.complete) whole = std::move(r);
            } catch (const MemoryLimit&) {
                break;
            }
        }
        // (they are in what it found: another exploration follows the calls)
        starts.resize(had);
        parts = opts.part;
        called.reset();
        return whole;
    };
    RunSetup first = s;
    first.joins = opts.joins;
    first.join_lines = opts.join_lines;
    VmResult r = explore(first);
    if (called && !opts.max_nodes)  // (opts.part)
        if (std::optional<VmResult> apart = calls_apart()) return std::move(*apart);
    // The arms joined where more than each of `past` lines follow (in their
    // order): those that finish, stop nowhere - or `stopped`: the one they
    // stand beside does too - and print fewer lines than it, `most`; the
    // fewest first, each trace once. (None where the first isn't one.)
    const auto joined_ways = [&](std::span<const u32> past, u64 most, bool stopped) {
        std::vector<VmResult> ways;
        for (const u32 lines : past) {
            if (lines >= most) continue;
            RunSetup j = s;
            j.joins = true;
            j.join_lines = lines;
            try {
                VmResult x = explore(j);
                MemoSet<Value> seen;
                const bool whole = !stops(x.trace, seen);
                if (!x.complete || !(whole || stopped) ||
                    !((whole && stopped) || printed_lines(x.trace) + kFewCopied <= most)) {
                    if (ways.empty()) break;
                    continue;
                }
                x.join_lines = lines;
                if (std::none_of(ways.begin(), ways.end(), [&](const VmResult& y) { return y.trace == x.trace; }))
                    ways.push_back(std::move(x));
            } catch (const MemoryLimit&) {
                break;  // (past the function's memory: those there are)
            }
        }
        std::stable_sort(ways.begin(), ways.end(),
                         [](const VmResult& a, const VmResult& b) { return printed_lines(a.trace) < printed_lines(b.trace); });
        return ways;
    };
    if (r.complete && opts.both && !opts.joins) {
        // Waiting for one line more: what each arm wrote is no more one word
        // where they meet, a call's function, a pointer; the short tails
        // copied keep their names, and where the paths are many, none of the
        // long ones is copied for having waited at them.
        MemoSet<Value> seen;
        const bool stopped = stops(r.trace, seen);
        if (copied > kFewCopied || stopped) r.joined = joined_ways(std::array<u32, 3>{1, 12, 60}, printed_lines(r.trace), stopped);
        return r;
    }
    if (!r.complete) {
        // (the same deadline: a run that took all its time leaves none)
        bool plain_narrow = narrow;
        if (!opts.joins) {
            // (for the caller to compare: the one that joins the fewest arms,
            // of those that finish, in the plain one's place)
            constexpr u32 kPast[] = {200, 60, 12, 1};
            for (usize k = opts.both ? 0 : std::size(kPast) - 1; k < std::size(kPast); ++k) {
                RunSetup j = s;
                j.joins = true;
                j.join_lines = kPast[k];
                try {
                    VmResult joined = explore(j);
                    plain_narrow |= narrow;
                    if (!joined.complete) {
                        if (narrow) break;  // (one long path: no arms to join)
                        continue;
                    }
                    if (opts.both && k + 1 < std::size(kPast))
                        joined.joined = joined_ways(std::span<const u32>(kPast + k + 1, 1), printed_lines(joined.trace), false);
                    return joined;
                } catch (const MemoryLimit&) {
                    // (past the function's memory: the first run's result)
                    break;
                }
            }
        }
        if ((plain_narrow || crowded) && !opts.max_nodes) {
            // Its limits are for the paths that multiply: a long computation
            // explored one path after the other (c00978's E-CLP math, GMX's
            // market info, a governance proposal's hundreds of calls) stopped
            // with a sliver of its nodes still to explore - or a few arms of
            // a fork that each run the same code so, a sliver of blocks for
            // each (uniswa410's test_fuzz_swap: Pool.swap called in each of
            // six arms; narrow_frontier). Explored again
            // from its start with twice the nodes and as many steps, the
            // arms joined, within the same deadline; and while it still goes
            // on one path after the other, with twice that again, up to
            // kNarrowTries times: that result if it finishes, else the first
            // one - the function whole, or as it was.
            // Where the calls, each at each of its places, are more than the
            // flow holds: those most called apart, after the first try (their
            // returns seen by then) - that result where it took many times
            // fewer nodes than the try did without finishing, or where no
            // try finishes.
            std::optional<VmResult> apart;
            for (u32 k = 1; k <= kNarrowTries; ++k) {
                RunSetup again = s;
                again.joins = true;
                again.max_nodes = kNarrowNodes << (k - 1);
                again.rounds = again.max_nodes / limits::VM_ROUND_STEPS;
                bool goes_on = false;
                try {
                    VmResult whole = explore(again);
                    if (whole.complete) return whole;
                    goes_on = narrow;
                } catch (const MemoryLimit&) {
                    // (past the function's memory: the first run's result)
                    break;
                }
                if (called && !apart) {
                    apart = calls_apart();
                    if (apart && kApartGain * apart->nodes <= again.max_nodes) return std::move(*apart);
                }
                if (!goes_on) break;
            }
            if (apart) return std::move(*apart);
        }
    }
    return r;
}

}  // namespace pan::vm
