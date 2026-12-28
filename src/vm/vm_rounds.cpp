// The symbolic VM's exploration (python VM.run): breadth first by rounds -
// run the nodes not run yet, find the loops (replace_loops), the recursive
// internal functions (replace_recursions), turn the loops into labels and
// gotos (continue_loops), merge the branches that meet again
// (merge_branches) - and the trace of the tree (make_trace).
#include <algorithm>
#include <cstdio>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/platform.hpp"
#include "vm/vm_impl.hpp"

namespace pan::vm {

namespace {

Value small(i64 x) { return Value::small(x); }

bool is_jumpdest_int(const CodeMap& m, Value v) {
    return v.is_small() && v.small_val() >= 0 && m.is_jumpdest(u64(v.small_val()));
}

}  // namespace

// ---- the rounds ---------------------------------------------------------------------

bool Vm::should_quit() {
    if (quit_) return true;
    const u32 max_nodes = setup_.max_nodes ? setup_.max_nodes : limits::MAX_NODE_COUNT;
    if (node_count_ > max_nodes)
        stop_ = Stop::Nodes;
    else if (node_count_ > limits::WIDE_NODE_COUNT && u64(16) * frontier_count_ > node_count_)
        stop_ = Stop::Wide;
    else if (setup_.deadline_ns && platform::monotonic_ns() > setup_.deadline_ns)
        stop_ = Stop::Time;
    quit_ = stop_ != Stop::None;
    return quit_;
}

bool narrow_frontier(u32 nodes, std::span<FrontierBlock> blocks) {
    const u64 n = blocks.size();
    if (u64(kNarrowRatio) * n < nodes) return true;
    std::sort(blocks.begin(), blocks.end());
    const u64 d = u64(std::unique(blocks.begin(), blocks.end()) - blocks.begin());
    return u64(kNarrowRatio) * d < nodes && n <= u64(kNarrowCopies) * d;
}

bool Vm::stopped_narrow() const {
    if (stop_ != Stop::Nodes && stop_ != Stop::Steps) return false;
    std::vector<FrontierBlock> blocks;
    blocks.reserve(frontier_.size());
    for (const NodeId n : frontier_) {
        const Node& x = nodes_[n];
        if (!x.waits || eager_) blocks.push_back(FrontierBlock{x.start, x.sw, x.stack.size()});
    }
    return narrow_frontier(node_count_, blocks);
}

void Vm::explore() {
    // python name_past: its own names past those of what it's given (the
    // dispatcher's, which another VM named)
    if (!setup_.given.nil()) {
        SmallVec<Value, 64> todo{setup_.given};
        while (!todo.empty()) {
            poll();
            Value v = todo.back();
            todo.pop_back();
            if (v.is_name()) {
                switch (v.name_kind()) {
                    case NameKind::TMP: counter_ = std::max(counter_, v.name_id()); break;
                    case NameKind::LOOP: next_loop_key_ = std::max(next_loop_key_, (v.name_id() >> 12) + 1); break;
                    case NameKind::PRECOMPILE: {
                        u32 a = v.name_id() >> 24, k = v.name_id() & 0xffffff;
                        u32 base = a == 3 ? 2 : a;
                        if (base < 9) precompile_count_[base] = std::max(precompile_count_[base], k);
                        break;
                    }
                    default: break;
                }
            }
            for (Value a : v.children()) todo.push_back(a);
        }
    }

    const u32 last_call = setup_.inside ? kAmbiguousCall : 0;
    NodeId func = new_node(setup_.start, true, setup_.stack, Value(true), setup_.known, last_call);
    root_ = new_node(setup_.start, true, setup_.stack, Value(true), setup_.known, last_call);
    links_[root_].jump = root_;
    {
        Node& r = nodes_[root_];
        r.dead = false;
        r.end = End::Jump;
        r.a = func;
    }
    set_prev(func, root_);

    dirty_ = true;
    // PANORAMIX_VM_STATS=2: the frontier at each step too (python's
    // find_nodes before expand_trace: start/stack length, in order)
    const char* stats_env = platform::env("PANORAMIX_VM_STATS");
    const bool log_steps = stats_env && stats_env[0] == '2';
    // (the paths that wait for others make as many steps as nodes, at most)
    const u32 most = setup_.max_nodes ? setup_.max_nodes : limits::MAX_NODE_COUNT;
    const u32 rounds = setup_.rounds ? setup_.rounds : joins_ ? std::max(limits::VM_ROUNDS, most / limits::VM_ROUND_STEPS) : limits::VM_ROUNDS;
    for (u32 j = 0; j < rounds; ++j) {
        for (u32 i = 0; i < limits::VM_ROUND_STEPS; ++i) {
            poll();
            ++stats_.rounds;
            refresh_frontier();
            if (log_steps) {
                std::string line = "step " + std::to_string(stats_.rounds - 1) + " nodes " +
                                   std::to_string(node_count_) + " frontier " + std::to_string(frontier_.size()) + ":";
                for (NodeId n : frontier_) {
                    const Node& x = nodes_[n];
                    line += x.sw ? " sw" + std::to_string(x.start) + "." + std::to_string(x.sw - 1)
                                 : " " + std::to_string(x.start);
                    line += "/" + std::to_string(x.stack.size());
                }
                std::fprintf(stderr, "%s\n", line.c_str());
            }
            expand_trace();
            replace_loops();
            replace_recursions();
            continue_loops();
            merge_branches();
            refresh_frontier();
            frontier_count_ = u32(std::count_if(frontier_.begin(), frontier_.end(),
                                                [this](NodeId n) { return !nodes_[n].waits || eager_; }));
            if (frontier_.empty() || should_quit()) break;
        }
        continue_loops();
        refresh_frontier();
        if (frontier_.empty() || should_quit()) break;
    }
    if (!quit_ && !frontier_.empty()) stop_ = Stop::Steps;  // (all its rounds run)
    if (stats_on_) {
        const Stats& s = stats_;
        std::fprintf(stderr,
                     "vm stats: start %u nodes %u steps %llu passes %llu pairs %llu merge_at %llu memo %llu "
                     "pops %llu skips %llu summarized %llu merged-branch steps %llu recursion steps %llu "
                     "merges %llu\n",
                     setup_.start, node_count_, (unsigned long long)s.rounds, (unsigned long long)s.passes,
                     (unsigned long long)s.pairs, (unsigned long long)s.merge_calls,
                     (unsigned long long)s.memo_hits, (unsigned long long)s.visit_pops,
                     (unsigned long long)s.skips, (unsigned long long)s.summarized,
                     (unsigned long long)s.merged_branch_steps, (unsigned long long)s.recursion_steps,
                     (unsigned long long)s.merges);
    }
}

void Vm::expand_trace() {
    // the nodes not run yet, run in the order of the tree; each run node's
    // place in the frontier taken by its children not run yet
    bool dispatch_only = false;
    if (setup_.just_fdests) {
        // the dispatcher first, a function's body with the nodes left once
        // it's done (explored with it, the default function's body took all
        // the nodes, and the functions past where the dispatcher was cut were
        // left to it)
        for (NodeId n : frontier_)
            if (in_dispatcher(n)) {
                dispatch_only = true;
                break;
            }
    }
    ++gen_;  // (the changes of this round, until the merges)
    if (eager_) mark_eager();
    std::pmr::vector<NodeId> next(res_), below(res_);
    next.reserve(frontier_.size() * 2);
    bool quit = false;
    for (NodeId n : frontier_) {
        if (!quit && nodes_[n].end == End::None && (!dispatch_only || in_dispatcher(n)) && !nodes_[n].waits) {
            // (one node's run can take long when the expressions get big)
            if (should_quit()) {
                quit = true;
            } else {
                poll();
                run_node(n);
            }
        }
        if (nodes_[n].end == End::None) {
            next.push_back(n);
        } else {
            find_nodes(n, [](const Node& x) { return x.end == End::None; }, below);
            next.insert(next.end(), below.begin(), below.end());
        }
    }
    frontier_.swap(next);
    if (check_ && !dirty_ && reborn_.empty()) check_frontier();
}

u32 Vm::flow_state(NodeId n) {
    Node& x = nodes_[n];
    if (x.flow_gen != flow_gen_ || x.flow == 0) {
        x.flow_gen = flow_gen_;
        x.flow = 1 + (x.sw ? Flow::kNone : flow_->state(x.start, x.stack));
    }
    return x.flow - 1;
}

bool Vm::both_go_on(NodeId a, NodeId b) {
    if (!flow_ || !flow_->ok()) return true;
    const u32 sa = flow_state(a), sb = flow_state(b);
    if (sa == Flow::kNone || sb == Flow::kNone) return true;
    return !flow_->small_tail(sa) && !flow_->small_tail(sb);
}

bool Vm::waiting_join(NodeId n) {
    const u32 s = flow_state(n);
    return s != Flow::kNone && flow_->join(s) && !fails_soon(s) &&
           (flow_->tail_lines(s) > std::max(kFewLines, setup_.join_lines) || between_loops(n));
}

bool Vm::between_loops(NodeId n) {
    const u32 s = flow_state(n);
    bool past = false;
    for (NodeId a = links_[n].prev; a != NO_NODE; a = links_[a].prev) {
        if (!is_label(a)) continue;
        poll();
        const u32 h = flow_state(a);
        const u64* body = h == Flow::kNone ? nullptr : flow_->loop_body(h);
        if (!body) continue;
        if (body[s >> 6] >> (s & 63) & 1) return past;  // (the nearest loop it is still in)
        past = true;
    }
    return false;
}

bool Vm::fails_soon(u32 s) const { return flow_->tail_lines(s) <= kFailLines && flow_->only_fails(s); }

bool Vm::own_errors(std::span<const NodeId> hits) {
    if (!flow_ || !flow_->ok()) return false;
    const u32 s = flow_state(hits[0]);
    if (s == Flow::kNone || !fails_soon(s)) return false;
    // a word of the stack a number of its own on each path
    const u32 len = nodes_[hits[0]].stack.size();
    for (u32 i = 0; i < len; ++i) {
        bool differ = false, numbers = true;
        for (const NodeId h : hits) {
            const Value v = nodes_[h].stack[i];
            differ |= v != nodes_[hits[0]].stack[i];
            numbers &= v.is_int();
        }
        if (differ && numbers) return true;
    }
    // a word of the memory two paths wrote with a number each (what one wrote
    // where another didn't - the zeroes past a text's end - is no error's)
    bool own = false;
    for (usize k = 1; k < hits.size() && !own; ++k)
        nodes_[hits[k]].known.each_newest_first([&](const Fact& f) {
            if (f.kind != FactKind::Mem || f.c.nil() || !f.c.is_int()) return true;
            for (usize i = 0; i < k && !own; ++i)
                nodes_[hits[i]].known.each_newest_first([&](const Fact& g) {
                    if (g.kind != FactKind::Mem || g.a != f.a || g.b != f.b) return true;
                    own = !g.c.nil() && g.c.is_int() && g.c != f.c;
                    return false;
                });
            return !own;
        });
    return own;
}

// Of two paths, whether m comes before n in the code: where the calls they are
// in part - the code addresses on their stacks, the outermost first, then the
// block itself -, the one whose place in the last function both are in comes
// first; one in a call that returns where the other is, before it.
bool Vm::before(NodeId m, NodeId n) const {
    const Value a = nodes_[m].jd, b = nodes_[n].jd;  // (start, switch, length, the addresses...)
    const u32 na = a.size() < 3 ? 0 : a.size() - 3, nb = b.size() < 3 ? 0 : b.size() - 3;
    u32 i = 0;
    while (i < na && i < nb && a[3 + i] == b[3 + i]) ++i;
    const i64 pa = i < na ? a[3 + i].small_val() : i64(nodes_[m].start);
    const i64 pb = i < nb ? b[3 + i].small_val() : i64(nodes_[n].start);
    if (pa != pb) return pa < pb;
    return i < na && i >= nb;
}

// The outermost IF where a path that got to r's jd too parted from r, not
// merged yet: its depth (no such path: past any)
u32 Vm::outermost_mate(NodeId r) const {
    u32 top = ~u32{0};
    const u32* head = jd_head_.find(nodes_[r].jd);
    for (NodeId o = head ? *head - 1 : NO_NODE; o != NO_NODE; o = nodes_[o].same_jd) {
        if (o == r || nodes_[o].dead || nodes_[o].end == End::Merged) continue;
        const NodeId p = common_ancestor(r, o);
        if (p != r && p != o && nodes_[p].end == End::If && nodes_[p].cont == NO_NODE)
            top = std::min(top, links_[p].depth);
    }
    return top;
}

// Whether the paths at the root r wait for m, a path of the frontier. One that
// can still get to their join (or, in the body of a loop whose exits get
// there, will be back at its head): it comes. One that can't, where the merge
// needs it to have ended - it takes every path below its IF, got there or
// ended -: a path that will end soon, or that parted from r below the IF
// where another that got there did. (Not past a merge made: no IF of theirs
// left to join them at.)
Vm::Wait Vm::waits_for(NodeId r, NodeId m, u32 top, u32 s, const u64*& anc) {
    const Node& y = nodes_[m];
    if (y.dead || y.end != End::None || y.recursing || m == r || y.spec_root == r) return Wait::No;
    const u32 t = flow_state(m);
    if (t == Flow::kNone) return Wait::No;
    const NodeId p = common_ancestor(r, m);
    if (p == r || !(nodes_[p].end == End::If && nodes_[p].cont == NO_NODE)) return Wait::No;
    // It got there, and maybe ran past: it is waited for only where it waits
    // itself for others at a join before - what they make of it comes there.
    const u32* head = jd_head_.find(nodes_[r].jd);
    for (NodeId o = head ? *head - 1 : NO_NODE; o != NO_NODE; o = nodes_[o].same_jd)
        if (o != r && !nodes_[o].dead && nodes_[o].end != End::Merged && (o == m || below(m, o)))
            return y.spec_root != NO_NODE && y.spec_root != o && !y.ending && below(o, y.spec_root) ? Wait::Comes : Wait::No;
    if (t == s) return Wait::No;
    if (anc[t >> 6] >> (t & 63) & 1) return Wait::Comes;
    if (is_label(p)) {
        const u32 h = flow_state(p);
        const u64* body = h == Flow::kNone ? nullptr : flow_->loop_body(h);
        anc = flow_->ancestors(s);  // (the bitsets may have moved)
        if (!anc) return Wait::No;
        if (body && (body[t >> 6] >> (t & 63) & 1)) return Wait::Comes;
    }
    return links_[p].depth >= top || flow_->small_tail(t) ? Wait::Ends : Wait::No;
}

NodeId Vm::find_witness(NodeId r) {
    const u32 s = flow_state(r);
    if (s == Flow::kNone) return NO_NODE;
    const u64* anc = flow_->ancestors(s);
    if (!anc) return NO_NODE;
    const u32 top = outermost_mate(r);
    // (the one it waited for, those that go on now, the others)
    if (const NodeId w = nodes_[r].witness; w != NO_NODE && waits_for(r, w, top, s, anc) != Wait::No) return w;
    for (const bool waiting : {false, true})
        for (const NodeId m : frontier_) {
            if (nodes_[m].waits != waiting) continue;
            if (waits_for(r, m, top, s, anc) != Wait::No) return m;
            if (!anc) return NO_NODE;
        }
    return NO_NODE;
}

// Every path left waits for another. First, the paths at a join no other can
// get to any more merge where they can: at an IF below the one that some leave
// for good, or for a while (the merge there would take them all). Then
// something is to be copied: where the paths at a join wait for others only to
// end - a check's error, an early return's few lines to the next iteration,
// that wait themselves for the paths still to come -, and what follows those
// is shorter than what follows the join, they go on to their end where they
// are: then the join's merge. Else one root is let go, the first in the order
// of the code.
bool Vm::let_go() {
    SmallVec<NodeId, 16> here;
    SmallVec<NodeId, 64> shorter;
    NodeId first = NO_NODE;
    for (const NodeId r : spec_roots_) {
        poll();
        if (first == NO_NODE || before(r, first)) first = r;
        const u32 s = flow_state(r);
        const u64* anc = s == Flow::kNone ? nullptr : flow_->ancestors(s);
        if (!anc) continue;
        const u32 top = outermost_mate(r), after = flow_->tail_lines(s);
        const usize had = shorter.size();
        bool comes = false;
        for (const NodeId m : frontier_) {
            const Wait w = waits_for(r, m, top, s, anc);
            if (!anc) break;
            if ((comes = w == Wait::Comes)) break;
            if (w != Wait::Ends || nodes_[m].spec_root == NO_NODE) continue;
            const u32 lines = flow_->tail_lines(flow_state(m));
            if (lines <= kShortLines && lines < after) shorter.push_back(m);
        }
        if (comes)
            while (shorter.size() > had) shorter.pop_back();
        else
            here.push_back(r);
    }
    const u64 made = stats_.merges;
    Memo<Key2, u8> tried;
    for (const NodeId r : here) merge_root(r, tried);
    if (stats_.merges != made) {
        refresh_frontier();
        return true;
    }
    for (const NodeId m : shorter) {
        nodes_[m].ending = true;
        nodes_[m].waits = false;
    }
    if (!shorter.empty()) return false;
    for (const NodeId r : here)
        if (before(r, first) || std::find(here.begin(), here.end(), first) == here.end()) first = r;
    if (first != NO_NODE)
        ripe_.push_back(first);
    else  // (calls in their own calls alone)
        for (NodeId n : frontier_) nodes_[n].waits = false;
    return false;
}

void Vm::merge_root(NodeId r, Memo<Key2, u8>& tried) {
    const Node& x = nodes_[r];
    if (x.dead || x.end == End::Merged || x.switched) return;
    std::pmr::vector<NodeId> group(res_);
    const u32* head = jd_head_.find(x.jd);
    for (NodeId o = head ? *head - 1 : NO_NODE; o != NO_NODE; o = nodes_[o].same_jd)
        if (!nodes_[o].dead) group.push_back(o);
    if (group.size() >= 2) merges_of(r, std::span<const NodeId>(group.data(), group.size()), tried);
}

void Vm::mark_waiting() {
    spec_roots_.clear();
    ripe_.clear();
    if (frontier_.size() < 2 && !(frontier_.size() == 1 && nodes_[frontier_[0]].spec_root != NO_NODE)) {
        for (NodeId n : frontier_) nodes_[n].waits = false;
        return;
    }
    if (!flow_ || flow_internal_ != internal_.size()) {
        flow_ = std::make_unique<Flow>(map_, std::span<const InternalEntry>(internal_), setup_.start, setup_.stack,
                                       res_);
        flow_internal_ = internal_.size();
        ++flow_gen_;
    }
    // (the places the paths got to by a jump the flow didn't follow)
    if (flow_->ok() && learned_ < kLearned) {
        bool more = false;
        for (NodeId n : frontier_) {
            const Node& x = nodes_[n];
            if (x.sw || x.recursing || flow_state(n) != Flow::kNone) continue;
            const NodeId p = links_[n].prev;
            more |= flow_->learn(p == NO_NODE ? Flow::kNone : flow_state(p), x.start, x.stack);
        }
        if (more) {
            ++learned_;
            flow_->relink(std::span<const InternalEntry>(internal_));
            ++flow_gen_;
        }
    }
    if (!flow_->ok()) {
        for (NodeId n : frontier_) nodes_[n].waits = false;
        return;
    }
    // a path that got to a join goes on for a few nodes that print a few
    // lines at most (what follows may end soon: printed where it is,
    // ends_soon), then waits while a path that may get there too is left -
    // the merge there takes them all
    for (NodeId n : frontier_) {
        poll();
        Node& x = nodes_[n];
        if (x.spec_root != NO_NODE && nodes_[x.spec_root].dead) {
            x.spec_root = NO_NODE;
            x.spec_left = 0;
            x.ending = false;
        }
        if (x.recursing) {
            x.waits = true;
            continue;
        }
        if (x.spec_root == NO_NODE && waiting_join(n)) {
            x.spec_root = n;
            x.spec_left = 1;
            x.spec_count = 0;
            x.spec_lines = 0;
            x.witness = NO_NODE;
        }
        if (x.spec_root == NO_NODE) {
            x.waits = false;
            continue;
        }
        Node& root = nodes_[x.spec_root];
        if (std::find(spec_roots_.begin(), spec_roots_.end(), x.spec_root) == spec_roots_.end()) {
            spec_roots_.push_back(x.spec_root);
            root.busy = false;
        }
        if (x.spec_left) {
            const u32 s = flow_state(n);
            if (root.spec_lines + (s == Flow::kNone ? 1 : flow_->lines(s)) > kFewLines) x.spec_left = 0;
        }
        x.waits = !x.spec_left && !x.ending;
        root.busy |= !x.waits;
    }
    for (NodeId r : spec_roots_) {
        poll();
        if (nodes_[r].busy) continue;
        const NodeId w = find_witness(r);
        nodes_[r].witness = w;
        if (w == NO_NODE) ripe_.push_back(r);
    }
    // (merges made there: who waits, again)
    if (ripe_.empty() && !frontier_.empty() &&
        std::all_of(frontier_.begin(), frontier_.end(), [&](NodeId n) { return nodes_[n].waits; }) && let_go())
        mark_waiting();
}

NodeId Vm::wait_if_of(NodeId root) {
    const u32 s = flow_state(root);
    const u64* anc = flow_->ancestors(s);
    if (!anc) return NO_NODE;
    const u32 words = flow_->words();
    // (a frontier's state that gets there; else, unless the frontier is
    // wide, one in the body of a loop whose exits get there, or a short tail)
    bool any = false;
    for (u32 w = 0; w < words && !any; ++w) any = (anc[w] & flow_seen_[w]) != 0;
    if (!any && frontier_.size() > 256) return NO_NODE;
    NodeId lowest = NO_NODE;
    for (const NodeId m : frontier_) {
        if (m == root || nodes_[m].end != End::None || below(m, root)) continue;
        const u32 t = flow_state(m);
        if (t == Flow::kNone || t == s) continue;
        // a path that can still get there - or, in the body of a loop whose
        // exits got there, will be back at its head; or will end soon (a
        // short tail: a revert's) - and a merge where it parted from this
        // one, which waits for it to get there or end
        const NodeId p = common_ancestor(root, m);
        if (!(nodes_[p].end == End::If && nodes_[p].cont == NO_NODE)) continue;
        bool reaches = anc[t >> 6] >> (t & 63) & 1;
        if (!reaches && is_label(p)) {
            const u32 h = flow_state(p);
            const u64* body = h == Flow::kNone ? nullptr : flow_->loop_body(h);
            anc = flow_->ancestors(s);  // (the bitsets may have moved)
            if (!anc) return NO_NODE;
            reaches = body && (body[t >> 6] >> (t & 63) & 1);
        }
        if (!reaches) reaches = flow_->small_tail(t);
        if (reaches && (lowest == NO_NODE || links_[p].depth > links_[lowest].depth)) lowest = p;
    }
    return lowest;
}

void Vm::mark_eager() {
    for (NodeId n : frontier_) nodes_[n].waits = false;
    if (frontier_.size() < 2) return;
    if (!flow_ || flow_internal_ != internal_.size()) {
        flow_ = std::make_unique<Flow>(map_, std::span<const InternalEntry>(internal_), setup_.start, setup_.stack,
                                       res_);
        flow_internal_ = internal_.size();
        ++flow_gen_;
    }
    if (!flow_->ok()) return;
    flow_seen_.assign(flow_->words(), 0);
    for (NodeId n : frontier_) {
        if (nodes_[n].end != End::None) continue;
        const u32 s = flow_state(n);
        if (s != Flow::kNone) flow_seen_[s >> 6] |= u64{1} << (s & 63);
    }
    Memo<Value, NodeId> known;  // (a root + 1, as a small int) -> its wait_if_of, this step's
    const auto wait_if = [&](NodeId r) {
        const Value key = small(i64(r) + 1);
        if (const NodeId* l = known.find(key)) return *l;
        const NodeId l = wait_if_of(r);
        known.put(key, l);
        return l;
    };
    spec_roots_.clear();
    bool runs = false;
    for (NodeId n : frontier_) {
        poll();
        Node& x = nodes_[n];
        if (x.end != End::None) continue;
        x.wait_if = NO_NODE;
        if (x.spec_root != NO_NODE && nodes_[x.spec_root].dead) {
            x.spec_root = NO_NODE;
            x.spec_left = 0;
        }
        if (x.spec_root == NO_NODE) {
            const u32 s = flow_state(n);
            if (s != Flow::kNone && flow_->join(s) && !ends_execution(x.start) && !flow_->small_tail(s)) {
                x.spec_root = n;
                x.spec_left = 1;
                x.spec_count = 0;
            }
            runs = true;
            continue;
        }
        if (std::find(spec_roots_.begin(), spec_roots_.end(), x.spec_root) == spec_roots_.end())
            spec_roots_.push_back(x.spec_root);
        if (x.spec_left > 0) {
            runs = true;
            continue;
        }
        const NodeId lowest = wait_if(x.spec_root);
        if (lowest == NO_NODE) {
            // (no path left that may get there: the wait is over)
            x.spec_root = NO_NODE;
            runs = true;
            continue;
        }
        x.waits = true;
        x.wait_if = lowest;
    }
    if (!runs)
        for (NodeId n : frontier_) nodes_[n].waits = false;
    // (the roots' merges skip the IFs where a path that may still get there
    // parted from them)
    for (NodeId r : spec_roots_) nodes_[r].wait_if = wait_if(r);
}

void Vm::join_ripe(Memo<Key2, u8>& tried) {
    for (const NodeId r : ripe_) {
        poll();
        merge_root(r, tried);
    }
    refresh_frontier();
    // the wait of a path not merged is over there: it goes on - from the next
    // join it ran past in the meantime, where it waits in its turn
    for (NodeId n : frontier_) {
        poll();
        Node& x = nodes_[n];
        if (x.spec_root == NO_NODE || std::find(ripe_.begin(), ripe_.end(), x.spec_root) == ripe_.end()) continue;
        NodeId next = NO_NODE;
        for (NodeId q = n; q != NO_NODE && q != x.spec_root; q = links_[q].prev)
            if (waiting_join(q)) next = q;
        x.spec_root = next;
        x.spec_left = next != NO_NODE;
        x.waits = false;
        x.ending = false;
        if (next == NO_NODE) continue;
        Node& root = nodes_[next];
        root.witness = NO_NODE;
        root.spec_count = 0;
        root.spec_lines = 0;
        for (NodeId q = links_[n].prev; q != NO_NODE && below(q, next); q = links_[q].prev) {
            ++root.spec_count;
            root.spec_lines = u16(std::min<u32>(root.spec_lines + printed_lines(nodes_[q]), 0xffff));
        }
    }
}

void Vm::fold_stacks(Value first, Value second, u32 key, Value& folded, std::pmr::vector<LoopVar>& vars) const {
    // the positions that differ between the stack at the loop's start and
    // after an iteration become the loop's variables (python fold_stacks)
    vars.clear();
    const u32 n = first.size();
    SmallVec<Value, 64> f(first.args());
    for (u32 idx = n; idx-- > 0;) {
        if (first[idx] != second[idx]) {
            Value var = Value::name(NameKind::LOOP, key << 12 | (n - idx));
            vars.push_back({var, first[idx], idx});
            f[idx] = var;
        }
    }
    folded = mk_list(f.span());
}

void Vm::stack_vars(Value first, std::span<const u32> positions, u32 key, Value& folded,
                    std::pmr::vector<LoopVar>& vars) const {
    vars.clear();
    const u32 n = first.size();
    SmallVec<Value, 64> f(first.args());
    SmallVec<u32, 16> pos(positions);
    std::sort(pos.begin(), pos.end(), std::greater<u32>());
    for (u32 idx : pos) {
        Value var = Value::name(NameKind::LOOP, key << 12 | (n - idx));
        vars.push_back({var, first[idx], idx});
        f[idx] = var;
    }
    folded = mk_list(f.span());
}

void Vm::replace_loops() {
    // the paths that get back to a jumpdest an ancestor started at, with the
    // same stack layout (the return addresses on it the same: not a
    // function's call), loop - the nearest such ancestor (python history)
    // among the nodes at the same jd
    new_loops_.clear();
    std::pmr::vector<NodeId> rest(res_);
    rest.reserve(frontier_.size());
    for (NodeId id : frontier_) {
        Node& n = nodes_[id];
        NodeId a = NO_NODE;
        if (n.waits && !eager_) {  // (looked at when it was made)
            rest.push_back(id);
            continue;
        }
        if (n.stack.size() != 0) {
            const u32* head = jd_head_.find(n.jd);
            const u32 depth = links_[id].depth;
            for (NodeId c = head ? *head - 1 : NO_NODE; c != NO_NODE; c = nodes_[c].same_jd) {
                if (c == id || nodes_[c].dead || links_[c].depth >= depth) continue;
                if ((a == NO_NODE || links_[c].depth > links_[a].depth) && below(id, c)) a = c;
            }
        }
        if (a == NO_NODE) {
            rest.push_back(id);
            continue;
        }
        new_loops_.push_back(id);
        Value folded;
        std::pmr::vector<LoopVar> vars(res_);
        fold_stacks(nodes_[a].stack, n.stack, loop_key(a), folded, vars);
        Node& m = nodes_[id];
        m.end = End::Loop;
        touch(id);
        m.dest = a;
        m.loop_stack = m.stack;
        m.loop_folded = folded;
        m.loop_vars.assign(vars.begin(), vars.end());
    }
    frontier_.swap(rest);
}

void Vm::set_label(NodeId self_id, NodeId dest_id, std::span<const LoopVar> vars, Value stack) {
    Node& self = nodes_[self_id];
    Node& dest = nodes_[dest_id];
    self.label = dest_id;
    dest.begin_vars.assign(vars.begin(), vars.end());
    if (self.stack.size() != stack.size()) throw InternalError("vm: a loop's stacks differ in length");
    self.stack = stack;
    // the iterations may differ in the call whose return data they have
    if (self.last_call != dest.last_call) self.last_call = kAmbiguousCall;
    dest.lines.clear();
    dest.end = End::Jump;
    dest.a = self_id;
    dest.cont = NO_NODE;
    cut(dest_id);
    set_prev(self_id, dest_id);
    became_unexpanded(self_id);
    // This node is now the body of a loop, executed for every iteration,
    // the first one included: what is known there is what was known before
    // the loop, not what the first iteration found out on its way here.
    // Except the code addresses in memory - where Vyper keeps the return
    // address of a private function - for as long as no iteration changes
    // them (see continue_loops).
    Node& s = nodes_[self_id];
    const Node& d = nodes_[dest_id];
    Facts known = d.known.forget(Forget::Volatile).without_memory();
    s.assumed_memory.clear();
    SmallVec<Fact, 32> v;
    d.known.to_vector(v);
    for (const Fact& f : v) {
        if (f.kind == FactKind::Mem && f.b == small(32) && is_jumpdest_int(map_, f.c) &&
            std::find(s.rejected_memory.begin(), s.rejected_memory.end(), f) == s.rejected_memory.end()) {
            s.assumed_memory.push_back(f);
            known = known.with(f);
        }
    }
    s.known = known;
    // (the schedule's: it goes on as the head did, not as the path that got
    // back there - gone, one that only had the way back left)
    if (!eager_) {
        s.spec_root = d.spec_root;
        s.spec_left = d.spec_root != NO_NODE;
        s.ending = d.ending;
        s.waits = false;
    }
    touch(self_id);  // (a label now)
}

bool Vm::continue_loops() {
    // the loops replace_loops just made - or, when the tree changed since or
    // an earlier round left some, all of them (python find_nodes)
    std::pmr::vector<NodeId> loops(res_);
    if (dirty_ || stale_loops_) {
        find_nodes(root_, [](const Node& n) { return n.end == End::Loop; }, loops);
    } else {
        loops.assign(new_loops_.begin(), new_loops_.end());
        if (check_) {
            std::pmr::vector<NodeId> walk(res_);
            find_nodes(root_, [](const Node& n) { return n.end == End::Loop; }, walk);
            if (walk != loops) throw InternalError("vm: the new loops differ from the tree's (PANORAMIX_VM_CHECK)");
        }
    }
    new_loops_.clear();
    stale_loops_ = true;  // (until all are done)
    for (NodeId id : loops) {
        poll();
        if (nodes_[id].end != End::Loop) continue;
        const NodeId dest = nodes_[id].dest;
        if (is_label(dest)) {
            Node& d = nodes_[dest];
            const Node& n = nodes_[id];
            SmallVec<Fact, 2> broken;
            for (const Fact& f : d.assumed_memory)
                if (!n.known.contains(f)) broken.push_back(f);
            if (!broken.empty()) {
                // an iteration changes what was assumed in memory at the start
                // of the loop: explored again without it
                SmallVec<Fact, 32> v, keep;
                d.known.to_vector(v);
                for (const Fact& f : v)
                    if (std::find(broken.begin(), broken.end(), f) == broken.end()) keep.push_back(f);
                d.known = Facts::from(keep.span());
                SmallVec<Fact, 2> still;
                for (const Fact& f : d.assumed_memory)
                    if (std::find(broken.begin(), broken.end(), f) == broken.end()) still.push_back(f);
                d.assumed_memory = still;
                for (const Fact& f : broken) d.rejected_memory.push_back(f);
                d.end = End::None;
                cut(dest);
                became_unexpanded(dest);
                return false;
            }
            // the iterations may differ in the call whose return data they
            // have: explored again with none known
            if (n.last_call != d.last_call && d.last_call != kAmbiguousCall) {
                d.last_call = kAmbiguousCall;
                d.end = End::None;
                cut(dest);
                became_unexpanded(dest);
                return false;
            }
            const Value old_stack = d.stack;
            const Value stack = n.loop_stack;
            const NodeId head = d.label;
            const auto& beginvars = nodes_[head].begin_vars;
            if (beginvars.empty()) {
                // (a loop of its own, from dest: see set_label)
                Value folded;
                std::pmr::vector<LoopVar> vars(res_);
                fold_stacks(old_stack, stack, loop_key(dest), folded, vars);
                if (!vars.empty()) {
                    nodes_[id].end = End::None;
                    set_label(id, dest, vars, folded);
                    continue;
                }
                // nothing on the stack changes from one iteration to the next
                // (the loop keeps what it changes in memory, as Vyper does):
                // back to the start, rather than a label again
                Node& m = nodes_[id];
                m.end = End::Goto;
                m.setvars = mk_trace({});
                touch(id);
                continue;
            }
            SmallVec<Value, 16> setvars;
            SmallVec<u32, 16> positions;
            for (const LoopVar& v : beginvars) {
                setvars.push_back(mk(Op::SETVAR, v.var, stack[v.pos]));
                positions.push_back(v.pos);
            }
            SmallVec<u32, 16> changed;
            for (u32 idx = 0; idx < old_stack.size(); ++idx)
                if (std::find(positions.begin(), positions.end(), idx) == positions.end() &&
                    old_stack[idx] != stack[idx])
                    changed.push_back(idx);
            if (!changed.empty()) {
                // The loop variables were found by comparing the stack before
                // and after the first iteration, and this one changes
                // something else (`s += i * i` leaves s at 0 the first time):
                // explored again, with a variable there too
                for (u32 c : changed) positions.push_back(c);
                Value folded;
                std::pmr::vector<LoopVar> vars(res_);
                stack_vars(nodes_[head].stack, positions.span(), loop_key(head), folded, vars);
                Node& dd = nodes_[dest];
                dd.end = End::None;
                cut(dest);
                set_label(dest, head, vars, folded);
                // (the other loops found in this pass may be in the part of
                // the tree just thrown away)
                return false;
            }
            Node& m = nodes_[id];
            m.end = End::Goto;
            m.setvars = mk_trace(setvars.span());
            touch(id);
            for (Value l : setvars) cx().pcs.note(l, m.start);
        } else {
            Node& m = nodes_[id];
            m.end = End::None;
            std::pmr::vector<LoopVar> vars(m.loop_vars.begin(), m.loop_vars.end(), res_);
            set_label(id, dest, vars, m.loop_folded);
        }
    }
    stale_loops_ = false;
    return true;
}

// ---- merges -----------------------------------------------------------------------------

bool Vm::ends_execution(u32 pc) const {
    // the block from pc can only end the execution
    const u32 size = map_.size();
    while (pc < size && map_.is_insn_start(pc)) {
        const u8 op = code_[pc];
        switch (kClass[op]) {
            case InsnClass::Halt:
            case InsnClass::Unknown:
                return true;
            case InsnClass::Jump:
            case InsnClass::JumpI:
                return false;
            default:
                break;
        }
        pc += 1 + kImm[op];
    }
    return false;
}

bool Vm::in_merged_branch(NodeId n, NodeId p) const {
    // n, below p, is in a branch of an IF between them whose paths were
    // merged: its path goes on in that IF's continuation, not after p's
    NodeId child = n;
    NodeId a = links_[n].prev;
    while (a != NO_NODE && a != p) {
        const Node& x = nodes_[a];
        ++stats_.merged_branch_steps;
        if (x.end == End::If && x.cont != NO_NODE && (x.a == child || x.b == child)) return true;
        child = a;
        a = links_[a].prev;
    }
    return false;
}

void Vm::merge_branches() {
    if (setup_.just_fdests) return;
    // The exits of a loop: where its exit condition and a break in its body
    // get to - too early to tell when they get there: tried again as the
    // paths get explored (python pending_merges), the oldest first.
    for (usize i = 0; i < pending_.size();) {
        auto [p, jd] = pending_[i];
        if (!attached(p) || merge_at(p, jd, true).has_value())
            pending_.erase(pending_.begin() + isize(i));
        else
            ++i;
    }
    refresh_frontier();
    if (!frontier_.empty()) {
        if (eager_) mark_eager();
        if (joins_) mark_waiting();
        // (a copy: the merges change the tree; at a join, or past one, a
        // path is merged when its root is ripe - one that only goes on to its
        // end, with those that meet it on its way)
        std::pmr::vector<NodeId> unexp(res_);
        for (NodeId n : frontier_) {
            const Node& x = nodes_[n];
            if (!joins_ || ((x.spec_root == NO_NODE || x.ending) && !x.recursing)) unexp.push_back(n);
        }
        merge_unexpanded(unexp);
    }
}

void Vm::merge_unexpanded(std::pmr::vector<NodeId>& unexp) {
    // the live nodes at the jds of the unexpanded ones, in the order of the
    // tree, as the pass starts (python's by_jd)
    struct Group {
        u32 off, len;
    };
    ++stats_.passes;
    std::pmr::vector<Group> groups(res_);
    std::pmr::vector<NodeId> members(res_), tmp(res_);
    Memo<Value, u32> index;  // jd -> 1 + its group
    for (NodeId node : unexp) {
        u32& g = index.slot(nodes_[node].jd);
        if (g) continue;
        same_jd(nodes_[node].jd, tmp);
        groups.push_back({u32(members.size()), u32(tmp.size())});
        members.insert(members.end(), tmp.begin(), tmp.end());
        g = u32(groups.size());
    }
    if (check_) {
        // the groups as python's by_jd makes them: a walk of the whole tree
        std::pmr::vector<NodeId> all(res_);
        find_nodes(root_, [](const Node&) { return true; }, all);
        std::pmr::vector<u32> seen(groups.size(), 0, res_);
        for (NodeId n : all) {
            const u32* g = index.find(nodes_[n].jd);
            if (!g) continue;
            const Group& grp = groups[*g - 1];
            u32& k = seen[*g - 1];
            if (k >= grp.len || members[grp.off + k] != n)
                throw InternalError("vm: a merge pass's group differs from python's by_jd (PANORAMIX_VM_CHECK)");
            ++k;
        }
        for (usize i = 0; i < groups.size(); ++i)
            if (seen[i] != groups[i].len)
                throw InternalError("vm: a merge pass's group differs from python's by_jd (PANORAMIX_VM_CHECK)");
    }
    Memo<Key2, u8> tried;  // (p + 1, jd)

    for (NodeId node : unexp) {
        poll();
        const Node& x = nodes_[node];
        if (x.end != End::None) continue;  // merged into another during this pass
        if (x.switched) continue;          // a code switch's path: merged, what it copies wouldn't be known
        const Group grp = groups[*index.find(x.jd) - 1];
        if (grp.len < 2 || (x.sw == 0 && ends_execution(x.start))) continue;
        merges_of(node, std::span<const NodeId>(members.data() + grp.off, grp.len), tried);
    }
    if (joins_) join_ripe(tried);
    if (!eager_) return;
    // the joins whose paths go on past them for a few nodes: their merges, as
    // the paths that may get there get there or end
    for (usize i = 0; i < spec_roots_.size(); ++i) {
        poll();
        const NodeId r = spec_roots_[i];
        const Node& x = nodes_[r];
        if (x.dead || x.end == End::None || x.end == End::Merged || x.switched) continue;
        same_jd(x.jd, tmp);
        if (tmp.size() >= 2) merges_of(r, std::span<const NodeId>(tmp.data(), tmp.size()), tried);
    }
}

void Vm::merges_of(NodeId node, std::span<const NodeId> group, Memo<Key2, u8>& tried) {
    const Node& x = nodes_[node];
    const Value jd = x.jd;
    // the paths to node and the others diverged at their closest common
    // ancestor: if it's an IF, that's where they could be merged - the
    // outermost first (a merge there takes the paths of the IFs below it)
    SmallVec<NodeId, 16> cands;
    for (const NodeId other : group) {
        if (other == node) continue;
        ++stats_.pairs;
        const NodeId p = common_ancestor(node, other);
        if (std::find(cands.begin(), cands.end(), p) == cands.end()) cands.push_back(p);
    }
    if (joins_ || eager_)
        std::stable_sort(cands.begin(), cands.end(),
                         [&](NodeId a, NodeId b) { return links_[a].depth < links_[b].depth; });
    const NodeId wait_if = eager_ ? x.wait_if : NO_NODE;
    for (NodeId p : cands) {
        if (wait_if != NO_NODE && below(wait_if, p)) continue;
        const Node& pn = nodes_[p];
        if (!(pn.end == End::If && pn.cont == NO_NODE)) continue;
        if (!tried.add(Key2{u64(p) + 1, jd.raw()})) continue;
        auto merged = merge_at(p, jd, false);
        if (merged && *merged) break;
        if (!merged && is_label(p)) {
            // at the head of a loop: its exits, maybe
            bool dup = false;
            for (auto& [pp, jj] : pending_) dup |= pp == p && jj == jd;
            if (!dup) pending_.push_back({p, jd});
        }
    }
}

u32 Vm::printed_lines(const Node& x) const {
    u32 n = x.end == End::If ? 1 : 0;
    for (const Value l : x.lines)
        if (!l.is(Op::SETVAR) && !l.is(Op::SETMEM) && !l.is(Op::ASM)) ++n;
    return n;
}

u64 Vm::copied_lines() const {
    u64 n = 0;
    for (NodeId i = 0; i < nodes_.size(); ++i) {
        const Node& x = nodes_[i];
        if (x.dead || x.end == End::Merged || x.label != NO_NODE) continue;
        const u64 k = u64(std::count_if(x.lines.begin(), x.lines.end(), [](Value l) { return !l.is(Op::ASM); })) + (x.end == End::If);
        if (k == 0) continue;
        // (an earlier live node there: this one is its copy)
        for (NodeId o = x.same_jd; o != NO_NODE; o = nodes_[o].same_jd)
            if (!nodes_[o].dead && nodes_[o].end != End::Merged && nodes_[o].label == NO_NODE) {
                n += k;
                break;
            }
    }
    return n;
}

bool Vm::ends_soon(NodeId n) const {
    // every path from n run, each ending in a halt, few lines in all - as few
    // as follow a join no path waits at (waiting_join) - or, without a flow to
    // tell which will (more calls than it holds), a few nodes
    const bool by_lines = joins_ && flow_ && flow_->ok();
    SmallVec<NodeId, 64> todo{n};
    u32 count = 0, lines = 0;
    while (!todo.empty()) {
        const NodeId y = todo.back();
        todo.pop_back();
        const Node& z = nodes_[y];
        if (++count > 2u * kSpeculation) return false;
        lines += printed_lines(z);
        if (by_lines && lines > std::max(kFewLines, setup_.join_lines)) return false;
        poll();
        switch (z.end) {
            case End::Halt:
                continue;
            case End::Merged:
                // (goes on at the continuation of an IF of n's, visited too)
                if (!below(z.merge_point, n)) return false;
                continue;
            case End::Jump:
            case End::If:
                break;
            default:  // not run, a loop, a goto
                return false;
        }
        for (NodeId c = z.first; c != NO_NODE; c = nodes_[c].sibling) todo.push_back(c);
    }
    return true;
}

bool Vm::shares_failure(NodeId n, std::span<const NodeId> hits) const {
    // (every end below n: a halt, ends_soon)
    SmallVec<NodeId, 16> todo{n};
    while (!todo.empty()) {
        const Node& z = nodes_[todo.back()];
        todo.pop_back();
        if (z.end == End::Halt && !(z.lines.back().is(Op::REVERT) || z.lines.back().is(Op::INVALID))) return false;
        for (NodeId c = z.first; c != NO_NODE; c = nodes_[c].sibling) todo.push_back(c);
    }
    const auto knows = [](const Node& a, const Node& b) {  // what b knows of the memory, a knows
        bool all = true;
        b.known.each_newest_first([&](const Fact& f) {
            all = f.kind != FactKind::Mem || a.known.contains(f);
            return all;
        });
        return all;
    };
    const Node& x = nodes_[n];
    for (const NodeId h : hits) {
        // one word apart, a number against a value (a number each: an error
        // of its own, `return 9`), the memory and the last call as they are:
        // past the merge the others read nothing as a variable but the test
        const Node& y = nodes_[h];
        u32 apart = 0;
        for (u32 i = 0; i < x.stack.size() && apart < 2; ++i)
            if (x.stack[i] != y.stack[i])
                apart += x.known.decided(x.stack[i]).is_int() && !y.known.decided(y.stack[i]).is_int() ? 1 : 2;
        if (apart != 1 || x.last_call != y.last_call || !knows(x, y) || !knows(y, x)) return false;
    }
    return true;
}

// Merge the paths going out of the IF node p at jd: true if done, nullopt
// when it can't be told yet (some paths not explored yet), false if not.
// loop_exit: only where jd is where the loop p heads goes on when it's left.
std::optional<bool> Vm::merge_at(NodeId p, Value jd, bool loop_exit) {
    {
        const Node& pn = nodes_[p];
        if (jd == pn.jd || !(pn.end == End::If && pn.cont == NO_NODE)) return false;
    }
    // the answer for p's subtree as it was, if it hasn't changed since (the
    // answer reads nothing else: asm's merge_visit stamps)
    const Key2 key{(u64(p) + 1) << 1 | u64(loop_exit), jd.raw()};
    std::optional<std::optional<bool>> memoized;
    ++stats_.merge_calls;
    if (const MergeMemo* m = merge_memo_.find(key); m && m->stamp == links_[p].stamp) {
        memoized = m->result == 0 ? std::optional<bool>(false) : std::nullopt;
        ++stats_.memo_hits;
        if (!check_) return *memoized;
    }
    auto memo = [&](std::optional<bool> r) {
        if (memoized && *memoized != r)
            throw InternalError("vm: a memoized merge answer differs (PANORAMIX_VM_CHECK)");
        merge_memo_.put(key, MergeMemo{links_[p].stamp, i8(r ? 0 : 2)});
        visited_ = true;
        return r;
    };
    std::pmr::vector<NodeId> hits(res_), ended(res_), continues(res_);

    const NodeId if_true = nodes_[p].a, if_false = nodes_[p].b;
    std::optional<bool> s1 = merge_visit(if_true, p, jd, false, true, hits, ended, continues);
    std::optional<bool> s2;
    if (!s1 || *s1) s2 = merge_visit(if_false, p, jd, !s1, true, hits, ended, continues);
    if (check_) {
        // the walks' answer as python's, which skips nothing
        std::pmr::vector<NodeId> h(res_), e(res_), c(res_);
        std::optional<bool> t1 = merge_visit(if_true, p, jd, false, false, h, e, c), t2;
        if (!t1 || *t1) t2 = merge_visit(if_false, p, jd, false, false, h, e, c);
        auto answer = [](std::optional<bool> a, std::optional<bool> b) -> std::optional<bool> {
            if ((a && !*a) || (b && !*b)) return false;
            if (!a || !b) return std::nullopt;
            return true;
        };
        if (answer(s1, s2) != answer(t1, t2) ||
            (answer(t1, t2) == std::optional<bool>(true) && (h != hits || e != ended || c != continues)))
            throw InternalError("vm: a merge's walk with skips differs (PANORAMIX_VM_CHECK)");
    }
    if (s1 && !*s1) return memo(false);
    if (s2 && !*s2) return memo(false);
    if (!s1 || !s2) return memo(std::nullopt);
    if (joins_ && !hits.empty() && !loop_exit)
        for (const usize others = hits.size(); const NodeId n : ended)
            if (shares_failure(n, std::span<const NodeId>(hits.data(), others))) hits.push_back(n);
    if (hits.size() < 2) return memo(false);
    if (loop_exit) {
        bool direct = false;
        for (NodeId h : hits) direct |= h == if_true || h == if_false;
        if (continues.empty() || !direct) return memo(false);
    }
    std::pmr::vector<NodeId> found(res_);
    for (NodeId h : hits) {
        // the path from h was merged with others further down, at an IF
        // above p: cut at h, it wouldn't get to that merge any more
        find_nodes(h, [&](const Node& m) { return m.merged && !below(m.merge_point, h); }, found);
        if (!found.empty()) return memo(false);
    }

    const u32 len = nodes_[hits[0]].stack.size();
    SmallVec<Value, 64> merged(nodes_[hits[0]].stack.args());
    std::vector<SmallVec<Value, 8>> setvars(hits.size());
    SmallVec<Value, 8> vals;
    // the variables made, each with the values the paths give it
    std::vector<std::pair<Value, SmallVec<Value, 8>>> made;
    for (u32 idx = 0; idx < len; ++idx) {
        vals.clear();
        for (NodeId h : hits) vals.push_back(nodes_[h].stack[idx]);
        if (std::all_of(vals.begin(), vals.end(), [&](Value v) { return v == vals[0]; })) continue;
        // what a path knows of a value it has of its own: the left of a `&&`
        // that stopped it is false there
        for (usize k = 0; k < hits.size(); ++k) vals[k] = nodes_[hits[k]].known.decided(vals[k]);
        if (std::all_of(vals.begin(), vals.end(), [&](Value v) { return v == vals[0]; })) {
            merged[idx] = vals[0];
            continue;
        }
        // (not a jump destination as a variable)
        for (Value v : vals)
            if (is_jumpdest_int(map_, v)) return memo(false);
        // the values another word has on every path: its variable
        Value same;
        if (joins_ || eager_)
            for (const auto& [v, w] : made)
                if (std::equal(vals.begin(), vals.end(), w.begin(), w.end())) {
                    same = v;
                    break;
                }
        if (!same.nil()) {
            merged[idx] = same;
            continue;
        }
        Value t = fresh_tmp();
        merged[idx] = t;
        made.push_back({t, vals});
        for (usize k = 0; k < hits.size(); ++k) setvars[k].push_back(mk(Op::SETVAR, t, vals[k]));
    }

    // what's known at the merge point is what's known on every path, and
    // what only some of them wrote in memory isn't (not even that it's zero)
    SmallVec<Fact, 32> first, keep;
    nodes_[hits[0]].known.to_vector(first);
    for (const Fact& f : first) {
        bool all = true;
        for (usize k = 1; k < hits.size() && all; ++k) all = nodes_[hits[k]].known.contains(f);
        if (all) keep.push_back(f);
    }
    Facts known = Facts::from(keep.span());
    for (NodeId h : hits) {
        SmallVec<Fact, 32> v;
        nodes_[h].known.to_vector(v);
        for (const Fact& f : v) {
            if (f.kind != FactKind::Mem || known.contains(f)) continue;
            Fact u{FactKind::Mem, f.a, f.b, Value()};
            if (!known.contains(u)) known = known.with(u);
        }
    }
    // the last call: the paths' if they have the same, else a record of
    // each path's (the return data read after the merge: variables the
    // paths set, merged_size) - but where one can't tell its own
    u32 last_call = nodes_[hits[0]].last_call;
    bool differ = false, ambiguous = false;
    for (NodeId h : hits) {
        differ |= nodes_[h].last_call != last_call;
        ambiguous |= nodes_[h].last_call == kAmbiguousCall;
    }
    if (joins_ && own_errors(hits)) return memo(false);
    // (joined, the return data read after them would be no one call's: each
    // goes on with its own until nothing reads it any more)
    if (joins_ && differ && ambiguous && flow_ && flow_->ok())
        if (const u32 s = flow_state(hits[0]); s != Flow::kNone && flow_->reads_return(s)) return memo(false);

    if (memoized) throw InternalError("vm: a memoized merge answer differs (PANORAMIX_VM_CHECK)");
    ++gen_;  // (a merge: the memo's answers below p and above it no longer hold)
    ++stats_.merges;
    if (differ && ambiguous) {
        last_call = kAmbiguousCall;
    } else if (differ) {
        CallMerge m;
        for (NodeId h : hits) m.paths.push_back(CallPath{h, nodes_[h].last_call});
        last_call = kMergedCall | u32(call_merges_.size());
        call_merges_.push_back(std::move(m));
    }
    for (usize k = 0; k < hits.size(); ++k) {
        Node& h = nodes_[hits[k]];
        h.lines.assign(setvars[k].begin(), setvars[k].end());
        for (Value l : setvars[k]) cx().pcs.note(l, h.start);
        h.end = End::Merged;
        h.cont = NO_NODE;
        h.merged = true;
        h.merge_point = p;
        cut(hits[k]);  // (and touched: merged now)
    }
    const Node& h0 = nodes_[hits[0]];
    NodeId node = new_node(h0.start, h0.safe, mk_list(merged.span()), Value(true), known, last_call, h0.sw);
    set_prev(node, p);
    nodes_[p].cont = node;
    became_unexpanded(node);
    return true;
}

// Every path below start ends, reaches jd, or loops back: true; one doesn't
// (the head of a loop at jd, or a merged node whose paths go on above p):
// false; too early to tell: nullopt. Depth first, the children in order.
std::optional<bool> Vm::merge_visit(NodeId start, NodeId p, Value jd, bool false_only, bool skips,
                                    std::pmr::vector<NodeId>& hits, std::pmr::vector<NodeId>& ended,
                                    std::pmr::vector<NodeId>& continues) {
    std::optional<bool> result = true;
    const NodeId plabel = nodes_[p].label;
    std::pmr::vector<NodeId>& todo = visit_walk_;
    todo.clear();
    todo.push_back(start);
    while (!todo.empty()) {
        poll();
        NodeId n = todo.back();
        todo.pop_back();
        ++stats_.visit_pops;
        // only a false would change the answer now: not in a subtree that
        // can't give one (84% of the nodes zx_Staking's merges walked were
        // such a rest, says the asm)
        if (skips && (false_only || !result) && can_skip(n, p, jd)) {
            ++stats_.skips;
            continue;
        }
        const Node& x = nodes_[n];
        if (x.merged) {
            // goes on in the continuation of the IF it was merged at,
            // visited as well if that's below p
            if (!below(x.merge_point, p)) return false;
            continue;
        }
        if (x.label != NO_NODE) {
            // the head of a loop: kept so
            if (x.jd == jd) return false;
        } else if (x.jd == jd && !in_merged_branch(n, p)) {
            // (a path that ends a few nodes past the jd is left where it is)
            ((joins_ || eager_) && x.end != End::None && ends_soon(n) ? ended : hits).push_back(n);
            continue;
        }
        if (x.end == End::None) {
            result = std::nullopt;
            continue;
        }
        if (x.has_children()) {
            push_children(x, todo);
            continue;
        }
        if (x.end == End::Goto) {
            if (x.dest == p || x.dest == plabel) continues.push_back(n);
            continue;
        }
        if (x.end == End::Halt || x.end == End::Merged) continue;
        // (a loop not turned into a label yet)
        result = std::nullopt;
    }
    return result;
}

void Vm::summarize(NodeId root) {
    auto good = [this](NodeId n) { return links_[n].sum_stamp == links_[n].stamp + 1; };
    if (good(root)) return;
    // bottom up, the subtrees whose summary holds kept (the trees are
    // thousands deep: a stack of its own)
    std::pmr::vector<u64>& st = sum_walk_;
    st.clear();
    st.push_back(u64(root) << 1);
    while (!st.empty()) {
        const u64 top = st.back();
        const NodeId n = NodeId(top >> 1);
        Node& x = nodes_[n];
        if (!(top & 1)) {
            if (good(n)) {
                st.pop_back();
                continue;
            }
            if (x.merged) {
                // (python's walk stops there): its merge point, outside it
                st.pop_back();
                x.sum_en = 0;
                if (!below(x.merge_point, n)) x.sum_e[x.sum_en++] = x.merge_point;
                links_[n].sum_mask = kSumMerged;
                links_[n].sum_stamp = links_[n].stamp + 1;
                continue;
            }
            // its children first, then itself
            st.back() = top | 1;
            for (NodeId c = x.first; c != NO_NODE; c = nodes_[c].sibling)
                if (!good(c)) st.push_back(u64(c) << 1);
            continue;
        }
        st.pop_back();
        ++stats_.summarized;
        // its own loop's jd, its children's summaries, their merge points
        // that aren't below it
        u64 mask = x.label != NO_NODE ? sum_jd_bit(x.jd) : 0;
        u8 en = 0;
        for (NodeId c = x.first; c != NO_NODE; c = nodes_[c].sibling) {
            const u64 cm = links_[c].sum_mask;
            mask |= cm;
            if (mask & kSumUnknown) break;
            if (!(cm & kSumMerged)) continue;
            const Node& y = nodes_[c];
            for (u32 i = 0; i < y.sum_en && !(mask & kSumUnknown); ++i) {
                const NodeId e = y.sum_e[i];
                if (below(e, n) || std::find(x.sum_e, x.sum_e + en, e) != x.sum_e + en) continue;
                if (en == kSumRoom)
                    mask |= kSumUnknown;
                else
                    x.sum_e[en++] = e;
            }
        }
        x.sum_en = en;
        links_[n].sum_mask = mask;
        links_[n].sum_stamp = links_[n].stamp + 1;
    }
    visited_ = true;
}

bool Vm::can_skip(NodeId n, NodeId p, Value jd) {
    summarize(n);
    const u64 mask = links_[n].sum_mask;
    if (mask & (kSumUnknown | sum_jd_bit(jd))) return false;  // (a loop at jd, maybe)
    if (mask & kSumMerged) {
        // its merge points below n are below p as long as n is; those
        // outside it, one by one
        if (!below(n, p)) return false;
        const Node& x = nodes_[n];
        for (u32 i = 0; i < x.sum_en; ++i)
            if (!below(x.sum_e[i], p)) return false;
    }
    return true;
}

// ---- recursive internal functions ---------------------------------------------------------

const InternalEntry* Vm::internal_of(u32 start) const {
    for (const InternalEntry& e : internal_)
        if (e.entry == start) return &e;
    return nullptr;
}

bool Vm::internal_call_at(u32 start, Value stack) const {
    // start, with stack, is the call of a recursive internal function
    const InternalEntry* e = internal_of(start);
    if (!e) return false;
    if (stack.size() <= e->nargs) return false;
    Value ret = stack[stack.size() - e->nargs - 1];
    return is_jumpdest_int(map_, ret);
}

void Vm::internal_call(NodeId id) {
    // the call of the recursive internal function at start: INTERNAL(start,
    // its arguments, variables for its results), then where it returns, with
    // the state as a call may leave it (python internal_call)
    const u32 start = nodes_[id].start;
    const InternalEntry e = *internal_of(start);
    snapshot(Op::DELEGATECALL, Value(), start);
    const u32 n = e.nargs;
    const usize len = st_.size();
    if (setup_.inside && start == setup_.start) self_frame_ = std::max(self_frame_, u32(len) - setup_.stack.size());
    SmallVec<Value, 16> args;
    for (usize i = len - n; i < len; ++i) args.push_back(st_[i]);
    Value ret = st_[len - n - 1];
    SmallVec<Value, 8> results;
    for (u32 i = 0; i < e.nresults; ++i) results.push_back(fresh_tmp());
    emit(mk(Op::INTERNAL, small(start), mk_list(args.span()), mk_list(results.span())), start);
    known_ = known_.forget(Forget::Volatile).without_memory();
    last_call_ = kAmbiguousCall;
    while (st_.size() > len - n - 1) st_.pop_back();
    for (Value r : results) st_.push_back(r);
    NodeId c = child_at(ret, false, condition_, known_, start);
    Node& x = nodes_[id];
    x.lines.assign(out_.begin(), out_.end());
    x.end = End::Jump;
    x.end_pc = start;
    x.a = c;
    link(id);
}

bool Vm::within(NodeId x, u32 k, Value stack) const {
    const Value s = nodes_[x].stack;
    if (s.size() <= k) return false;
    for (u32 i = 0; i <= k; ++i)
        if (s[i] != stack[i]) return false;
    return true;
}

bool Vm::dest_above(Value stack, u32 k) const {
    for (u32 i = k + 1; i < stack.size(); ++i)
        if (is_jumpdest_int(map_, stack[i])) return true;
    return false;
}

void Vm::call_entry(NodeId prev, u32 p, NodeId node, u32 q, u32& entry, u32& nargs, u32& frame) const {
    // where the function prev and node are the calls of starts: the
    // outermost node of prev's call that node's call has too (python
    // call_entry)
    const Value pstack = nodes_[prev].stack, nstack = nodes_[node].stack;
    SmallVec<NodeId, 32> outer, inner;
    for (NodeId x = prev; x != NO_NODE && within(x, p, pstack); x = links_[x].prev) outer.push_back(x);
    for (NodeId y = node; y != NO_NODE && within(y, q, nstack); y = links_[y].prev) inner.push_back(y);
    // A code address above the one the call returns to: the block is in a
    // call of its own (the paths that got to the function met there, past
    // its start: merged_start). Made a function from there, the address
    // would be an argument, the jump to it unknown: the first block with
    // none, unless they all have some.
    bool have = false;
    for (usize i = outer.size(); i-- > 0;) {
        const Node& x = nodes_[outer[i]];
        for (NodeId yi : inner) {
            const Node& y = nodes_[yi];
            if (!(y.start == x.start && y.stack.size() - q == x.stack.size() - p)) continue;
            const bool alone = !dest_above(x.stack, p);
            if (!have || alone) {
                entry = x.start;
                nargs = x.stack.size() - p - 1;
                frame = y.stack.size() - x.stack.size();
                have = true;
            }
            if (alone) return;
            break;
        }
    }
    if (have) return;
    entry = nodes_[prev].start;
    nargs = pstack.size() - p - 1;
    frame = nstack.size() - pstack.size();
}

// The start of the function prev and node are the calls of, where prev's call
// begins with the continuation of a merge: the paths merged had run the first
// blocks of the function, each its own copy, and met past its start. The
// start is the first block of node's call - a call no path but one is in -
// that each of them ran in prev's call too; none when it isn't so.
std::optional<InternalEntry> Vm::merged_start(NodeId prev, u32 p, NodeId node, u32 q) const {
    const Value pstack = nodes_[prev].stack, nstack = nodes_[node].stack;
    NodeId first = prev;
    for (NodeId x = links_[first].prev; x != NO_NODE && within(x, p, pstack); x = links_[x].prev) first = x;
    const NodeId at = links_[first].prev;
    if (at == NO_NODE || nodes_[at].cont != first) return std::nullopt;
    SmallVec<NodeId, 8> merged;
    for (NodeId h = 0; h < nodes_.size(); ++h) {
        poll();
        const Node& x = nodes_[h];
        if (!x.dead && x.merged && x.merge_point == at) merged.push_back(h);
    }
    SmallVec<NodeId, 32> inner;
    for (NodeId y = node; y != NO_NODE && within(y, q, nstack); y = links_[y].prev) inner.push_back(y);
    for (usize i = inner.size(); i-- > 0;) {
        const Node& y = nodes_[inner[i]];
        if (y.start == nodes_[first].start) break;  // (call_entry's)
        if (y.sw || dest_above(y.stack, q)) continue;
        const auto ran = [&](NodeId h) {
            const Value stack = nodes_[h].stack;
            for (NodeId a = links_[h].prev; a != NO_NODE && a != at && within(a, p, stack); a = links_[a].prev) {
                const Node& x = nodes_[a];
                if (x.start == y.start && !x.sw && x.stack.size() - p == y.stack.size() - q) return true;
            }
            return false;
        };
        if (!merged.empty() && std::all_of(merged.begin(), merged.end(), ran))
            return InternalEntry{y.start, y.stack.size() - q - 1, 0, nstack.size() - pstack.size()};
    }
    return std::nullopt;
}

u32 Vm::top_dest(Value stack) const {
    for (u32 i = stack.size(); i-- > 0;)
        if (is_jumpdest_int(map_, stack[i])) return i;
    return ~u32{0};
}

// A call, in this exploration: a node at a JUMPDEST E, a code address R of
// its stack with n words above it - the arguments -, and all that follows
// with the words up to R as they are; it returns where a node starts at R
// with the words below R as they were and R gone, m words above - the
// results. n is E's: the topmost code address of the stacks it runs with, a
// number among the arguments that is one by chance aside (the lowest of
// them: each stack has one there). E is a function's block when it runs with
// two different R: called from two places; its start, the first such block
// of each call. Whatever the code, the lines from E on are a function of the
// n words, the memory and the state, to where it returns: INTERNAL(E, the
// arguments) says that much, as a recursive function's call does
// (internal_call).
std::optional<InternalEntry> Vm::most_called(u32 part) const {
    constexpr u32 kNone = ~u32{0}, kMaxArgs = 32;
    struct Calls {
        u32 args = 0;         // n + 1
        u32 ret = 0;          // R + 1, of the first
        bool places = false;  // another R seen
        bool odd = false;     // not a function's: another n, it returns elsewhere
        u32 results = 0;      // m + 1
        u32 calls = 0;
        u64 nodes = 0;
    };
    Memo<Key2, Calls> by;
    const auto at = [](const Node& x) { return Key2{u64(x.start) + 1, 0}; };
    const auto block = [&](NodeId n) {
        const Node& x = nodes_[n];
        return !x.dead && !x.sw && map_.is_jumpdest(x.start) && x.stack.size() > 0;
    };
    for (NodeId n = 0; n < nodes_.size(); ++n) {
        poll();
        if (!block(n)) continue;
        const u32 p = top_dest(nodes_[n].stack);
        if (p == kNone) continue;
        Calls& c = by.slot(at(nodes_[n]));
        c.args = std::max(c.args, nodes_[n].stack.size() - p);
    }
    std::pmr::vector<u32> top(nodes_.size(), kNone, res_);  // the index of R
    for (NodeId n = 0; n < nodes_.size(); ++n) {
        poll();
        if (!block(n)) continue;
        const Node& x = nodes_[n];
        Calls* c = by.find(at(x));
        if (!c) continue;
        if (c->args - 1 > kMaxArgs || x.stack.size() < c->args || !is_jumpdest_int(map_, x.stack[x.stack.size() - c->args])) {
            c->odd = true;
            continue;
        }
        top[n] = x.stack.size() - c->args;
        const u32 r = u32(x.stack[top[n]].small_val()) + 1;
        if (!c->ret) c->ret = r;
        c->places |= c->ret != r;
    }
    const auto shared = [&](NodeId n) {
        if (top[n] == kNone) return false;
        const Calls* c = by.find(at(nodes_[n]));
        return c->places && !c->odd;
    };
    std::pmr::vector<NodeId> todo(res_);
    for (NodeId n = 0; n < nodes_.size(); ++n) {
        poll();
        if (top[n] == kNone || !shared(n)) continue;
        const Node& x = nodes_[n];
        const u32 p = top[n];
        // (the call's first such block: none above it in the call)
        bool first = true;
        for (NodeId a = links_[n].prev; a != NO_NODE && within(a, p, x.stack); a = links_[a].prev) {
            poll();
            if (top[a] == p && shared(a)) {
                first = false;
                break;
            }
        }
        if (!first) continue;
        Calls& c = *by.find(at(x));
        ++c.calls;
        const u64 ret = u64(x.stack[p].small_val());
        todo.assign(1, n);
        while (!todo.empty()) {
            poll();
            const NodeId y = todo.back();
            todo.pop_back();
            const Node& z = nodes_[y];
            if (z.dead) continue;
            if (within(y, p, x.stack)) {
                ++c.nodes;
                // (it reads the return data of a call its caller made: a line
                // of its own wouldn't say which)
                c.odd |= z.reads_before && z.last_call == x.last_call;
                for (NodeId k = z.first; k != NO_NODE; k = nodes_[k].sibling) todo.push_back(k);
                continue;
            }
            // out of the call: back at R, all below it as it was
            const bool back = z.start == ret && !z.sw && z.stack.size() >= p && (p == 0 || within(y, p - 1, x.stack));
            if (!back || (c.results && c.results != z.stack.size() - p + 1))
                c.odd = true;
            else
                c.results = z.stack.size() - p + 1;
        }
    }
    std::optional<InternalEntry> best;
    u64 most = 0;
    by.each([&](const Key2& k, const Calls& c) {
        const u32 entry = u32(k.a - 1);
        if (!c.places || c.odd || c.calls < 2 || !c.results || entry == setup_.start) return;
        if (c.nodes < u64(kApartNodes) * c.calls) return;
        if (std::find(setup_.kept_in.begin(), setup_.kept_in.end(), entry) != setup_.kept_in.end()) return;
        const u64 saved = c.nodes - c.calls;
        if (saved > most || (saved == most && best && entry < best->entry)) {
            most = saved;
            best = InternalEntry{entry, c.args - 1, c.results - 1, 0};
        }
    });
    if (u64(part) * most < nodes_.size()) return std::nullopt;
    return best;
}

std::optional<InternalEntry> Vm::recursion_of(NodeId id, bool& open) {
    // node starts the call of an internal function in its own call: an
    // ancestor starts there too, with the address its call returns to (the
    // topmost on its stack) on node's stack, all below it the same, and
    // above it as many words as node has above its own (python recursion_of)
    const Node& node = nodes_[id];
    const u32 start = node.start;
    if (node.sw || !map_.is_jumpdest(start)) return std::nullopt;
    auto top_dest = [&](Value stack) -> std::optional<u32> {
        const u32 i = this->top_dest(stack);
        return i == ~u32{0} ? std::nullopt : std::optional<u32>(i);
    };
    auto q = top_dest(node.stack);
    if (!q) return std::nullopt;
    const Value nstack = node.stack;
    std::optional<InternalEntry> rec;
    std::pmr::vector<NodeId> found(res_);
    for (NodeId prev = links_[id].prev; prev != NO_NODE; prev = links_[prev].prev) {
        poll();
        ++stats_.recursion_steps;
        {
            const Link& l = links_[prev];
            if (l.start != start || l.sw || l.nstack >= nstack.size()) continue;
        }
        const Node& pn = nodes_[prev];
        auto p = top_dest(pn.stack);
        if (!p || *p >= *q || pn.stack.size() - *p != nstack.size() - *q) continue;
        bool same = true;
        for (u32 i = 0; i <= *p && same; ++i) same = pn.stack[i] == nstack[i];
        if (!same) continue;
        if (!rec) {
            InternalEntry e;
            call_entry(prev, *p, id, *q, e.entry, e.nargs, e.frame);
            rec = e;
        }
        // its results: where its call returns, the stack below the address
        // the same and the address gone
        const Value ret = pn.stack[*p];
        const u32 pp = *p;
        const Value pstack = pn.stack;
        find_nodes(
            prev,
            [&](const Node& x) {
                if (!(x.start == u64(ret.small_val()) && x.sw == 0 && x.stack.size() >= pp)) return false;
                for (u32 i = 0; i < pp; ++i)
                    if (x.stack[i] != pstack[i]) return false;
                return !(x.stack.size() > pp && x.stack[pp] == ret);
            },
            found);
        if (!found.empty()) {
            rec->nresults = nodes_[found[0]].stack.size() - pp;
            if (!setup_.again) return rec;
            if (std::optional<InternalEntry> start = merged_start(prev, *p, id, *q); start && !internal_of(start->entry)) {
                start->nresults = rec->nresults;
                again_ = start;
                quit_ = true;
            }
            return rec;
        }
        // (its call, but no path has returned from it yet)
        open = true;
    }
    return std::nullopt;
}

void Vm::replace_recursions() {
    // where a node starts the call of an internal function in its own call,
    // the function is a recursive one: every call of it is a line - those of
    // the path explored, the first one included, explored again as such
    if (setup_.just_fdests) return;
    refresh_frontier();
    std::pmr::vector<NodeId> nodes(frontier_.begin(), frontier_.end(), res_), redo(res_);
    for (NodeId id : nodes) {
        poll();
        const Node& n = nodes_[id];
        if (n.end != End::None) continue;
        if (n.waits && !n.recursing && !eager_) continue;  // (looked at when it was made)
        if (internal_call_at(n.start, n.stack)) continue;
        bool open = false;
        auto rec = recursion_of(id, open);
        nodes_[id].recursing = joins_ && !rec && open;
        if (!rec || internal_of(rec->entry)) continue;
        internal_.push_back(*rec);
        found_.push_back(*rec);
        const u32 entry = rec->entry;
        find_nodes(
            root_,
            [&](const Node& x) {
                return x.start == entry && x.sw == 0 && x.end != End::None && internal_call_at(x.start, x.stack);
            },
            redo);
        for (NodeId x : redo) {
            Node& m = nodes_[x];
            m.end = End::None;
            cut(x);
            m.lines.clear();
            m.cont = NO_NODE;
            became_unexpanded(x);
        }
        return;
    }
}

// ---- the trace --------------------------------------------------------------------------

u32 Vm::loop_id_of(NodeId label) {
    Node& x = nodes_[label];
    if (x.loop_id == 0) {
        x.loop_id = next_loop_id_++;
        loops_.push_back({x.loop_id, x.start});
    }
    return x.loop_id;
}

bool Vm::has_goto_to(NodeId label) const {
    const NodeId head = nodes_[label].label;
    std::pmr::vector<NodeId> found(res_);
    find_nodes(label, [&](const Node& x) { return x.end == End::Goto && (x.dest == label || x.dest == head); },
               found);
    return !found.empty();
}

void Vm::begin_trace(NodeId n, std::pmr::vector<Value>& out) {
    const Node& x = nodes_[n];
    if (x.end == End::None) {
        complete_ = false;
        Value l = mk(Op::UNDEFINED, small(i64(UndefinedReason::UNFINISHED)), small(x.start));
        cx().pcs.note(l, x.start);
        out.push_back(l);
        return;
    }
    if (x.label == NO_NODE) return;
    SmallVec<Value, 16> setvars;
    for (const LoopVar& v : nodes_[x.label].begin_vars) {
        Value l = mk(Op::SETVAR, v.var, v.val);
        cx().pcs.note(l, x.start);
        setvars.push_back(l);
    }
    if (has_goto_to(n)) {
        Value l = mk(Op::LABEL, Value::name(NameKind::LOOP_ID, loop_id_of(n)), mk_trace(setvars.span()));
        cx().pcs.note(l, x.start);
        out.push_back(l);
    } else {
        // nothing loops back here any more: a merge took the paths that did
        // to the continuation of an IF above, where the loop is found again;
        // what's left here is the first iteration
        for (Value l : setvars) out.push_back(l);
    }
}

void Vm::trace_into(NodeId n, std::pmr::vector<Value>& out) {
    check_stack();
    // the nodes form long chains (a jump at the end of each), walked in a
    // loop: the recursion is only as deep as the IFs are nested
    while (n != NO_NODE) {
        poll();
        begin_trace(n, out);
        const Node& x = nodes_[n];
        if (x.end == End::None) return;
        for (Value l : x.lines) out.push_back(l);
        switch (x.end) {
            case End::Jump:
                n = x.a;
                continue;
            case End::If: {
                Value t = make_trace_of(x.a);
                Value f = make_trace_of(x.b);
                Value l = mk(Op::IF, x.cond, t, f);
                cx().pcs.note(l, x.end_pc);
                out.push_back(l);
                n = x.cont;
                continue;
            }
            case End::Goto: {
                Value l = mk(Op::GOTO, Value::name(NameKind::LOOP_ID, loop_id_of(x.dest)), x.setvars);
                cx().pcs.note(l, x.start);
                out.push_back(l);
                return;
            }
            case End::Loop: {
                // (a loop the VM stopped before it was made one)
                complete_ = false;
                Value l = mk(Op::UNDEFINED, small(i64(UndefinedReason::UNFINISHED)), small(x.start));
                cx().pcs.note(l, x.start);
                out.push_back(l);
                return;
            }
            default:
                return;
        }
    }
}

Value Vm::make_trace_of(NodeId n) {
    std::pmr::vector<Value> out(res_);
    trace_into(n, out);
    return mk_trace(std::span<const Value>(out.data(), out.size()));
}

Value Vm::make_trace() { return make_trace_of(root_); }

std::vector<CallSite> Vm::calls_of(Value trace) const {
    // the calls whose lines are in the trace
    std::vector<u32> ids;
    SmallVec<Value, 64> todo{trace};
    while (!todo.empty()) {
        poll();
        Value v = todo.back();
        todo.pop_back();
        if (v.is_list()) {
            for (Value l : v.args()) todo.push_back(l);
            continue;
        }
        switch (v.op()) {
            case Op::CALL: case Op::CALLCODE: case Op::DELEGATECALL: case Op::STATICCALL:
            case Op::CREATE: case Op::CREATE2: case Op::PRECOMPILED:
                ids.push_back(u32(v[0].small_val()));
                break;
            case Op::IF:
                todo.push_back(v[1]);
                todo.push_back(v[2]);
                break;
            default:
                break;
        }
    }
    std::sort(ids.begin(), ids.end());
    std::vector<CallSite> res;
    for (const CallSite& c : calls_)
        if (std::binary_search(ids.begin(), ids.end(), c.id)) res.push_back(c);
    std::sort(res.begin(), res.end(), [](const CallSite& a, const CallSite& b) { return a.id < b.id; });
    return res;
}

std::vector<LoopInfo> Vm::loops() const { return loops_; }

}  // namespace pan::vm
