// Round 12, package 4: what lines one after the other write to words next to each
// other - zeroes, words copied from words next to each other, the words a call
// takes - is one line of the text (output/fold.cpp joined_writes). The traces run
// before and after in the trace machine.
#include "r8_support.hpp"

#include "output/output.hpp"

using namespace pan;
using namespace r8;

namespace {

// a function that writes at a place of the calldata, then returns 256 bytes of
// it: folded, checked by running both
Value folded(const std::string& lines) {
    const Value t = V("{(setvar tmp1 (mask_shl 10 0 0 (calldataload 4))) (setmem (range tmp1 128) (calldata_bytes 36 128)) " + lines +
                      " (return (mem (range tmp1 256)))}");
    const Value u = output::fold(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
std::string zero(const std::string& at, int n = 32) {
    return " (setmem (range " + at + " " + std::to_string(n) + ") (sized " + std::to_string(n) + " 0))";
}
// the writes of u after its two first lines
std::vector<Value> writes(Value u) {
    std::vector<Value> out;
    for (u32 i = 2; i < u.size(); ++i)
        if (u[i].is(Op::SETMEM, 2)) out.push_back(u[i]);
    return out;
}
Value line(const std::string& at, int n) {
    const Value t = V("{" + zero(at, n) + "}");
    return t[0];
}

}  // namespace

TEST_CASE("r12 joined writes: the words of an object given zero are one line") {
    Fixture fx;
    // four words in a row, whatever their order
    for (const std::string& s : {zero("tmp1") + zero("(add 32 tmp1)") + zero("(add 64 tmp1)") + zero("(add 96 tmp1)"),
                                 zero("(add 96 tmp1)") + zero("(add 32 tmp1)") + zero("tmp1") + zero("(add 64 tmp1)")}) {
        const Value u = folded(s);
        const auto w = writes(u);
        REQUIRE(w.size() == 1);
        CHECK(w[0] == line("tmp1", 128));
        const std::string text = output::print_trace(u);
        CHECK_MESSAGE(text.find("mem[_1 len 128] = 0\n") != std::string::npos, text);
    }
    // two stretches: a line each, where the first of each was
    {
        const auto w = writes(folded(zero("(add 160 tmp1)") + zero("tmp1") + zero("(add 32 tmp1)") + zero("(add 192 tmp1)")));
        REQUIRE(w.size() == 2);
        CHECK(w[0] == line("(add 160 tmp1)", 64));
        CHECK(w[1] == line("tmp1", 64));
    }
    // bytes that overlap, that are no word
    {
        const auto w = writes(folded(zero("(add 5 tmp1)", 40) + zero("(add 8 tmp1)") + zero("(add 45 tmp1)", 3)));
        REQUIRE(w.size() == 1);
        CHECK(w[0] == line("(add 5 tmp1)", 43));
    }
    // in the branches of an if, in a loop's body
    {
        const Value u = folded("(if (calldataload 36) {" + zero("tmp1") + zero("(add 32 tmp1)") + "} {(store 256 0 1 2)})"
                               " (while (lt loop1 2) {" + zero("(add 64 tmp1 (mul 64 loop1))") + zero("(add 96 tmp1 (mul 64 loop1))") +
                               " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])");
        CHECK_MESSAGE(count_op(u, Op::SETMEM) == 3, dump_trace(u));
    }
}

TEST_CASE("r12 joined writes: what isn't zeroes side by side stays a line each") {
    Fixture fx;
    // a gap; another value between them (0, 7 then: two words, one line); a line that is no write
    CHECK(writes(folded(zero("tmp1") + zero("(add 64 tmp1)"))).size() == 2);
    CHECK(writes(folded(zero("tmp1") + " (setmem (range (add 32 tmp1) 32) (sized 32 7))" + zero("(add 32 tmp1)") + zero("(add 64 tmp1)"))).size() == 2);
    CHECK(writes(folded(zero("tmp1") + " (store 256 0 1 2)" + zero("(add 32 tmp1)"))).size() == 2);
    // places no number apart; a place read from memory, which the write before may move
    CHECK(writes(folded(zero("tmp1") + zero("(add tmp1 (mask_shl 7 0 0 (calldataload 68)))"))).size() == 2);
    CHECK(writes(folded(" (setmem (range 1024 32) (sized 32 1024))" + zero("(mem (range 1024 32))") + zero("(add 32 (mem (range 1024 32)))"))).size() == 3);
}

namespace {

// a word at `from` copied to `to`
std::string copied(const std::string& to, const std::string& word) { return " (setmem (range " + to + " 32) (sized 32 " + word + "))"; }
std::string plus(int k, const std::string& p) { return k ? "(add " + std::to_string(k) + " " + p + ")" : p; }
std::string mem_at(const std::string& p) { return "(mem (range " + p + " 32))"; }
// the write of 64 bytes at tmp1, whatever block it is in
Value find_word_copy(Value v) {
    if (v.is(Op::SETMEM, 2) && v[0] == V("(range tmp1 64)")) return v;
    if (v.is_expr() || v.is_list())
        for (Value a : v.args())
            if (const Value r = find_word_copy(a); !r.nil()) return r;
    return Value();
}

}  // namespace

TEST_CASE("r12 joined writes: a struct's words copied one by one are the copy of its bytes") {
    Fixture fx;
    const std::string there = "(setvar tmp2 (mask_shl 9 0 0 (calldataload 36))) (setmem (range tmp2 128) (calldata_bytes 68 128))";
    // from memory, nothing told of the two places: in the order of the lines - what
    // the first words leave where the ranges meet is what the next ones read
    {
        std::string s = there;
        for (int k : {0, 32, 64}) s += copied(plus(k, "tmp1"), mem_at(plus(k, "tmp2")));
        const Value u = folded(s);
        const auto w = writes(u);
        REQUIRE(w.size() == 2);
        CHECK(w[1][0] == V("(range tmp1 96)"));
        CHECK(w[1][1] == V("(wordwise (mem (range tmp2 96)) tmp1 1)"));
        // (as the text says it: tests/text_interp_test.cpp runs such lines)
        const std::string text = output::print_trace(u);
        CHECK_MESSAGE(text.find("mem[_1 len 96] = mem[_2 len 96]  # word by word\n") != std::string::npos, text);
    }
    // places a number apart: no word written is read later, or one is
    for (const auto& [to, from, plain] : {std::tuple{96, 0, true}, {0, 32, true}, {64, 0, false}, {32, 0, false}}) {
        std::string s = there;
        for (int k : {0, 32, 64}) s += copied(plus(to + k, "tmp2"), mem_at(plus(from + k, "tmp2")));
        const auto w = writes(folded(s));
        REQUIRE(w.size() == 2);
        CHECK(w[1][1].is(Op::MEM) == plain);
        CHECK(w[1][1].is(Op::WORDWISE) == !plain);
    }
    // from the calldata, from what a call returned
    {
        const std::string q = "(mask_shl 9 0 0 (calldataload 68))";
        const auto w = writes(folded(copied("tmp1", "(calldataload (add 4 " + q + "))") + copied("(add 32 tmp1)", "(calldataload (add 36 " + q + "))")));
        REQUIRE(w.size() == 1);
        CHECK(w[0][0] == V("(range tmp1 64)"));
        CHECK(w[0][1] == V("(calldata_bytes (add 4 " + q + ") 64)"));
    }
    {
        const auto w = writes(folded("(call 1 gas 0xdead 0 None None) (if (lt (returndatasize 1) 64) {(revert None)} {})" +
                                     copied("(add 64 tmp1)", "(returndata_bytes 1 0 32)") + copied("(add 96 tmp1)", "(returndata_bytes 1 32 32)")));
        REQUIRE(w.size() == 1);
        CHECK(w[0][1] == V("(returndata_bytes 1 0 64)"));
    }
    // a word of another place, to another place, a part of it, a place read from memory
    CHECK(writes(folded(there + copied("tmp1", mem_at("tmp2")) + copied("(add 32 tmp1)", mem_at("(add 64 tmp2)")))).size() == 3);
    CHECK(writes(folded(there + copied("tmp1", mem_at("tmp2")) + copied("(add 64 tmp1)", mem_at("(add 32 tmp2)")))).size() == 3);
    CHECK(writes(folded(there + copied("tmp1", mem_at("tmp2")) + copied("(add 32 tmp1)", "(mask_shl 160 0 0 " + mem_at("(add 32 tmp2)") + ")"))).size() == 3);
    CHECK(writes(folded(" (setmem (range 1024 32) (sized 32 1024))" + copied("1024", mem_at("(mem (range 1024 32))")) +
                        copied("1056", mem_at("(add 32 (mem (range 1024 32)))"))))
              .size() == 3);
}

TEST_CASE("r12 joined writes: words of the calldata are its bytes where no word's offset wraps") {
    Fixture fx;
    // two words of the calldata from q on, one line: whether it says their bytes, or
    // each word by itself
    const auto words = [](const std::string& q) { return copied("tmp1", "(calldataload " + plus(4, q) + ")") + copied("(add 32 tmp1)", "(calldataload " + plus(36, q) + ")"); };
    const auto bytes = [&](const std::string& before, const std::string& q, const std::string& after = "") {
        const Value u = folded(before + words(q) + after);
        const Value w = find_word_copy(u);
        REQUIRE(!w.nil());
        if (w[1].is(Op::WORDWISE)) {
            CHECK(w[1] == V("(wordwise (calldata_bytes " + plus(4, q) + " 64) tmp1 1)"));
            const std::string text = output::print_trace(u);
            CHECK_MESSAGE(text.find(" + 4 len 64]  # word by word\n") != std::string::npos, text);
        } else {
            CHECK(w[1] == V("(calldata_bytes " + plus(4, q) + " 64)"));
        }
        return w[1].is(Op::CALLDATA_BYTES);
    };
    // nothing tells of tmp2, a word: 2^256 - 36 + 36 is the first word
    const std::string word = "(setvar tmp2 (calldataload 36))", stop = " {(revert None)} {})";
    CHECK_FALSE(bytes(word, "tmp2"));
    // a test before that goes on one way; that holds where they are; of no use
    CHECK(bytes(word + "(if (gt tmp2 0xffffffffffffffff)" + stop, "tmp2"));
    CHECK(bytes(word + "(if (lt tmp2 4096) {(store 256 0 1 2)}" + stop, "tmp2") == false);
    CHECK(bytes(word + "(if (lt tmp2 4096) {(store 256 0 1 2)} {(revert None)})", "tmp2"));
    CHECK(bytes(word + "(if (lt tmp2 4096) {", "tmp2", "} {(store 256 0 1 2)})"));
    CHECK_FALSE(bytes(word + "(if (lt tmp2 4096) {(store 256 0 1 2)} {", "tmp2", "})"));
    CHECK_FALSE(bytes(word + "(if (gt tmp2 4096) {(store 256 0 1 2)} {})", "tmp2"));
    CHECK_FALSE(bytes(word + "(if (lt tmp2 4096)" + stop, "tmp2"));
    // the name another word since; a loop's names, a word each turn
    CHECK_FALSE(bytes(word + "(if (gt tmp2 0xffffffff)" + stop + "(setvar tmp2 (calldataload 68))", "tmp2"));
    CHECK(bytes("(while (lt loop1 2) {", "loop1", " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])"));
    CHECK_FALSE(bytes(word + "(if (gt tmp2 0xffffffff)" + stop + "(while (lt loop1 2) {", "tmp2",
                      " (setvar tmp2 (calldataload (add 68 (mul 32 loop1)))) (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])"));
    // two words whose offsets do wrap: the last word there is, then the first
    {
        const std::string last = "0x" + std::string(62, 'f') + "e0";
        const Value u = folded(copied("tmp1", "(calldataload " + last + ")") + copied("(add 32 tmp1)", "(calldataload 0)"));
        const auto w = writes(u);
        REQUIRE(w.size() == 1);
        CHECK(w[0][1] == V("(wordwise (calldata_bytes " + last + " 64) tmp1 1)"));
    }
    // what a call returned, at a place of the calldata
    {
        const auto w = writes(folded("(call 1 gas 0xdead 0 None None)" + word + copied("tmp1", "(returndata_bytes 1 tmp2 32)") +
                                     copied("(add 32 tmp1)", "(returndata_bytes 1 (add 32 tmp2) 32)")));
        REQUIRE(w.size() == 1);
        CHECK(w[0][1] == V("(wordwise (returndata_bytes 1 tmp2 64) tmp1 1)"));
    }
}

TEST_CASE("r12 joined writes: a function's bytes and its arguments are the data they make") {
    Fixture fx;
    const auto word = [](int k, const std::string& v) { return " (setmem (range " + plus(k, "tmp1") + " 32) (sized 32 " + v + "))"; };
    const std::string call = "0x7d9d6074" + std::string(56, '0'), a = "caller", b = "(mask_shl 160 0 0 (calldataload 36))";
    {
        const Value u = folded(word(0, call) + word(4, a) + word(36, b));
        const auto w = writes(u);
        REQUIRE(w.size() == 1);
        CHECK(w[0] == V("{(setmem (range tmp1 68) (data (sized 4 0x7d9d6074) (sized 32 caller) (sized 32 " + b + ")))}")[0]);
        const std::string text = output::print_trace(u);
        CHECK_MESSAGE(text.find("mem[_1 len 68] = Bytes(4, 0x7d9d6074), caller, ") != std::string::npos, text);
    }
    // after other words: the call's data is a line of its own
    {
        const auto w = writes(folded(word(0, "1") + word(32, a) + word(64, call) + word(68, a)));
        REQUIRE(w.size() == 2);
        CHECK(w[0][0] == V("(range tmp1 64)"));
        CHECK(w[1][0] == V("(range (add 64 tmp1) 36)"));
    }
    // (a number with bytes after its first four, which the next line writes over)
    CHECK(writes(folded(word(0, "0x7d9d607400" + std::string(52, '0') + "01") + word(4, a))).size() == 2);
    // a word that a line reads by itself keeps its line; what memory says is no word of them
    {
        const auto w = writes(folded(word(0, "1") + word(32, a) + word(64, b) + word(96, a) + " (store 256 0 1 (mem (range (add 32 tmp1) 32)))"));
        REQUIRE(w.size() == 3);
        CHECK(w[1] == V("{" + word(32, a) + "}")[0]);
        CHECK(w[2][0] == V("(range (add 64 tmp1) 64)"));
    }
    CHECK(writes(folded(word(0, "1") + word(32, "(add 1 (mem (range 2048 32)))") + word(64, a))).size() == 3);
    // as long as the line isn't
    {
        std::string s;
        for (int k = 0; k < 8; ++k) s += word(32 * k, "(add " + std::to_string(1000001 + k) + " (calldataload (add " + std::to_string(4 + 32 * k) + " tmp1)))");
        const auto w = writes(folded(s));
        CHECK(w.size() > 1);
        CHECK(w.size() < 8);
    }
}

TEST_CASE("r12 joined writes: a text goes with its length, or has a line of its own") {
    Fixture fx;
    const auto word = [](int k, const std::string& v) { return " (setmem (range " + plus(k, "tmp1") + " 32) (sized 32 " + v + "))"; };
    // 'CONTROLLER', ten bytes; a text of 33, two words
    const std::string text = "0x434f4e54524f4c4c4552" + std::string(44, '0');
    const std::string first = "0x746865206c656e677468206f6620746869732074657874206973206c6f6e6765", rest = "0x72" + std::string(62, '0');
    {
        const Value u = folded(word(0, "caller") + word(32, "10") + word(64, text) + word(96, "7"));
        CHECK(writes(u).size() == 1);
        const std::string s = output::print_trace(u);
        CHECK_MESSAGE(s.find("mem[_1 len 128] = caller, 10, 'CONTROLLER', Bytes(22, 0), 7\n") != std::string::npos, s);
    }
    {
        const Value u = folded(word(0, "caller") + word(32, "33") + word(64, first) + word(96, rest));
        CHECK(writes(u).size() == 1);
        const std::string s = output::print_trace(u);
        CHECK_MESSAGE(s.find("33, 'the length of this text is longer', Bytes(31, 0)\n") != std::string::npos, s);
    }
    // its length elsewhere; its length there, and not all of it
    {
        const Value u = folded(word(0, "caller") + word(32, "7") + word(64, text));
        const auto w = writes(u);
        REQUIRE(w.size() == 2);
        CHECK(w[1][0] == V("(range (add 64 tmp1) 32)"));
        const std::string s = output::print_trace(u);
        CHECK_MESSAGE(s.find("'CONTROLLER', Bytes(22, 0)\n") != std::string::npos, s);
    }
    {
        const auto w = writes(folded(word(0, "caller") + word(32, "1") + word(64, "33") + word(96, first)));
        REQUIRE(w.size() == 3);
        CHECK(w[1][0] == V("(range (add 64 tmp1) 32)"));
    }
}
