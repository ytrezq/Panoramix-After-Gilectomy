// Round 12, package 4 (T12): words a copy of calldata ends in, bytes inside it.
//
// A string parameter copied to memory, `mem[p len n] = call.data[s len n];
// mem[p + n] = 0`, and stored: the last word of its bytes, or its only one,
// holds the copy's bytes as far as its end - no word of the calldata, whose
// next bytes are something else. Read under the mask of its first bytes, or
// with the zeroes after them, it is the calldata's word with that mask
// (simplify/mems.cpp top_bytes). The zeroes up to the next buffer are kept
// where that buffer's first word is written (mem/memory.cpp untouched). A byte
// at a place that is no constant is the calldata's where the tests of the path
// put it inside the copy (simplify/mems.cpp in_copied).
//
// The passes are checked by running the trace before and after, the lengths
// 0 to 63.
#include "r8_support.hpp"

#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

const std::string kLen = "(mask_shl 6 0 0 (calldataload 4))";                      // the string's length, 0 to 63
const std::string kFloor = "(mask_shl 251 5 0 " + kLen + ")";                      // (rounded down)
const std::string kCeil = "(mask_shl 251 5 0 (add 31 " + kLen + "))";              // (rounded up)
const std::string kOnes = "0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
// its bytes copied to 160, a zero word written past them
const std::string kCopied = "(setmem (range 160 " + kLen + ") (calldata_bytes 36 " + kLen + "))" +
                            " (setmem (range (add 160 " + kLen + ") 32) (sized 32 0))";
// the next buffer: its first word right after them
const std::string kNext = " (setmem (range (add 160 " + kCeil + ") 32) (sized 32 (calldataload 100)))";

// a world whose calldata is random, the length word's low bits the seed's
struct Strings final : exec::SimpleHost {
    explicit Strings(u64 seed) {
        calldata.resize(4 + 32 * 5);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i) | 1);
        calldata[35] = u8(seed / 2 % 64);
        // (half of the worlds: the length the whole word)
        if (seed % 2)
            for (usize i = 4; i < 35; ++i) calldata[i] = 0;
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

bool same_strings(Value t, Value u) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < 256; ++s) {
        Strings w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("length " << s / 2 % 64 << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

// the memory pass, and the whole simplifier, on a trace: what each made
Value mems_strings(const std::string& text) {
    const Value t = V(text);
    Vars vars(t);
    const Value u = simplify::cleanup_mems(t);
    CHECK_MESSAGE(same_strings(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
Value whole_strings(const std::string& text) {
    const Value t = V(text);
    const Value u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_strings(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

}  // namespace

TEST_CASE("r12 calldata copies: the last word of a string's bytes, its rest masked away") {
    Fixture fx;
    const std::string mask = "(not (shr (mask_shl 5 0 3 (calldataload 4)) " + kOnes + "))";
    const std::string stored = " (store 256 0 7 (and " + mask + " (mem (range (add 160 " + kFloor + ") 32)))) (stop)}";
    for (const bool next : {false, true}) {
        const Value u = mems_strings("{" + kCopied + (next ? kNext : "") + stored);
        const Value s = find_line(u, Op::STORE);
        REQUIRE(!s.nil());
        CHECK_MESSAGE(!has_op(s, Op::MEM), dump_trace(u));
        CHECK_MESSAGE(has_op(s, Op::CALLDATALOAD), dump_trace(u));
    }
    {
        // (the mask keeps more bytes than the copy has there: memory's after
        // it are read too)
        const std::string more = "(not (shr (add 8 (mask_shl 5 0 3 (calldataload 4))) " + kOnes + "))";
        const Value u = mems_strings("{(setmem (range 160 " + kLen + ") (calldata_bytes 36 " + kLen +
                                     ")) (store 256 0 7 (and " + more + " (mem (range (add 160 " + kFloor +
                                     ") 32)))) (stop)}");
        CHECK_MESSAGE(has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
    }
}

TEST_CASE("r12 calldata copies: a string of less than a word, its zeroes after it") {
    Fixture fx;
    const std::string word = "(mem (range 160 32))", top = "(mul 256 (mem (range 160 31)))";
    for (const std::string& read : {word, top}) {
        const auto stored = [&](const std::string& next, const std::string& c) {
            return "{" + kCopied + next + " (if " + c + " {(stop)} {(store 256 0 7 (or (mul 2 " + kLen + ") " + read +
                   ")) (stop)})}";
        };
        {
            // nothing after the string
            const Value u = mems_strings(stored("", "(gt " + kLen + " 31)"));
            CHECK_MESSAGE(!has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
        }
        {
            // the next buffer after it: the bytes are the string's where it has some
            const Value u = mems_strings("{" + kCopied + kNext + " (if (iszero " + kLen + ") {(stop)} {(if (gt " + kLen +
                                         " 31) {(stop)} {(store 256 0 7 (or (mul 2 " + kLen + ") " + read +
                                         ")) (stop)})})}");
            CHECK_MESSAGE(!has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
        }
        {
            // (it may have none: the next buffer's first word is there then)
            const Value u = mems_strings(stored(kNext, "(gt " + kLen + " 31)"));
            CHECK_MESSAGE(has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
        }
        {
            // (it may be longer than a word: another word then)
            const Value u = mems_strings(stored("", "(gt " + kLen + " 40)"));
            CHECK_MESSAGE(has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
        }
    }
}

TEST_CASE("r12 calldata copies: the first bytes of a word of a short string need no mask but their own") {
    Fixture fx;
    // `name = 2 * n | Mask(248, 8, mem[160])`, n at most 31: the word's last
    // byte is one of the zeroes after the string
    const auto text = [](const std::string& most) {
        return "{" + kCopied + " (if (gt " + kLen + " " + most + ") {(stop)} {(store 256 0 7 (or (mul 2 " + kLen +
               ") (mask_shl 248 8 0 (mem (range 160 32))))) (stop)})}";
    };
    const Value u = mems_strings(text("31"));
    CHECK_MESSAGE(!has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
    CHECK_MESSAGE(dump(find_line(u, Op::STORE)).find("248") == std::string::npos, dump_trace(u));
    // (one byte more: the word is full of the string's)
    CHECK(has_op(find_line(mems_strings(text("40")), Op::STORE), Op::MEM));
}

TEST_CASE("r12 calldata copies: a value zero where its test is, on both paths of the test") {
    Fixture fx;
    {
        // the word of a string that may have no bytes: `if not n: v = 0 else:
        // v = its bytes` (its length a word of the calldata, checked)
        const std::string n = "(calldataload 4)", up = "(mask_shl 251 5 0 (add 31 (calldataload 4)))";
        const Value u = whole_strings(
            "{(if (gt " + n + " 63) {(stop)} {}) (setmem (range 160 " + n + ") (calldata_bytes 36 " + n +
            ")) (setmem (range (add 160 " + n + ") 32) (sized 32 0)) (setmem (range (add 160 " + up +
            ") 32) (sized 32 (calldataload 100))) (if (gt " + n + " 31) {(stop)} {}) (if (iszero " + n +
            ") {(setvar tmp5 0)} {(setvar tmp5 (mem (range 160 32)))}) (store 256 0 7 (or (mul 2 " + n + ") (and (not (shr (mul 8 " +
            n + ") " + kOnes + ")) tmp5))) (stop)}");
        const Value s = find_line(u, Op::STORE);
        REQUIRE(!s.nil());
        CHECK_MESSAGE(!has_op(s, Op::MEM), dump_trace(u));
        CHECK_MESSAGE(find_line(u, Op::SETVAR).nil(), dump_trace(u));
    }
    const auto select = [](const std::string& c, const std::string& t, const std::string& e) {
        return simplify::min_ifs(V("{(if " + c + " {(setvar tmp5 " + t + ")} {(setvar tmp5 " + e + ")}) (return (sized 32 tmp5))}"));
    };
    // v = b ? a / b : 0; the test the other way round; a value that isn't 0 there
    CHECK(find_line(select("(calldataload 4)", "(div (calldataload 36) (calldataload 4))", "0"), Op::IF).nil());
    CHECK(find_line(select("(iszero (calldataload 4))", "0", "(div (calldataload 36) (calldataload 4))"), Op::IF).nil());
    CHECK(find_line(select("(calldataload 4)", "(add (calldataload 36) (calldataload 4))", "(calldataload 36)"), Op::IF).nil());
    CHECK(!find_line(select("(calldataload 4)", "(div (calldataload 36) (calldataload 4))", "1"), Op::IF).nil());
    CHECK(!find_line(select("(calldataload 4)", "(calldataload 36)", "0"), Op::IF).nil());
    CHECK(!find_line(select("(calldataload 4)", "0", "(div (calldataload 36) (calldataload 4))"), Op::IF).nil());
}

TEST_CASE("r12 calldata copies: a byte at a place of the copy a test puts inside it") {
    Fixture fx;
    const std::string last = "(store 256 0 7 (mem (range (add 159 " + kLen + ") 1)))";
    for (const bool next : {false, true}) {
        // `bytes(s)[bytes(s).length - 1]`, the string not empty
        const Value u = mems_strings("{" + kCopied + (next ? kNext : "") + " (if (iszero " + kLen + ") {(stop)} {" + last +
                                     " (stop)})}");
        CHECK_MESSAGE(!has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
    }
    for (const char* test : {"(gt less n)", "(ge less n)", "(iszero (le less n))", "(lt n less)"}) {
        // the subtraction itself checked, `if n - 1 > n: revert`: where it
        // goes on n isn't 0
        std::string c = test;
        for (const auto& [name, value] : {std::pair<std::string, std::string>{"less", "(add -1 " + kLen + ")"}, {"n", kLen}})
            for (usize i = 0; (i = c.find(" " + name, i)) != std::string::npos; i += value.size()) c.replace(i + 1, name.size(), value);
        const Value u = mems_strings("{" + kCopied + " (if " + c + " {(stop)} {" + last + " (stop)})}");
        CHECK_MESSAGE(!has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
        // (and where it doesn't, n is 0)
        const Value v = mems_strings("{" + kCopied + " (if " + c + " {" + last + " (stop)} {(stop)})}");
        CHECK_MESSAGE(has_op(find_line(v, Op::STORE), Op::MEM), dump_trace(v));
    }
    {
        // (it may be: the byte before the copy)
        const Value u = mems_strings("{" + kCopied + " " + last + " (stop)}");
        CHECK_MESSAGE(has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
    }
    const std::string at = "(store 256 0 7 (mem (range (add 160 (calldataload 100)) 1)))";
    {
        // an index below the length, the index any word of the calldata
        const Value u = mems_strings("{" + kCopied + " (if (lt (calldataload 100) " + kLen + ") {" + at + " (stop)} {(stop)})}");
        CHECK_MESSAGE(!has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
    }
    {
        // (one past the end: the zeroes after it)
        const Value u = mems_strings("{" + kCopied + " (if (le (calldataload 100) " + kLen + ") {" + at + " (stop)} {(stop)})}");
        CHECK_MESSAGE(has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
    }
}

TEST_CASE("r12 calldata copies: a string's bytes and the zeroes after them, one path writing the zeroes again") {
    Fixture fx;
    // an encoder's copy of a string in memory (rounded words: its bytes, then
    // zeroes), the word past its bytes cleared where the last isn't full
    const std::string copied = "(setmem (range 160 " + kCeil + ") (data (calldata_bytes 36 " + kLen + ") (sized (add " + kCeil +
                               " (mul -1 " + kLen + ")) 0)))";
    const auto text = [&](const std::string& test, const std::string& write) {
        return "{" + copied + " (if " + test + " {" + write + "} {}) (log1 (mem (range 160 " + kCeil + ")) 7) (stop)}";
    };
    const std::string partial = "(gt " + kCeil + " " + kLen + ")";
    {
        const Value u = mems_strings(text(partial, "(setmem (range (add 160 " + kLen + ") 32) (sized 32 0))"));
        const Value l = find_line(u, Op::LOG1);
        REQUIRE(!l.nil());
        CHECK_MESSAGE(!has_op(l, Op::MEM), dump_trace(u));
    }
    {
        // (no zeroes: what is there then is known on one path alone)
        const Value u = mems_strings(text(partial, "(setmem (range (add 160 " + kLen + ") 32) (sized 32 (calldataload 100)))"));
        CHECK_MESSAGE(has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    }
    {
        // (zeroes over the string's own last byte)
        const Value u = mems_strings(text("(gt " + kLen + " 0)", "(setmem (range (add 159 " + kLen + ") 32) (sized 32 0))"));
        CHECK_MESSAGE(has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    }
}

TEST_CASE("r12 calldata copies: the zeroes past a string's bytes, written on the path that has some") {
    Fixture fx;
    // an encoder's copy in rounded words, what its source has past the string
    // unknown (here the calldata's next bytes), then `if ceil32(n) > n: mem[p
    // + n] = 0`: past the string zeroes on that path, no bytes on the other
    const auto text = [&](const std::string& test, const std::string& write) {
        return "{(setmem (range 160 " + kCeil + ") (calldata_bytes 36 " + kCeil + ")) (if " + test + " {" + write +
               "} {}) (log1 (mem (range 160 " + kCeil + ")) 7) (stop)}";
    };
    const auto logged = [&](const std::string& t) { return find_line(mems_strings(t), Op::LOG1); };
    const std::string partial = "(gt " + kCeil + " " + kLen + ")";
    CHECK(!has_op(logged(text(partial, "(setmem (range (add 160 " + kLen + ") 32) (sized 32 0))")), Op::MEM));
    // (the test turned round, the write in the other branch)
    CHECK(!has_op(logged("{(setmem (range 160 " + kCeil + ") (calldata_bytes 36 " + kCeil + ")) (if (le " + kCeil + " " + kLen +
                         ") {} {(setmem (range (add 160 " + kLen + ") 32) (sized 32 0))}) (log1 (mem (range 160 " + kCeil +
                         ")) 7) (stop)}"),
                  Op::MEM));
    // (some bytes past the string on the path that wrote none)
    CHECK(has_op(logged(text("(gt " + kLen + " 5)", "(setmem (range (add 160 " + kLen + ") 32) (sized 32 0))")), Op::MEM));
    // (fewer zeroes than there may be bytes)
    CHECK(has_op(logged(text(partial, "(setmem (range (add 160 " + kLen + ") 8) (sized 8 0))")), Op::MEM));
}

TEST_CASE("r12 calldata copies: an element of an array of the calldata, its index below the length") {
    Fixture fx;
    // n words of the calldata copied to 160, the i-th read, or some of its bytes
    const auto text = [](const std::string& most, const std::string& test, const std::string& at) {
        return "{(if (gt (calldataload 4) " + most + ") {(stop)} {}) (setmem (range 160 (mul 32 (calldataload 4)))"
               " (calldata_bytes 36 (mul 32 (calldataload 4)))) (if " + test + " {(store 256 0 7 (mem " + at + ")) (stop)} {(stop)})}";
    };
    const std::string below = "(lt (calldataload 68) (calldataload 4))";
    const auto stored = [&](const std::string& t) { return find_line(mems_strings(t), Op::STORE); };
    CHECK(!has_op(stored(text("63", below, "(range (add 160 (mul 32 (calldataload 68))) 32)")), Op::MEM));
    CHECK(!has_op(stored(text("63", below, "(range (add 172 (mul 32 (calldataload 68))) 20)")), Op::MEM));
    // (at the length: the word past the last)
    CHECK(has_op(stored(text("63", "(le (calldataload 68) (calldataload 4))", "(range (add 160 (mul 32 (calldataload 68))) 32)")), Op::MEM));
    // (bytes of two elements)
    CHECK(has_op(stored(text("63", below, "(range (add 172 (mul 32 (calldataload 68))) 32)")), Op::MEM));
    // (a length of 2^251 and more: 32 times it is a small word, the copy short)
    CHECK(has_op(stored(text("0x0800000000000000000000000000000000000000000000000000000000000001", below,
                             "(range (add 160 (mul 32 (calldataload 68))) 32)")), Op::MEM));
}

TEST_CASE("r12 calldata copies: a word at an offset the code read, the bytes left after it checked as signed words") {
    Fixture fx;
    // what a decoder does with a structure in a string of bytes: `require
    // length - offset >=' 32`, then the word at the offset
    const auto text = [](const std::string& offset, const std::string& test, const std::string& n) {
        return "{" + kCopied + " (if " + test + " {(store 256 0 7 (mem (range (add 160 " + offset + ") " + n + "))) (stop)} {(stop)})}";
    };
    const std::string offset = "(mask_shl 5 0 0 (calldataload 68))", left = "(add " + kLen + " (mul -1 " + offset + "))";
    const auto stored = [&](const std::string& t) { return find_line(mems_strings(t), Op::STORE); };
    for (const std::string& test : {"(sge " + left + " 32)", "(iszero (slt " + left + " 32))", "(sgt " + left + " 31)",
                                    "(sle 32 " + left + ")", "(iszero (sge 31 " + left + "))"})
        CHECK_MESSAGE(!has_op(stored(text(offset, test, "32")), Op::MEM), test);
    // (one byte fewer: the last is the zero after the copy, or the next buffer's)
    CHECK(has_op(stored(text(offset, "(sge " + left + " 31)", "32")), Op::MEM));
    CHECK(!has_op(stored(text(offset, "(sge " + left + " 31)", "31")), Op::MEM));
    // (the test turned round)
    CHECK(has_op(stored(text(offset, "(slt " + left + " 32)", "32")), Op::MEM));
    // an offset any word of the calldata: past the length the difference wraps,
    // and is as large - the word is before the copy
    const std::string any = "(calldataload 68)", wraps = "(add " + kLen + " (mul -1 " + any + "))";
    CHECK(has_op(stored(text(any, "(sge " + wraps + " 32)", "32")), Op::MEM));
    // the two sides with a term in common, the buffer's place in both: `p +
    // offset + 31 < p + length`
    const auto both = [&](const std::string& op, const std::string& p, i64 more) {
        return stored(text(offset, "(" + op + " (add " + std::to_string(160 + more) + " " + p + " " + offset + ") (add 160 " + p + " " + kLen + "))", "32"));
    };
    const std::string some = "(mask_shl 16 0 0 (calldataload 100))", word = "(calldataload 100)";
    CHECK(!has_op(both("slt", some, 31), Op::MEM));
    CHECK(!has_op(both("lt", some, 31), Op::MEM));
    CHECK(!has_op(both("le", some, 32), Op::MEM));
    CHECK(has_op(both("le", some, 31), Op::MEM));
    CHECK(has_op(both("slt", some, 30), Op::MEM));
    // (any word added to both: one sum may wrap and not the other)
    CHECK(has_op(both("lt", word, 31), Op::MEM));
    CHECK(has_op(both("slt", word, 31), Op::MEM));
    // (until a check bounds it)
    CHECK(!has_op(find_line(mems_strings("{(if (gt " + any + " 63) {(stop)} {}) " + text(any, "(sge " + wraps + " 32)", "32").substr(1)),
                            Op::STORE),
                  Op::MEM));
    // a string there, of a length of its own, checked to end inside the copy
    {
        const std::string n = "(mask_shl 6 0 0 (calldataload 100))";
        const auto returned = [&](const std::string& end) {
            return find_line(mems_strings("{" + kCopied + " (if (gt " + end + " " + kLen + ") {(stop)} {}) (setmem (range 512 " + n +
                                          ") (mem (range (add 160 " + offset + ") " + n + "))) (return (mem (range 512 " + n + ")))}"),
                             Op::RETURN);
        };
        CHECK(!has_op(returned("(add " + offset + " " + n + ")"), Op::MEM));
        CHECK(has_op(returned(n), Op::MEM));
    }
    // the bytes past the last whole word of a string, in a copy of it with the
    // zeroes that fill the next one: the string's
    {
        const Value l = find_line(mems_strings("{(if (iszero (calldataload 68)) {(stop)} {}) (setmem (range 160 " + kCeil + ") (data (calldata_bytes 36 " + kLen +
                                               ") (sized (add " + kCeil + " (mul -1 " + kLen + ")) 0))) (return (mem (range (add 160 " + kFloor +
                                               ") (mask_shl 5 0 0 (calldataload 4)))))}"),
                                  Op::RETURN);
        CHECK(!has_op(l, Op::MEM));
        CHECK(has_op(l, Op::CALLDATA_BYTES));
    }
}

TEST_CASE("r12 calldata copies: an offset read back from the copy, and the places made of it") {
    Fixture fx;
    // the calldata's bytes from the length on, as many, past other data at a
    // place no number says; at least a word of them, the first an offset in them
    const std::string p = "(add 160 (mul 32 (and 3 (calldataload 100))))", word = "(mem (range " + p + " 32))";
    const std::string start = "{(if (gt (calldataload 4) 63) {(stop)} {}) (setmem (range " + p + " " + kLen + ") (calldata_bytes 4 " + kLen +
                              ")) (if (lt " + kLen + " 32) {(stop)} {})";
    // a word of memory in a place is below 2^64, as any: the write past 512
    // leaves the word at 64. (The calldata's, which nothing checks, would be
    // anywhere)
    for (const std::string& name : {std::string("tmp2"), word}) {
        const Value u = mems_strings(start + " (setmem (range 64 32) (sized 32 320)) (setvar tmp2 " + word + ") (setmem (range (add 512 " + name +
                                     ") 32) (sized 32 5)) (return (mem (range 64 32)))}");
        CHECK_MESSAGE(u[u.size() - 1] == V("(return (sized 32 320))"), dump_trace(u));
        CHECK_MESSAGE(has_op(find_line(u, Op::SETVAR), Op::MEM), dump_trace(u));
    }
    {
        // the word at the offset, checked inside the copy: the calldata's
        const std::string at = "(mask_shl 5 0 0 " + word + ")";
        const Value l = find_line(mems_strings(start + " (if (gt (add 32 " + at + ") " + kLen + ") {(stop)} {}) (store 256 0 7 (mem (range (add " + p +
                                               " " + at + ") 32))) (stop)}"),
                                  Op::STORE);
        REQUIRE(!l.nil());
        CHECK(l[3].is(Op::CALLDATALOAD, 1));
        CHECK(has_op(l[3], Op::MEM));
    }
    // a word no place is made of: the calldata's
    CHECK(!has_op(find_line(mems_strings(start + " (store 256 0 7 " + word + ") (stop)}"), Op::STORE), Op::MEM));
    {
        // the whole simplifier, the offset checked once it is read: a name for
        // it, and what it is
        const std::string copied = "{(setmem (range " + p + " " + kLen + ") (calldata_bytes 36 " + kLen + ")) (if (lt " + kLen + " 32) {(stop)} {})";
        const Value u = whole_strings(copied + " (setvar tmp2 " + word + ") (if (gt tmp2 31) {(stop)} {}) (if (gt (add 32 tmp2) " + kLen +
                                      ") {(stop)} {}) (store 256 0 7 (mem (range (add " + p + " tmp2) 32))) (store 256 0 8 tmp2) (stop)}");
        CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
        CHECK_MESSAGE(has_op(u, Op::CALLDATALOAD), dump_trace(u));
    }
    {
        // the same of what a call returned: an offset in it, the word there
        const std::string size = "(returndatasize 1)";
        const Value u = whole_strings("{(call 1 gas caller 0 None None) (setmem (range " + p + " " + size + ") (returndata_bytes 1 0 " + size + ")) (if (lt " +
                                      size + " 32) {(stop)} {}) (setvar tmp2 " + word + ") (if (gt tmp2 31) {(stop)} {}) (if (gt (add 32 tmp2) " + size +
                                      ") {(stop)} {}) (store 256 0 7 (mem (range (add " + p + " tmp2) 32))) (store 256 0 8 tmp2) (stop)}");
        CHECK_MESSAGE(!has_op(u, Op::MEM), dump_trace(u));
        CHECK_MESSAGE(find_line(u, Op::STORE)[3] == V("(returndata_bytes 1 (returndata_bytes 1 0 32) 32)"), dump_trace(u));
    }
    {
        // - at the end, past a write at a sum that has a name by then: past the
        // copy as the sum is. (Not where the name is of a sum below its end)
        const auto told = [&](const std::string& up) {
            const Value t = V(start + " (setvar tmp9 (add " + p + " " + up + ")) (setmem (range (add 32 tmp9) 32) (sized 32 7)) (setvar tmp2 " + word +
                              ") (return (sized 32 tmp2))}");
            Vars vars(t);
            simplify::run_flags().kept_places = true;
            const Value u = simplify::given_offsets(t);
            simplify::run_flags().kept_places = false;
            CHECK_MESSAGE(same_strings(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
            return u[u.size() - 2];
        };
        CHECK(told(kCeil)[1].is(Op::CALLDATALOAD, 1));
        CHECK(has_op(told("(mul -32 (and 1 (calldataload 68)))"), Op::MEM));
        // - by two such names, one made of the other: a string copied out of the
        // copy, the zeroes after it at a name of its own; its first word read
        const std::string n = "(mask_shl 6 0 0 (calldataload 68))";
        const Value t = V(start + " (if (gt " + n + " " + kLen + ") {(stop)} {}) (if (lt " + n + " 32) {(stop)} {}) (setvar tmp9 (add " + p + " " + kCeil +
                          ")) (setvar tmp8 (add tmp9 " + n + ")) (setmem (range (add 32 tmp9) " + n + ") (mem (range " + p + " " + n +
                          "))) (setmem (range (add 32 tmp8) 32) (sized 32 0)) (setvar tmp2 (mem (range (add 32 tmp9) 32))) (return (sized 32 tmp2))}");
        Vars vars(t);
        simplify::run_flags().kept_places = true;
        const Value u = simplify::given_offsets(t);
        simplify::run_flags().kept_places = false;
        CHECK_MESSAGE(same_strings(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        CHECK_MESSAGE(u[u.size() - 2][1].is(Op::CALLDATALOAD, 1), dump_trace(u));
    }
}
