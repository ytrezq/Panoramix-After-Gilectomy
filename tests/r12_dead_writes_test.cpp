// Round 12: the writes of memory nothing reads (simplify/live.hpp,
// deadwrites.cpp) - the backward walk alone (drop_dead_writes): what it drops,
// what it must keep, each checked by running the trace before and after on
// random worlds; then random traces, the same way.
#include "r8_support.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <tuple>

#include "algebra/compare.hpp"
#include "algebra/facts.hpp"
#include "mem/why.hpp"
#include "output/print.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"
#include "simplify/live.hpp"

using namespace pan;
using namespace r8;

namespace {

// the exact walk (deadwrites.cpp: the one after the rounds), for a scope;
// fresh: the memory zeroes where the trace starts, as at a function's
struct Exact {
    explicit Exact(bool fresh = false) {
        simplify::run_flags().exact_writes = true;
        simplify::run_flags().fresh = fresh;
    }
    ~Exact() { simplify::run_flags().exact_writes = simplify::run_flags().fresh = false; }
    Exact(const Exact&) = delete;
    Exact& operator=(const Exact&) = delete;
};

// that walk on the trace (after nothing: no floor before it), checked by
// execution
Value walked(Value t, bool fresh = false) {
    Vars vars(t);
    const Exact exact(fresh);
    const Value u = simplify::drop_dead_writes(t, alg::Facts{}, 0);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
Value walked(const std::string& text, bool fresh = false) { return walked(V(text), fresh); }

// The walks: the exact one, the same with nothing to spend on its loops (their
// heads bounds of what their lines read), and the rounds' quick one.
struct Walk {
    const char* name;
    bool exact;
    i64 lines;
};
std::vector<Walk> walks() { return {{"exact", true, -1}, {"exact, no line to walk again", true, 0}, {"quick", false, -1}}; }
Value dropped(Value t, const Walk& w, bool fresh = false) {
    Vars vars(t);
    const Exact exact(fresh);
    simplify::run_flags().exact_writes = w.exact;
    return simplify::drop_dead_writes(t, alg::Facts{}, 0, w.lines);
}

// the writes of memory of a trace, its nested lists' with them
void writes_of(Value t, std::vector<Value>& out) {
    if (!t.is_list()) return;
    for (Value l : t.args()) {
        if (l.is(Op::SETMEM, 2)) out.push_back(l);
        if (!l.is_expr()) continue;
        for (Value a : l.args())
            if (a.is_trace()) writes_of(a, out);
    }
}
usize writes(Value t) {
    std::vector<Value> w;
    writes_of(t, w);
    return w.size();
}
// a write at the place `range` is left in the trace
bool writes_at(Value t, const char* range) {
    std::vector<Value> w;
    writes_of(t, w);
    const Value r = V(range);
    return std::any_of(w.begin(), w.end(), [&](Value l) { return l[0] == r; });
}

// a write of the bytes v is left in the trace
bool writes_of_value(Value t, Value v) {
    std::vector<Value> w;
    writes_of(t, w);
    return std::any_of(w.begin(), w.end(), [&](Value l) { return l[1] == v; });
}

// the free pointer at 128, `lines`
std::string with_pointer(const std::string& lines) { return "{(setmem (range 64 32) (sized 32 128)) " + lines + "}"; }

}  // namespace

// ---- a line that writes what a range reads ----------------------------------------------------------

TEST_CASE("r12 dead writes: a word a later range reads, written: the range with the value") {
    Fixture fx;
    {
        // the bytes a call returned, copied to a buffer - its length's word,
        // then the bytes - and read through the word: `mem[p + 32 len mem[p]]`
        // is all written, once the length written is read as the size
        const Value u = walked(with_pointer(
            "(setvar tmp1 (mem (range 64 32)))"
            " (setmem (range tmp1 32) (sized 32 7)) (setmem (range (add 32 tmp1) 32) (sized 32 8))"
            " (call 1 gas 0xdead 0 (sized 4 1) None)"
            " (setmem (range (add 96 tmp1) 32) (sized 32 (returndatasize 1)))"
            " (setmem (range (add 128 tmp1) (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
            " (revert (mem (range (add 128 tmp1) (mem (range (add 96 tmp1) 32)))))"));
        CHECK_MESSAGE(!writes_at(u, "(range tmp1 32)"), dump_trace(u));
        CHECK_MESSAGE(!writes_at(u, "(range (add 32 tmp1) 32)"), dump_trace(u));
        CHECK_MESSAGE(writes_at(u, "(range (add 96 tmp1) 32)"), dump_trace(u));
    }
    {
        // the word a pointer is kept in, moved: what is read through it past
        // the move is past the buffer written before it
        const Value u = walked(with_pointer(
            "(setvar tmp1 (mem (range 64 32)))"
            " (setmem (range tmp1 32) (sized 32 (calldataload 4)))"
            " (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 36)))"
            " (setmem (range 64 32) (sized 32 (add 64 tmp1)))"
            " (setmem (range (mem (range 64 32)) 32) (sized 32 5))"
            " (return (mem (range (mem (range 64 32)) 64)))"));
        CHECK_MESSAGE(!writes_at(u, "(range tmp1 32)"), dump_trace(u));
        CHECK_MESSAGE(!writes_at(u, "(range (add 32 tmp1) 32)"), dump_trace(u));
        CHECK_MESSAGE(writes_at(u, "(range 64 32)"), dump_trace(u));
    }
    {
        // a part of the word written: the range reads that part
        const Value u = walked("{(setmem (range 256 32) (sized 32 1)) (setmem (range 352 32) (sized 32 2))"
                               " (setmem (range 0 32) (sized 32 (and 0xff (calldataload 4))))"
                               " (return (mem (range (add 512 (mem (range 31 1))) 32)))}");
        CHECK_MESSAGE(writes(u) == 1, dump_trace(u));
    }
    {
        // (the range's own word still read from before: `mem[q]` read past a
        // write that may be there - what is kept is what it may be)
        const Value u = walked("{(setmem (range 0 32) (sized 32 160)) (setmem (range 160 32) (sized 32 9))"
                               " (setmem (range (and 0x20 (calldataload 4)) 32) (sized 32 192))"
                               " (setmem (range 192 32) (sized 32 (calldataload 36)))"
                               " (return (mem (range (mem (range 0 32)) 32)))}");
        CHECK_MESSAGE(writes(u) == 4, dump_trace(u));
    }
}

TEST_CASE("r12 dead writes: a range a line moves in a way not known: from the least it may start at") {
    Fixture fx;
    {
        // what a call returns sizes a buffer: what is read past it is at or
        // past where it starts, whatever its size - the scratch words and the
        // pointer's word aren't read
        const Value u = walked(with_pointer(
            "(setmem (range 0 32) (sized 32 (calldataload 4))) (setmem (range 32 32) (sized 32 3))"
            " (setvar tmp1 (mem (range 64 32)))"
            " (call 1 gas 0xdead 0 (sized 4 1) None)"
            " (setmem (range (add tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1)))) 32) (sized 32 6))"
            " (if (calldataload 36) {(setmem (range (add 32 tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1)))) 32) (sized 32 4))} {})"
            " (return (mem (range (add tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1)))) 64)))"));
        CHECK_MESSAGE(!writes_at(u, "(range 0 32)"), dump_trace(u));
        CHECK_MESSAGE(!writes_at(u, "(range 32 32)"), dump_trace(u));
        CHECK_MESSAGE(writes_at(u, "(range 64 32)"), dump_trace(u));
    }
    {
        // - and the buffer before it is where the size, tested past the call,
        // says how long that one is
        const char* call = "(call 1 gas 0xdead 0 (sized 4 1) None)"
                           " (setmem (range tmp1 (min 32 (returndatasize 1))) (returndata_bytes 1 0 (min 32 (returndatasize 1))))";
        const char* after = " (if (calldataload 36) {(setmem (range (add tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1)))) 32) (sized 32 4))} {})"
                            " (return (mem (range (add tmp1 (mask_shl 251 5 0 (add 31 (returndatasize 1)))) 32)))";
        const std::string before = "(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 0x1234)) ";
        const Value u = walked(with_pointer(before + call + " (require (ge (returndatasize 1) 32) None)" + after));
        CHECK_MESSAGE(!writes_at(u, "(range tmp1 32)"), dump_trace(u));
        CHECK_MESSAGE(!writes_at(u, "(range tmp1 (min 32 (returndatasize 1)))"), dump_trace(u));
        // (no test: a call that returns nothing leaves the word where the
        // next buffer starts)
        const Value w = walked(with_pointer(before + call + after));
        CHECK_MESSAGE(writes_at(w, "(range tmp1 32)"), dump_trace(w));
    }
    {
        // (a start with a word taken away: at least nothing: all of it)
        const Value u = walked("{(setmem (range 0 32) (sized 32 1)) (setmem (range 224 32) (sized 32 2))"
                               " (setmem (range 512 32) (sized 32 3)) (call 1 gas 0xdead 0 (sized 4 1) None)"
                               " (return (mem (range (add 512 (mul -1 (min 512 (mul 8 (returndatasize 1))))) 32)))}");
        CHECK_MESSAGE(writes(u) == 3, dump_trace(u));
    }
}

// A read at a place nothing is known of may be anywhere - but not of what a
// write covers on the way to it (live.hpp LiveRange::but).
TEST_CASE("r12 dead writes: what is written again before a read that may be anywhere isn't read") {
    Fixture fx;
    const std::string anywhere = "(mem (range (calldataload 36) 32))";
    {
        const Value u = walked("{(setmem (range 64 32) (sized 32 128)) (setmem (range 0 32) (sized 32 7))"
                               " (setmem (range 64 32) (sized 32 (calldataload 4))) (return " + anywhere + ")}");
        CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
        CHECK_MESSAGE(writes_at(u, "(range 0 32)"), dump_trace(u));
        CHECK_MESSAGE(!writes_of_value(u, V("(sized 32 128)")), dump_trace(u));
    }
    {
        // a part of it alone
        const Value u = walked("{(setmem (range 64 32) (sized 32 128)) (setmem (range 64 28) (sized 28 1)) (return " + anywhere + ")}");
        CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
        // the two parts of it, 4 bytes and the rest
        const Value w = walked("{(setmem (range 64 32) (sized 32 128)) (setmem (range 64 4) (sized 4 1))"
                               " (setmem (range 68 32) (sized 32 2)) (return " + anywhere + ")}");
        CHECK_MESSAGE(writes(w) == 2, dump_trace(w));
    }
    {
        // on one path only: read on the other
        const std::string before = "{(setmem (range 0 32) (sized 32 5)) ";
        const Value u = walked(before + "(if (calldataload 4) {(setmem (range 0 32) (sized 32 6))} {}) (return " + anywhere + ")}");
        CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
        const Value w = walked(before + "(if (calldataload 4) {(setmem (range 0 32) (sized 32 6))} {(setmem (range 0 32) (sized 32 8))})"
                                        " (return " + anywhere + ")}");
        CHECK_MESSAGE(writes(w) == 2, dump_trace(w));
        // the word read itself, past it
        const Value x = walked(before + "(store 256 0 1 (mem (range 0 32))) (setmem (range 0 32) (sized 32 6)) (return " + anywhere + ")}");
        CHECK_MESSAGE(writes(x) == 2, dump_trace(x));
    }
    {
        // in a loop: each iteration writes the scratch word before it reads
        // memory; one that reads first, reads the first iteration's
        auto loop = [&](const std::string& lines) {
            return "{(setmem (range 0 32) (sized 32 5)) (while (lt loop1 (and 3 (calldataload 4))) {" + lines +
                   " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) (stop)}";
        };
        const std::string write = "(setmem (range 0 32) (sized 32 loop1))", read = " (store 256 0 loop1 " + anywhere + ")";
        CHECK(writes(walked(loop(write + read))) == 1);
        CHECK(writes(walked(loop(read + write))) == 2);
    }
}

TEST_CASE("r12 dead writes: a write that goes to the range's end leaves what is before it") {
    Fixture fx;
    // what a call returned from its 37th byte on, copied to 64, then
    // `[0, size + 28)` returned: the words before 64 are read, none from there
    // on - whether 64 is within what is returned isn't known
    auto text = [](const char* from) {
        return std::string("{(setmem (range 0 32) (sized 32 (calldataload 4))) (setmem (range 160 32) (sized 32 9))"
                           " (call 1 gas 0xdead 0 (sized 4 1) None) (setmem (range 32 32) (sized 32 64))"
                           " (setmem (range ") + from + " (add -36 (returndatasize 1))) (returndata_bytes 1 36 (add -36 (returndatasize 1))))"
               " (return (mem (range 0 (add 28 (returndatasize 1)))))}";
    };
    const Value u = walked(text("64"));
    CHECK_MESSAGE(writes(u) == 3, dump_trace(u));
    CHECK_MESSAGE(!writes_at(u, "(range 160 32)"), dump_trace(u));
    // (it ends before the last bytes read)
    const Value w = walked(text("32"));
    CHECK_MESSAGE(writes_at(w, "(range 160 32)"), dump_trace(w));
}

TEST_CASE("r12 dead writes: a range from past a join, within the branch that says what it is") {
    Fixture fx;
    // the bytes a call returned copied to a buffer - the length's word, then
    // as many bytes -, read past the join through its variable and that word:
    // the copy writes all of them, what was at the place before is read by
    // nothing
    auto text = [](const char* length) {
        return with_pointer(std::string("(setvar tmp1 (mem (range 64 32)))"
                            " (setmem (range tmp1 32) (sized 32 (calldataload 36))) (setmem (range (add 32 tmp1) 32) (sized 32 7))"
                            " (setmem (range (add 64 tmp1) 32) (sized 32 8)) (call 1 gas 0xdead 0 (sized 4 1) (mem (range tmp1 32)))"
                            " (if (calldataload 4) {(setvar tmp3 (mem (range 64 32)))"
                            " (setmem (range 64 32) (sized 32 (add 32 tmp3 (mask_shl 251 5 0 (add 31 (returndatasize 1))))))"
                            " (setmem (range tmp3 32) (sized 32 ") + length + "))"
                            " (setmem (range (add 32 tmp3) (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
                            " (setvar tmp2 tmp3)} {(setmem (range 0 32) (sized 32 0)) (setvar tmp2 0)})"
                            " (return (mem (range (add 32 tmp2) (mem (range tmp2 32)))))");
    };
    Value u = walked(text("(returndatasize 1)"));
    CHECK_MESSAGE(writes_at(u, "(range tmp1 32)"), dump_trace(u));  // (the call's own)
    CHECK_MESSAGE(!writes_at(u, "(range (add 32 tmp1) 32)"), dump_trace(u));
    CHECK_MESSAGE(!writes_at(u, "(range (add 64 tmp1) 32)"), dump_trace(u));
    // one word of them, where the length is 32 or more: said of the length's
    // word, whose value the copy's length is
    auto word_of = [&](const char* length, const char* least) {
        std::string t = text(length);
        const std::string whole = " (return (mem (range (add 32 tmp2) (mem (range tmp2 32)))))";
        t.replace(t.find(whole), whole.size(), std::string(" (if (sge (mem (range tmp2 32)) ") + least + ") {(return (mem (range (add 32 tmp2) 32)))} {(revert None)})");
        return t;
    };
    u = walked(word_of("(returndatasize 1)", "32"));
    CHECK_MESSAGE(!writes_at(u, "(range (add 32 tmp1) 32)"), dump_trace(u));
    CHECK_MESSAGE(!writes_at(u, "(range (add 64 tmp1) 32)"), dump_trace(u));
    u = walked(word_of("(returndatasize 1)", "31"));
    CHECK_MESSAGE(writes_at(u, "(range (add 32 tmp1) 32)"), dump_trace(u));
    u = walked(word_of("(and 0xff (calldataload 68))", "32"));
    CHECK_MESSAGE(writes_at(u, "(range (add 32 tmp1) 32)"), dump_trace(u));
    {
        // (a word read into a variable that the place of a word written
        // after it is made of: each said with what was there before it)
        const Value x = walked(with_pointer("(setvar tmp1 (mem (range 64 32))) (setmem (range (add 256 tmp1) 32) (sized 32 (and 0xe0 (calldataload 4))))"
                                            " (setvar tmp2 (mem (range (add 256 tmp1) 32)))"
                                            " (if (calldataload 36) {(setmem (range (add 256 tmp1) 32) (sized 32 64))} {})"
                                            " (setmem (range (add 352 tmp1 tmp2) 32) (sized 32 0)) (setmem (range (add 96 tmp1) 32) (sized 32 5))"
                                            " (return (mem (range (add 256 (mem (range 64 32))) 256)))"));
        CHECK_MESSAGE(!writes_at(x, "(range (add 96 tmp1) 32)"), dump_trace(x));
        const Value y = walked("{(setvar tmp1 (add 128 (and 0x7f (calldataload 4)))) (setvar tmp2 (mem (range (add 256 tmp1) 32)))"
                               " (setmem (range (add 347 tmp1 tmp2) 32) (sized 32 0)) (setmem (range (add 96 tmp1) 32) (sized 32 5))"
                               " (return (mem (range (add 64 tmp1) 64)))}");
        CHECK_MESSAGE(writes_at(y, "(range (add 96 tmp1) 32)"), dump_trace(y));
    }
    // (a length that may be more than what is copied)
    const Value w = walked(text("(and 0xff (calldataload 68))"));
    CHECK_MESSAGE(writes_at(w, "(range (add 32 tmp1) 32)"), dump_trace(w));
    CHECK_MESSAGE(writes_at(w, "(range (add 64 tmp1) 32)"), dump_trace(w));
}

TEST_CASE("r12 dead writes: a word nothing wrote is zero: no byte after it is read") {
    Fixture fx;
    // what a call returned, or the empty bytes - the word at 96, never
    // written - where it returned nothing: `p = 96` on that path, the bytes
    // past p as many as the word at p says. The buffer of the call before it
    // is read on neither
    auto text = [](const char* before) {
        return with_pointer(std::string("(setvar tmp1 (mem (range 64 32))) ") + before +
                            " (setmem (range tmp1 32) (sized 32 5)) (setmem (range (add 32 tmp1) 32) (sized 32 6))"
                            " (call 1 gas 0xdead 0 (sized 4 1) (mem (range tmp1 64)))"
                            " (setmem (range tmp1 32) (sized 32 7))"
                            " (if (iszero (returndatasize 1)) {(setvar tmp2 96)}"
                            " {(setvar tmp3 (mem (range 64 32)))"
                            " (setmem (range 64 32) (sized 32 (add 32 tmp3 (mask_shl 251 5 0 (add 31 (returndatasize 1))))))"
                            " (setmem (range tmp3 32) (sized 32 (returndatasize 1)))"
                            " (setmem (range (add 32 tmp3) (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
                            " (setvar tmp2 tmp3)})"
                            " (return (mem (range (add 32 tmp2) (mem (range tmp2 32)))))");
    };
    auto sevens = [](Value u) {
        std::vector<Value> w;
        writes_of(u, w);
        return std::count_if(w.begin(), w.end(), [](Value l) { return l[1] == V("(sized 32 7)"); });
    };
    Value u = walked(text(""), true);
    CHECK_MESSAGE(sevens(u) == 0, dump_trace(u));
    CHECK_MESSAGE(writes_at(u, "(range tmp1 32)"), dump_trace(u));  // (the call's own)
    // (the length tested, past the join: on the path of the empty bytes it
    // is 0, the test fails - what is read past it isn't read there)
    auto tested = [](const char* test) {
        return with_pointer(std::string("(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 7))"
                            " (call 1 gas 0xdead 0 (sized 4 1) None)"
                            " (if (iszero (returndatasize 1)) {(setvar tmp2 96)} {(setvar tmp2 192)"
                            " (setmem (range 192 32) (sized 32 (returndatasize 1))) (setmem (range 224 64) (returndata_bytes 1 0 64))}) ") +
                            test + " (return (mem (range (add 32 tmp2) 32)))");
    };
    u = walked(tested("(require (ge (mem (range tmp2 32)) 32) None)"), true);
    CHECK_MESSAGE(sevens(u) == 0, dump_trace(u));
    u = walked(tested("(if (iszero (returndatasize 1)) {(stop)} {})"), false);
    CHECK_MESSAGE(sevens(u) == 0, dump_trace(u));
    u = walked(tested(""), true);
    CHECK_MESSAGE(sevens(u) == 1, dump_trace(u));
    // (written before: not zero)
    u = walked(text("(setmem (range 96 32) (sized 32 (and 0xff (calldataload 4))))"), true);
    CHECK_MESSAGE(sevens(u) == 1, dump_trace(u));
    // (a write that may be there, on one path)
    u = walked(text("(if (calldataload 4) {(setmem (range (and 0x60 (calldataload 36)) 32) (sized 32 3))} {})"), true);
    CHECK_MESSAGE(sevens(u) == 1, dump_trace(u));
    // (memory that isn't zeroes where the trace starts: an internal function's)
    u = walked(text(""), false);
    CHECK_MESSAGE(sevens(u) == 1, dump_trace(u));
    // past a loop that writes at more places than its summary lists: each of
    // its lines is asked
    std::string many;
    for (int k = 0; k < 40; ++k)
        many += "(setmem (range (add " + std::to_string(1024 + 64 * k) + " (mem (range 64 32)) (mul 32 loop1)) 32) (sized 32 loop1)) ";
    auto looped = [&](const std::string& last) {
        return "(while (lt loop1 3) {" + many + last + "(continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])";
    };
    u = walked(text(looped("").c_str()), true);
    CHECK_MESSAGE(sevens(u) == 0, dump_trace(u));
    u = walked(text(looped("(setmem (range 96 32) (sized 32 loop1)) ").c_str()), true);
    CHECK_MESSAGE(sevens(u) == 1, dump_trace(u));
}

TEST_CASE("r12 dead writes: a line that reads more places than its summary lists") {
    Fixture fx;
    // 40 words of memory in one return: past effects.hpp's kMaxPlaces
    std::string text = "{";
    for (int i = 0; i < 40; ++i)
        text += "(setmem (range " + std::to_string(1024 + 64 * i) + " 32) (sized 32 " + std::to_string(i + 1) + ")) ";
    text += "(setmem (range 0 32) (sized 32 77)) (setmem (range 1056 32) (sized 32 78)) (return (data";
    for (int i = 0; i < 40; ++i) text += " (mem (range " + std::to_string(1024 + 64 * i) + " 32))";
    text += "))}";
    const Value u = walked(text);
    CHECK_MESSAGE(writes(u) == 40, dump_trace(u));
    CHECK(!writes_at(u, "(range 0 32)"));
    CHECK(!writes_at(u, "(range 1056 32)"));
}

// ---- the tests on the way ----------------------------------------------------------------------------

TEST_CASE("r12 dead writes: read on one side of a test only") {
    Fixture fx;
    {
        // the word past `n` bytes, where n is at least 32: not the word at
        // the buffer's start
        const std::string n = "(mask_shl 8 0 0 (calldataload 4))";
        const std::string head = "{(setmem (range 256 32) (sized 32 1))";
        const std::string tail = " (return (mem (range (add 256 " + n + ") 32)))}";
        const Value u = walked(head + " (if (lt " + n + " 32) {(revert None)} {})" + tail);
        CHECK_MESSAGE(writes(u) == 0, dump_trace(u));
        const Value v = walked(head + " (require (ge " + n + " 32) None)" + tail);
        CHECK_MESSAGE(writes(v) == 0, dump_trace(v));
        const Value w = walked(head + tail);
        CHECK_MESSAGE(writes(w) == 1, dump_trace(w));
        // (a test of something else: as it was)
        const Value x = walked(head + " (if (lt (calldataload 36) 32) {(revert None)} {})" + tail);
        CHECK_MESSAGE(writes(x) == 1, dump_trace(x));
        // (the test before the variable is set again: of its old value)
        const Value y = walked("{(setvar tmp1 (and 0xff (calldataload 4))) (setmem (range 256 32) (sized 32 1))"
                               " (if (lt tmp1 32) {(revert None)} {}) (setvar tmp1 (and 0xff (calldataload 36)))"
                               " (return (mem (range (add 256 tmp1) 32)))}");
        CHECK_MESSAGE(writes(y) == 1, dump_trace(y));
    }
    {
        // (both sides read it: each side's test says nothing any more)
        const Value u = walked("{(setvar tmp1 (and 0xff (calldataload 4))) (setmem (range 256 32) (sized 32 1))"
                               " (if (lt tmp1 32) {(return (mem (range (add 256 tmp1) 32)))} {})"
                               " (return (mem (range (add 256 tmp1) 32)))}");
        CHECK_MESSAGE(writes(u) == 1, dump_trace(u));
    }
}

// ---- loops ---------------------------------------------------------------------------------------------

TEST_CASE("r12 dead writes: what an iteration reads after it wrote it isn't live at its head") {
    Fixture fx;
    // a call's buffer at the pointer, made and read by every iteration; what
    // was written at the pointer before the loop is read by nothing
    const std::string body =
        "(setvar tmp2 (mem (range 64 32))) (setmem (range tmp2 32) (sized 32 loop1))"
        " (setmem (range (add 32 tmp2) 32) (sized 32 (calldataload 36)))"
        " (call 1 gas 0xdead 0 None (mem (range tmp2 64)))"
        " (setmem (range 64 32) (sized 32 (add 64 tmp2)))";
    const std::string next = " (continue loopid1 [(setvar loop1 (add 1 loop1))])";
    auto loop = [&](const std::string& in, const std::string& after) {
        return with_pointer("(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 99))"
                            " (setmem (range 0 32) (sized 32 98))"
                            " (while (lt loop1 (and 3 (calldataload 4))) {" + in + "} loopid1 [(setvar loop1 0)]) " + after);
    };
    {
        const Value u = walked(loop(body + next, "(stop)"));
        CHECK_MESSAGE(!writes_at(u, "(range tmp1 32)"), dump_trace(u));
        CHECK_MESSAGE(!writes_at(u, "(range 0 32)"), dump_trace(u));
        CHECK_MESSAGE(writes_at(u, "(range tmp2 32)"), dump_trace(u));
        CHECK_MESSAGE(writes_at(u, "(range (add 32 tmp2) 32)"), dump_trace(u));
    }
    {
        // (read by the first iteration before it writes: live before the loop)
        const Value u = walked(loop("(log0 (mem (range (mem (range 64 32)) 32))) " + body + next, "(stop)"));
        CHECK_MESSAGE(writes_at(u, "(range tmp1 32)"), dump_trace(u));
    }
    {
        // (read after the loop, which may not run at all)
        const Value u = walked(loop(body + next, "(return (mem (range tmp1 32)))"));
        CHECK_MESSAGE(writes_at(u, "(range tmp1 32)"), dump_trace(u));
    }
    {
        // (what the last iteration wrote, read by the next)
        const Value u = walked("{(setmem (range 0 32) (sized 32 1))"
                               " (while (lt loop1 (and 3 (calldataload 4))) {(setvar tmp1 (mem (range 0 32)))"
                               " (store 256 0 loop1 tmp1) (setmem (range 0 32) (sized 32 (add 5 loop1)))"
                               " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) (stop)}");
        CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
    }
    {
        // (a BREAK: read by what follows the loop, not by the next iteration)
        const Value u = walked("{(setmem (range 0 32) (sized 32 1))"
                               " (while (lt loop1 4) {(if (lt (and 7 (calldataload 4)) loop1)"
                               " {(setmem (range 0 32) (sized 32 (add 7 loop1))) (break loopid1)} {})"
                               " (setmem (range 32 32) (sized 32 loop1))"
                               " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])"
                               " (return (mem (range 0 32)))}");
        CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
        CHECK_MESSAGE(!writes_at(u, "(range 32 32)"), dump_trace(u));
    }
    {
        // (an outer loop's next iteration reads what the inner one wrote)
        const Value u = walked("{(setmem (range 0 32) (sized 32 1))"
                               " (while (lt loop1 3) {(store 256 0 loop1 (mem (range 0 32)))"
                               " (while (lt loop2 (and 3 (calldataload 4))) {(setmem (range 0 32) (sized 32 (add 9 loop2)))"
                               " (setmem (range 32 32) (sized 32 loop2))"
                               " (continue loopid2 [(setvar loop2 (add 1 loop2))])} loopid2 [(setvar loop2 0)])"
                               " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) (stop)}");
        CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
        CHECK_MESSAGE(!writes_at(u, "(range 32 32)"), dump_trace(u));
    }
}

TEST_CASE("r12 dead writes: an inner loop that goes on with the outer one") {
    Fixture fx;
    // what the inner loop wrote is read by the outer one's next iteration,
    // reached from inside the inner loop - though every path past the inner
    // loop writes it again first
    const Value t = V("{(setmem (range 0 32) (sized 32 1))"
                      " (while (lt loop1 3) {(store 256 0 loop1 (mem (range 0 32)))"
                      " (while (lt loop2 5) {(if (lt loop2 (and 3 (calldataload 4)))"
                      " {(setmem (range 0 32) (sized 32 (add 9 loop2))) (continue loopid2 [(setvar loop2 (add 1 loop2))])}"
                      " {(continue loopid1 [(setvar loop1 (add 1 loop1))])})} loopid2 [(setvar loop2 0)])"
                      " (setmem (range 0 32) (sized 32 77))"
                      " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) (stop)}");
    for (const Walk& w : walks()) {
        const Value u = dropped(t, w);
        CHECK_MESSAGE(same_runs(t, u), w.name << "\n" << dump_trace(t) << "\n->\n" << dump_trace(u));
        CHECK_MESSAGE(writes(u) == 3, w.name << "\n" << dump_trace(u));
    }
}

TEST_CASE("r12 dead writes: a loop left by a BREAK where its test never changes") {
    Fixture fx;
    // read after the loop, which its one iteration leaves with the test true
    const Value t = V("{(setmem (range 0 32) (sized 32 1)) (setmem (range 32 32) (sized 32 2))"
                      " (while (lt (calldataload 36) (calldataload 68)) {(log0 (mem (range 0 32))) (break loopid1)}"
                      " loopid1 [(setvar loop1 0)]) (return (mem (range 32 32)))}");
    for (const Walk& w : walks()) {
        const Value u = dropped(t, w);
        CHECK_MESSAGE(same_runs(t, u), w.name << "\n" << dump_trace(t) << "\n->\n" << dump_trace(u));
        CHECK_MESSAGE(writes(u) == 2, w.name << "\n" << dump_trace(u));
    }
}

// A loop with no test is left by its BREAKs alone: what follows it isn't read
// at the head of an iteration.
TEST_CASE("r12 dead writes: a loop without a test isn't left at its head") {
    Fixture fx;
    auto loop = [](const std::string& test) {
        return "{(setmem (range 128 32) (sized 32 3)) (setvar tmp2 64) (while " + test +
               " {(setvar tmp2 (add 128 (and 0x20 (calldataload 36)))) (if (ge loop1 (and 3 (calldataload 4))) {(break loopid1)} {}) (setvar tmp2 64)"
               " (setmem (range 64 32) (sized 32 loop1)) (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])"
               " (return (mem (range tmp2 32)))}";
    };
    const Value u = walked(loop("1"));
    CHECK_MESSAGE(!writes_at(u, "(range 64 32)"), dump_trace(u));
    CHECK_MESSAGE(writes_at(u, "(range 128 32)"), dump_trace(u));
    // (left at the head: the variable is what the last iteration set it to)
    const Value w = walked(loop("(lt loop1 2)"));
    CHECK_MESSAGE(writes_at(w, "(range 64 32)"), dump_trace(w));
}

TEST_CASE("r12 dead writes: the words a loop reads one after the other end where its last iteration does") {
    Fixture fx;
    // n words from 160 on, summed; a buffer past them (320 + ...), and the
    // words before them
    auto text = [](const char* bound, const char* read) {
        return std::string("{(setmem (range 128 32) (sized 32 5)) (setmem (range 160 32) (sized 32 1))"
                           " (setmem (range 192 32) (sized 32 2)) (setmem (range 224 32) (sized 32 3))"
                           " (setmem (range 256 32) (sized 32 4)) (setmem (range 288 32) (sized 32 6))"
                           " (while (lt loop1 ") + bound + ") {(store 256 0 loop1 " + read +
               ") (continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))])}"
               " loopid1 [(setvar loop1 0) (setvar loop2 160)]) (stop)}";
    };
    {
        // three words: 160, 192, 224
        const Value u = walked(text("3", "(mem (range (add 160 (mul 32 loop1)) 32))"));
        CHECK_MESSAGE(writes(u) == 3, dump_trace(u));
        CHECK(writes_at(u, "(range 224 32)"));
        // the same through the pointer that moves with the counter
        const Value w = walked(text("3", "(mem (range loop2 32))"));
        CHECK_MESSAGE(writes(w) == 3, dump_trace(w));
    }
    {
        // as many as the calldata says: from the first on
        const Value u = walked(text("(and 7 (calldataload 4))", "(mem (range (add 160 (mul 32 loop1)) 32))"));
        CHECK_MESSAGE(!writes_at(u, "(range 128 32)"), dump_trace(u));
        CHECK_MESSAGE(writes(u) == 5, dump_trace(u));
    }
}

TEST_CASE("r12 dead writes: a copy nothing reads is dropped with what it reads itself") {
    Fixture fx;
    // word by word, source and destination one word apart: each iteration
    // reads what the one before wrote - and nothing else does
    auto text = [](const char* after) {
        return std::string("{(setmem (range 256 32) (sized 32 (calldataload 36)))"
                           " (while (lt loop1 (and 0x7f (calldataload 4)))"
                           " {(setmem (range (add 288 loop1) 32) (mem (range (add 256 loop1) 32)))"
                           " (continue loopid1 [(setvar loop1 (add 32 loop1))])} loopid1 [(setvar loop1 0)]) ") + after + "}";
    };
    const Value u = walked(text("(stop)"));
    CHECK_MESSAGE(writes(u) == 0, dump_trace(u));
    const Value w = walked(text("(return (mem (range 320 32)))"));
    CHECK_MESSAGE(writes(w) == 2, dump_trace(w));
}

// ---- what reads all of it ------------------------------------------------------------------------------

// A variable that no line that stays reads: what it is set to is read by
// nothing, whatever the trace does with it (live.hpp LiveNames).
TEST_CASE("r12 dead writes: what is read into a variable for a dropped write alone isn't read") {
    Fixture fx;
    // the free pointer moved, read, moved: all of it at once
    const std::string moves = "(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp1)))"
                              " (setvar tmp2 (mem (range 64 32))) (setvar tmp3 (add 64 tmp2))"
                              " (setmem (range 64 32) (sized 32 tmp3)) ";
    Value u = walked(with_pointer(moves + "(return (sized 32 (calldataload 4)))"));
    CHECK_MESSAGE(writes(u) == 0, dump_trace(u));
    // (one of them read by a line that stays: what it is made of too)
    u = walked(with_pointer(moves + "(store 256 0 1 tmp3) (return (sized 32 (calldataload 4)))"));
    CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
    u = walked(with_pointer(moves + "(if tmp1 {(return (sized 32 1))} {(return (sized 32 2))})"));
    CHECK_MESSAGE(writes(u) == 1, dump_trace(u));
    // (one set again before it is read)
    u = walked(with_pointer(moves + "(setvar tmp3 (calldataload 36)) (store 256 0 1 tmp3) (return (sized 32 1))"));
    CHECK_MESSAGE(writes(u) == 0, dump_trace(u));
    // a loop's: the word is read by its own moves, one variable on each path
    auto loop = [](const std::string& next, const std::string& start, const std::string& after) {
        return with_pointer("(while (lt loop1 (mask_shl 3 0 0 (calldataload 4))) {(setvar tmp1 (mem (range 64 32)))"
                            " (if (calldataload 36) {(setmem (range 64 32) (sized 32 (add 64 tmp1)))}"
                            " {(setmem (range 64 32) (sized 32 (add 96 tmp1)))})"
                            " (continue loopid1 [(setvar loop1 (add 1 loop1))" + next + "])} loopid1 [(setvar loop1 0)" + start +
                            "]) " + after);
    };
    u = walked(loop("", "", "(return (sized 32 1))"));
    CHECK_MESSAGE(writes(u) == 0, dump_trace(u));
    // (read after the loop - or carried by a variable of the loop alone, which
    // the text shows; through others from one iteration to the next)
    u = walked(loop(" (setvar loop2 tmp1)", " (setvar loop2 (mem (range 64 32)))", "(return (sized 32 1))"));
    CHECK_MESSAGE(writes(u) == 3, dump_trace(u));
    u = walked(loop(" (setvar loop2 tmp1)", " (setvar loop2 0)", "(store 256 0 1 loop2) (return (sized 32 1))"));
    CHECK_MESSAGE(writes(u) == 3, dump_trace(u));
    u = walked(loop(" (setvar loop2 loop3) (setvar loop3 loop4) (setvar loop4 tmp1)",
                    " (setvar loop2 0) (setvar loop3 0) (setvar loop4 0)", "(store 256 0 1 loop2) (return (sized 32 1))"));
    CHECK_MESSAGE(writes(u) == 3, dump_trace(u));
}

TEST_CASE("r12 dead writes: a caller, a raw loop's lines, msize") {
    Fixture fx;
    const Exact exact;
    {
        // LEAVE: the caller goes on with the memory - but the words written
        // again before it
        const Value t = V("{(setmem (range 0 32) (sized 32 1)) (setmem (range 0 32) (sized 32 2))"
                          " (setmem (range 512 32) (sized 32 3)) (leave [])}");
        const Value u = simplify::drop_dead_writes(t, alg::Facts{}, 0);
        CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
    }
    {
        // a raw loop (LABEL, GOTO): what its lines read, whatever the order
        const Value u = walked("{(setmem (range 0 32) (sized 32 1)) (setmem (range 32 32) (sized 32 2))"
                               " (label loopid1 [(setvar loop1 0)])"
                               " (if (lt loop1 3) {(store 256 0 loop1 (mem (range 0 32)))"
                               " (setmem (range 0 32) (sized 32 (add 4 loop1))) (goto loopid1 [(setvar loop1 (add 1 loop1))])}"
                               " {(stop)})}");
        CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
        CHECK_MESSAGE(!writes_at(u, "(range 32 32)"), dump_trace(u));
    }
    {
        // msize read after it: the write moves it, unless it ends in the
        // memory that is there anyway
        const Value t = V("{(setmem (range 0 32) (sized 32 1)) (setmem (range 512 32) (sized 32 2)) (return (sized 32 msize))}");
        simplify::run_flags().msize = true;
        const Value u = simplify::drop_dead_writes(t, alg::Facts{}, 96);
        simplify::run_flags().msize = false;
        CHECK_MESSAGE(writes(u) == 1, dump_trace(u));
        CHECK(writes_at(u, "(range 512 32)"));
    }
}

// ---- the rounds after ------------------------------------------------------------------------------------

// The free pointer moved twice: the first write of its word is dead, and went
// before the second was told apart from the places through the variables - a
// variable of a place past the first buffer (tmp2 = tmp1 + 100) read as the
// word again (mem[64] + 100) up to the second write, and as nothing past it.
TEST_CASE("r12 dead writes: a place from another variable stays one past a write of the word") {
    Fixture fx;
    {
        // cleanup_vars alone: tmp2's value is tmp1's place plus 100 past the
        // write (vars.cpp Entry::from)
        const Value t = V("{(setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 68))"
                          " (setvar tmp2 (add 100 tmp1)) (setmem (range 64 32) (sized 32 (add 164 tmp1)))"
                          " (setmem (range tmp2 32) (sized 32 (calldataload 4))) (return (mem (range tmp1 164)))}");
        Vars vars(t);
        const Value u = simplify::cleanup_vars(t);
        CHECK_MESSAGE(writes_at(u, "(range (add 100 tmp1) 32)"), dump_trace(u));
        CHECK(same_runs(t, u));
        // (not where the first variable is set again between)
        const Value w = V("{(setvar tmp1 (mem (range 64 32))) (setvar tmp2 (add 100 tmp1))"
                          " (setmem (range 64 32) (sized 32 (add 164 tmp1))) (setvar tmp1 (mem (range 64 32)))"
                          " (setmem (range tmp2 32) (sized 32 (calldataload 4))) (return (mem (range tmp1 32)))}");
        Vars vars2(w);
        const Value x = simplify::cleanup_vars(w);
        CHECK_MESSAGE(writes_at(x, "(range tmp2 32)"), dump_trace(x));
        CHECK(same_runs(w, x));
        // (nor where it is before the write, while the word still says the value)
        const Value y = V("{(setvar tmp1 (mem (range 64 32))) (setvar tmp2 (add 100 tmp1))"
                          " (setvar tmp1 (add 512 (and 0xe0 (calldataload 36)))) (setmem (range tmp1 32) (sized 32 9))"
                          " (setmem (range 64 32) (sized 32 (add 164 (mem (range 64 32)))))"
                          " (setmem (range tmp2 32) (sized 32 (calldataload 4)))"
                          " (return (mem (range (add -64 (mem (range 64 32))) 32)))}");
        Vars vars3(y);
        const Value z = simplify::cleanup_vars(y);
        CHECK_MESSAGE(writes_at(z, "(range tmp2 32)"), dump_trace(z));
        CHECK(same_runs(y, z));
    }
    {
        // the whole simplifier: a buffer's length, written through the first
        // pointer, known where the bytes are read
        const Value u = whole("{(setmem (range 64 32) (sized 32 128)) (if (calldataload 4) {(setmem (range 64 32) (sized 32 288))} {})"
                              " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 64))"
                              " (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 36)))"
                              " (setmem (range (add 64 tmp1) 32) (sized 32 (calldataload 68)))"
                              " (setmem (range 64 32) (sized 32 (add 96 (mem (range 64 32)))))"
                              " (setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp2)))"
                              " (setmem (range tmp2 32) (sized 32 32)) (setmem (range (add 32 tmp2) 32) (sized 32 7))"
                              " (if (calldataload 100) {(return (mem (range tmp2 64)))} {})"
                              " (return (mem (range (add 32 tmp1) (mem (range tmp1 32)))))}");
        const Value r = last(u);
        REQUIRE(r.is(Op::RETURN));
        CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
        CHECK_MESSAGE(count_op(u, Op::SETMEM) == 0, dump_trace(u));
    }
}

// With the dead writes gone the naming (name_values) meets lines that stood
// apart: what it leaves of the names.
TEST_CASE("r12 dead writes: a name set once to another is that one, whatever sets it is counted") {
    Fixture fx;
    auto merged = [](const char* text, bool run = true) {
        const Value t = V(text), u = simplify::merge_copies(t);
        if (run) CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    // the sum tmp2 was set to, named for the line before it
    const Value u = merged("{(setvar tmp1 (add 7 (calldataload 4))) (if (lt tmp1 9) {(revert None)} {})"
                           " (setvar tmp2 tmp1) (store 256 0 2 tmp2) (return (sized 32 (add 5 tmp2)))}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
    // not where another line sets it too: the result of an internal
    // function on one path, the copy on the other
    for (const char* t : {"{(setvar tmp1 (calldataload 4)) (if (calldataload 36) {(internal 100 [3] [tmp2])} {(setvar tmp2 tmp1)})"
                          " (return (sized 32 tmp2))}",
                          "{(setvar tmp1 (calldataload 4)) (if (calldataload 36) {(internal 100 [3] [tmp2])}"
                          " {(if (calldataload 68) {(setvar tmp2 tmp1)} {(setvar tmp2 tmp1)})}) (return (sized 32 tmp2))}"}) {
        const Value w = merged(t, false);
        CHECK_MESSAGE(w == V(t), dump_trace(w));
    }
}

TEST_CASE("r12 dead writes: an event's topic is the name a line before gave the word") {
    Fixture fx;
    const std::string p = "(add 512 (mask_shl 8 0 0 (calldataload 4)))", w = "(mem (range " + p + " 32))";
    const Value t = V("{(setmem (range " + p + " 32) (sized 32 (calldataload 36)))"
                      " (store 256 0 (sha3 (data (sized 32 " + w + ") (sized 32 3))) 1)"
                      " (store 256 0 (sha3 (data (sized 32 " + w + ") (sized 32 4))) 2)"
                      " (log2 (data (sized 32 7)) 99 " + w + ") (stop)}");
    Vars vars(t);
    const Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value l = find_line(u, Op::LOG2);
    REQUIRE(l.is(Op::LOG2, 3));
    CHECK_MESSAGE(l[2].is_name(NameKind::TMP), dump_trace(u));
}

// The writes gone that put a text into memory by itself, the text stands in the
// hash of the words it was packed in alone: a value over the edge of two of
// them is one part, the number beside it another (lines.cpp over_edge).
TEST_CASE("r12 dead writes: a value over the edge of two hashed parts is one") {
    Fixture fx;
    auto hashed = [](const std::string& parts) {
        // (as one operand of the hash, or each part one)
        Value made[2];
        for (int k = 0; k < 2; ++k) {
            const Value t = V("{(return (sized 32 (sha3 " + (k ? parts : "(data " + parts + ")") + ")))}");
            const Value u = simplify::postprocess_exps(t);
            CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
            const Value r = find_line(u, Op::RETURN);
            REQUIRE(r.is(Op::RETURN, 1));
            const Value h = r[0][1];
            made[k] = h.size() == 1 ? h[0] : mk(Op::DATA, h.args());
        }
        CHECK(made[0] == made[1]);
        return made[0];
    };
    const std::string x = "(calldataload 4)", whole20 = "(sized 20 (mask_shl 160 0 0 (calldataload 4)))";
    // 15 bytes of text and 20 of an address, as 32 bytes and 3
    const std::string packed = "(sized 32 (or 0x696e746572657374456e61626c65640000000000000000000000000000000000"
                               " (mask_shl 136 24 -24 " + x + "))) ";
    CHECK(hashed(packed + "(sized 3 (mask_shl 24 0 0 " + x + "))") ==
          V("(data (sized 15 0x696e746572657374456e61626c6564) " + whole20 + ")"));
    // a selector, the zeros of the address's word, the address: as 32 bytes and 4
    CHECK(hashed("(sized 32 (or 0x1de45ad100000000000000000000000000000000000000000000000000000000 (mask_shl 128 32 -32 " + x +
                 "))) (sized 4 (mask_shl 32 0 0 " + x + "))") ==
          V("(data (sized 4 0x1de45ad1) (sized 32 (mask_shl 160 0 0 " + x + ")))"));
    // a number before the address and another after it, as 23 bytes and 32
    CHECK(hashed("(sized 23 (or 0x3d602d80600a3d3981f3363d3d373d3d3d363d73000000 (mask_shl 24 136 -136 " + x + ")))"
                 " (sized 32 (or 0x5af43d82803e903d91602b57fd5bf3 (mask_shl 136 0 120 " + x + ")))") ==
          V("(data (sized 20 0x3d602d80600a3d3981f3363d3d373d3d3d363d73) " + whole20 +
            " (sized 15 0x5af43d82803e903d91602b57fd5bf3))"));
    // not another value's bytes, nor the value's with some of it left out, nor
    // where the number has bits in the value's bytes
    for (const std::string& parts :
         {packed + "(sized 3 (mask_shl 24 0 0 (calldataload 36)))", packed + "(sized 2 (mask_shl 16 0 0 " + x + "))",
          "(sized 32 (or 0x696e7465726573740000000000000000000000000000000000000000000000ff (mask_shl 160 24 -24 " + x +
              "))) (sized 3 (mask_shl 24 0 0 " + x + "))"})
        CHECK(hashed(parts) == V("(data " + parts + ")"));
}

// Nor is the text a contract stores printed any more where the code wrote it
// into memory first: the store has it - a number that fills a field of the
// slot, all of its bytes characters (output/lines.cpp text_value, kept_string).
TEST_CASE("r12 dead writes: a text stored, or written without its length, is printed as the text") {
    Fixture fx;
    auto printed = [](const char* t) { return output::print_trace(V(t)); };
    // 'ostiumLP', 'oLP'
    CHECK(printed("{(set (st 64 (sf (sr 7) 192) 64) 0x6f737469756d4c50)}") == "  stor[7].field_192 = 'ostiumLP'\n");
    CHECK(printed("{(set (st 24 (sf (sr 7) 232) 24) 0x6f4c50)}") == "  stor[7].field_232 = 'oLP'\n");
    CHECK(printed("{(set (st 64 (sf (sr 7) 128) 128) 0x6f737469756d4c50)}") == "  uint64(stor[7].field_128) = 'ostiumLP'\n");
    // not where a byte of the field is no character, nor two bytes
    CHECK(printed("{(set (st 64 (sf (sr 7) 192) 64) 0x737469756d4c50)}") == "  stor[7].field_192 = 32497618612210768\n");
    CHECK(printed("{(set (st 16 (sf (sr 7) 240) 16) 0x4c50)}") == "  stor[7].field_240 = 19536\n");
    // two letters written, their length's write gone
    const std::string zeros(60, '0');
    CHECK(printed(("{(setmem (range 160 32) (sized 32 0x4334" + zeros + "))}").c_str()) == "  mem[160] = 'C4', Bytes(30, 0)\n");
    CHECK(printed(("{(setmem (range 160 32) (sized 32 0x6080" + zeros + "))}").c_str()) == "  mem[160] = 0x6080" + zeros + "\n");
    CHECK(printed("{(setmem (range 160 32) (sized 32 7))}") == "  mem[160] = 7\n");
    // five or more; not four: they may be a selector's
    CHECK(printed("{(setmem (range 160 32) (sized 32 0x524f4c4553000000000000000000000000000000000000000000000000000000))}") ==
          "  mem[160] = 'ROLES', Bytes(27, 0)\n");
    CHECK(printed("{(setmem (range 160 32) (sized 32 0x524f4c4500000000000000000000000000000000000000000000000000000000))}") ==
          "  mem[160] = 0x524f4c4500000000000000000000000000000000000000000000000000000000\n");
    // one letter, a digit: not a power of two, nor a byte that is no character
    CHECK(printed(("{(setmem (range 160 32) (sized 32 0x3000" + zeros + "))}").c_str()) == "  mem[160] = '0', Bytes(31, 0)\n");
    CHECK(printed(("{(setmem (range 160 32) (sized 32 0x4000" + zeros + "))}").c_str()) == "  mem[160] = 0x4000" + zeros + "\n");
    CHECK(printed(("{(setmem (range 160 32) (sized 32 0x1900" + zeros + "))}").c_str()) == "  mem[160] = 0x1900" + zeros + "\n");
    // a word of text in a variable: its number
    CHECK(printed("{(setvar tmp1 0x454d412074696d65207370616e206d75737420626520706f7369746976650000)}") ==
          "  _1 = 'EMA time span must be positive' << 16\n");
    CHECK(printed("{(setvar tmp1 0x454d41207363686564756c6520616c726561647920696e697469616c697a6564)}") ==
          "  _1 = 'EMA schedule already initialized'\n");
    CHECK(printed("{(setvar tmp1 0x524f4c4500000000000000000000000000000000000000000000000000000000)}") ==
          "  _1 = 0x524f4c4500000000000000000000000000000000000000000000000000000000\n");
    // the slot whole: the text's bytes at its top, twice their number below
    CHECK(printed("{(set (st 256 (sr 7) 256) 0x4e4f5f55524c000000000000000000000000000000000000000000000000000c)}") ==
          "  stor[7] = 0x4e4f5f55524c000000000000000000000000000000000000000000000000000c  # 'NO_URL'\n");
}

// With the writes between gone, the rounds put a word where the variable that
// holds it was read more often: the naming reads it as that variable again,
// whole or its low bytes (vars.cpp name_here, low_named).
TEST_CASE("r12 dead writes: a word a variable holds is read as the variable, its low bytes too") {
    Fixture fx;
    auto named = [](const std::string& text) {
        const Value t = V(text);
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    // the reads of n bytes of memory left in a trace
    std::function<usize(Value, i64)> slices = [&](Value v, i64 n) -> usize {
        if (!(v.is_expr() || v.is_list())) return 0;
        usize k = v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][1] == Value::small(n);
        for (Value a : v.args()) k += slices(a, n);
        return k;
    };
    const std::string p = "(add 512 (mask_shl 8 0 0 (calldataload 4)))", w = "(mem (range " + p + " 32))",
                      low = "(mem (range (add 524 (mask_shl 8 0 0 (calldataload 4))) 20))";
    const std::string put = "(setmem (range " + p + " 32) (sized 32 (calldataload 36))) (setvar tmp1 " + w + ") ";
    // tested, hashed, passed on, stored
    Value u = named("{" + put + "(if (eq " + low + " caller) {(revert None)} {}) (store 256 0 (sha3 (sized 12 0) " + low +
                    " (sized 32 3)) tmp1) (log1 (data (sized 12 0) " + low + ") 7) (return (data (sized 12 0) " + low + "))}");
    CHECK_MESSAGE(slices(u, 20) == 0, dump_trace(u));
    CHECK_MESSAGE(find_line(u, Op::RETURN) == V("(return (sized 32 (mask_shl 160 0 0 tmp1)))"), dump_trace(u));
    // not past a write that may be over it, nor once the variable is another
    u = named("{" + put + "(setmem (range (add 512 (mask_shl 8 0 0 (calldataload 68))) 32) (sized 32 9)) (store 256 0 1 tmp1)"
              " (return (data (sized 12 0) " + low + "))}");
    CHECK_MESSAGE(slices(u, 20) == 1, dump_trace(u));
    // the end of a value whose first bytes are known
    u = named("{(setmem (range " + p + " 32) (sized 32 (calldataload 36)))"
              " (setvar tmp1 (or (mask_shl 64 0 56 (calldataload 68)) (mem (range (add 537 (mask_shl 8 0 0 (calldataload 4))) 7))))"
              " (store 256 0 1 tmp1) (store 256 0 2 (mem (range (add 542 (mask_shl 8 0 0 (calldataload 4))) 2)))"
              " (return (sized 32 (add 7 (mem (range (add 542 (mask_shl 8 0 0 (calldataload 4))) 2)))))}");
    CHECK_MESSAGE(slices(u, 2) == 0, dump_trace(u));
    // (written whole, zeroes before it: the word cast, past a write through a
    // name of a sum that reads memory - floor.cpp floor_rest)
    u = named("{(setmem (range " + p + " 32) (sized 32 (calldataload 36)))"
              " (setvar tmp1 (or (mask_shl 64 0 56 (calldataload 68)) (mem (range (add 537 (mask_shl 8 0 0 (calldataload 4))) 7))))"
              " (store 256 0 1 tmp1)"
              " (setvar tmp2 (add 576 (mask_shl 8 0 0 (calldataload 4)) (mem (range (add 542 (mask_shl 8 0 0 (calldataload 4))) 2))))"
              " (setmem (range tmp2 32) (sized 32 9)) (store 256 0 2 (mem (range tmp2 32)))"
              " (setmem (range (add 600 (mask_shl 8 0 0 (calldataload 4))) 32)"
              " (data (sized 30 0) (mem (range (add 542 (mask_shl 8 0 0 (calldataload 4))) 2)))) (store 256 0 3 tmp2)"
              " (return (mem (range (add 600 (mask_shl 8 0 0 (calldataload 4))) 32)))}");
    CHECK_MESSAGE(slices(u, 2) == 0, dump_trace(u));
    CHECK_MESSAGE(dump_trace(u).find("(sized 30 0)") == std::string::npos, dump_trace(u));
    // a word at a constant address, in a length of the bytes returned
    u = named("{(setmem (range 96 32) (sized 32 (mask_shl 5 0 0 (calldataload 4)))) (setvar tmp1 (mem (range 96 32)))"
              " (store 256 0 1 tmp1) (store 256 0 2 tmp1)"
              " (return (data (sized 32 1) (mem (range 512 (add 64 (mem (range 96 32)))))))}");
    CHECK_MESSAGE(find_line(u, Op::RETURN) == V("(return (data (sized 32 1) (mem (range 512 (add 64 tmp1)))))"), dump_trace(u));
    // (one of its bytes past the end is no part of it)
    u = named("{(setmem (range " + p + " 32) (sized 32 (calldataload 36)))"
              " (setvar tmp1 (or (mask_shl 64 0 56 (calldataload 68)) (mem (range (add 537 (mask_shl 8 0 0 (calldataload 4))) 7))))"
              " (store 256 0 1 tmp1) (return (sized 32 (add 7 (mem (range (add 543 (mask_shl 8 0 0 (calldataload 4))) 2)))))}");
    CHECK_MESSAGE(slices(u, 2) == 1, dump_trace(u));
    // a line the two branches share stays one, whichever variable holds the
    // word on each
    const std::string ending = "(log1 (data (sized 12 0) " + low + ") 7) (return (data (sized 32 5) " + w + "))";
    u = named("{(setmem (range " + p + " 32) (sized 32 (calldataload 36))) (if (calldataload 68) {(setvar tmp1 " + w +
              ") (store 256 0 1 tmp1) (store 256 0 2 tmp1) " + ending + "} {(setvar tmp2 " + w +
              ") (store 256 0 3 tmp2) (store 256 0 4 tmp2) " + ending + "})}");
    const Value branch = find_line(u, Op::IF);
    REQUIRE(branch.is(Op::IF, 3));
    CHECK_MESSAGE(find_line(branch[1], Op::LOG1) == find_line(branch[2], Op::LOG1), dump_trace(u));
    CHECK_MESSAGE(find_line(branch[1], Op::RETURN) == find_line(branch[2], Op::RETURN), dump_trace(u));
    // (the same variable on both: it stands in them)
    u = named("{(setmem (range " + p + " 32) (sized 32 (calldataload 36))) (setvar tmp1 " + w + ") (store 256 0 1 tmp1)"
              " (if (calldataload 68) {(store 256 0 2 tmp1) " + ending + "} {(store 256 0 3 tmp1) " + ending + "})}");
    CHECK_MESSAGE(slices(u, 20) == 0, dump_trace(u));
    CHECK_MESSAGE(slices(u, 32) == 1, dump_trace(u));
}

// The bytes above the low ones: a selector at the top of the word, a field in
// its middle (vars.cpp Env::slice_of).
TEST_CASE("r12 dead writes: any bytes of a word a variable holds are the variable's") {
    Fixture fx;
    auto named = [](const std::string& text) {
        const Value t = V(text);
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return u;
    };
    const std::string x = "(mask_shl 8 0 0 (calldataload 4))", w = "(mem (range (add 512 " + x + ") 32))";
    const std::string put = "{(setmem (range (add 512 " + x + ") 32) (sized 32 (calldataload 36))) (setvar tmp1 " + w +
                            ") (store 256 0 1 tmp1) (store 256 0 2 tmp1) ";
    Value u = named(put + "(revert (data (sized 4 7) (mem (range (add 512 " + x + ") 4)) (sized 28 0) (sized 32 3)))}");
    CHECK_MESSAGE(find_line(u, Op::REVERT) == V("(revert (data (sized 4 7) (sized 32 (mask_shl 32 224 0 tmp1)) (sized 32 3)))"),
                  dump_trace(u));
    u = named(put + "(store 256 0 3 (mask_shl 32 0 224 (mem (range (add 512 " + x + ") 4)))) (return (sized 32 (add 1 (mem (range (add 520 " +
              x + ") 8)))))}");
    CHECK_MESSAGE(find_line(u, Op::RETURN) == V("(return (sized 32 (add 1 (mask_shl 64 128 -128 tmp1))))"), dump_trace(u));
    CHECK_MESSAGE(dump_trace(u).find("(mask_shl 32 224 0 tmp1)") != std::string::npos, dump_trace(u));
    // not bytes that run past its end
    u = named(put + "(return (sized 32 (add 1 (mem (range (add 540 " + x + ") 8)))))}");
    CHECK_MESSAGE(find_line(u, Op::RETURN) == V("(return (sized 32 (add 1 (mem (range (add 540 " + x + ") 8)))))"), dump_trace(u));
}

// A word read through the free pointer's word, then written again once that
// word has moved, at the place the pointer had: the variable that holds it
// (vars.cpp Env::from, held_word).
TEST_CASE("r12 dead writes: a word held by a variable is written as it past a move of the pointer") {
    Fixture fx;
    auto value = [](const std::string& between) {
        const Value t = V("{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32)))"
                          " (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 4))) (setvar tmp2 (mem (range (add 32 (mem (range 64 32))) 32)))"
                          " (store 256 0 1 tmp2) (setmem (range 64 32) (sized 32 (add 128 tmp1))) " + between +
                          "(setmem (range (add 64 tmp1) 32) (mem (range (add 32 tmp1) 32))) (return (mem (range tmp1 96)))}");
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        std::vector<Value> w;
        writes_of(u, w);
        return w.empty() ? Value() : w.back()[1];
    };
    CHECK(value("") == V("tmp2"));
    // (the word written in between)
    CHECK(value("(setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 36))) ") != V("tmp2"));
}

// A name set to a sum of lengths says nothing to the floors: what a line does
// is decided on the line as it was before its names (vars.cpp seen_line). The
// word at 96 stays its name's past writes through such a name - in a loop
// too -, then one through the free pointer, whose floor they leave alone.
TEST_CASE("r12 dead writes: a write through a sum's name leaves the pointer's floor") {
    Fixture fx;
    std::function<usize(Value, Value)> reads = [&](Value v, Value w) -> usize {
        if (v == w) return 1;
        if (!(v.is_expr() || v.is_list())) return 0;
        usize k = 0;
        for (Value a : v.args()) k += reads(a, w);
        return k;
    };
    auto rounded = [](int k) { return "(mask_shl 251 5 0 (add 31 (returndatasize " + std::to_string(k) + ")))"; };
    const std::string sum = rounded(1) + " " + rounded(2) + " " + rounded(3);
    auto at = [&](int k) { return "(range (add " + std::to_string(416 + k) + " " + sum + ") 32)"; };
    const std::string w = "(mem (range 96 32))";
    const std::string before =
        "{(setmem (range 64 32) (sized 32 (add 128 (and 0xffe0 (calldataload 4))))) (setmem (range 96 32) (sized 32 (calldataload 36)))"
        " (call 1 gas 0xdead 0 (sized 4 1) None) (call 2 gas 0xdead 0 (sized 4 2) None) (call 3 gas 0xdead 0 (sized 4 3) None)"
        " (store 256 0 1 " + w + ") (store 256 0 2 (add 7 " + w + ")) ";
    const std::string writes = "(setmem " + at(0) + " (sized 32 (calldataload 68))) (setmem " + at(32) + " (sized 32 5)) (setmem " + at(64) +
                               " (sized 32 6)) (setmem " + at(96) + " (sized 32 7)) ";
    const std::string after = "(setmem (range (add 32 (mem (range 64 32))) 32) (sized 32 6)) (store 256 0 3 " + w + ") (store 256 0 4 (add 9 " +
                              w + ")) (return (mem (range (add 416 " + sum + ") 128)))}";
    for (const std::string& text :
         {before + writes + after,
          before + "(while (lt loop1 (mask_shl 2 0 0 (calldataload 100))) {" + writes +
              "(continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) " + after}) {
        const Value t = V(text);
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        // (the sum has a name)
        CHECK_MESSAGE(reads(u, V("(add 416 " + sum + ")")) <= 1, dump_trace(u));
        CHECK_MESSAGE(reads(u, V(w)) == 1, dump_trace(u));
    }
}

// A long line reads storage keyed by a word of memory that a variable holds:
// the key as the variable, so that what the line repeats gets names (vars.cpp
// held_words).
TEST_CASE("r12 dead writes: a long line's words as the variables that hold them") {
    Fixture fx;
    const std::string w = "(mem (range (add 512 (mask_shl 8 0 0 (calldataload 4))) 32))";
    auto field = [&](int size, int at) {
        return "(storage " + std::to_string(size) + " " + std::to_string(at) + " (sha3 (sized 32 (mask_shl 160 0 0 " + w + ")) (sized 32 5)))";
    };
    std::string sum;
    for (const int k : {33, 47, 59, 71}) sum += " (div (mul " + std::to_string(k) + " " + field(64, 91) + " " + field(16, 0) + ") " + field(33, 58) + ")";
    const Value t = V("{(setmem (range (add 512 (mask_shl 8 0 0 (calldataload 4))) 32) (sized 32 (calldataload 36))) (setvar tmp1 " + w +
                      ") (store 256 0 1 tmp1) (store 256 0 2 tmp1) (setvar tmp2 (add" + sum + ")) (store 256 0 3 (add 1 " + field(33, 58) +
                      ")) (return (sized 32 tmp2))}");
    Vars vars(t);
    const Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    bool found = false;
    for (Value l : u.args())
        if (l.is(Op::SETVAR, 2) && l[0] == V("tmp2")) {
            found = true;
            CHECK_MESSAGE(!l[1].has_flags(F_MEM), dump_trace(u));
            CHECK_MESSAGE(dump(l).size() < 200, dump_trace(u));
        } else if (l.is(Op::STORE, 4) && l[2] == Value::small(3)) {
            // (a line that isn't long: what the long one named, by its name)
            CHECK_MESSAGE(!l[3].has_flags(F_STORAGE), dump_trace(u));
        }
    CHECK(found);
}

// A wide hash gets its name before the first line that reads it in the block
// that has all those that do - the write of memory that made its name is gone,
// which nothing read (vars.cpp plan_hashes).
TEST_CASE("r12 dead writes: a wide hash is named where all its readers are") {
    Fixture fx;
    std::function<usize(Value, Value)> reads = [&](Value v, Value w) -> usize {
        if (v == w) return 1;
        if (!(v.is_expr() || v.is_list())) return 0;
        usize k = 0;
        for (Value a : v.args()) k += reads(a, w);
        return k;
    };
    const std::string type = "(sized 32 0x23ad11f0a1505378b82984192ad0461e6a012820fc5bf2e4ba16513f8e430552)";
    auto hash = [&](const std::string& word) {
        return "(sha3 " + type + " (sized 32 0x1c0eb4c27d5b523ca136c0b3b83a4dcac8b70225b38be8507ba1a3f2af03cfca) (sized 32 " + word +
               ") (sized 32 (calldataload 36)))";
    };
    auto named = [&](const std::string& text, const std::string& h) {
        const Value t = V(text);
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return std::pair<Value, usize>{u, reads(u, V(h))};
    };
    const std::string h = hash("(calldataload 4)");
    auto slot = [](const std::string& k, int at) { return "(sha3 (sized 32 " + k + ") (sized 32 " + std::to_string(at) + "))"; };
    // read as a mapping's key, by an event, in a return: on either branch
    const std::string branches = "(if (calldataload 100) {(if (storage 256 0 " + slot(h, 23) + ") {(revert None)} {}) (log1 (sized 32 " + h +
                                 ") 7) (stop)} {(store 256 0 " + slot(h, 24) + " 1) (return (sized 32 " + h + "))})";
    auto [u, n] = named("{" + branches + "}", h);
    CHECK_MESSAGE(n == 1, dump_trace(u));
    CHECK_MESSAGE((u.size() == 2 && u[0].is(Op::SETVAR, 2) && u[0][1] == V(h)), dump_trace(u));
    // one line reads it: as it is
    std::tie(u, n) = named("{(store 256 0 " + slot(h, 24) + " 1) (stop)}", h);
    CHECK_MESSAGE((n == 1 && u.size() == 2), dump_trace(u));
    // what it hashes is set in a branch: named there, past that line
    const std::string v = hash("tmp5");
    auto [x, m] = named("{(if (calldataload 100) {(setvar tmp5 (storage 256 0 8)) (store 256 0 8 7) (store 256 0 " + slot(v, 23) +
                            " tmp5) (return (sized 32 " + v + "))} {(return None)})}",
                        v);
    CHECK_MESSAGE((x.size() == 1 && m == 1), dump_trace(x));
}

// A hash of what a line after it changes - a transaction's, of the nonce it
// then moves -, hashed again: the variable that holds it, not the hash of what
// is there by then (vars.cpp unname).
TEST_CASE("r12 dead writes: a hash of what has changed since stays its variable") {
    Fixture fx;
    const std::string h = "(sha3 (sized 32 0x23ad11f0a1505378b82984192ad0461e6a012820fc5bf2e4ba16513f8e430552) (sized 32 (calldataload 4))"
                          " (sized 32 (calldataload 36)) (sized 32 (storage 256 0 5)))";
    const std::string digest = "(sha3 (sized 2 6401) (sized 32 (calldataload 68)) (sized 32 tmp3))";
    for (const std::string& first : {"(store 256 0 8 " + h + ") (setvar tmp3 " + h + ")", "(setvar tmp3 " + h + ") (store 256 0 8 " + h + ")"}) {
        const Value t = V("{" + first + " (store 256 0 5 (add 1 (storage 256 0 5)))"
                          " (if (calldataload 100) {(store 256 0 10 " + digest + ")} {(store 256 0 (sha3 (sized 32 " + digest + ") (sized 32 7)) 1)})"
                          " (return (sized 32 " + digest + "))}");
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        // (the hash is computed once, before the line that changes it)
        const std::string text = dump_trace(u);
        const auto at = text.find("(sized 32 (storage 256 0 5))");
        CHECK_MESSAGE((at != std::string::npos && text.find("(sized 32 (storage 256 0 5))", at + 1) == std::string::npos), text);
    }
}

// An address's word of memory, 12 zero bytes then 20 of memory, at a place the
// floors alone say is 12 or more (vars.cpp address_words).
TEST_CASE("r12 dead writes: an address read past a pointer less a constant is the word's") {
    Fixture fx;
    const std::string r = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))";
    // (tmp1: a place two paths met with, which no line can write out)
    auto line = [&](const std::string& pointer, const std::string& before = "", const std::string& after = "") {
        const Value t = V("{" + pointer + " (call 1 gas 0xdead 0 (sized 4 1) None)"
                          " (if (calldataload 4) {(setvar tmp1 (add 68 (mem (range 64 32))))} {(setvar tmp1 (add 100 (mem (range 64 32))))})"
                          " (setmem (range (add -68 tmp1 " + r + ") 32) (sized 32 (calldataload 4))) (setmem (range 64 32) (sized 32 tmp1))"
                          " (store 256 0 1 tmp1) (return (data (sized 32 1) " + before + "(sized 12 0) (mem (range (add -56 tmp1 " + r + ") 20))" + after + "))}");
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return find_line(u, Op::RETURN);
    };
    const std::string address = "(sized 32 (mask_shl 160 0 0 (mem (range (add -68 tmp1 " + r + ") 32))))";
    const std::string pointer = "(setmem (range 64 32) (sized 32 128))", anywhere = "(setmem (range 64 32) (sized 32 (calldataload 36)))";
    CHECK(line(pointer) == V("(return (data (sized 32 1) " + address + "))"));
    CHECK(line(anywhere) != V("(return (data (sized 32 1) " + address + "))"));
    // in an array's data
    CHECK(line(pointer, "(arr 2 ", " (sized 32 7))") == V("(return (data (sized 32 1) (arr 2 " + address + " (sized 32 7))))"));
    CHECK(line(anywhere, "(arr 2 ", " (sized 32 7))") != V("(return (data (sized 32 1) (arr 2 " + address + " (sized 32 7))))"));
}

// Where the memory writes made a path the longer, or a line of a block twice
// (output/fold.cpp lighter_guards, printed_lines; ast.cpp).
TEST_CASE("r12 dead writes: the text's guards, copies and words once the writes are gone") {
    Fixture fx;
    auto printed = [](const std::string& t) {
        FunctionInfo fn;
        fn.kind = FunctionInfo::Kind::Selector;
        fn.trace = V(t);
        return output::print_trace(output::make_ast(fn));
    };
    auto sets = [](int from, int n) {
        std::string s;
        for (int k = from; k < from + n; ++k) s += "(store 256 0 " + std::to_string(k) + " (calldataload " + std::to_string(4 + 32 * k) + ")) ";
        return s;
    };
    // both sides end: the one that prints fewer lines is the guard, its loop's
    // lines counted
    const std::string loop = "(while (lt loop1 (calldataload 4)) {" + sets(10, 12) +
                             "(continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) (return (sized 32 1))";
    std::string text = printed("{(if (calldataload 36) {" + loop + "} {" + sets(1, 4) + "(return (sized 32 2))})}");
    CHECK_MESSAGE(text.rfind("  if not cd[36]:\n", 0) == 0, text);
    CHECK_MESSAGE(text.find("\n  while ") != std::string::npos, text);
    // (no lighter: as it is)
    text = printed("{(if (calldataload 36) {" + loop + "} {" + sets(1, 9) + "(return (sized 32 2))})}");
    CHECK_MESSAGE(text.rfind("  if cd[36]:\n", 0) == 0, text);
    // an iteration's skip is a guard: a variable of the loop that keeps its
    // value is no line of the ending copied
    text = printed("{(while (lt loop1 loop2) {(if (storage 256 0 loop1) {} {" + sets(10, 17) +
                   "}) (continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 loop2)])} loopid1"
                   " [(setvar loop1 0) (setvar loop2 (calldataload 4))]) (stop)}");
    CHECK_MESSAGE(text.find("      if stor[s]:\n          s = s + 1\n          continue\n      stor[10] = ") != std::string::npos, text);
    // a result of a call held past another one, named for a line: one name
    text = printed("{(call 1 gas 0xdead 0 (sized 4 1) None) (call 2 gas 0xdead 0 (sized 4 2) None) (if (calldataload 4)"
                   " {(setvar tmp7 (returndata_bytes 1 0 32)) (store 256 0 1 (mul tmp7 tmp7)) (stop)} {})"
                   " (store 256 0 2 (returndata_bytes 1 0 32)) (stop)}");
    CHECK_MESSAGE(text.find("_7") == std::string::npos, text);
    // a word named for the first line of two branches, one line once folded
    text = printed("{(setvar tmp1 (mem (range 64 32))) (if (calldataload 4) {(setmem (range 64 32) (sized 32 (add 64 tmp1))) (store 256 0 1 2)"
                   " (return (mem (range 64 32)))} {(setmem (range 64 32) (sized 32 (add 64 tmp1))) (store 256 0 1 3) (store 256 0 2 3)"
                   " (return (mem (range 64 32)))})}");
    CHECK_MESSAGE(text.rfind("  mem[64] = mem[64] + 64\n", 0) == 0, text);
}

// The pointer moved in a loop by a size that reads it, past a check that the
// sum isn't below the pointer plus the 64 bytes of a struct (that move, a write
// nothing read, is gone): the word never goes down, its floor holds at the
// head and after the loop (floor.cpp).
TEST_CASE("r12 dead writes: a pointer moved past a check of the sum keeps its floor") {
    Fixture fx;
    const std::string m = "(mem (range 64 32))";
    const std::string past = "(add 96 " + m + " (and 0xff (calldataload 36)))";
    auto loop = [&](const std::string& least, const std::string& end) {
        const std::string v = "(add 64 " + m + " (mask_shl 251 5 0 (add -33 tmp7 (mul -1 " + m + "))))";
        return V("(while (lt loop1 (calldataload 4)) {(setvar tmp7 " + end + ")"
                 " (if (or (gt " + v + " 0xffffffffffffffff) (lt " + v + " " + least + ")) {(revert None)} {})"
                 " (setmem (range 64 32) (sized 32 " + v + ")) (continue loopid1 [(setvar loop1 (add 1 loop1))])}"
                 " loopid1 [(setvar loop1 0)])");
    };
    const alg::Facts before = alg::Facts{}.with_floor(64, Value::small(128));
    CHECK(simplify::floor_loop(before, loop("(add 64 " + m + ")", past)).floor_of(64) == Value::small(128));
    CHECK(simplify::floor_loop(before, loop(m, past)).floor_of(64) == Value::small(128));
    CHECK(simplify::floor_loop(before, loop(m, "(calldataload 36)")).floor_of(64) == Value::small(128));
    // (not checked against the word, the end any word: it may go down)
    CHECK(simplify::floor_loop(before, loop("100", "(calldataload 36)")).floor_of(64).nil());
}

// The place of a buffer is the floor of the variable set to it, whether the
// free pointer's word was given it or not (floor.cpp place_past): that write,
// where nothing reads the word, is dropped.
TEST_CASE("r12 dead writes: a variable set to a place is at least that place") {
    Fixture fx;
    // (once the writes nothing reads are gone: before, the word says it)
    CHECK(simplify::floor_walk(alg::Facts{}, V("{(setvar tmp1 (add 416 (mask_shl 251 5 0 (add 31 (returndatasize 1)))))}")).floor_of(V("tmp1")).nil());
    simplify::run_flags().unread_gone = true;
    struct Reset {
        ~Reset() { simplify::run_flags().unread_gone = false; }
    } reset;
    const std::string r = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))";
    auto floor_of = [&](const std::string& v) {
        return simplify::floor_walk(alg::Facts{}, V("{(setvar tmp1 " + v + ")}")).floor_of(V("tmp1"));
    };
    CHECK(floor_of("(add 416 " + r + ")") == V("(add 416 " + r + ")"));
    CHECK(floor_of("(add 64 (calldataload 36) (mul 32 (calldataload 4)))") == V("(add 64 (calldataload 36) (mul 32 (calldataload 4)))"));
    // (no whole words in it, a number past them, a difference)
    CHECK(floor_of("(add 416 (calldataload 4))").nil());
    CHECK(floor_of("(add 0xffffffff " + r + ")").nil());
    CHECK(floor_of("(add 416 (mul -32 (calldataload 4)))").nil());
    CHECK(floor_of("(add 4 (mul 32 (calldataload 4)))").nil());
    // two paths' places: the least
    CHECK(simplify::floor_walk(alg::Facts{}, V("{(if (calldataload 4) {(setvar tmp1 (add 416 " + r + "))} {(setvar tmp1 (add 192 " + r + "))})}"))
              .floor_of(V("tmp1")) == V("(add 192 " + r + ")"));
    // a loop that writes past it leaves the free pointer's floor
    const Value loop = V("(while (lt loop1 4) {(setmem (range (add 64 tmp1 " + r + ") 32) (sized 32 loop1))"
                         " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])");
    const alg::Facts before = alg::Facts{}.with_floor(64, Value::small(128));
    CHECK(simplify::floor_loop(before, loop).floor_of(64).nil());
    CHECK(simplify::floor_loop(simplify::floor_transfer(before, V("(setvar tmp1 (add 416 " + r + "))")), loop).floor_of(64) == Value::small(128));
}

// Two ways to a struct, each at a place of its own, the free pointer past it on
// both: what is allocated after them is past the struct, whichever it is (FloorsAt
// joined_by) - the data of a call there is read by no field of it. Not where one way
// leaves the pointer within it.
TEST_CASE("r12 dead writes: the free pointer is past the struct each way chose") {
    Fixture fx;
    const auto text = [](const std::string& first, const std::string& second, const std::string& then = "") {
        return "{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 1))"
               " (if (calldataload 4) {(setmem (range 64 32) (sized 32 (add " + first + " tmp1))) (setmem (range tmp1 32) (sized 32 (calldataload 36))) (setvar tmp2 tmp1)}"
               " {(setmem (range 64 32) (sized 32 (add " + second + " tmp1))) (setmem (range (add 256 tmp1) 32) (sized 32 (calldataload 68))) (setvar tmp2 (add 192 tmp1))})"
               " (setvar tmp3 (mem (range 64 32)))" + then +
               " (setmem (range tmp3 32) (sized 32 0x48c8949100000000000000000000000000000000000000000000000000000000))"
               " (setmem (range (add 4 tmp3) 32) (sized 32 77)) (call 1 gas 0xdead 0 None (data (sized 4 0x48c89491) (sized 32 77)))"
               " (return (mem (range tmp2 192)))}";
    };
    const Value u = walked(text("192", "384"));
    CHECK_MESSAGE(!writes_at(u, "(range tmp3 32)"), dump_trace(u));
    CHECK_MESSAGE(!writes_at(u, "(range (add 4 tmp3) 32)"), dump_trace(u));
    // (the pointer moved from itself before the ways part, from the other's place)
    const Value v = walked("{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 192 (mem (range 64 32)))))"
                           " (setmem (range tmp1 32) (sized 32 (calldataload 36)))"
                           " (if (calldataload 4) {(setvar tmp2 tmp1)} {(setmem (range 64 32) (sized 32 (add 384 tmp1)))"
                           " (setmem (range (add 256 tmp1) 32) (sized 32 (calldataload 68))) (setvar tmp2 (add 192 tmp1))})"
                           " (setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 77)) (log1 (data (sized 32 77)) 5)"
                           " (return (mem (range tmp2 192)))}");
    CHECK_MESSAGE(!writes_at(v, "(range tmp3 32)"), dump_trace(v));
    // (further past it on one way: the lesser of the two)
    CHECK(!writes_at(walked(text("224", "384")), "(range tmp3 32)"));
    // (within it on one way; the variable set again after them)
    const Value w = walked(text("192", "352"));
    CHECK_MESSAGE(writes_at(w, "(range tmp3 32)"), dump_trace(w));
    const Value x = walked(text("192", "384", " (setvar tmp2 (add 32 tmp2))"));
    CHECK_MESSAGE(writes_at(x, "(range tmp3 32)"), dump_trace(x));
}

// The report of the writes kept (PANORAMIX_MEMWHY, mem/why.hpp) says each of
// them once: those of a loop too, whose lines the walk goes through until
// nothing is new at its head.
TEST_CASE("r12 dead writes: the report says each write kept once") {
    Fixture fx;
    const Value t = V("{(setmem (range 128 32) (sized 32 (calldataload 4)))"
                      " (while (lt loop1 (and 3 (calldataload 36))) {(setmem (range (add 160 (mul 32 loop1)) 32) (sized 32 loop1))"
                      " (while (lt loop2 4) {(setmem (range (add 4096 (mul 32 loop2)) 32) (sized 32 (mem (range (add 160 (mul 32 loop1)) 32))))"
                      " (continue loopid2 [(setvar loop2 (add 1 loop2))])} loopid2 [(setvar loop2 0)])"
                      " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])"
                      " (return (mem (range 128 8000)))}");
    std::FILE* const said = std::tmpfile();
    REQUIRE(said);
    std::fflush(stderr);
    const int was = dup(2);
    dup2(fileno(said), 2);
    mem::why_flags().on = true;
    const Value u = dropped(t, walks()[0]);
    mem::why_flags() = mem::WhyFlags{};
    std::fflush(stderr);
    dup2(was, 2);
    close(was);
    std::rewind(said);
    std::vector<std::string> lines;
    for (char line[4096]; std::fgets(line, sizeof line, said);)
        if (const std::string l = line; l.find("\twrite\t") != std::string::npos) lines.push_back(l);
    std::fclose(said);
    CHECK(u == t);
    CHECK(lines.size() == 3);
    std::sort(lines.begin(), lines.end());
    CHECK(std::unique(lines.begin(), lines.end()) == lines.end());
}

// Two places nothing orders, k bytes past the one and m past the other, are
// told so once for every k and m (mem/memory.cpp unordered): the answers are
// those of the comparison itself (compare.hpp le), whatever was asked before -
// of sums that may wrap too (a word of the calldata nothing bounds), where
// 0 <= x holds and 32 <= x + 1024 isn't known; with conditions that bound one of
// the two, or compare one of the places asked about.
TEST_CASE("r12 dead writes: what is told at once of two places is what comparing them says") {
    Fixture fx;
    Vars vars(V("{(setvar tmp1 (add 160 (mem (range 64 32)))) (setvar tmp2 (calldataload 4)) (setvar tmp3 (add 4 (calldataload 4)))}"));
    const std::string m = "(mem (range 64 32))", r = "(mask_shl 251 5 0 (add 31 (calldataload 36)))";
    const std::vector<Value> places = {V("0"),    V(m),      V("tmp1"), V("tmp2"), V("(add " + m + " " + r + ")"), V("(add tmp1 (mul 32 tmp2))"),
                                       V("tmp3"), V("tmp4"), V(r),      V("(mem (range 128 32))")};
    const std::vector<i64> past = {0, 4, 31, 32, 64, 96, 160, 192, 200, 1024, 1100, 5000};
    const alg::Facts none, floors = none.with_floor(64, Value::small(128)).with_floor(V("tmp4"), V("(add 352 " + m + ")")),
                           tests = none.with_cond(V("(lt tmp2 0xffffffffffffffff)")).with_cond(V("(iszero (gt " + r + " 256))")),
                           both = tests.with_floor(64, Value::small(128)).with_cond(V("(gt tmp4 (add 95 tmp1))"));
    struct Asked {
        Value a, b;
        const alg::Facts* f;
        Tri le = Tri::None, meet = Tri::None;
    };
    std::vector<Asked> all;
    for (const alg::Facts* f : {&none, &floors, &tests, &both})
        for (Value a : places)
            for (Value b : places)
                for (i64 k : past)
                    for (i64 n : past)
                        if (a != b) all.push_back({alg::add(a, Value::small(k)), alg::add(b, Value::small(n)), f});
    auto ask = [](Asked& q, bool check) {
        const Tri le = mem::at_most(q.a, q.b, q.f),
                  meet = mem::overlaps(mem::make_range(q.a, Value::small(32)), mem::make_range(q.b, Value::small(64)), q.f);
        if (check)
            REQUIRE_MESSAGE((le == q.le && meet == q.meet), dump(q.a) << " and " << dump(q.b) << ": " << int(le) << " for " << int(q.le) << ", "
                                                                      << int(meet) << " for " << int(q.meet));
        q.le = le;
        q.meet = meet;
    };
    // (each comparison made, alone; the ranges as they are told alone)
    auto compared = [](Value a, Value b, const alg::Facts& f) {
        const Tri t = alg::le(a, b, alg::memory_top(), nullptr);
        return t == Tri::True || t == Tri::False ? t : alg::le(a, b, alg::memory_top(), &f);
    };
    usize open = 0, known = 0;
    for (Asked& q : all) {
        cx().clear_caches();
        ask(q, false);
        const Tri le = compared(q.a, q.b, *q.f);
        REQUIRE_MESSAGE(q.le == (le == Tri::Cannot ? Tri::None : le), dump(q.a) << " and " << dump(q.b) << ": " << int(q.le) << " for " << int(le));
        ++(q.le == Tri::None ? open : known);
    }
    CHECK(open > all.size() / 10);
    CHECK(known > all.size() / 10);
    // one after the other, back, and in three orders without one
    cx().clear_caches();
    for (Asked& q : all) ask(q, true);
    cx().clear_caches();
    for (usize i = all.size(); i-- > 0;) ask(all[i], true);
    for (u64 seed = 1; seed <= 3; ++seed) {
        cx().clear_caches();
        u64 at = seed;
        for (usize i = 0; i < all.size(); ++i) {
            at = at * 6364136223846793005ull + 1442695040888963407ull;
            ask(all[(at >> 20) % all.size()], true);
        }
    }
}

// What a check says of two places that aren't its sides: `x < y` that x + 1 <= y
// and x <= y - 1; and a signed one - `require offset + 31 <' end`, the ABI
// decoder's of a word at an offset it read - the same of two words below 2^255
// (algebra/compare.cpp Decider::proves).
TEST_CASE("r12 dead writes: a signed check of two places, and what a strict one says of the next byte") {
    Fixture fx;
    Vars vars(V("{(setvar tmp1 (mem (range 64 32))) (setvar tmp2 (mem (range 64 32))) (setvar tmp3 (calldataload 4))}"));
    auto le = [](const char* a, const char* b, const char* known) {
        const alg::Facts f = alg::Facts{}.with(V(known), true);
        return alg::le(V(a), V(b), alg::memory_top(), &f);
    };
    for (const char* known : {"(slt (add 31 tmp1) tmp2)", "(lt (add 31 tmp1) tmp2)", "(sgt tmp2 (add 31 tmp1))", "(iszero (sge (add 31 tmp1) tmp2))"}) {
        CHECK_MESSAGE(le("(add 32 tmp1)", "tmp2", known) == Tri::True, known);
        CHECK_MESSAGE(le("(add 31 tmp1)", "(add -1 tmp2)", known) == Tri::True, known);
        CHECK_MESSAGE(le("(add 33 tmp1)", "tmp2", known) == Tri::None, known);
        CHECK_MESSAGE(le("(add 32 tmp1)", "(add -1 tmp2)", known) == Tri::None, known);
    }
    // (not strict: no byte more; `end - start >=' 32`)
    CHECK(le("(add 32 tmp1)", "tmp2", "(sle (add 31 tmp1) tmp2)") == Tri::None);
    CHECK(le("(add 31 tmp1)", "tmp2", "(sle (add 31 tmp1) tmp2)") == Tri::True);
    // (a word nothing bounds, below 0 where it is signed)
    CHECK(le("(calldataload 4)", "tmp2", "(slt (calldataload 4) tmp2)") == Tri::None);
    CHECK(le("(calldataload 4)", "tmp2", "(lt (calldataload 4) tmp2)") == Tri::True);
}

// The check of how much is left, `require end - offset >=' 96`: as many bytes from
// offset on are before end. A signed one, which the walk keeps as what it says of the
// difference as a word (LiveMemory::with_condition); each decision holds for all the
// words the facts allow, tried around where something wraps.
TEST_CASE("r12 dead writes: two places by a check of how much is left between them") {
    Fixture fx;
    const Value x = V("(calldataload 4)"), y = V("(calldataload 36)");
    const EvmInt top = EvmInt::pow2(64) - EvmInt(1);
    const auto below = [&](Value v) { return alg::cmp(Op::LE, v, top.value()); };
    const std::vector<EvmInt> marks = {EvmInt(0), EvmInt(1), EvmInt(31), EvmInt(32), EvmInt(95), EvmInt(96), EvmInt(97), EvmInt(1000), top - EvmInt(96), top - EvmInt(1), top,
                                       EvmInt::pow2(255) - EvmInt(1), EvmInt::pow2(255), word_max() - EvmInt(95), word_max()};
    const auto sum = [](const EvmInt& a, i64 k) { return pan::add(Word256::from_int(a), Word256::from_int(EvmInt(k))); };
    const auto negative = [](const Word256& w) { return !(w < Word256::from_int(EvmInt::pow2(255))); };
    usize said = 0;
    for (const bool bounded : {true, false})
        for (const i64 left : {1, 32, 96})
            for (const i64 k : {-1, 0, 1, 31, 32, 95, 96, 97})
                for (const i64 less : {0, 32})
                    for (const Op op : {Op::LE, Op::LT}) {
                        // y - x - less >=' left: x + k <= y ?
                        const Value rest = alg::add(alg::sub(y, x), Value::small(-less));
                        alg::Facts f = simplify::LiveMemory::with_condition(alg::Facts{}, alg::cmp(Op::SGE, rest, Value::small(left)));
                        if (bounded) f = f.with_cond(below(x)).with_cond(below(y));
                        const Value a = alg::add(x, Value::small(k));
                        const Tri t = alg::decide_cmp(op, a, y, alg::memory_top(), &f);
                        if (t != Tri::True && t != Tri::False) {
                            CHECK_MESSAGE((!bounded || k < 0 || k > left + less - (op == Op::LT ? 1 : 0)), left << " " << less << " " << k);
                            continue;
                        }
                        ++said;
                        for (const EvmInt& vx : marks)
                            for (const EvmInt& vy : marks) {
                                const Word256 wx = Word256::from_int(vx), wy = Word256::from_int(vy), d = pan::sub(pan::sub(wy, wx), Word256::from_int(EvmInt(less)));
                                if (negative(d) || d < Word256::from_int(EvmInt(left)) || (bounded && (top < vx || top < vy))) continue;
                                const Word256 wa = sum(vx, k);
                                REQUIRE_MESSAGE((op == Op::LE ? wa <= wy : wa < wy) == (t == Tri::True), left << " " << less << " " << k);
                            }
                    }
    CHECK(said > 20);
}

// A call's data in a buffer the text writes again in the call's line, then what
// the call returned over it, and the word read at the offset returned: checked
// to be within what was returned, no byte of the data - with the check as the
// decoders write it, a signed one -; with one byte less checked, it may be one.
TEST_CASE("r12 dead writes: a word of what a call returned, at an offset checked as a signed word") {
    Fixture fx;
    auto text = [](const std::string& check) {
        return "{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32)))"
               " (setmem (range tmp1 32) (sized 32 0x48c8949100000000000000000000000000000000000000000000000000000000))"
               " (setmem (range (add 4 tmp1) 32) (sized 32 (calldataload 4))) (setmem (range (add 36 tmp1) 32) (sized 32 77))"
               " (call 1 gas 0xdead 0 None (data (sized 4 0x48c89491) (sized 32 (calldataload 4)) (sized 32 77)))"
               " (setmem (range tmp1 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
               " (require (ge (returndatasize 1) 32) None) (setvar tmp2 (and 0xe0 (returndata_bytes 1 0 32)))"
               " (require " + check + " None) (return (mem (range (add tmp1 tmp2) 32)))}";
    };
    for (const char* check : {"(slt (add 31 tmp1 tmp2) (add tmp1 (returndatasize 1)))", "(lt (add 31 tmp1 tmp2) (add tmp1 (returndatasize 1)))",
                              "(le (add 32 tmp1 tmp2) (add tmp1 (returndatasize 1)))"}) {
        const Value u = walked(text(check));
        CHECK_MESSAGE(writes(u) == 2, check << "\n" << dump_trace(u));
        CHECK_MESSAGE(writes_at(u, "(range tmp1 (returndatasize 1))"), dump_trace(u));
    }
    const Value w = walked(text("(slt (add 30 tmp1 tmp2) (add tmp1 (returndatasize 1)))"));
    CHECK_MESSAGE(writes_at(w, "(range (add 36 tmp1) 32)"), dump_trace(w));
}

// The same, the offset read where the call's bytes were copied: it is the
// returned one where the size returned is checked to hold it - after the copy, by a
// line that what is read at the offset is read past.
TEST_CASE("r12 dead writes: an offset read from the bytes a call returned, their number checked after") {
    Fixture fx;
    auto text = [](const std::string& size) {
        return "{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32)))"
               " (setmem (range tmp1 32) (sized 32 0x48c8949100000000000000000000000000000000000000000000000000000000))"
               " (setmem (range (add 4 tmp1) 32) (sized 32 (calldataload 4))) (setmem (range (add 36 tmp1) 32) (sized 32 77))"
               " (call 1 gas 0xdead 0 None (data (sized 4 0x48c89491) (sized 32 (calldataload 4)) (sized 32 77)))"
               " (setmem (range tmp1 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))" + size +
               " (setvar tmp2 (mem (range tmp1 32))) (require (le tmp2 0xffffffffffffffff) None)"
               " (require (slt (add 31 tmp1 tmp2) (add tmp1 (returndatasize 1))) None) (return (mem (range (add tmp1 tmp2) 32)))}";
    };
    for (const char* size : {" (require (sge (returndatasize 1) 32) None)", " (if (slt (returndatasize 1) 32) {(revert None)} {})"}) {
        const Value u = walked(text(size));
        CHECK_MESSAGE(writes(u) == 2, size << "\n" << dump_trace(u));
        CHECK_MESSAGE(writes_at(u, "(range tmp1 (returndatasize 1))"), dump_trace(u));
    }
    // (not checked: the offset may be some of the data's first bytes)
    const Value w = walked(text(""));
    CHECK_MESSAGE(writes_at(w, "(range tmp1 32)"), dump_trace(w));
}

// One more step: a word read there is an offset too, or a length the next buffer
// is placed by. What the checks say of it is said by the returned bytes once the
// first offset is known to be within them (Before::said, until none is left).
TEST_CASE("r12 dead writes: an offset, a length read at an offset a call returned") {
    Fixture fx;
    auto text = [](const std::string& rest) {
        return "{(setmem (range 64 32) (sized 32 128)) (setvar tmp1 (mem (range 64 32)))"
               " (setmem (range tmp1 32) (sized 32 0x48c8949100000000000000000000000000000000000000000000000000000000))"
               " (setmem (range (add 4 tmp1) 32) (sized 32 (calldataload 4))) (setmem (range (add 36 tmp1) 32) (sized 32 77))"
               " (call 1 gas 0xdead 0 None (data (sized 4 0x48c89491) (sized 32 (calldataload 4)) (sized 32 77)))"
               " (setmem (range tmp1 (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
               " (require (sge (returndatasize 1) 32) None) (setvar tmp2 (mem (range tmp1 32))) (require (le tmp2 0xffffffffffffffff) None)"
               " (require (slt (add 31 tmp1 tmp2) (add (returndatasize 1) tmp1)) None) (setvar tmp3 (mem (range (add tmp1 tmp2) 32)))"
               " (require (le tmp3 0xffffffffffffffff) None)" +
               rest + "}";
    };
    const std::string size = "(returndatasize 1)";
    const Value u = walked(text(" (require (slt (add 31 tmp1 tmp3) (add " + size + " tmp1)) None) (return (mem (range (add tmp1 tmp3) 32)))"));
    CHECK_MESSAGE(writes(u) == 2, dump_trace(u));
    CHECK_MESSAGE(writes_at(u, "(range tmp1 (returndatasize 1))"), dump_trace(u));
    // (a structure there: how much is left past the offset checked, then its words)
    const std::string rest = " (require (sge (add " + size + " (mul -1 tmp3)) 96) None) (return (mem (range (add ";
    const Value v = walked(text(rest + "64 tmp1 tmp3) 32)))"));
    CHECK_MESSAGE(writes(v) == 2, dump_trace(v));
    const Value over = walked(text(rest + "65 tmp1 tmp3) 32)))"));
    CHECK_MESSAGE(writes_at(over, "(range (add 36 tmp1) 32)"), dump_trace(over));
    // (the next buffer, past what was returned and as many bytes as the word says:
    // what is read of it unwritten is past the call's data)
    const std::string r = "(mask_shl 251 5 0 (add 31 " + size + "))", n = "(mask_shl 251 5 0 (add 31 tmp3))";
    const Value w = walked(text(" (setvar tmp4 (add 32 tmp1 " + r + " " + n + ")) (setmem (range tmp4 32) (sized 32 5))"
                                " (return (mem (range tmp4 96)))"));
    CHECK_MESSAGE(!writes_at(w, "(range tmp1 32)"), dump_trace(w));
    CHECK_MESSAGE(!writes_at(w, "(range (add 4 tmp1) 32)"), dump_trace(w));
    CHECK_MESSAGE(writes_at(w, "(range tmp4 32)"), dump_trace(w));
}

// A place written twice before a read that nothing places by it: the first write
// is read by no one, wherever the read is - the zeroes of a struct in memory, then
// its fields (LiveRange::again). Not where something reads between, nor where the
// second write may not run, or is elsewhere by then.
TEST_CASE("r12 dead writes: a place written again before a read that may be anywhere") {
    Fixture fx;
    const std::string p = "(add 512 (and 0xe0 (calldataload 4)))", start = "{(setvar tmp1 " + p + ")", any = "(mem (range (and 0x3ff (calldataload 36)) 32))",
                      end = " (return " + any + ")}";
    auto set = [](const std::string& at, const std::string& v, const std::string& n = "32") { return " (setmem (range " + at + " " + n + ") (sized " + n + " " + v + "))"; };
    const std::string zeroes = set("tmp1", "0") + set("(add 32 tmp1)", "96"), fields = set("(add 32 tmp1)", "7") + set("tmp1", "(calldataload 68)");
    struct Shape {
        const char* what;
        std::string text;
        usize left;
    };
    for (const Shape& x : {
             Shape{"a struct's zeroes, then its fields", start + zeroes + fields + end, 2},
             Shape{"a read between", start + zeroes + " (setvar tmp2 " + any + ")" + fields + " (return (data (sized 32 tmp2) " + any + "))}", 4},
             Shape{"both ways write it again", start + set("tmp1", "0") + " (if (calldataload 68) {" + set("tmp1", "1") + "} {" + set("tmp1", "2") + "})" + end, 2},
             Shape{"one way does", start + set("tmp1", "0") + " (if (calldataload 68) {" + set("tmp1", "1") + "} {})" + end, 2},
             Shape{"one way does, the other fails", start + set("tmp1", "0") + " (if (calldataload 68) {(revert None)} {" + set("tmp1", "1") + "})" + end, 1},
             Shape{"the variable moved between", start + set("tmp1", "0") + " (setvar tmp1 (add 32 tmp1))" + set("tmp1", "5") + end, 2},
             Shape{"another variable for the same place", start + set("tmp1", "0") + " (setvar tmp2 tmp1)" + set("tmp2", "5") + end, 1},
             Shape{"the word the place is read from written between",
                   "{" + set("64", p) + set("(mem (range 64 32))", "0") + set("64", "(add 32 " + p + ")") + set("(mem (range 64 32))", "5") + end, 4},
             Shape{"the word left as it is", "{" + set("64", p) + set("(mem (range 64 32))", "0") + set("(mem (range 64 32))", "5") + end, 2},
             Shape{"the first bytes alone written again", start + set("tmp1", "0") + set("tmp1", "77", "4") + end, 2},
             Shape{"some bytes, then the word they are in", start + set("(add 4 tmp1)", "3", "20") + set("tmp1", "5") + end, 1},
             Shape{"in a loop that may not run",
                   start + set("tmp1", "9") + " (while (lt loop1 (and 3 (calldataload 68))) {" + set("tmp1", "loop1") +
                       " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])" + end, 2},
             Shape{"twice at each iteration",
                   start + " (while (lt loop1 3) {" + set("tmp1", "9") + set("tmp1", "loop1") + " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])" +
                       end, 1},
         }) {
        const Value u = walked(x.text);
        CHECK_MESSAGE(writes(u) == x.left, x.what << "\n" << dump_trace(u));
    }
}

// A long comparison is a condition all the same: the offset a call returned, checked
// in a buffer placed by twenty-two lengths.
TEST_CASE("r12 dead writes: a check of two long sums") {
    Fixture fx;
    std::vector<Value> terms;
    for (i64 k = 0; k < 22; ++k)
        terms.push_back(alg::mask(251, 5, 0, alg::add(Value::small(31), alg::band(Value::small(255), V("(calldataload " + std::to_string(4 + 32 * k) + ")")))));
    const Value p = alg::add(Value::small(512), alg::add(std::span<const Value>(terms))), size = V("(returndatasize 1)");
    const auto range = [](Value a, Value n) { return mk(Op::RANGE, a, n); };
    const auto word = [](Value v) { return mk(Op::SIZED, Value::small(32), v); };
    const Value offset = mk(Op::MEM, range(p, Value::small(32))), top = V("0xffffffffffffffff");
    const auto lines = [&](std::vector<Value> v) { return mk_trace(std::span<const Value>(v)); };
    const Value t = lines({mk(Op::SETMEM, range(p, Value::small(32)), word(Value::small(77))), V("(call 1 gas 0xdead 0 None (data (sized 32 77)))"),
                           mk(Op::SETMEM, range(p, size), mk(Op::RETURNDATA_BYTES, Value::small(1), Value::small(0), size)),
                           mk(Op::REQUIRE, mk(Op::SGE, size, Value::small(32)), Value::none()), mk(Op::REQUIRE, mk(Op::LE, offset, top), Value::none()),
                           mk(Op::REQUIRE, mk(Op::LE, p, top), Value::none()),
                           mk(Op::REQUIRE, mk(Op::SLT, alg::add(alg::add(p, Value::small(31)), offset), alg::add(p, size)), Value::none()),
                           mk(Op::RETURN, mk(Op::MEM, range(alg::add(p, offset), Value::small(32))))});
    const Value u = walked(t);
    CHECK_MESSAGE(writes(u) == 1, dump_trace(u));
}

// What a condition says of a word that is made of numbers alone - the first one a
// call returned - counts for the places made of it, as what it says of a word of
// the call data does.
TEST_CASE("r12 dead writes: the bound of a word a call returned is one of a place made of it") {
    using simplify::Known, simplify::LiveMemory, simplify::LiveRange;
    Fixture fx;
    Vars vars(V("(setvar tmp1 (add 160 (mem (range 64 32))))"));
    for (const std::string word : {"(calldataload 4)", "(returndata_bytes 1 0 32)"}) {
        const alg::Facts says = alg::Facts{}.with_cond(V("(le " + word + " 1000)")).with_cond(V("(ge (returndatasize 1) 2000)"));
        const Value w = V("(range (add tmp1 (returndatasize 1)) 32)");
        LiveRange r;
        r.start = V("(add tmp1 " + word + ")");
        r.len = Value::small(32);
        CHECK_MESSAGE(mem::overlaps(w, mem::make_range(r.start, r.len)) == Tri::None, word);
        CHECK_MESSAGE(mem::overlaps(w, mem::make_range(r.start, r.len), &says) == Tri::False, word);
        LiveMemory any, under;
        any.add(r);
        CHECK_MESSAGE(any.meets(w, Known{}), word);
        r.when = says;
        under.add(r);
        CHECK_MESSAGE(!under.meets(w, Known{}), word);
    }
}

// The same for a write and the ranges live where it is (live.cpp WriteAt): what
// it leaves of one is what the comparisons of the two say - without facts, with
// the floors, with the conditions too -, whatever was asked before.
TEST_CASE("r12 dead writes: what a write leaves of a range is what comparing the two says") {
    using simplify::Known, simplify::LiveMemory, simplify::LiveRange;
    Fixture fx;
    Vars vars(V("{(setvar tmp1 (add 160 (mem (range 64 32)))) (setvar tmp2 (calldataload 4)) (setvar tmp3 (mem (range 64 32)))}"));
    const std::string m = "(mem (range 64 32))", r = "(mask_shl 251 5 0 (add 31 tmp2))";
    const alg::Facts floors = alg::Facts{}.with_floor(64, Value::small(128)).with_floor(V("tmp4"), V("(add 352 " + m + ")")),
                     tests = alg::Facts{}.with_cond(V("(lt tmp2 1000)")).with_cond(V("(gt (mem (range tmp5 32)) (add 95 tmp1))")),
                     under = alg::Facts{}.with_cond(V("(lt tmp2 tmp5)"));
    const Known knows[] = {Known{}, Known{&floors, &tests}, Known{&floors, &tests, {}, V("[tmp3 " + m + " (mem (range tmp5 32)) (add 64 tmp4)]")}};
    const std::vector<Value> places = {V("0"), V("tmp1"), V("tmp3"), V("tmp4"), V("tmp5"), V(m), V("(add tmp1 " + r + ")")};
    const std::vector<i64> past = {0, 4, 32, 100, 200, 900, 3000};
    struct Asked {
        Value w;
        LiveRange r;
        const Known* k;
        bool met = false;
        std::vector<std::pair<Value, Value>> left = {};
    };
    std::vector<Asked> all;
    for (const Known& k : knows)
        for (Value a : places)
            for (Value b : places)
                for (i64 i : past)
                    for (i64 j : past)
                        for (Value n : {V("32"), V(r), Value()}) {
                            LiveRange x;
                            x.start = alg::add(b, Value::small(j));
                            x.len = n;
                            if (j == 32) x.when = under;
                            all.push_back({mem::make_range(alg::add(a, Value::small(i)), Value::small(i % 64 ? 4 : 32)), x, &k});
                        }
    auto ask = [](const Asked& q) {
        LiveMemory live;
        live.add(q.r);
        std::pair<bool, std::vector<std::pair<Value, Value>>> is{live.meets(q.w, *q.k), {}};
        if (is.first) live.overwrite(q.w);
        for (const LiveRange& x : live.ranges()) is.second.emplace_back(x.start, x.len);
        return is;
    };
    // (what the comparisons say of a range with an end; not with values)
    auto compared = [](const Asked& q) {
        std::vector<std::pair<Value, Value>> left{{q.r.start, q.r.len}};
        alg::Facts f = q.k->floors ? *q.k->floors : alg::Facts{};
        std::vector<alg::Facts> facts{alg::Facts{}, f};
        for (const alg::Facts* c : {q.k->tests, &q.r.when})
            if (c) c->each_newest_first([&](const alg::Fact& x) {
                f = f.with(x);
                return true;
            });
        facts.push_back(f);
        const Value range = mem::make_range(q.r.start, q.r.len);
        for (const alg::Facts& x : facts)
            if (mem::overlaps(q.w, range, &x) == Tri::False) return std::pair{false, left};
        for (const alg::Facts& x : facts) {
            const auto parts = mem::survivors(range, q.w, &x);
            if (parts.size() == 1 && parts[0] == range) continue;
            left.clear();
            for (Value p : parts) left.emplace_back(p[0], p[1]);
            break;
        }
        return std::pair{true, left};
    };
    usize whole = 0, cut = 0, apart = 0;
    for (Asked& q : all) {
        cx().clear_caches();
        std::tie(q.met, q.left) = ask(q);
        if (!q.r.len.nil() && q.k->values.nil()) {
            const auto [met, left] = compared(q);
            REQUIRE_MESSAGE((met == q.met && left == q.left), dump(q.w) << " and " << dump(q.r.start) << ", " << dump(q.r.len) << ": " << q.met << " for " << met);
        }
        const bool same = q.left.size() == 1 && q.left[0] == std::pair{q.r.start, q.r.len};
        ++(!q.met ? apart : same ? whole : cut);
    }
    CHECK(whole > all.size() / 10);
    CHECK(cut > all.size() / 100);
    CHECK(apart > all.size() / 10);
    auto check = [&](const Asked& q) {
        const auto [met, left] = ask(q);
        REQUIRE_MESSAGE((met == q.met && left == q.left), dump(q.w) << " and " << dump(q.r.start) << ", " << dump(q.r.len) << ": " << met << " for " << q.met);
    };
    cx().clear_caches();
    for (const Asked& q : all) check(q);
    for (u64 seed = 1; seed <= 3; ++seed) {
        cx().clear_caches();
        u64 at = seed;
        for (usize i = 0; i < all.size(); ++i) {
            at = at * 6364136223846793005ull + 1442695040888963407ull;
            check(all[(at >> 20) % all.size()]);
        }
    }
}

// What the lines write is decided with the conditions of their path where the
// floors don't say it (vars.cpp Path): the free pointer's word is one name
// past a write at a place made of a length checked before it - on a path, in
// a loop, where two paths that both checked it meet.
TEST_CASE("r12 dead writes: a name is kept past a write at a checked length's place") {
    Fixture fx;
    std::function<usize(Value, Value)> reads = [&](Value v, Value w) -> usize {
        if (v == w) return 1;
        if (!(v.is_expr() || v.is_list())) return 0;
        usize k = 0;
        for (Value a : v.args()) k += reads(a, w);
        return k;
    };
    const Value m = V("(mem (range 64 32))");
    auto count = [&](const std::string& lines) {
        const Value t = V("{(store 256 0 1 (mem (range 64 32))) (store 256 0 2 (add 7 (mem (range 64 32)))) " + lines +
                          " (store 256 0 3 (mem (range 64 32))) (store 256 0 4 (add 9 (mem (range 64 32)))) (stop)}");
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return reads(u, m);
    };
    const std::string n = "(calldataload 4)", check = "(if (gt " + n + " 0xffffffffffffffff) {(revert None)} {}) ";
    const std::string write = "(setmem (range (add 928 (mul 32 " + n + ")) 32) (sized 32 (calldataload 36))) ";
    CHECK(count(check + write) == 1);
    CHECK(count(write) == 2);
    const std::string loop = "(while (lt loop1 " + n + ") {(setmem (range (add 928 (mul 32 loop1)) 32) (sized 32 loop1))"
                             " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) ";
    CHECK(count("(if (gt " + n + " 7) {(revert None)} {}) " + loop) == 1);
    // both paths checked it, or one alone
    const std::string other = "(if (gt " + n + " 0xffffffffffffffff) {(revert None)} {}) ";
    CHECK(count("(if (calldataload 100) {" + check + "(store 256 0 5 1)} {" + other + "(store 256 0 5 2)}) " + write) == 1);
    CHECK(count("(if (calldataload 100) {" + check + "(store 256 0 5 1)} {(store 256 0 5 2)}) " + write) == 2);
    // (the length is another past a line that sets it - on one path)
    const std::string past = "(if (calldataload 100) {(setvar tmp7 (calldataload 4))} {(setvar tmp7 (calldataload 36))})"
                             " (if (gt tmp7 0xffffffffffffffff) {(revert None)} {}) ";
    const std::string there = "(setmem (range (add 928 (mul 32 tmp7)) 32) (sized 32 (calldataload 36))) ";
    CHECK(count(past + there) == 1);
    CHECK(count(past + "(if (calldataload 132) {(setvar tmp7 (calldataload 68))} {}) " + there) == 2);
}

// A read of memory that a long line of one branch names and the other branch
// reads too is named before the if (vars.cpp share_reads): the lines past it
// read the name.
TEST_CASE("r12 dead writes: a read both branches make is named before them") {
    Fixture fx;
    std::function<usize(Value, Value)> reads = [&](Value v, Value w) -> usize {
        if (v == w) return 1;
        if (!(v.is_expr() || v.is_list())) return 0;
        usize k = 0;
        for (Value a : v.args()) k += reads(a, w);
        return k;
    };
    // (at 256 + 32 * n)
    const std::string x = "(mem (range (add 336 (mul 32 (calldataload 4))) 16))";
    std::string sum = "(add (mul " + x + " (calldataload 4)) (div " + x + " (add 1 (calldataload 36)))";
    for (int k = 0; k < 14; ++k)
        sum += " (mul (calldataload " + std::to_string(68 + 96 * k) + ") (calldataload " + std::to_string(100 + 96 * k) + ") (calldataload " +
               std::to_string(132 + 96 * k) + "))";
    sum += ")";
    auto count = [&](const std::string& before, const std::string& other) {
        const Value t = V("{(if (lt (calldataload 4) 1000) {} {(revert None)})"
                          " (setmem (range (add 320 (mul 32 (calldataload 4))) 32) (sized 32 (calldataload 36))) (if (calldataload 68) {" + before +
                          "(store 256 0 1 " + sum + ")} {" + other + "}) (store 256 0 3 " + x + ") (store 256 0 4 (add 5 " + x + ")) (stop)}");
        Vars vars(t);
        const Value u = simplify::name_values(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return reads(u, V(x));
    };
    CHECK(count("", "(store 256 0 2 (add 7 " + x + "))") == 1);
    // (written in the one branch, or in the other)
    const std::string write = "(setmem (range (add 320 (mul 32 (calldataload 4))) 32) (sized 32 (calldataload 100))) ";
    CHECK(count(write, "(store 256 0 2 (add 7 " + x + "))") > 1);
    CHECK(count("", write + "(store 256 0 2 (add 7 " + x + "))") > 1);
}

// The dispatcher's lines a text shows: those the body may read
// (simplify::entry_writes_read) - the free pointer's first value not where the
// body writes the word before it reads it, or reads other places alone.
TEST_CASE("r12 dead writes: the entry's writes the body reads") {
    Fixture fx;
    const Value entry = V("{(setmem (range 64 32) (sized 32 128)) (setmem (range 0 32) (sized 32 5))}");
    auto shown = [&](const char* body) { return simplify::entry_writes_read(entry, V(body)); };
    CHECK(shown("{(return (mem (range 64 32)))}") == V("[(setmem (range 64 32) (sized 32 128))]"));
    CHECK(shown("{(setmem (range 64 32) (sized 32 256)) (return (mem (range (mem (range 64 32)) 32)))}") == V("[]"));
    // (a place of the calldata's, checked: past the word)
    CHECK(shown("{(require (lt (calldataload 4) 100) None)"
                " (return (mem (range (add 160 (mul 32 (calldataload 4))) 32)))}") == V("[]"));
    // (not checked: anywhere)
    CHECK(shown("{(return (mem (range (add 160 (mul 32 (calldataload 4))) 32)))}").size() == 2);
    // (on one path only)
    CHECK(shown("{(if (calldataload 4) {(setmem (range 0 32) (sized 32 1))} {}) (return (mem (range 0 32)))}") ==
          V("[(setmem (range 0 32) (sized 32 5))]"));
    // (written before what may be read anywhere)
    CHECK(shown("{(setmem (range 64 32) (sized 32 256)) (return (mem (range (calldataload 4) 32)))}") ==
          V("[(setmem (range 0 32) (sized 32 5))]"));
    // (past a loop: read by its body, by what follows it, by neither - the
    // word is written by each iteration before it reads it -; by its test)
    auto loop = [&](const std::string& test, const std::string& body, const std::string& after) {
        return shown(("{(while " + test + " {" + body + " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) " + after + "}").c_str());
    };
    const std::string few = "(lt loop1 (and 3 (calldataload 4)))", word = "(setmem (range 64 32) (sized 32 loop1))", read = "(log0 (mem (range 64 32)))";
    CHECK(loop(few, read, "(stop)") == V("[(setmem (range 64 32) (sized 32 128))]"));
    CHECK(loop(few, word + read, "(stop)") == V("[]"));
    CHECK(loop(few, word, read + "(stop)") == V("[(setmem (range 64 32) (sized 32 128))]"));
    CHECK(loop("(lt loop1 (mem (range 0 32)))", word, "(stop)") == V("[(setmem (range 0 32) (sized 32 5))]"));
    // (left by a BREAK before the iteration writes it, read by what follows)
    CHECK(loop(few, "(if (lt 1 loop1) {(break loopid1)} {})" + word, word + read + "(stop)") == V("[]"));
    CHECK(loop(few, "(if (lt 1 loop1) {(break loopid1)} {})" + word, read + "(stop)") == V("[(setmem (range 64 32) (sized 32 128))]"));
    // (the branch that writes the word moves a variable to the scratch one,
    // read at it past the branches - or where that branch wasn't taken alone)
    const std::string moved = "{(setvar tmp1 256) (if (calldataload 4) {(setmem (range 64 32) (sized 32 1)) (setvar tmp1 0)} {})";
    CHECK(shown((moved + " (return (mem (range tmp1 32)))}").c_str()) == V("[(setmem (range 0 32) (sized 32 5))]"));
    CHECK(shown((moved + " (if (calldataload 4) {} {(return (mem (range tmp1 32)))}) (stop)}").c_str()) == V("[]"));
    CHECK(shown("{(setvar tmp1 (add 256 (and 0xe0 (calldataload 4)))) (if (calldataload 36) {(setmem (range 64 32) (sized 32 1)) (stop)} {})"
                " (return (mem (range tmp1 32)))}") == V("[]"));
}

// ---- random traces ----------------------------------------------------------------------------------------

namespace {

struct Rng {
    u64 s;
    u32 next(u32 n) {
        s = mix(s + 0x9e3779b97f4a7c15ull);
        return u32(s % n);
    }
    bool coin(u32 in = 2) { return next(in) == 0; }
};

Value sm(i64 x) { return Value::small(x); }

// A world whose calldata's words are small in some of the runs, and whose
// calls return from none to three words.
struct SmallWorld final : exec::SimpleHost {
    explicit SmallWorld(u64 seed) : seed_(seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const bool low = i >= 4 && (i - 4) % 32 == 31;
            calldata[i] = low ? u8(mix(seed * 31 + i)) : 0;
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
    exec::CallResult call(exec::CallKind kind, const Word256& target, const Word256& value,
                          std::span<const u8> input) override {
        exec::SimpleHost::call(kind, target, value, input);
        const u64 h = mix(seed_ + 77 * ++calls_);
        std::vector<u8> r(usize(h % 4) * 32, 0);
        for (usize i = 31; i < r.size(); i += 32) r[i] = u8(mix(h + i));
        return exec::CallResult{h % 5 != 0, std::move(r)};
    }

private:
    u64 seed_;
    u64 calls_ = 0;
};

// Traces as compilers' output has them: a pointer kept at 64, buffers at it
// (variables set to it, constants added), words and lengths written and read,
// calls whose results are copied there, tests that end the run, loops that
// fill, read and copy arrays, and allocate; and scratch words.
class Traces {
public:
    explicit Traces(u64 seed) : r_{seed} {}

    Value make() {
        std::vector<Value> out{write(sm(64), sm(32), word(sm(128)))};
        block(out, 0, 3 + r_.next(5));
        out.push_back(r_.coin(4) ? mk(Op::STOP) : mk(Op::RETURN, read()));
        return mk_trace(std::span<const Value>(out));
    }

private:
    static Value word(Value v) { return mk(Op::SIZED, sm(32), v); }
    static Value write(Value p, Value n, Value v) { return mk(Op::SETMEM, mk(Op::RANGE, p, n), v); }
    static Value mem(Value p, Value n) { return mk(Op::MEM, mk(Op::RANGE, p, n)); }
    static Value set(Value x, Value v) { return mk(Op::SETVAR, x, v); }
    static Value list(std::initializer_list<Value> l) { return mk_list(std::span<const Value>(l.begin(), l.size())); }
    Value tmp() { return Value::name(NameKind::TMP, ++tmps_); }
    // a small word of the calldata
    Value given(i64 mask) { return alg::band(sm(mask), mk(Op::CALLDATALOAD, sm(4 + 32 * r_.next(6)))); }
    Value rds() { return Value::leaf(Op::RETURNDATASIZE, calls_); }

    // a place: a scratch word, the pointer, a variable set to a place, a
    // loop's
    Value place() {
        const u32 k = r_.next(12);
        Value base;
        if (k < 3) return sm(32 * r_.next(4));
        if (k < 5)
            base = mem(sm(64), sm(32));
        else if (k < 6)
            base = sm(128 + 32 * r_.next(6));
        else if (!places_.empty())
            base = places_[r_.next(u32(places_.size()))];
        else
            base = sm(128);
        Value p = r_.coin() ? base : alg::add(base, sm(32 * r_.next(5)));
        if (calls_ && r_.coin(6)) p = alg::add(p, alg::mask(251, 5, 0, alg::add(sm(31), rds())));
        if (r_.coin(9)) p = alg::add(p, given(0xe0));
        if (!lengths_.empty() && r_.coin(6)) p = alg::add(p, lengths_[r_.next(u32(lengths_.size()))]);
        if (!steps_.empty() && r_.coin(4)) p = alg::add(p, alg::mul(sm(32), steps_[r_.next(u32(steps_.size()))]));
        return p;
    }
    Value length() {
        switch (r_.next(8)) {
            case 0: return sm(64);
            case 1: return sm(4);
            case 2: return calls_ ? alg::min({sm(32), rds()}) : sm(20);
            case 3: return given(0x7f);
            case 4: return alg::band(sm(0x7f), mem(place(), sm(32)));
            default: return sm(32);
        }
    }
    Value value() {
        switch (r_.next(7)) {
            case 0: return sm(i64(r_.next(200)));
            case 1: return given(0xff);
            case 2: return mem(place(), sm(32));
            case 3: return calls_ ? rds() : sm(7);
            case 4: return places_.empty() ? sm(128) : places_[r_.next(u32(places_.size()))];
            case 5: return mk(Op::CALLDATALOAD, sm(4 + 32 * r_.next(6)));
            default: return sm(i64(32 * r_.next(12)));
        }
    }
    Value read() { return mem(place(), length()); }
    Value test() {
        const Value a = r_.coin(3) && calls_ ? rds() : r_.coin(3) ? mem(place(), sm(32)) : given(0xff);
        const Value b = r_.coin(3) ? given(0xff) : sm(32 * i64(r_.next(4)));
        return alg::cmp(r_.coin() ? Op::LT : Op::GE, a, b);
    }

    void block(std::vector<Value>& out, u32 depth, u32 n) {
        for (u32 i = 0; i < n; ++i) {
            const u32 k = r_.next(24);
            if (k < 8) {
                // a word, or as many bytes as a length says
                if (r_.coin(5) && calls_) {
                    const Value len = r_.coin() ? rds() : alg::min({sm(32), rds()});
                    out.push_back(write(place(), len, mk(Op::RETURNDATA_BYTES, sm(calls_), sm(0), len)));
                } else if (r_.coin(6)) {
                    const Value len = length();
                    out.push_back(write(place(), len, mem(place(), len)));
                } else {
                    out.push_back(write(place(), sm(32), word(value())));
                }
            } else if (k < 11) {
                // (a word read back, a length: places are made of it)
                if (r_.coin(4)) {
                    const Value n = tmp();
                    out.push_back(set(n, r_.coin(3) ? alg::band(sm(0x1e0), mem(place(), sm(32))) : mem(place(), sm(32))));
                    lengths_.push_back(n);
                    continue;
                }
                // (one of those there set again, at times)
                const bool again = !set_.empty() && r_.coin(5);
                const Value x = again ? set_[r_.next(u32(set_.size()))] : tmp();
                out.push_back(set(x, r_.coin(4) ? place() : mem(sm(64), sm(32))));
                if (again) continue;
                places_.push_back(x);
                set_.push_back(x);
            } else if (k < 14) {
                // the pointer moved past a buffer
                Value to = r_.coin() || places_.empty() ? mem(sm(64), sm(32)) : places_.back();
                to = alg::add(to, calls_ && r_.coin() ? alg::mask(251, 5, 0, alg::add(sm(31), rds())) : sm(32 * r_.next(4)));
                out.push_back(write(sm(64), sm(32), word(to)));
            } else if (k < 16) {
                ++calls_;
                out.push_back(mk(Op::CALL, {sm(calls_), Value::leaf(Op::GAS), sm(0xdead), sm(0), None, r_.coin(3) ? None : read()}));
            } else if (k < 17) {
                out.push_back(mk(Op::LOG0, read()));
            } else if (k < 18) {
                out.push_back(mk(Op::STORE, {sm(256), sm(0), sm(i64(r_.next(4))), mem(place(), sm(32))}));
            } else if (k < 20) {
                out.push_back(mk(Op::IF, test(), mk_trace({mk(Op::REVERT, r_.coin() ? None : read())}), mk_trace({})));
            } else if (k < 22 && depth < 3) {
                const auto places = places_, sets = set_, lengths = lengths_;
                std::vector<Value> a, b;
                const u32 calls = calls_;
                block(a, depth + 1, 1 + r_.next(3));
                if (r_.coin(4)) a.push_back(mk(Op::RETURN, read()));
                places_ = places;
                set_ = sets;
                lengths_ = lengths;
                calls_ = calls;  // (a call's results are read on its own path only)
                if (r_.coin()) block(b, depth + 1, 1 + r_.next(2));
                places_ = places;
                set_ = sets;
                lengths_ = lengths;
                calls_ = calls;
                calls_seen_ += 8;
                out.push_back(mk(Op::IF, test(), mk_trace(std::span<const Value>(a)), mk_trace(std::span<const Value>(b))));
            } else if (depth < 3) {
                loop(out, depth);
            }
        }
    }
    void loop(std::vector<Value>& out, u32 depth) {
        const Value i = Value::name(NameKind::LOOP, ++loops_), id = Value::name(NameKind::LOOP_ID, loops_);
        const Value q = Value::name(NameKind::LOOP, ++loops_);
        const auto places = places_, sets = set_, lengths = lengths_;
        const auto steps = steps_;
        const u32 calls = calls_;
        const Value from = place();
        const i64 by = 32 * i64(r_.next(3));
        const Value bound = r_.coin() ? sm(1 + r_.next(4)) : given(3);
        // (no test at the head: left by a BREAK)
        const bool untested = r_.coin(5);
        steps_.push_back(i);
        places_.push_back(q);
        const Value next = mk(Op::CONTINUE, id, list({set(i, alg::add(sm(1), i)), set(q, alg::add(sm(by), q))}));
        std::vector<Value> body;
        around_.push_back(next);
        if (untested) body.push_back(mk(Op::IF, alg::cmp(Op::GE, i, bound), mk_trace({mk(Op::BREAK, id)}), mk_trace({})));
        block(body, depth + 1, 1 + r_.next(4));
        around_.pop_back();
        if (r_.coin(5))
            body.push_back(mk(Op::IF, test(), mk_trace({mk(Op::BREAK, id)}), mk_trace({})));
        // (on with the loop around it)
        if (!around_.empty() && r_.coin(3)) {
            const Value go = around_[r_.next(u32(around_.size()))];
            body.push_back(mk(Op::IF, test(), mk_trace({go}), mk_trace({})));
        }
        body.push_back(next);
        steps_ = steps;
        places_ = places;
        set_ = sets;
        lengths_ = lengths;
        calls_ = calls;
        out.push_back(mk(Op::WHILE, {untested ? sm(1) : alg::cmp(Op::LT, i, bound), mk_trace(std::span<const Value>(body)), id,
                                     list({set(i, sm(0)), set(q, from)})}));
    }

    Rng r_;
    u32 tmps_ = 0, loops_ = 0, calls_ = 0, calls_seen_ = 0;
    std::vector<Value> places_, steps_, around_, set_, lengths_;
};

// (a RETURN of no byte is a STOP)
bool same_end(const exec::Outcome& a, const exec::Outcome& b) {
    auto status = [](const exec::Outcome& o) {
        return o.status == exec::Status::Return && o.data.empty() ? exec::Status::Stop : o.status;
    };
    return status(a) == status(b) && a.data == b.data;
}

// what the run did, a slot stored in two parts, one line after the other,
// as stored once (split_lines writes the parts of a word so)
std::vector<exec::SimpleHost::Effect> effects_of(const SmallWorld& w) {
    using Sstore = exec::SimpleHost::Sstore;
    std::vector<exec::SimpleHost::Effect> r;
    for (const auto& e : w.effects) {
        const Sstore* s = std::get_if<Sstore>(&e);
        const Sstore* last = r.empty() ? nullptr : std::get_if<Sstore>(&r.back());
        if (s && last && s->slot == last->slot) r.pop_back();
        r.push_back(e);
    }
    return r;
}

// t runs in n worlds as each of `made`: the one that doesn't (made.size():
// none); bug: a run of t reads a result not there
usize other_run(Value t, std::span<const Value> made, int n, bool* bug) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        SmallWorld w1{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t);
        if (a.status == exec::Status::Bug) *bug = true;
        if (*bug) break;
        // (a place no run pays for: a write there ends the run - the memory
        // model's premise)
        if (a.status == exec::Status::Exhausted) continue;
        for (usize k = 0; k < made.size(); ++k) {
            if (made[k] == t || (k && made[k] == made[k - 1])) continue;
            SmallWorld w2{u64(s)};
            const exec::Outcome b = m.run(w2, fn, made[k]);
            if (!same_end(a, b) || effects_of(w1) != effects_of(w2)) {
                MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
                return k;
            }
        }
    }
    return made.size();
}

}  // namespace

// Deterministic (the seeds are the traces' numbers); PANORAMIX_DEAD_WRITES=N
// for more of them.
TEST_CASE("r12 dead writes: random traces run the same without them") {
    const char* more = std::getenv("PANORAMIX_DEAD_WRITES");
    const char* first = std::getenv("PANORAMIX_DEAD_WRITES_FROM");
    const u64 n = more ? std::strtoull(more, nullptr, 10) : 1500, from = first ? std::strtoull(first, nullptr, 10) : 0;
    const std::vector<Walk> ways = walks();
    std::vector<u64> kept(ways.size());
    u64 all = 0, bugs = 0;
    for (u64 seed = from; seed < from + n; ++seed) {
        Fixture fx;
        const Value t = Traces(seed * 1000003 + 17).make();
        std::vector<Value> made;
        for (const Walk& w : ways) made.push_back(dropped(t, w, seed % 2 == 0));
        bool bug = false;
        const usize k = other_run(t, made, 12, &bug);
        REQUIRE_MESSAGE(k == ways.size(), "trace " << seed << ", " << ways[k].name << "\n"
                                                   << dump_trace(t) << "\n->\n" << dump_trace(made[k]));
        bugs += bug;
        all += writes(t);
        for (usize i = 0; i < ways.size(); ++i) kept[i] += writes(made[i]);
    }
    // (the test tests something: writes went, writes stayed, the traces ran)
    MESSAGE("writes " << all << " -> " << kept[0] << " (" << kept[1] << " with no line to walk again, " << kept[2]
                      << " the quick walk), " << bugs << " of " << n << " traces left out");
    CHECK(kept[0] < kept[1]);
    CHECK(kept[1] < all);
    CHECK(kept[0] < kept[2]);
    CHECK(kept[0] > 0);
    CHECK(bugs * 4 < n);
}

// What was written before them, where no line of theirs is said to read it
// (entry_writes_read: asked going down from the write, then backward): the
// same without it.
TEST_CASE("r12 dead writes: random traces run the same without what the entry wrote for no one") {
    const char* more = std::getenv("PANORAMIX_DEAD_WRITES");
    const u64 n = more ? std::strtoull(more, nullptr, 10) : 1500;
    u64 all = 0, kept = 0, none = 0;
    for (u64 seed = 0; seed < n; ++seed) {
        Fixture fx;
        const Value t = Traces(seed * 1000003 + 41).make();
        // (its first line, the pointer's word, and a scratch word)
        const Value entry = mk_list({t[0], V(seed % 3 ? "(setmem (range 0 32) (sized 32 77))" : "(setmem (range 32 64) (data (sized 32 5) (sized 32 9)))")});
        const Value body = mk_trace(t.args().subspan(1));
        const Value read = simplify::entry_writes_read(entry, body);
        const auto run = [&](Value before) {
            std::vector<Value> lines(before.begin(), before.end());
            lines.insert(lines.end(), body.begin(), body.end());
            return mk_trace(std::span<const Value>(lines));
        };
        const Value made[1] = {run(read)};
        bool bug = false;
        const usize k = other_run(run(entry), made, 12, &bug);
        REQUIRE_MESSAGE(k == 1, "trace " << seed << ": " << dump(read) << " of " << dump(entry) << "\n" << dump_trace(body));
        all += entry.size();
        kept += read.size();
        none += read.size() == 0;
    }
    MESSAGE("entry writes " << all << " -> " << kept << ", none for " << none << " of " << n);
    CHECK(none > n / 20);
    CHECK(kept > n / 4);
}

// The whole simplifier on them - its rounds with the quick walk, then with the
// exact one -, the same way (PANORAMIX_DEAD_WRITES_WHOLE=N for more).
TEST_CASE("r12 dead writes: random traces simplified run the same") {
    const char* more = std::getenv("PANORAMIX_DEAD_WRITES_WHOLE");
    const char* first = std::getenv("PANORAMIX_DEAD_WRITES_FROM");
    const u64 n = more ? std::strtoull(more, nullptr, 10) : 200, from = first ? std::strtoull(first, nullptr, 10) : 0;
    u64 bugs = 0;
    for (u64 seed = from; seed < from + n; ++seed) {
        Fixture fx;
        const Value t = Traces(seed * 1000003 + 29).make();
        simplify::SimplifyOptions so;
        so.fresh_memory = seed % 2 == 0;
        const Value made[1] = {simplify::simplify_trace(t, so)};
        bool bug = false;
        const usize k = other_run(t, made, 12, &bug);
        REQUIRE_MESSAGE(k == 1, "trace " << seed << "\n" << dump_trace(t) << "\n->\n" << dump_trace(made[0]));
        bugs += bug;
    }
    CHECK(bugs * 4 < n);
}
