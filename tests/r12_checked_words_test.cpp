// Round 12, package 4 (T12): the words every position checks first
// (simplify/checked_words.cpp).
//
// A word the contract is given is below 2^64 in an address where each position
// of the trace that depends on it is on a path past a check of it: a branch's
// own check, a loop's turn's, the copy of as many bytes. What must not be
// concluded is here too - a word checked on one path and used on another, read
// before its check, stored before it -, and the passes are run before and
// after in the trace machine.
#include "r8_support.hpp"

#include "simplify/internal.hpp"

using namespace pan;
using namespace r8;

namespace {

// The whole simplifier on a trace whose length, the calldata's word at 36, is
// checked nowhere: run before and after with the length small and large. A
// copy of a large one costs more gas than there is (Exhausted: the run says
// nothing of what comes after it).
Value whole_length(const std::string& text) {
    struct Lengths final : exec::SimpleHost {
        explicit Lengths(u64 seed) {
            calldata.resize(4 + 32 * 6);
            for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
            if (seed % 4)
                for (usize i = 36; i < 67; ++i) calldata[i] = 0;
            call_env.caller = Word256::of(0x1234);
            call_env.address = Word256::of(0x5678);
        }
    };
    const Value t = V(text), u = simplify::simplify_trace(t);
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    int compared = 0;
    for (u64 s = 0; s < 64; ++s) {
        Lengths w1{s}, w2{s};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Exhausted) continue;
        ++compared;
        CHECK_MESSAGE((a.status == b.status && a.data == b.data && w1.effects == w2.effects),
                      "world " << s << ": " << show(a) << " vs " << show(b) << "\n" << dump_trace(t) << "\n->\n" << dump_trace(u));
    }
    CHECK(compared >= 48);
    return u;
}

// every (variable, value) the trace sets, by variable: what the simplifier
// gives checked_words
std::vector<std::pair<Value, Value>> values_in(Value trace) {
    std::vector<std::pair<Value, Value>> r;
    std::vector<Value> todo{trace};
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if (v.is(Op::SETVAR, 2)) {
            if (const std::pair<Value, Value> p{v[0], v[1]}; std::find(r.begin(), r.end(), p) == r.end()) r.push_back(p);
        } else if (v.is_list() || (v.is_expr() && has(v.op(), LINE))) {
            for (Value x : v.children()) todo.push_back(x);
        }
    }
    std::sort(r.begin(), r.end(), [](const auto& a, const auto& b) {
        const int c = compare(a.first, b.first);
        return c != 0 ? c < 0 : compare(a.second, b.second) < 0;
    });
    return r;
}

}  // namespace

TEST_CASE("r12 checked words: a word checked on the path of every position that reads it is a small one") {
    Fixture fx;
    const auto words = [](const std::string& text) {
        const Value t = V(text);
        Vars vars(t);
        return simplify::checked_words(t, values_in(t), [](Value id) { return id == V("1"); });
    };
    const Value n = V("(calldataload 36)");
    const auto has = [&](const std::vector<Value>& ws) { return std::find(ws.begin(), ws.end(), n) != ws.end(); };
    const std::string check = " (if (gt (calldataload 36) 0xffffffffffffffff) {(revert None)} {})";
    const std::string past = " (setmem (range (add 672 (calldataload 36)) 32) (sized 32 0))";
    // in one branch of a function, no position reading it in the other
    CHECK(has(words("{(if (eq (calldataload 4) 1) {" + check + past + "} {}) (stop)}")));
    // both branches, each its check
    CHECK(has(words("{(if (eq (calldataload 4) 1) {" + check + past + "} {" + check + past + "}) (stop)}")));
    // a position before it, or on a path without it
    CHECK(!has(words("{(if (eq (calldataload 4) 1) {" + past + check + "} {}) (stop)}")));
    CHECK(!has(words("{(if (eq (calldataload 4) 1) {" + check + past + "} {" + past + "}) (stop)}")));
    CHECK(!has(words("{(if (eq (calldataload 4) 1) {" + check + "} {})" + past + " (stop)}")));
    // stored in memory before its check, a position that reads memory between
    const std::string stored = "(setmem (range 64 32) (sized 32 (calldataload 36)))";
    const std::string at_it = " (setmem (range (mem (range 64 32)) 32) (sized 32 5))";
    CHECK(!has(words("{" + stored + at_it + check + past + " (stop)}")));
    CHECK(has(words("{" + stored + check + past + at_it + " (stop)}")));
    // no check of it
    CHECK(!has(words("{" + past + " (stop)}")));
    // a write of as many bytes: past it, it was one that gas pays for
    const std::string copy = " (setmem (range 672 (calldataload 36)) (calldata_bytes 68 (calldataload 36)))";
    CHECK(has(words("{" + stored + copy + past + at_it + " (stop)}")));
    CHECK(!has(words("{" + stored + at_it + copy + past + " (stop)}")));
    CHECK(!has(words("{" + past + copy + " (stop)}")));
    CHECK(!has(words("{(if (eq (calldataload 4) 1) {" + copy + "} {})" + past + " (stop)}")));
    // a pointer read from memory before the length was stored there (a decoder
    // that allocates the copy it checks by making): nothing of the length
    const std::string before = "(setvar tmp1 (mem (range 64 32)))", through = " (setmem (range tmp1 32) (sized 32 5))";
    CHECK(has(words("{" + before + stored + through + copy + past + " (stop)}")));
    // - read after: the position is past the check, or not
    CHECK(!has(words("{" + stored + before + through + copy + past + " (stop)}")));
    CHECK(has(words("{" + stored + before + copy + through + past + " (stop)}")));
    // - through another variable, through memory again
    CHECK(!has(words("{" + stored + before + "(setvar tmp2 (add 32 tmp1)) (setmem (range tmp2 32) (sized 32 5))" + copy + " (stop)}")));
    CHECK(!has(words("{" + stored + before + "(setmem (range 96 32) (sized 32 tmp1)) (setmem (range (mem (range 96 32)) 32) (sized 32 5))" +
                     copy + " (stop)}")));
    // - at the end of a loop's turn: the next one's position reads it
    CHECK(!has(words("{(setmem (range 64 32) (sized 32 640)) (while (lt loop1 4) {(setmem (range loop2 32) (sized 32 5)) " + stored +
                     " (continue 1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (mem (range 64 32)))])} 1 [(setvar loop1 0) (setvar loop2 640)])" +
                     copy + past + " (stop)}")));
    // (of 32 times as many: a small number for a large word too)
    CHECK(!has(words("{(setmem (range 672 (mul 32 (calldataload 36))) (calldata_bytes 68 (mul 32 (calldataload 36))))" + past +
                     " (stop)}")));
    // what a call returned: one that runs once, one that may run again - its
    // result checked since
    const auto returned = [&](const std::string& id, bool again) {
        const std::string w = "(returndata_bytes " + id + " 0 32)", call = "(call " + id + " gas 0xdead 0 None None) ";
        const auto ws = words("{" + call + "(if (gt " + w + " 0xffffffffffffffff) {(revert None)} {}) " + (again ? call : "") +
                              "(setmem (range (add 640 " + w + ") 32) (sized 32 5)) (stop)}");
        return std::find(ws.begin(), ws.end(), V(w)) != ws.end();
    };
    CHECK(returned("1", false));
    CHECK(returned("2", false));
    CHECK(!returned("2", true));
}

TEST_CASE("r12 checked words: a place made of the word in the branch that checked it, of none in the other") {
    // `free = 672 + n` past n's check in one arm, `free = 672` in the other:
    // past the two no check of n holds, and none is needed - each value the
    // place may have was one of a word below 2^64, or has nothing of it.
    Fixture fx;
    const auto small = [](const std::string& text) {
        const Value t = V(text);
        Vars vars(t);
        const auto ws = simplify::checked_words(t, values_in(t), [](Value) { return false; });
        return std::find(ws.begin(), ws.end(), V("(calldataload 36)")) != ws.end();
    };
    const std::string check = " (if (gt (calldataload 36) 0xffffffffffffffff) {(revert None)} {})";
    const std::string with = " (setvar tmp1 (add 672 (calldataload 36)))", without = " (setvar tmp1 672)";
    const std::string at_it = " (setmem (range tmp1 32) (sized 32 5))";
    const auto arms = [&](const std::string& a, const std::string& b, const std::string& then) {
        return small("{(if (eq (calldataload 4) 1) {" + a + "} {" + b + "})" + then + " (stop)}");
    };
    CHECK(arms(check + with, without, at_it));
    // - through another variable, through memory
    CHECK(arms(check + with, without, " (setvar tmp2 (add 32 tmp1)) (setmem (range tmp2 32) (sized 32 5))"));
    CHECK(arms(check + with, without,
               " (setmem (range 64 32) (sized 32 tmp1)) (setmem (range (mem (range 64 32)) 32) (sized 32 5))"));
    // what must not be concluded: an arm that never checks it, the one or the
    // other; a check on no path to the position; a position before the arms'
    // end that reads what an earlier turn gave
    CHECK(!arms(with, without, at_it));
    CHECK(!arms(check + with, with, at_it));
    CHECK(!arms(with, check + without, at_it));
    CHECK(!arms(with, without, " (setmem (range 64 32) (sized 32 tmp1)) (setmem (range (mem (range 64 32)) 32) (sized 32 5))"));
    CHECK(!small("{(setvar tmp1 672) (while (lt loop1 4) {" + at_it +
                 " (if (eq loop1 2) {(setvar tmp1 (add 672 (calldataload 36)))} {}) (continue 1 [(setvar loop1 (add 1 loop1))])} 1 "
                 "[(setvar loop1 0)]) (stop)}"));
    CHECK(small("{(setvar tmp1 672) (while (lt loop1 4) {" + at_it + " (if (eq loop1 2) {" + check + with +
                "} {}) (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)]) (stop)}"));
    // run: the string decoded in one arm, another word written after both
    (void)whole_length("{(if (eq (calldataload 4) 1) {" + check +
                       " (setmem (range 128 32) (sized 32 (calldataload 36))) (setmem (range 160 (calldataload 36)) "
                       "(calldata_bytes 68 (calldataload 36))) (setvar tmp1 (add 160 (calldataload 36)))} {(setmem (range 128 32) "
                       "(sized 32 0)) (setvar tmp1 160)}) (setmem (range tmp1 32) (sized 32 7)) (return (mem (range 128 64)))}");
}

TEST_CASE("r12 checked words: a word that is another at each turn of a loop, checked at that turn") {
    Fixture fx;
    // what is small in a loop's body: `x`, the calldata's word at 32 * loop1,
    // the variable tmp5 set to it
    const Value x = V("(calldataload (mul 32 loop1))"), tmp5 = V("tmp5");
    const auto small = [&](const std::string& body, const std::string& next = "", const std::string& start = "") {
        const Value t = V("{(while (lt loop1 4) {" + body + " (continue 1 [(setvar loop1 (add 1 loop1))" + next +
                          "])} 1 [(setvar loop1 0)" + start + "]) (setmem (range (mem (range 64 32)) 32) (sized 32 5)) (stop)}");
        Vars vars(t);
        std::string r;
        for (Value w : simplify::checked_words(t, values_in(t), [](Value) { return false; })) r += w == x ? "x" : w == tmp5 ? "5" : "?";
        std::sort(r.begin(), r.end());
        return r;
    };
    const std::string X = "(calldataload (mul 32 loop1))";
    const std::string check = " (if (gt " + X + " 4096) {(revert None)} {})", at = " (setmem (range (add 640 " + X + ") 32) (sized 32 5))";
    CHECK(small(check + at) == "x");
    CHECK(small(at + check) == "");
    CHECK(small("(if (eq loop1 2) {" + check + "} {})" + at) == "");
    // (checked, then the next one read)
    CHECK(small(check + " (setmem (range (add 640 (calldataload (add 32 (mul 32 loop1)))) 32) (sized 32 5))" + at) == "x");
    // a variable set to it: either is checked
    const std::string set = "(setvar tmp5 " + X + ")", check5 = " (if (gt tmp5 4096) {(revert None)} {})",
                      at5 = " (setmem (range (add 640 tmp5) 32) (sized 32 5))";
    CHECK(small(set + check5 + at5 + at) == "5x");
    CHECK(small(set + check + at5 + at) == "5x");
    CHECK(small(set + at5 + check5) == "");
    CHECK(small(check5 + set + at5) == "");
    // read through a variable: checked where it was given it
    CHECK(small(check + " (setvar tmp6 (add 640 " + X + ")) (setmem (range tmp6 32) (sized 32 5))") == "x");
    CHECK(small("(setvar tmp6 (add 640 " + X + "))" + check + " (setmem (range tmp6 32) (sized 32 5))") == "");
    // - given it at the end of the turn, read in the next
    CHECK(small(check + " (setmem (range (add 640 loop2) 32) (sized 32 5))", " (setvar loop2 " + X + ")", " (setvar loop2 0)") == "x");
    CHECK(small("(setmem (range (add 640 loop2) 32) (sized 32 5))" + check, " (setvar loop2 (add 1 " + X + "))", " (setvar loop2 0)") == "x");
    CHECK(small("(setmem (range (add 640 loop2) 32) (sized 32 5)) (if (eq loop1 1) {" + check + "} {})",
                " (setvar loop2 (add 1 " + X + "))", " (setvar loop2 0)") == "");
    // stored in memory (positions read the word at 64 after the loop): past
    // its check; before it, the check at the same turn; no check, the next turn
    // storing another
    const std::string store = " (setmem (range 64 32) (sized 32 " + X + "))";
    CHECK(small(check + store) == "x");
    CHECK(small(store + check) == "x");
    CHECK(small(store + " (setmem (range (mem (range 64 32)) 32) (sized 32 5))" + check) == "");
    CHECK(small(store + " (if (eq loop1 2) {" + check + "} {})") == "");
    // what a call made at each turn returned: past its check, the call not
    // made again since
    const auto returned = [&](const std::string& body) {
        const Value t = V("{(while (lt loop1 4) {" + body + " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)]) (stop)}");
        Vars vars(t);
        return !simplify::checked_words(t, values_in(t), [](Value) { return false; }).empty();
    };
    const std::string call = "(call 1 gas 0xdead 0 None None)", R = "(returndata_bytes 1 0 32)",
                      checked = " (if (gt " + R + " 4096) {(revert None)} {})", used = " (setmem (range (add 640 " + R + ") 32) (sized 32 5))";
    CHECK(returned(call + checked + used));
    CHECK(!returned(call + checked + call + used));
    CHECK(!returned(call + used + checked));
}

TEST_CASE("r12 checked words: one word however it is written") {
    Fixture fx;
    // the first element of an array of the calldata: as a loop's first turn
    // unrolled has it, simplified, by a variable set once to its place
    const std::string ways[] = {"(calldataload (add 36 (calldataload 4) (mul 32 0)))", "(calldataload (add 36 (calldataload 4)))",
                                "(calldataload tmp7)"};
    const auto small = [&](const std::string& lines) {
        const Value t = V("{(setvar tmp7 (add 36 (calldataload 4))) " + lines + " (stop)}");
        Vars vars(t);
        return simplify::checked_words(t, values_in(t), [](Value) { return false; });
    };
    const auto check = [](const std::string& x) { return " (if (gt " + x + " 4096) {(revert None)} {})"; };
    const auto at = [](const std::string& x) { return " (setmem (range (add 640 " + x + ") 32) (sized 32 5))"; };
    const auto has = [](const std::vector<Value>& ws, const std::string& x) { return std::find(ws.begin(), ws.end(), V(x)) != ws.end(); };
    CHECK(V(ways[0]) != V(ways[1]));
    for (const std::string& x : ways)
        for (const std::string& y : ways) {
            const auto ws = small(check(x) + at(y));
            // (each way the trace has it, and the one the passes give it)
            CHECK_MESSAGE((has(ws, x) && has(ws, y) && has(ws, ways[1])), x << " checked, " << y << " read");
            // a position before the check, whatever the way it reads it
            CHECK_MESSAGE(small(at(y) + check(x)).empty(), y << " read, " << x << " checked");
            CHECK_MESSAGE(small(at(y) + check(x) + at(x)).empty(), y << " read, " << x << " checked and read");
        }
}

TEST_CASE("r12 checked words: a word that is its own low bits, or whose others are 0") {
    Fixture fx;
    const auto small = [](const std::string& test) {
        const Value t = V("{(if " + test + " {(setmem (range (add 640 (calldataload 36)) 32) (sized 32 5))} {(revert None)}) (stop)}");
        Vars vars(t);
        const auto ws = simplify::checked_words(t, {}, [](Value) { return false; });
        return std::find(ws.begin(), ws.end(), V("(calldataload 36)")) != ws.end();
    };
    CHECK(small("(eq (calldataload 36) (mask_shl 64 0 0 (calldataload 36)))"));
    CHECK(small("(eq (mask_shl 32 0 0 (calldataload 36)) (calldataload 36))"));
    CHECK(!small("(eq (calldataload 36) (mask_shl 160 0 0 (calldataload 36)))"));
    CHECK(!small("(eq (calldataload 36) (mask_shl 32 0 0 (calldataload 68)))"));
    CHECK(!small("(iszero (eq (calldataload 36) (mask_shl 32 0 0 (calldataload 36))))"));
    CHECK(small("(iszero (mask_shl 192 64 -64 (calldataload 36)))"));
    CHECK(small("(iszero (mask_shl 224 32 0 (calldataload 36)))"));
    CHECK(!small("(iszero (mask_shl 96 160 -160 (calldataload 36)))"));
    CHECK(!small("(iszero (mask_shl 128 64 -64 (calldataload 36)))"));
}

TEST_CASE("r12 checked words: the struct a decoder filled in one branch is known past its copy") {
    Fixture fx;
    // (review c00048's offer(): the words of the struct, then its last
    // member's bytes copied past it, their length checked in the branch)
    const auto text = [](const std::string& check, bool copied) {
        return "{(if (eq (and 1 (calldataload 4)) 1) {(setmem (range 384 32) (sized 32 (calldataload 100)))" + check +
               " (setmem (range 640 32) (sized 32 (calldataload 36)))" +
               (copied ? " (setmem (range 672 (calldataload 36)) (calldata_bytes 68 (calldataload 36)))" : "") +
               " (setmem (range (add 672 (calldataload 36)) 32) (sized 32 0))"
               " (log1 (mem (range 384 32)) 7)} {}) (stop)}";
    };
    const std::string check = " (if (gt (calldataload 36) 65535) {(revert None)} {})";
    for (const auto& [test, copied] : {std::pair{check, true}, std::pair{check, false}, std::pair{std::string(), true}}) {
        const Value u = whole_length(text(test, copied));
        const Value l = find_line(u, Op::LOG1);
        REQUIRE(!l.nil());
        CHECK_MESSAGE(l[0] == V("(sized 32 (calldataload 100))"), dump_trace(u));
    }
    {
        // (neither a check nor a copy: the zeroes may be written over the struct)
        const Value u = whole_length(text("", false));
        CHECK_MESSAGE(has_op(find_line(u, Op::LOG1), Op::MEM), dump_trace(u));
    }
}

TEST_CASE("r12 checked words: past a loop, its copies as long as words checked at each turn") {
    Fixture fx;
    // the length at the turn's index: at another turn another word, as small
    const std::string len = "(calldataload (add 36 (mul 32 loop1)))";
    const auto text = [&](const std::string& check) {
        return "{(setmem (range 64 32) (sized 32 320)) (while (lt loop1 (mask_shl 2 0 0 (calldataload 4))) {" + check +
               " (setmem (range loop2 " + len + ") (calldata_bytes 100 " + len +
               ")) (continue 1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 64 loop2))])} 1 [(setvar loop1 0) (setvar loop2 512)])"
               " (return (mem (range 64 32)))}";
    };
    const Value u = whole_length(text("(if (gt " + len + " 63) {(stop)} {})"));
    CHECK_MESSAGE(last(u) == V("(return (sized 32 320))"), dump_trace(u));
}

TEST_CASE("r12 checked words: a length that a round finds to be the calldata's") {
    Fixture fx;
    // read back from the copy of the arguments, checked, then allocated: the
    // word of the calldata isn't in the trace until the copy is read
    const std::string up = "(mask_shl 251 5 0 (add 31 tmp1))", at = "(mem (range 64 32))";
    const Value u = whole_length("{(setmem (range 160 96) (calldata_bytes 4 96)) (setvar tmp1 (mem (range 192 32))) (if (gt tmp1 63) {(stop)} {})"
                                 " (setmem (range 64 32) (sized 32 (add 512 " + up + "))) (setmem (range " + at + " 32) (sized 32 7))"
                                 " (setmem (range (add 32 " + at + ") 32) (sized 32 8)) (return (data (mem (range " + at + " 64)) " + at + "))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}
