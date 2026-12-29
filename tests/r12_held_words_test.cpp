// Round 12: what a variable holds, read as the variable.
//
//  - a read of memory the passes left raw - the whole word a variable was set
//    to, or bytes of it -, with nothing written there since, is the variable
//    in the last walk (simplify.hpp held_reads): the write that stood between
//    may have gone since the walk that would have resolved it;
//  - a word of memory made of a slot a variable holds, past a line that may
//    store the slot anew (a call), is made of the variable (MemState::hold_slot):
//    `approve`'s data encoded from `token` before the call and passed on after
//    it, `_6 = token` the code's own local;
//  - a wide hash only the slots of mappings read - `stor8[sha3(targets, values,
//    ...)]`, a timelock's id of a batch, in line after line - is named where the
//    first of them reads it (vars.cpp wide_key_cands);
//  - a word of calldata at an offset the calldata says, when it prints wide -
//    `cd[_param1 + cd[32 * idx + _param1 + 36] + 100]` - is named where a test, a
//    key, the bytes of a call or of an event read it more than once (wide_cd);
//  - the first bytes of a word a call returned, at the top of a word, print as
//    that word's top bits, `Mask(32, 224, ext_call.return_data[0])`.
//
// Every pass is checked by running the trace before and after in the trace
// machine on random worlds.
#include "r8_support.hpp"

#include "output/output.hpp"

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

Value named(const std::string& text) {
    const Value t = V(text), u = simplify::name_values(t);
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
    const std::string read = " (log1 (mem (range " + at + " 32)) 7)", after = " (log1 (mem (range " + at + " 32)) 9)";
    u = held("{" + set + loop(read + " (setmem (range 0 32) (sized 32 loop0))") + after + " (stop)}");
    CHECK_MESSAGE(count_op(u, Op::MEM) == 1, dump_trace(u));
    // (one line, in the loop and past it)
    u = held("{" + set + loop(read) + read + " (stop)}");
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
    // an encoding whose length is that word: its array, read once the length is a
    // variable
    u = held("{" + set + " (log1 (data (sized 32 32) (mem (range " + at + " 32)) (mem (range (add 192 (mask_shl 5 5 0 (calldataload 4)))"
             " (mul 32 (mem (range " + at + " 32)))))) 7) (stop)}");
    CHECK_MESSAGE(count_op(u, Op::ARR) == 1, dump_trace(u));
}

// A word of a buffer that several lines still read raw, no variable holding it any
// more: a variable, set before the first of them (c00419's length of the bytes
// a call is given: a loop's test, the zeroes' place, the data's length).
TEST_CASE("r12 held reads: a word of a buffer that several lines read gets a name") {
    Fixture fx;
    const std::string w = "(mem (range (add 32 tmp1) 32))";
    const auto text = [&](const std::string& between) {
        return "{(setvar tmp1 (mem (range 64 32))) (setmem (range (add 32 tmp1) 32) (sized 32 (mask_shl 6 0 0 (calldataload 4))))"
               " (setmem (range (add 96 tmp1) 32) " + w + ")" + between +
               " (while (lt loop0 " + w + ") {(setmem (range (add 128 tmp1 loop0) 32) (sized 32 loop0)) (continue loopid1 {(setvar loop0 (add 32 loop0))})}"
               " loopid1 {(setvar loop0 0)}) (log1 (mem (range (add 128 tmp1) " + w + ")) 9) (stop)}";
    };
    Value u = held(text(""));
    CHECK_MESSAGE(count_of(u, V(w.c_str())) == 1, dump_trace(u));
    // (another word perhaps past a write: the first line's own read stays)
    u = held(text(" (setmem (range (mask_shl 8 0 0 (calldataload 36)) 32) (sized 32 3))"));
    CHECK_MESSAGE(count_of(u, V(w.c_str())) == 2, dump_trace(u));
    // (one line alone: as it was)
    const std::string once = "{(setvar tmp1 (mem (range 64 32))) (store 256 0 1 (add 1 " + w + ")) (stop)}";
    CHECK_MESSAGE(held(once) == V(once.c_str()), once);
}

TEST_CASE("r12 held reads: a line two branches share stays one, a name stays the one it is") {
    Fixture fx;
    // the ending both branches have (the folder writes it once, after the if):
    // a variable holds its word on one path only
    const std::string word = "(mem (range 160 32))", made = "(setmem (range 160 32) (sized 32 (storage 256 0 5)))", end = "(log1 " + word + " 7) (stop)";
    Value u = held("{(if (calldataload 4) {" + made + " (setvar tmp1 " + word + ") (log1 tmp1 8) " + end + "} {" + made + " " + end + "})}");
    CHECK_MESSAGE(count_of(u, V("(log1 " + word + " 7)")) == 2, dump_trace(u));
    // (its branches with it)
    const std::string nested = "(if (gt " + word + " 5) {(log1 " + word + " 7)} {}) (stop)";
    u = held("{(if (calldataload 4) {" + made + " (setvar tmp1 " + word + ") (log1 tmp1 8) " + nested + "} {" + made + " " + nested + "})}");
    CHECK_MESSAGE(count_of(u, V("(log1 " + word + " 7)")) == 2, dump_trace(u));
    // one the variable holds in each of its places: the variable in both, one
    // line still
    u = held("{" + made + " (setvar tmp1 " + word + ") (if (calldataload 4) {(store 256 0 1 5) " + end + "} {(store 256 0 2 5) " + end + "})}");
    CHECK_MESSAGE(count_of(u, V("(log1 (sized 32 tmp1) 7)")) == 2, dump_trace(u));
    // (two endings that aren't one: the variable where it holds the word)
    u = held("{(if (calldataload 4) {" + made + " (setvar tmp1 " + word + ") (log1 tmp1 8) " + end + "} {" + made + " (log1 " + word + " 9) (stop)})}");
    CHECK_MESSAGE(count_of(u, V("(log1 " + word + " 7)")) == 0, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(log1 " + word + " 9)")) == 1, dump_trace(u));
    // of two variables that hold one word each line keeps the one it reads
    u = held("{" + made + " (setvar tmp1 " + word + ") (setvar tmp2 " + word + ") (log1 tmp1 7) (log1 (add 1 tmp1) 8) (log1 tmp2 9) (stop)}");
    CHECK_MESSAGE(count_of(u, V("(log1 tmp1 7)")) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(log1 (add 1 tmp1) 8)")) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(log1 tmp2 9)")) == 1, dump_trace(u));
}

TEST_CASE("r12 held slots: a word made of a slot that a variable holds, past a store of the slot") {
    Fixture fx;
    const std::string token = "(storage 160 0 5)", store = " (store 256 0 5 (calldataload 4))", local = "(setvar tmp6 " + token + ")";
    const auto log = [](const std::string& text, Value& u) {
        u = mems(text.c_str());
        const Value l = find_line(u, Op::LOG1);
        REQUIRE(!l.nil());
        return l[0];
    };
    Value u;
    // computed from it: a selector over its top bytes
    const std::string over = "(setmem (range 128 32) (sized 32 (or 0x095ea7b300000000000000000000000000000000000000000000000000000000"
                             " (storage 128 32 5))))";
    const Value w = log("{" + local + over + store + " (log1 (mem (range 128 32)) tmp6) (stop)}", u);
    CHECK_MESSAGE(!has_op(w, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(!has_op(w, Op::STORAGE), dump_trace(u));
    CHECK_MESSAGE(count_of(w, V("tmp6")) == 1, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));  // (no name for the word)
    // the bytes of a call's data, not a word's: the field at the end
    const Value d = log("{" + local + "(setmem (range 128 52) (data (sized 32 (calldataload 36)) (sized 20 " + token + ")))" + store +
                            " (log1 (mem (range 128 52)) tmp6) (stop)}",
                        u);
    CHECK_MESSAGE(d == V("(data (sized 32 (calldataload 36)) (sized 20 tmp6))"), dump_trace(u));
    // not where the variable holds something else by then: set again, the slot
    // stored between the two; nor for more of the slot than it holds
    const auto holds = [&](const std::string& before, const std::string& word) {
        const Value r = log("{" + local + before + "(setmem (range 128 52) (data (sized 32 (calldataload 36)) (sized 20 " + word + ")))" +
                                store + " (log1 (mem (range 128 52)) tmp6) (stop)}",
                            u);
        return count_of(r, V("tmp6")) != 0;
    };
    CHECK(holds("", token));
    CHECK(!holds(" (setvar tmp6 (calldataload 68)) ", token));
    CHECK(!holds(" (store 256 0 5 (calldataload 68)) ", token));
    CHECK(!holds("", "(mask_shl 160 0 0 (storage 192 64 5))"));
}

TEST_CASE("r12 slot key names: a wide hash that only the slots of mappings read") {
    Fixture fx;
    const auto hash = [](std::initializer_list<int> at) {
        std::string r = "(sha3 (sized 32 128)";
        for (int k : at) r += " (sized 32 (calldataload (add " + std::to_string(k) + " (calldataload 4))))";
        return r + ")";
    };
    const std::string wide = hash({36, 68, 100, 132, 164});
    const auto slot_of = [](const std::string& h, const std::string& n) { return "(sha3 (sized 32 " + h + ") (sized 32 " + n + "))"; };
    const auto slot = [&](const std::string& n) { return slot_of(wide, n); };
    Value u = named("{(if (storage 256 0 " + slot("8") + ") {(revert None)} {}) (store 256 0 " + slot("8") + " 1) (store 256 0 " +
                    slot("9") + " (calldataload 4)) (stop)}");
    CHECK_MESSAGE(count_of(u, V(wide)) == 1, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
    // (a narrower one: as it was)
    u = named("{(if (storage 256 0 " + slot_of(hash({36, 68}), "8") + ") {(revert None)} {}) (store 256 0 " + slot_of(hash({36, 68}), "8") +
              " 1) (stop)}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    // (read by one line: as it is there)
    u = named("{(store 256 0 " + slot("8") + " 1) (stop)}");
    CHECK_MESSAGE(count_of(u, V(slot("8"))) == 1, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
}

TEST_CASE("r12 calldata names: a word at an offset the calldata says, in a test, a key, an event's data") {
    Fixture fx;
    // cd[cd[32 * cd[36] + cd[4] + 36] + cd[4] + 100]
    const std::string word = "(calldataload (add 100 (calldataload 4) (calldataload (add 36 (calldataload 4) (mul 32 (calldataload 36))))))";
    const std::string key = "(sha3 (sized 32 " + word + ") (sized 32 7))", test = "(if (gt " + word + " 100) {(revert None)} {})";
    Value u = named("{" + test + " (store 256 0 " + key + " 1) (stop)}");
    CHECK_MESSAGE(count_of(u, V(word)) == 1, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
    // the offset and the length of the bytes an event is given
    u = named("{(log1 (calldata_bytes (add 36 " + word + ") (mask_shl 5 0 0 " + word + ")) 7) (stop)}");
    CHECK_MESSAGE(count_of(u, V(word)) == 1, dump_trace(u));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
    // read once; a word that prints short
    u = named("{" + test + " (stop)}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    const std::string narrow = "(calldataload (add 4 (calldataload 36)))";
    u = named("{(if (gt " + narrow + " 100) {(revert None)} {}) (log1 (sized 32 " + narrow + ") 7) (stop)}");
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
}

TEST_CASE("r12 text reads: a name the last line of both branches reads is read once") {
    Fixture fx;
    // (a word of a buffer both branches read: one name before the if; the
    // line both end with is one line of the text, after it)
    const std::string word = "(mem (range (add 32 (mask_shl 8 0 0 (calldataload 4))) 32))";
    const auto text = [&](const std::string& topic) {
        return "{(if (calldataload 36) {(store 256 0 1 5) (log1 (sized 32 " + word + ") 7) (stop)} {(store 256 0 2 5) (log1 (sized 32 " + word + ") " +
               topic + ") (stop)})}";
    };
    Value u = named(text("7"));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 0, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(word)) == 2, dump_trace(u));
    u = named(text("9"));
    CHECK_MESSAGE(count_op(u, Op::SETVAR) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(word)) == 1, dump_trace(u));
}

TEST_CASE("r12 forms: the first bytes of a returned word at the top of a word") {
    Fixture fx;
    const auto print = [](const std::string& text) { return output::print_exp(V(text)); };
    // (2^224, 2^96 times them: the sums' form of the shift)
    const std::string p224 = dump(EvmInt::pow2(224).value()), p96 = dump(EvmInt::pow2(96).value()), p248 = dump(EvmInt::pow2(248).value());
    CHECK(print("(mul " + p224 + " (returndata_bytes 1 0 4))") == "Mask(32, 224, ext_call.return_data[0])");
    CHECK(print("(mul " + p96 + " (returndata_bytes 1 64 20))") == "Mask(160, 96, ext_call.return_data[64])");
    // the calldata's, compared with a constant: the bytes
    const std::string zeros(62, '0');
    CHECK(print("(eq (mask_shl 8 248 0 (calldataload (add 36 tmp1))) 0x22" + zeros + ")") == "call.data[_1 + 36 len 1] == 0x22");
    CHECK(print("(iszero (eq (mask_shl 32 224 0 (calldataload tmp1)) 0x150b7a02" + std::string(56, '0') + "))") ==
          "call.data[_1 len 4] != 0x150b7a02");
    CHECK(print("(eq (mask_shl 8 248 0 (calldataload tmp1)) 0x22" + std::string(61, '0') + "1)").starts_with("Mask(8, 248, "));
    // (a key packed as a text and an address after it, the address across two
    // words: 15 bytes of text, 17 of the address, then its last 3)
    const std::string key = "(sha3 (sized 32 (or 0x696e746572657374456e61626c65640000000000000000000000000000000000 (mask_shl 136 24 -24 param1)))"
                            " (sized 3 (mask_shl 24 0 0 param1)))";
    CHECK(print(key) == "sha3('interestEnabled', Bytes(20, address(_param2)))");
    // (another number's low bytes, a text over the address's bytes: as they are)
    CHECK(!print("(sha3 (sized 32 (or 0x696e746572657374456e61626c65640000000000000000000000000000000000 (mask_shl 136 24 -24 param1)))"
                 " (sized 3 (mask_shl 24 0 0 param2)))").contains("Bytes(20, "));
    CHECK(!print("(sha3 (sized 32 (or 0x696e746572657374456e61626c65640100000000000000000000000000000000 (mask_shl 136 24 -24 param1)))"
                 " (sized 3 (mask_shl 24 0 0 param1)))").contains("Bytes(20, "));
    // (the end of a word, bytes at a place the function computes: the slice)
    CHECK(print("(mask_shl 32 0 224 (returndata_bytes 1 28 4))") == "ext_call.return_data[28 len 4] << 224");
    CHECK(print("(mask_shl 8 0 248 (returndata_bytes 1 tmp1 1))") == "ext_call.return_data[_1 len 1] << 248");
    CHECK(!print("(mul " + p224 + " (returndata_bytes 1 28 4))").contains("Mask("));
    CHECK(!print("(mul " + p248 + " (returndata_bytes 1 tmp1 1))").contains("Mask("));
    CHECK(!print("(mul " + p96 + " (returndata_bytes 1 0 4))").contains("Mask("));
}
