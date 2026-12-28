// The flow of a function's code as its VM sees it, abstracted (lot 5): the
// blocks its nodes run - each from a pc, with the code addresses its stack
// holds (the words that are a JUMPDEST's pc: all a node's jd keeps of its
// stack) - and the blocks each one goes on to. Nothing else of the words is
// known: a jump to one ends the flow there, until the VM, which may know more
// - an address it reads from memory, one chosen by arithmetic - gets past it
// and tells it (learn). The VM reads it to schedule its
// exploration (Vm::mark_waiting): where the paths may go, never what they
// compute - the trace is the same whatever the order.
#pragma once

#include <memory_resource>
#include <span>
#include <vector>

#include "core/base.hpp"
#include "core/smallvec.hpp"
#include "core/value.hpp"
#include "evm/decoder.hpp"
#include "vm/vm.hpp"

namespace pan::vm {

// an instruction the text prints a line for: what it does to the state, the
// calls, the logs (what goes to memory or stays on the stack prints within
// the lines that read it)
bool prints_line(u8 op) noexcept;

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
    // The block at pc with stack, where the VM's path went on from the state
    // `from` (kNone: not known) by a jump the flow didn't follow; false: it had
    // it, or can't take it. After a number of them, relink() makes the flow
    // whole with what they go on to: the states' numbers stay, the rest of
    // what was read of it doesn't. Past its caps then: none (ok() false).
    bool learn(u32 from, u32 pc, Value stack);
    void relink(std::span<const InternalEntry> internal);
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
    // the lines what follows s prints, its own block included, each of its
    // paths apart - what a copy of it costs where nothing joins them: its
    // writes of the storage, its calls and logs, the test or the end a block
    // ends with, a loop's way back (prints_line; the writes of memory and the
    // values print within those); more than kMostLines, or not known (a jump
    // it doesn't follow): kMostLines + 1
    static constexpr u32 kMostLines = 250;
    u32 tail_lines(u32 s) const noexcept { return states_[s].tail; }
    // ... and each of its paths fails: a revert, an invalid instruction
    bool only_fails(u32 s) const noexcept { return states_[s].tail_fails; }
    // the lines s's own block prints
    u32 lines(u32 s) const noexcept { return states_[s].lines; }
    // some path from s reads the return data (its size, a copy of it) before
    // another call is made: that of the last call before s
    bool reads_return(u32 s) const noexcept { return states_[s].reads_return; }

private:
    struct State {
        u32 pc = 0;
        u32 len = 0;            // the stack's length
        u32 off = 0, n = 0;     // its code addresses: n (position, pc) pairs at addrs_[off]
        u32 succ[2] = {kNone, kNone};
        u8 nsucc = 0;
        u8 back = 0;            // bit k: succ[k] is a loop's way back
        bool fails = false;     // no block after it: the run fails there
        bool open = false;      // it ends with a jump to a word not known: more may follow it
        u16 lines = 0;          // the lines its block prints
        u8 tail = 0;            // tail_lines, only_fails
        bool tail_fails = false;
        bool reads_return = false;
        bool reads_first = false;   // its block reads the return data before a call
        bool calls = false;         // its block makes a call
    };
    // a state's key while it is made: pc, length, the (position, pc) pairs
    u32 intern(u32 pc, u32 len, std::span<const u32> pairs);
    u32 find(u32 pc, u32 len, std::span<const u32> pairs, u64 h) const;
    static u64 hash(u32 pc, u32 len, std::span<const u32> pairs) noexcept;
    void grow();
    u32 of_node(u32 pc, Value stack, SmallVec<u32, 32>& pairs) const;
    void link(std::span<const InternalEntry> internal);
    bool expand(u32 id, std::span<const InternalEntry> internal);
    void order();
    void returns();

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
