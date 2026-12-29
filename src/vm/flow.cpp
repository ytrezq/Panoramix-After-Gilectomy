// The abstract flow of a function's code (vm/flow.hpp): its blocks run by
// the reference exec machine (evm/exec_ref.rl) on stacks of code addresses,
// from the function's entry, each block with a stack once.
#include "vm/flow.hpp"

#include <algorithm>

#include "core/budget.hpp"
#include "core/ops.hpp"
#include "core/smallvec.hpp"

namespace pan::vm {

namespace {

constexpr u32 kMaxStates = u32{1} << 16;
constexpr u64 kMaxInsns = u64{1} << 23;
constexpr u64 kMaxAncestorWords = u64{1} << 21;  // 16 MiB of bitsets
constexpr usize kMaxStack = 1024;

// a word of the stack while a block runs: a number below 2^64, or unknown
struct Word {
    u64 v = 0;
    bool known = false;
};

Word unknown() { return Word{}; }
Word known(u64 v) { return Word{v, true}; }

// what the VM's constructors fold of the numbers - the code addresses it
// keeps where the flow must keep them (a word above 2^64 isn't one)
Word fold(u8 op, const Word* a, u32 n) {
    for (u32 i = 0; i < n; ++i)
        if (!a[i].known) return unknown();
    const u64 x = n > 0 ? a[0].v : 0, y = n > 1 ? a[1].v : 0;
    switch (Op(op)) {
        case Op::ADD:
            return x + y >= x ? known(x + y) : unknown();
        case Op::SUB:
            return x >= y ? known(x - y) : unknown();
        case Op::MUL: {
            const unsigned __int128 p = (unsigned __int128)x * y;
            return p >> 64 ? unknown() : known(u64(p));
        }
        case Op::DIV:
            return known(y ? x / y : 0);
        case Op::MOD:
            return known(y ? x % y : 0);
        case Op::AND:
            return known(x & y);
        case Op::OR:
            return known(x | y);
        case Op::XOR:
            return known(x ^ y);
        case Op::SHL:  // (shift, value)
            if (y == 0 || x >= 256) return known(x >= 256 ? 0 : y);
            return x < 64 && (y >> (63 - x)) >> 1 == 0 ? known(y << x) : unknown();
        case Op::SHR:
            return known(x >= 64 ? 0 : y >> x);
        case Op::EQ:
            return known(x == y);
        case Op::LT:
            return known(x < y);
        case Op::GT:
            return known(x > y);
        case Op::ISZERO:
            return known(x == 0);
        default:
            return unknown();
    }
}

struct Run {
    std::pmr::vector<Word>* st;
    u32 pc;  // the block's
    u32 size;
    bool failed = false;
    u64 insns = 0;
    u32 lines = 0;
    bool reads_return = false;  // the return data read before any call of the block
    bool calls = false;
};

bool makes_call(u8 op) noexcept {
    switch (Op(op)) {
        case Op::CALL:
        case Op::CALLCODE:
        case Op::DELEGATECALL:
        case Op::STATICCALL:
        case Op::CREATE:
        case Op::CREATE2:
            return true;
        default:
            return false;
    }
}

void step(const Insn& in, void* data) {
    Run& r = *static_cast<Run*>(data);
    if (r.failed) return;
    ++r.insns;
    std::pmr::vector<Word>& st = *r.st;
    const u8 op = in.op;
    switch (kClass[op]) {
        case InsnClass::Push: {
            const std::optional<u64> v = push_u64(in);
            st.push_back(v ? known(*v) : unknown());
            break;
        }
        case InsnClass::Dup: {
            const u32 n = u32(op - 0x7f);
            if (st.size() < n) {
                r.failed = true;
                return;
            }
            st.push_back(st[st.size() - n]);
            break;
        }
        case InsnClass::Swap: {
            const u32 n = u32(op - 0x8f);
            if (st.size() < n + 1) {
                r.failed = true;
                return;
            }
            std::swap(st[st.size() - 1], st[st.size() - 1 - n]);
            break;
        }
        case InsnClass::Plain: {
            r.lines += prints_line(op);
            r.calls |= makes_call(op);
            r.reads_return |= !r.calls && (Op(op) == Op::RETURNDATASIZE || Op(op) == Op::RETURNDATACOPY);
            const u32 in_n = kStackIn[op], out_n = kStackOut[op];
            if (st.size() < in_n) {
                r.failed = true;
                return;
            }
            Word args[8];
            for (u32 i = 0; i < in_n && i < 8; ++i) args[i] = st[st.size() - 1 - i];
            st.resize(st.size() - in_n);
            if (out_n == 1) {
                Word w = unknown();
                if (Op(op) == Op::PC)
                    w = known(in.pc);
                else if (Op(op) == Op::CODESIZE)
                    w = known(r.size);
                else if (in_n <= 2)
                    w = fold(op, args, in_n);
                st.push_back(w);
            } else {
                for (u32 i = 0; i < out_n; ++i) st.push_back(unknown());
            }
            break;
        }
        default:  // the block's end: read by Flow::expand
            break;
    }
    if (st.size() > kMaxStack) r.failed = true;
}

}  // namespace

bool prints_line(u8 op) noexcept {
    switch (Op(op)) {
        case Op::SSTORE:
        case Op::TSTORE:
        case Op::LOG0:
        case Op::LOG1:
        case Op::LOG2:
        case Op::LOG3:
        case Op::LOG4:
            return true;
        default:
            return makes_call(op);
    }
}

Flow::Flow(const CodeMap& map, std::span<const InternalEntry> internal, u32 start, Value stack,
           std::pmr::memory_resource* res)
    : map_(map),
      res_(res),
      states_(res),
      addrs_(res),
      table_(res),
      todo_(res),
      npred_(res),
      pred_off_(res),
      preds_(res),
      anc_(res),
      bits_(res),
      tail_(res),
      body_(res) {
    table_.assign(1024, 0);
    SmallVec<u32, 32> pairs;
    of_node(start, stack, pairs);
    intern(start, stack.size(), pairs.span());
    link(internal);
}

// what the states not looked at yet go on to, then what is read of the whole
void Flow::link(std::span<const InternalEntry> internal) {
    while (ok_ && !todo_.empty()) {
        poll();
        const u32 id = todo_.back();
        todo_.pop_back();
        if (!expand(id, internal)) ok_ = false;
    }
    if (ok_) order();
    if (ok_) returns();
}

// the code addresses of a node's stack, and its state (kNone: it has none)
u32 Flow::of_node(u32 pc, Value stack, SmallVec<u32, 32>& pairs) const {
    for (u32 i = 0; i < stack.size(); ++i) {
        const Value v = stack[i];
        if (v.is_small() && v.small_val() >= 0 && map_.is_jumpdest(u64(v.small_val()))) {
            pairs.push_back(i);
            pairs.push_back(u32(v.small_val()));
        }
    }
    return find(pc, stack.size(), pairs.span(), hash(pc, stack.size(), pairs.span()));
}

bool Flow::learn(u32 from, u32 pc, Value stack) {
    if (!ok_) return false;
    SmallVec<u32, 32> pairs;
    if (of_node(pc, stack, pairs) != kNone) return false;
    const u32 id = intern(pc, stack.size(), pairs.span());
    if (id == kNone) return false;
    if (from == kNone) return true;
    if (states_[from].nsucc == 2) {
        // (two already: a state of no block between, for the second and it)
        const u32 fork = intern(kNone, u32(states_.size()), {});
        if (fork == kNone) return false;
        State& f = states_[fork];
        f.succ[0] = states_[from].succ[1];
        f.succ[1] = id;
        f.nsucc = 2;
        states_[from].succ[1] = fork;
        return true;
    }
    State& s = states_[from];
    s.succ[s.nsucc++] = id;
    s.fails = false;
    return true;
}

void Flow::relink(std::span<const InternalEntry> internal) { link(internal); }

u64 Flow::hash(u32 pc, u32 len, std::span<const u32> pairs) noexcept {
    u64 h = (u64(pc) << 32 | len) * 0x9e3779b97f4a7c15ull;
    for (u32 x : pairs) h = (h ^ x) * 0x100000001b3ull + (h >> 29);
    return h;
}

u32 Flow::find(u32 pc, u32 len, std::span<const u32> pairs, u64 h) const {
    const usize mask = table_.size() - 1;
    for (usize i = h & mask;; i = (i + 1) & mask) {
        const u32 e = table_[i];
        if (e == 0) return kNone;
        const State& s = states_[e - 1];
        if (s.pc == pc && s.len == len && 2 * s.n == pairs.size() &&
            std::equal(pairs.begin(), pairs.end(), addrs_.begin() + s.off))
            return e - 1;
    }
}

void Flow::grow() {
    std::pmr::vector<u32> t(table_.size() * 2, 0, res_);
    const usize mask = t.size() - 1;
    for (u32 id = 0; id < states_.size(); ++id) {
        const State& s = states_[id];
        const u64 h = hash(s.pc, s.len, std::span<const u32>(addrs_.data() + s.off, 2 * s.n));
        usize i = h & mask;
        while (t[i]) i = (i + 1) & mask;
        t[i] = id + 1;
    }
    table_.swap(t);
}

u32 Flow::intern(u32 pc, u32 len, std::span<const u32> pairs) {
    const u64 h = hash(pc, len, pairs);
    if (u32 id = find(pc, len, pairs, h); id != kNone) return id;
    if (states_.size() >= kMaxStates) {
        ok_ = false;
        return kNone;
    }
    const u32 id = u32(states_.size());
    State s;
    s.pc = pc;
    s.len = len;
    s.off = u32(addrs_.size());
    s.n = u32(pairs.size() / 2);
    addrs_.insert(addrs_.end(), pairs.begin(), pairs.end());
    states_.push_back(s);
    if (2 * states_.size() > table_.size()) {
        grow();
    } else {
        const usize mask = table_.size() - 1;
        usize i = h & mask;
        while (table_[i]) i = (i + 1) & mask;
        table_[i] = id + 1;
    }
    todo_.push_back(id);
    return id;
}

u32 Flow::state(u32 pc, Value stack) const {
    if (!ok_) return kNone;
    SmallVec<u32, 32> pairs;
    return of_node(pc, stack, pairs);
}

// The blocks state id goes on to: false past the caps
bool Flow::expand(u32 id, std::span<const InternalEntry> internal) {
    const State s0 = states_[id];
    const u32 size = map_.size();
    std::pmr::vector<Word> st(s0.len, Word{}, res_);
    for (u32 k = 0; k < s0.n; ++k) st[addrs_[s0.off + 2 * k]] = known(addrs_[s0.off + 2 * k + 1]);
    SmallVec<u32, 32> pairs;
    // the state of the block at pc with st
    auto go = [&](u32 pc) {
        pairs.clear();
        for (u32 i = 0; i < st.size(); ++i)
            if (st[i].known && st[i].v < size && map_.is_jumpdest(st[i].v)) {
                pairs.push_back(i);
                pairs.push_back(u32(st[i].v));
            }
        const u32 next = intern(pc, u32(st.size()), pairs.span());
        if (next == kNone) return;
        State& s = states_[id];
        s.succ[s.nsucc++] = next;
    };
    auto is_dest = [&](const Word& w) { return w.known && w.v < size && map_.is_jumpdest(w.v); };
    // a recursive internal function's call: a line, then where it returns
    // (Vm::internal_call_at, internal_call)
    for (const InternalEntry& e : internal) {
        if (e.entry != s0.pc) continue;
        if (st.size() <= e.nargs) break;
        const Word ret = st[st.size() - e.nargs - 1];
        if (!is_dest(ret)) break;
        states_[id].lines = 1;  // (an INTERNAL line)
        states_[id].calls = true;
        st.resize(st.size() - e.nargs - 1);
        for (u32 i = 0; i < e.nresults; ++i) st.push_back(unknown());
        if (st.size() > kMaxStack) return true;
        go(u32(ret.v));
        return ok_;
    }
    if (s0.pc >= size || !map_.is_insn_start(s0.pc)) return true;  // the code's end, an invalid jump
    Run r{&st, s0.pc, size};
    const BlockEnd end = exec_block_ref(map_.code, s0.pc, step, &r);
    insns_ += r.insns;
    if (insns_ > kMaxInsns) return false;
    // (a test, a halt: a line; a jump, a block split by a JUMPDEST: none)
    const bool ends_line = r.failed || !(end.kind == BlockEndKind::Jump || end.kind == BlockEndKind::Split);
    states_[id].lines = u16(std::min<u32>(r.lines + ends_line, 0xffff));
    states_[id].reads_first = r.reads_return;
    states_[id].calls = r.calls;
    states_[id].fails = r.failed || end.kind == BlockEndKind::Unknown ||
                        (end.kind == BlockEndKind::Halt && (Op(end.op) == Op::REVERT || Op(end.op) == Op::INVALID));
    if (r.failed) return true;  // the stack under- or overflows: the path halts
    switch (end.kind) {
        case BlockEndKind::Jump: {
            if (st.empty()) return true;
            const Word t = st.back();
            st.pop_back();
            states_[id].open = !t.known;
            states_[id].fails = t.known && !is_dest(t);
            if (is_dest(t)) go(u32(t.v));
            return ok_;
        }
        case BlockEndKind::JumpI: {
            if (st.size() < 2) return true;
            const Word t = st.back();
            st.pop_back();
            st.pop_back();
            states_[id].open = !t.known;
            if (end.next < size) go(end.next);
            if (is_dest(t)) go(u32(t.v));
            return ok_;
        }
        case BlockEndKind::Split:
            go(end.pc);
            return ok_;
        default:  // a halt, an unknown byte, the code's end
            return true;
    }
}

// A depth first walk from the entry (then from the states learned that no
// other goes on to): the edges to a state on its stack are a loop's way back;
// the others, reversed, are what ancestors() walks.
void Flow::order() {
    const u32 n = u32(states_.size());
    std::pmr::vector<u8> color(n, 0, res_);  // 0 new, 1 on the stack, 2 done
    struct Frame {
        u32 id;
        u32 k;  // the next successor
    };
    std::pmr::vector<Frame> stack(res_);
    for (State& s : states_) s.back = 0;
    std::pmr::vector<u32> depth(n, 0, res_), outer(n, kNone, res_);
    std::pmr::vector<u8> ends_failing(n, 0, res_);
    for (u32 root = 0;;) {
        poll();
        if (stack.empty()) {
            while (root < n && color[root]) ++root;
            if (root == n) break;
            stack.push_back({root, 0});
            color[root] = 1;
        }
        Frame& f = stack.back();
        State& s = states_[f.id];
        if (f.k == s.nsucc) {
            // (what follows it: its successors' known - the heads of the
            // loops it goes back to aside, a continue. It only fails when
            // they do, and none goes back to a loop's head before it: `out`,
            // the outermost of those, all on the stack - one left already is
            // the head of a loop it gets into past its start)
            u32 lines = s.open ? kMostLines + 1 : s.lines, out = kNone;
            bool fails = !s.open && (s.nsucc > 0 || s.fails);
            for (u32 k = 0; k < s.nsucc; ++k) {
                const u32 c = s.succ[k];
                const bool back = s.back >> k & 1;
                lines += back ? 1 : states_[c].tail;
                if (!back) fails &= ends_failing[c] != 0;
                const u32 h = back ? c : outer[c];
                if (h == kNone) continue;
                if (color[h] != 1) fails = false;
                else if (out == kNone || depth[h] < depth[out]) out = h;
            }
            if (out == f.id) out = kNone;  // (its own loop)
            s.tail = u8(std::min(lines, kMostLines + 1));
            s.tail_fails = fails && out == kNone;
            ends_failing[f.id] = fails;
            outer[f.id] = out;
            color[f.id] = 2;
            stack.pop_back();
            continue;
        }
        const u32 k = f.k++;
        const u32 c = s.succ[k];
        if (color[c] == 1) {
            s.back |= u8(1u << k);
        } else if (color[c] == 0) {
            color[c] = 1;
            depth[c] = u32(stack.size());
            stack.push_back({c, 0});
        }
    }
    npred_.assign(n, 0);
    for (const State& s : states_)
        for (u32 k = 0; k < s.nsucc; ++k)
            if (!(s.back >> k & 1)) ++npred_[s.succ[k]];
    pred_off_.assign(n + 1, 0);
    for (u32 i = 0; i < n; ++i) pred_off_[i + 1] = pred_off_[i] + npred_[i];
    preds_.assign(pred_off_[n], 0);
    std::pmr::vector<u32> fill(pred_off_.begin(), pred_off_.end() - 1, res_);
    for (u32 i = 0; i < n; ++i) {
        const State& s = states_[i];
        for (u32 k = 0; k < s.nsucc; ++k)
            if (!(s.back >> k & 1)) preds_[fill[s.succ[k]]++] = i;
    }
    words_ = (n + 63) / 64;
    bits_.clear();
    full_ = false;
    anc_.assign(n, 0);
    tail_.assign(n, 0);
    body_.assign(n, 0);
}

// reads_return: a block's, or - where it makes no call - one it goes on to's,
// by any edge: the least of the sets that hold so
void Flow::returns() {
    std::pmr::vector<u32> todo(res_);
    const u32 n = u32(states_.size());
    // (the edges reversed, the loops' ways back too)
    std::pmr::vector<u32> off(n + 1, 0, res_), from(res_);
    for (const State& s : states_)
        for (u32 k = 0; k < s.nsucc; ++k) ++off[s.succ[k] + 1];
    for (u32 i = 0; i < n; ++i) off[i + 1] += off[i];
    from.assign(off[n], 0);
    std::pmr::vector<u32> fill(off.begin(), off.end() - 1, res_);
    for (u32 i = 0; i < n; ++i) {
        const State& s = states_[i];
        for (u32 k = 0; k < s.nsucc; ++k) from[fill[s.succ[k]]++] = i;
        states_[i].reads_return = s.reads_first;
        if (s.reads_first) todo.push_back(i);
    }
    while (!todo.empty()) {
        poll();
        const u32 x = todo.back();
        todo.pop_back();
        for (u32 i = off[x]; i < off[x + 1]; ++i) {
            State& p = states_[from[i]];
            if (p.reads_return || p.calls) continue;
            p.reads_return = true;
            todo.push_back(from[i]);
        }
    }
}

u64* Flow::bitset() {
    if (full_ || bits_.size() + words_ > kMaxAncestorWords) {
        full_ = true;
        return nullptr;
    }
    bits_.resize(bits_.size() + words_, 0);
    return bits_.data() + (bits_.size() - words_);
}

const u64* Flow::loop_body(u32 h) {
    if (body_[h]) return bits_.data() + (body_[h] - 1);
    u64* b = bitset();
    if (!b) return nullptr;
    const usize off = usize(b - bits_.data());
    std::pmr::vector<u32> todo(res_);
    // the blocks a way back to h leaves, then those that get to them
    for (u32 i = 0; i < states_.size(); ++i) {
        const State& s = states_[i];
        for (u32 k = 0; k < s.nsucc; ++k)
            if ((s.back >> k & 1) && s.succ[k] == h && !(b[i >> 6] >> (i & 63) & 1)) {
                b[i >> 6] |= u64{1} << (i & 63);
                todo.push_back(i);
            }
    }
    while (!todo.empty()) {
        poll();
        const u32 x = todo.back();
        todo.pop_back();
        for (u32 i = pred_off_[x]; i < pred_off_[x + 1]; ++i) {
            const u32 p = preds_[i];
            if (p == h || (b[p >> 6] >> (p & 63) & 1)) continue;
            b[p >> 6] |= u64{1} << (p & 63);
            todo.push_back(p);
        }
    }
    body_[h] = u32(off + 1);
    return bits_.data() + off;
}

bool Flow::small_tail(u32 s) {
    if (tail_[s]) return tail_[s] == 1;
    // the states s goes on to by any edge, up to one more than the bound
    std::pmr::vector<u32> seen(res_), todo(res_);
    seen.push_back(s);
    todo.push_back(s);
    bool small = true;
    while (!todo.empty() && small) {
        poll();
        const State& x = states_[todo.back()];
        todo.pop_back();
        small = !x.open;
        for (u32 k = 0; k < x.nsucc && small; ++k) {
            const u32 c = x.succ[k];
            if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
            seen.push_back(c);
            todo.push_back(c);
            small = seen.size() <= kSmallTail;
        }
    }
    tail_[s] = small ? 1 : 2;
    return small;
}

const u64* Flow::ancestors(u32 t) {
    if (anc_[t]) return bits_.data() + (anc_[t] - 1);
    u64* b = bitset();
    if (!b) return nullptr;
    const usize off = usize(b - bits_.data());
    std::pmr::vector<u32> todo(res_);
    todo.push_back(t);
    while (!todo.empty()) {
        poll();
        const u32 x = todo.back();
        todo.pop_back();
        for (u32 i = pred_off_[x]; i < pred_off_[x + 1]; ++i) {
            const u32 p = preds_[i];
            if (b[p >> 6] >> (p & 63) & 1) continue;
            b[p >> 6] |= u64{1} << (p & 63);
            todo.push_back(p);
        }
    }
    anc_[t] = u32(off + 1);
    return b;
}

}  // namespace pan::vm
