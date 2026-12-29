// Why a text still reads memory raw: a developer's report, on stderr
// (PANORAMIX_MEMWHY=1; corpus/tools/memwhy.py runs it over a corpus and sums it).
//
// Two things leave `mem[...]` in a text: a read the forward walk of the
// memory pass couldn't replace (simplify/mems.cpp: nothing known of those
// bytes there), and a write its backward walk kept (simplify/deadwrites.cpp:
// a read after it may see it). For each read left, the report says what took
// from the state (MemState) the last thing it knew of those bytes - a write
// that may overlap them, the join of two paths, a loop... -; for each write
// kept, the read it is kept for, or what made that a bound of what is read
// (a line, a loop that moves its place, a line that reads anywhere: live.hpp).
// Which cause to fix, and what a fix changed, is counted instead of guessed.
//
// A thread's own, off by default: the state notes a loss only where the
// report is on; nothing it does changes a decision.
#pragma once

#include <vector>

#include "core/smallvec.hpp"
#include "core/value.hpp"

namespace pan::alg {
class Facts;
}

namespace pan::mem {

// what took from a state what it knew of some bytes
enum class Loss : u8 {
    Never,      // (nothing was known of them on this path)
    Reads,      // a write may change memory their place or value reads
    Overlap,    // a write that may overlap them
    Unknown,    // a write of bytes nothing knows, over them (a loop's writes)
    Clear,      // a write that may go anywhere
    Place,      // a line changed the state their place reads
    State,      // a line changed the state their value reads
    Name,       // a variable their place or value reads, set again
    JoinValues, // two paths meet, each with a value of its own
    JoinPath,   // two paths meet, one of them knowing nothing of them
};
const char* loss_name(Loss l) noexcept;

// a loss: the bytes and what they were known to be, what did it (a write's
// range, the other path's value, the variable; NIL: a line's summary), and
// whether a loop's summary did it (what its iterations may write)
struct Lost {
    Value range, value, by;
    Loss why = Loss::Never;
    bool loop = false;
};

// the report's switches, a thread's
struct WhyFlags {
    bool on = false;    // the walks report what they leave
    bool loop = false;  // what is lost now is lost to a loop's summary
};
WhyFlags& why_flags() noexcept;
inline bool why_on() noexcept { return why_flags().on; }

// what a state lost, the oldest first (at most kMaxLosses: the oldest dropped)
class LossLog {
public:
    static constexpr usize kMaxLosses = 2048;
    void add(Value range, Value value, Value by, Loss why);
    // two paths meet: the other's losses since the two parted after ours
    void join(const LossLog& other);
    // the last loss of the bytes of range (all of them: whole; some of them:
    // not whole); nullptr when none
    const Lost* last(Value range, const alg::Facts* facts, bool& whole) const;

private:
    std::vector<Lost> log_;
};

// the report's lines (tab-separated, a Value as core/dump.hpp dumps it, cut):
//   MEMWHY trace                                     a function's trace begins
//   MEMWHY second                                    the same function's other
//     trace begins (simplify.cpp read_further): what is said from here on is of
//     it, up to
//   MEMWHY taken                                     which says that this one is
//     the function's (without: the first is)
//   MEMWHY read KIND CAUSE RANGE BY VALUE            a read left: KIND W (in a
//     write), N (a variable set to it), E (an effect, a test); CAUSE a
//     loss_name, `loop ` before it when a loop's summary did it, ` in part`
//     after it when it took a part of the bytes
//   MEMWHY write CAUSE RANGE LINE LIVE               a write kept: LIVE the
//     range that may read it (a start alone: from there on), CAUSE `read` when
//     a line reads that range, else what made it a bound of one, at LINE
//   MEMWHY head WHAT VALUE LINE NOW                  what is known before a
//     loop - a range and its bytes, a word or a variable and its floor - that
//     the walk of the body loses (mems.cpp verified_head): LINE the first line
//     past which it doesn't hold on a path that goes on, NOW what is known then
//   MEMWHY loop CAUSE RANGE SOURCE LOOP              a loop left whose body is one
//     write of memory: CAUSE what first keeps it from being one line
//     (loops/rewrite.cpp to_setmem), RANGE the bytes it writes over all its
//     iterations, SOURCE those it copies (each NIL where the proof didn't get
//     to them)
void why_trace(bool second = false);
void why_taken();
void why_loop(const char* cause, Value range, Value source, Value loop);
void why_read(const char* kind, const Lost* lost, bool whole, Value range);
void why_write(const char* cause, Value range, Value line, Value live);
void why_head(Value what, Value value, Value line, Value now);

}  // namespace pan::mem
