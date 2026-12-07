// The flow of a function's code as its VM sees it, abstracted (lot 5): the
// blocks its nodes run - each from a pc, with the code addresses its stack
// holds (the words that are a JUMPDEST's pc: all a node's jd keeps of its
// stack) - and the blocks each one goes on to. Nothing else of the words is
// known: a jump to one ends the flow there (the VM may know more: its nodes
// there are none of the flow's). The VM reads it to schedule its
// exploration (Vm::mark_waiting): where the paths may go, never what they
// compute - the trace is the same whatever the order.
#pragma once

#include <memory_resource>
#include <span>
#include <vector>

#include "core/base.hpp"
#include "core/value.hpp"
#include "evm/decoder.hpp"
#include "vm/vm.hpp"

namespace pan::vm {

class Flow {
public:
    static constexpr u32 kNone = ~u32{0};

    // The flow from the block at `start` with `stack` (a node's), the calls of
    // the recursive internal functions `internal` as the VM makes them (a
    // line, then where it returns). Past its caps it is none (ok() false).
    Flow(const CodeMap& map, std::span<const InternalEntry> internal, u32 start, Value stack,
         std::pmr::memory_resource* res);

    bool ok() const noexcept { return ok_; }
    u32 size() const noexcept { return u32(states_.size()); }
    // the state of a node at pc with stack, kNone when the flow hasn't it
    u32 state(u32 pc, Value stack) const;
    // two blocks or more go on to s by edges that aren't a loop's way back
    // (a depth first walk's back edges: what is left is acyclic)
    bool join(u32 s) const noexcept { return npred_[s] >= 2; }
    // the states that go on to t by such edges, one or more of them: a bitset
    // of words() words over the states (null past the memory the bitsets may
    // take); t isn't one of them
    const u64* ancestors(u32 t);
    u32 words() const noexcept { return words_; }
    // the states that get back to h by such edges and then a way back to h -
    // a loop's body at h, h's own block left out: a bitset as ancestors()'s
    const u64* loop_body(u32 h);
    // the blocks s goes on to, itself included, are kSmallTail or fewer: what
    // follows s is short (a shared tail that returns, reverts...)
    static constexpr u32 kSmallTail = 64;
    bool small_tail(u32 s);

private:
    struct State {
        u32 pc = 0;
        u32 len = 0;            // the stack's length
        u32 off = 0, n = 0;     // its code addresses: n (position, pc) pairs at addrs_[off]
        u32 succ[2] = {kNone, kNone};
        u8 nsucc = 0;
        u8 back = 0;            // bit k: succ[k] is a loop's way back
    };
    // a state's key while it is made: pc, length, the (position, pc) pairs
    u32 intern(u32 pc, u32 len, std::span<const u32> pairs);
    u32 find(u32 pc, u32 len, std::span<const u32> pairs, u64 h) const;
    static u64 hash(u32 pc, u32 len, std::span<const u32> pairs) noexcept;
    void grow();
    bool expand(u32 id, std::span<const InternalEntry> internal);
    void order();

    const CodeMap& map_;
    std::pmr::memory_resource* res_;
    bool ok_ = true;
    std::pmr::vector<State> states_;
    std::pmr::vector<u32> addrs_;
    std::pmr::vector<u32> table_;  // open addressing: state + 1 (0: empty)
    std::pmr::vector<u32> todo_;
    u64 insns_ = 0;
    // the edges that aren't a way back, reversed (CSR)
    std::pmr::vector<u32> npred_, pred_off_, preds_;
    u32 words_ = 0;
    // ancestors(t): t -> its bitset's offset in bits_ (+ 1; 0: not made)
    std::pmr::vector<u32> anc_;
    std::pmr::vector<u64> bits_;
    bool full_ = false;
    std::pmr::vector<u8> tail_;  // small_tail(s): 0 not known yet, 1 small, 2 not
    std::pmr::vector<u32> body_;  // loop_body(h): as anc_
    u64* bitset();  // a new bitset in bits_, zeroed (null past the memory)
};

}  // namespace pan::vm
