// The memory that may be read later, for cleanup_mems' backward walk
// (deadwrites.cpp): ranges of bytes, each made of values of one point of the
// trace, and how they are said before a line from what they are after it.
//
// What it means. T is the trace the walk is given, T' the one it makes (T
// without the writes it drops). Live(p), at a point p of T, is a set of
// ranges whose starts and lengths are expressions read in the state T has at
// p, each with conditions read there too. The invariant, by induction along
// a run of T:
//
//   (I) when the run of T is at p, the run of T' is at p as well, with the
//       same storage, calls and results, the same value in every variable
//       of Names(p), and its memory holds what T's does at every byte of
//       every range of Live(p) whose conditions hold.
//
// Names(p): the variables a line that stays reads later, before they are set
// again (LiveNames). It holds at the start (nothing ran yet), and each step
// of the walk keeps it, from the end of the trace to its start:
//
//  - a line that stays: what it reads is in Live before it (reads), and the
//    variables in Names, so it does in T' what it does in T - the same values,
//    the same writes, the same branch, the same effects. A byte live after
//    it either was written by it (the same byte in both runs), or was live
//    before it (before);
//  - a line that sets a variable not in Names after it, and does nothing
//    else: its value may be another in T', no line that stays reads it - what
//    it reads needn't be the same. (The pointer of a buffer read into a
//    variable to be moved past it, `_24 = mem[64]; mem[64] = _24 + 96`: where
//    nothing reads the word after, both go, and so do the moves before
//    them; in a loop, where the word is read by its own moves alone, too.);
//  - a write that goes: none of the bytes it writes is live after it, so each
//    byte live after it holds in T what it held before the line - what T'
//    holds;
//  - a path that a condition c doesn't let through needs nothing of what
//    follows it: a range read past `require c` is read only where c holds
//    (assume);
//  - bytes that a line which stays writes on the way to where a range is read
//    are those it wrote there, whatever they held before (LiveRange::but,
//    again): where nothing says how a range and a write lie - a read at a
//    place a loop's memory holds -, the write's own bytes are left out of the
//    range all the same (`mem[64] = 128`, the next allocation, then such a
//    read: nothing reads the 128; a struct's zeroes, then its fields at the
//    same places, then such a read: nothing reads the zeroes).
//
// So T' ends as T does, with the same effects. Two things follow for what is
// decided here. Everything is placed in the states of T: what is known at p
// - the floors (floor.hpp) - is known of T, and serves; the ranges go through
// the lines that are dropped as through the others. And a range may always
// be replaced by more bytes, a condition by a weaker one: where a range can't
// be said before a line (a call sets a size its start reads, a loop moves the
// variable it is placed from), a bound of it is - from the least its start may
// be to the most its end may be, or on to the end of memory.
#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "algebra/facts.hpp"
#include "core/smallvec.hpp"
#include "core/value.hpp"
#include "simplify/effects.hpp"

namespace pan::simplify {

// The words at some constant addresses (at) that are zero at a point, as at
// the start of the run: bit k, the word at at[k].
struct ZeroWords {
    std::span<const u64> at;
    u64 bits = 0;
    Value words = {};  // `at` as a LIST: the same words, the same
    // the n bytes at a are among them
    bool holds(u64 a, u64 n) const noexcept {
        for (usize k = 0; k < at.size(); ++k)
            if ((bits >> k & 1) && a >= at[k] && a + n <= at[k] + 32) return true;
        return false;
    }
};

// What is known at a point of the trace, for what is decided there.
struct Known {
    const alg::Facts* floors = nullptr;  // the floors (floor.hpp)
    const alg::Facts* tests = nullptr;   // the conditions of the tests passed on every path to it
    ZeroWords zero = {};
    // what some variables and words of memory hold there, as the lines that
    // set them had it: a LIST, a thing (a Name, a MEM of 32 bytes) then its
    // value; NIL: none. A range said back from past a join is made of the
    // join's variables: within a branch they are what the branch set them to,
    // and the length of bytes copied there is the word written before them.
    Value values = {};
};

// Variables that may be read later by a line that stays, each by a number
// the walk gives it; all: any of them.
class LiveNames {
public:
    bool all = false;
    bool has(u32 i) const noexcept { return all || (i / 64 < bits_.size() && (bits_[i / 64] >> (i % 64) & 1)); }
    void add(u32 i) {
        while (bits_.size() <= i / 64) bits_.push_back(0);
        bits_[i / 64] |= u64(1) << (i % 64);
    }
    void remove(u32 i) noexcept {
        if (i / 64 < bits_.size()) bits_[i / 64] &= ~(u64(1) << (i % 64));
    }
    // true: some of o's weren't there
    bool unite(const LiveNames& o) {
        if (all) return false;
        if (o.all) return all = true;
        while (bits_.size() < o.bits_.size()) bits_.push_back(0);
        bool more = false;
        for (usize k = 0; k < o.bits_.size(); ++k) {
            more |= (o.bits_[k] & ~bits_[k]) != 0;
            bits_[k] |= o.bits_[k];
        }
        return more;
    }

private:
    std::vector<u64> bits_;
};

// Bytes at constant places below kEnd, by fours.
class LowBytes {
public:
    static constexpr i64 kEnd = 1024;
    // the fours that are all in w, a RANGE (none where its place or its length
    // isn't a number)
    static LowBytes in(Value w);
    // those that one of the n bytes at a is in (a, n >= 0)
    static LowBytes of(i64 a, i64 n);
    // the same of w; nullopt: a byte of it may be past kEnd, or anywhere
    static std::optional<LowBytes> of(Value w);

    bool any() const noexcept { return (bits_[0] | bits_[1] | bits_[2] | bits_[3]) != 0; }
    bool has(const LowBytes& o) const noexcept {
        for (usize k = 0; k < 4; ++k)
            if (o.bits_[k] & ~bits_[k]) return false;
        return true;
    }
    void unite(const LowBytes& o) noexcept {
        for (usize k = 0; k < 4; ++k) bits_[k] |= o.bits_[k];
    }
    void keep(const LowBytes& o) noexcept {
        for (usize k = 0; k < 4; ++k) bits_[k] &= o.bits_[k];
    }

private:
    void add(i64 from, i64 to) noexcept;  // the fours from..to - 1
    u64 bits_[4] = {};
};

// Bytes that may be read later: [start, start + len), or all of them from
// start on (len NIL). start and len are read here; so is `when`: conditions
// (alg::FactKind::Cond) that hold on every path from here to those reads.
// but: those among them that a line between here and there writes, for sure -
// at every iteration of a loop alike: their places are numbers. again: the same
// at places that aren't numbers, a LIST of RANGEs read here (NIL: none); said
// before each line as the range is, or forgotten, and forgotten at a loop's
// head.
struct LiveRange {
    Value start, len;
    alg::Facts when;
    LowBytes but;
    Value again = {};
    // what all three read, or more, set by LiveMemory: the state (effects.hpp
    // S_*), the variables and the reads they are made of (a bit of 64 each),
    // the places of memory (a LIST; NIL: not said)
    u32 state = 0;
    u64 things = 0;
    Value reads = {};
    // (why.hpp) what made it a bound of what is read - NIL cause: nothing, it
    // is what a line reads -, the line that did, and what it was after it
    const char* cause = nullptr;
    Value line, was;
};

// A loop, for the ranges read at its head at some iteration: how they move
// from one iteration to the next, and what they are bounded by.
class LoopHead {
public:
    // floors: those before the loop (nullptr: none known)
    LoopHead(Value loop, const alg::Facts* floors);

    Value line() const noexcept { return loop_; }
    // the floors at its head, whatever the iteration
    const alg::Facts& floors() const noexcept { return head_; }
    // r, read at its head at some iteration, as a bound made of what no
    // iteration changes: the same bytes at every one of them, and before the
    // loop as at its first
    LiveRange bound(const LiveRange& r) const;
    // the same for a range its lines read, placed where they read it
    LiveRange bound_inside(const LiveRange& r) const;
    // The bytes r - read at its head - is at this iteration and at each one
    // after it, as one range: from where r starts now to where it ends at the
    // last iteration (nullopt: r doesn't move by the same number of bytes at
    // every iteration, up, or how many run isn't known). The start and the
    // end of r move by one constant, never down, so the r of an iteration i,
    // from now to the last, is within it: start(now) <= start(i), end(i) <=
    // end(last). (r read under the loop's condition: the last is the last
    // iteration that runs; else it is the head the loop is left from.)
    std::optional<LiveRange> onward(const LiveRange& r) const;
    // r is within a range onward made of it (for good: whatever the
    // comparisons say of its end; what the range leaves out aside)
    bool made(const LiveRange& r, const LiveRange& range) const;

private:
    Value loop_;
    alg::Facts before_, head_, writes_;
    mutable std::optional<alg::Facts> all_;
    // how the loop's variables move (made at its first question)
    struct Moves {
        SmallVec<Value, 8> names, conts;
        EffectSummary others;
        Value trips;
    };
    const Moves& moves() const;
    // what e, read at the head, is at the last iteration, and by how much it
    // moves at each (up, or not at all)
    std::optional<std::pair<Value, i64>> last(Value e, bool runs) const;
    bool runs(const LiveRange& r) const;
    mutable std::optional<Moves> moves_;
    // (what onward made: r's start and length, whether it needs the loop's
    // condition, where the range ends)
    struct Onward {
        Value start, len, to;
        bool runs;
    };
    mutable std::vector<Onward> onward_;
};

class LiveMemory {
public:
    bool msize = false;  // msize may be read later (the trace reads it)
    LiveNames names;     // (the exact walk's: the variables read later)

    std::span<const LiveRange> ranges() const noexcept { return {ranges_.data(), ranges_.size()}; }
    bool empty() const noexcept { return ranges_.empty() && !msize; }

    // all of the memory may be read
    void everything(const char* cause, Value line);
    void add(const LiveRange& r);
    // what a line, or an expression, reads - its places, one by one where its
    // summary has lost them (effects.hpp: past kMaxPlaces)
    // (only: ranges here asked about, none: all of memory - what is read apart
    // from each of them is left out)
    void reads(Value v, const Known& known, std::span<const Value> only = {});
    void unite(const LiveMemory& o);
    // what is read past a test: only where cond holds (holds) or doesn't
    void assume(Value cond, bool holds);

    // The ranges before `line` ran, from what they are after it: a variable
    // it sets, or a word of memory it writes, read as the value it gets - the
    // same bytes; what it changes in a way that isn't known, a bound. known:
    // before the line.
    void before(Value line, const Known& known);
    // before the setvars of a loop's head (all at once)
    void before_setvars(Value setvars);

    // a byte of w (a RANGE, read here) may be one of them; which: one of those
    // it may be in
    bool meets(Value w, const Known& known, const LiveRange** which = nullptr);
    // the bytes of w written, for sure: no longer to be read from before
    // (after meets(w), which says of each range what w leaves of it)
    void overwrite(Value w);

    // at a loop's head: the places written again (LiveRange::again) are one
    // iteration's
    void forget_again();

    // r, one more of a loop's head: what an iteration after the one a range of
    // it is read at reads (LoopHead)
    void widen(const LiveRange& r, const LoopHead& loop);

    // at most kMaxRanges: the ranges next to each other joined, then - past
    // it - bounds of several of them
    void fit(const alg::Facts* floors);

    static constexpr usize kMaxRanges = 64;
    // c, known to hold, bounds something a place may be made of: worth
    // keeping as a condition (assume keeps no other)
    static bool says_something(Value c);
    // when with c - at most kMaxConditions, or most, the last given kept; of (what a
    // place is made of, a bit each: assume): of those about it the last, before the others
    static alg::Facts with_condition(const alg::Facts& when, Value c, u32 most = 0, u64 of = 0);

private:
    // add, the range's state said
    void put(const LiveRange& r);
    std::vector<LiveRange> ranges_;
    std::vector<Value> left_;  // (meets: what its w leaves of each range)
};

// The same as LoopHead::bound for a raw loop, a LABEL's (line) whose lines may
// change what e says: with nothing known of what holds in it.
LiveRange raw_loop_bound(const LiveRange& r, const EffectSummary& e, Value line);

// every byte of x, wherever it is read, is one of r's, wherever that is read
// (floors: known here, or nullptr)
bool covers(const LiveRange& r, const LiveRange& x, const alg::Facts* floors);

// the conditions both have
alg::Facts common_conditions(const alg::Facts& a, const alg::Facts& b);

}  // namespace pan::simplify
