// Round 12: what a variable holds, read as the variable.
//
// A read of memory the passes left raw - the whole word a variable was set to,
// or bytes of it -, with nothing written there since, is the variable in the
// last walk (simplify.hpp held_reads): the write that stood between may have
// gone since the walk that would have resolved it.
//
// Every pass is checked by running the trace before and after in the trace
// machine on random worlds.
#include "r8_support.hpp"

using namespace pan;
using namespace r8;

namespace {

Value held(const std::string& text) {
    const Value t = V(text);
    Vars vars(t);
    const Value u = simplify::held_reads(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the subterms of v that are part (each occurrence)
u32 count_of(Value v, Value part) {
    if (v == part) return 1;
    if (!(v.is_expr() || v.is_list())) return 0;
    u32 n = 0;
    for (Value a : v.args()) n += count_of(a, part);
    return n;
}

}  // namespace

TEST_CASE("r12 held reads: memory a variable of the trace still holds, whole and in part") {
    Fixture fx;
    const std::string at = "(add 160 (mask_shl 5 5 0 (calldataload 4)))", past = "(add 172 (mask_shl 5 5 0 (calldataload 4)))";
    const std::string set = "(setmem (range " + at + " 32) (sized 32 (storage 256 0 5))) (setvar tmp1 (mem (range " + at + " 32)))";
    // the word, its low 20 bytes; a test, a value a slot is given
    Value u = held("{" + set + " (log1 (mem (range " + at + " 32)) 7) (log1 (mem (range " + past + " 20)) 8)"
                   " (if (gt (mem (range " + at + " 32)) 9) {(store 256 0 6 (mem (range " + past + " 20)))} {}) (stop)}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 1, dump_trace(u));  // (the variable's own)
    CHECK_MESSAGE(count_of(u, V("(sized 32 tmp1)")) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(sized 20 (mask_shl 160 0 0 tmp1))")) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(gt tmp1 9)")) == 1, dump_trace(u));
    // in a loop that writes elsewhere, and past it
    const auto loop = [](const std::string& body) {
        return " (while (lt loop0 3) {" + body + " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})";
    };
    const std::string read = " (log1 (mem (range " + at + " 32)) 7)";
    u = held("{" + set + loop(read + " (setmem (range 0 32) (sized 32 loop0))") + read + " (stop)}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 1, dump_trace(u));
    // past a write that may be there, in the lines or in the loop; past the
    // variable set again: the memory itself
    u = held("{" + set + " (setmem (range (mask_shl 8 0 0 (calldataload 36)) 32) (sized 32 3))" + read + " (stop)}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 2, dump_trace(u));
    u = held("{" + set + loop(read + " (setmem (range (mask_shl 8 0 0 (calldataload 36)) 32) (sized 32 loop0))") + " (stop)}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 2, dump_trace(u));
    u = held("{" + set + " (setvar tmp1 (calldataload 36))" + read + " (stop)}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 2, dump_trace(u));
    // (what is known and no variable holds stays a read: this walk names only)
    u = held("{(setmem (range " + at + " 32) (sized 32 (calldataload 36)))" + read + " (stop)}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 1, dump_trace(u));
}

TEST_CASE("r12 held reads: a line two branches share stays one, a name stays the one it is") {
    Fixture fx;
    // the ending both branches have (the folder writes it once, after the if):
    // a variable holds its word on one path only
    const std::string word = "(mem (range 160 32))", made = "(setmem (range 160 32) (sized 32 (storage 256 0 5)))", end = "(log1 " + word + " 7) (stop)";
    Value u = held("{(if (calldataload 4) {" + made + " (setvar tmp1 " + word + ") (log1 tmp1 8) " + end + "} {" + made + " " + end + "})}");
    CHECK_MESSAGE(count_of(u, V("(log1 " + word + " 7)")) == 2, dump_trace(u));
    // (two endings that aren't one: the variable where it holds the word)
    u = held("{(if (calldataload 4) {" + made + " (setvar tmp1 " + word + ") (log1 tmp1 8) " + end + "} {" + made + " (log1 " + word + " 9) (stop)})}");
    CHECK_MESSAGE(count_of(u, V("(log1 " + word + " 7)")) == 0, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(log1 " + word + " 9)")) == 1, dump_trace(u));
    // (both branches hold the variable: the line reads it, one line still)
    u = held("{" + made + " (setvar tmp1 " + word + ") (if (calldataload 4) {(log1 3 5) (log1 " + word + " 7)} {(log1 " + word + " 7)})"
             " (stop)}");
    CHECK_MESSAGE(count_of(u, V("(log1 " + word + " 7)")) == 0, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(log1 (sized 32 tmp1) 7)")) == 2, dump_trace(u));
    // of two variables that hold one word each line keeps the one it reads
    u = held("{" + made + " (setvar tmp1 " + word + ") (setvar tmp2 " + word + ") (log1 tmp1 7) (log1 (add 1 tmp1) 8) (log1 tmp2 9) (stop)}");
    CHECK_MESSAGE(count_of(u, V("(log1 tmp1 7)")) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(log1 (add 1 tmp1) 8)")) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(log1 tmp2 9)")) == 1, dump_trace(u));
}
