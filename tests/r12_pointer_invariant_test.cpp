// Round 12, package 4 (T6): where pointers point.
//
// - The least values of a function (simplify/bounds.cpp): what its variables,
//   and the words of memory it reads places from, are at least wherever they
//   are read, by one induction over all its assignments and writes - no line
//   has to keep it, no join nor loop can lose it. A write through a pointer
//   read where nothing was known of the free word (a loop that allocates, two
//   paths that moved it) is then not of the word itself.
//
// What must not be concluded is here too - a write at a place of the
// calldata, a word lowered, a pointer read from a word a write may have hit -
// and each pass is run before and after in the trace machine.
#include "r8_support.hpp"

#include "algebra/facts.hpp"
#include "core/platform.hpp"
#include "simplify/bounds.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"
#include "simplify/live.hpp"

using namespace pan;
using namespace r8;

namespace {

// the least value of a key (a variable, a word of memory) of the trace, a
// place at its end; NIL: none
Value least_of(std::string text, const std::string& key, const char* entry = "{}") {
    text.insert(text.rfind("(stop)}"), "(setmem (range " + key + " 32) (sized 32 0)) ");
    const Value t = V(text), e = V(entry), k = V(key);
    Vars vars(t);
    for (const auto& x : simplify::least_values(t, e))
        if (x.key == k) return x.least;
    return Value();
}

// a line that ends a run with what it reads
const std::string kShow = " (return (mem (range tmp9 32)))}";

const char* const kEntry = "{(setmem (range 64 32) (sized 32 128))}";

// the whole simplifier on a function's trace that runs after kEntry, checked
// by running both after it
Value after_entry(const std::string& text) {
    const Value t = V(text), e = V(kEntry);
    simplify::SimplifyOptions o;
    o.entry_lines = e;
    const Value u = simplify::simplify_trace(t, o);
    const auto run = [&](Value x) {
        std::vector<Value> lines(e.args().begin(), e.args().end());
        lines.insert(lines.end(), x.args().begin(), x.args().end());
        return mk_trace(std::span<const Value>(lines));
    };
    CHECK_MESSAGE(same_runs(run(t), run(u)), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// a function that allocates in a loop - the free word moved at each
// iteration, by as much as the iteration says - then writes and reads
// through the word
std::string looped(const std::string& body, const std::string& after) {
    return "{(while (lt loop1 (and 7 (calldataload 4))) {" + body +
           " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])" + after + "}";
}

}  // namespace

TEST_CASE("r12 least values: a pointer read from the free word is at least what the word was given") {
    Fixture fx;
    // one after the other: the second allocation past the first
    {
        const std::string t = "{(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp1)))"
                              " (setmem (range tmp1 32) (sized 32 7)) (setvar tmp2 (mem (range 64 32))) (stop)}";
        CHECK(least_of(t, "tmp1", kEntry) == V("128"));
        CHECK(least_of(t, "tmp2", kEntry) == V("224"));
        // (nothing before the trace: nothing known of the word)
        CHECK(least_of(t, "tmp1").nil());
        CHECK(least_of(t, "(mem (range 64 32))", kEntry) == V("128"));
    }
    // in a loop: the first iteration's, at least, at every one
    {
        const std::string t = looped("(setvar tmp3 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp3)))"
                                     " (setmem (range tmp3 32) (sized 32 loop1))"
                                     " (setmem (range (add 32 tmp3) 32) (sized 32 caller))",
                                     " (setvar tmp4 (mem (range 64 32))) (stop)");
        CHECK(least_of(t, "tmp3", kEntry) == V("128"));
        CHECK(least_of(t, "tmp4", kEntry) == V("128"));
        CHECK(least_of(t, "loop1", kEntry).nil());
    }
    // past two paths, each its own allocation: the lesser
    {
        const std::string t = "{(if (calldataload 4) {(setvar tmp1 (mem (range 64 32)))"
                              " (setmem (range 64 32) (sized 32 (add 64 tmp1)))} {(setvar tmp2 (mem (range 64 32)))"
                              " (setmem (range 64 32) (sized 32 (add 32 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36)))) tmp2)))})"
                              " (setvar tmp3 (mem (range 64 32))) (stop)}";
        CHECK(least_of(t, "tmp3", kEntry) == V("160"));
    }
    // each path's allocation past a length of its own, one of them twice (one
    // mask for the algebra): what they share of it
    {
        const std::string up = "(mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36))))";
        const std::string t = "{(if (calldataload 4) {(setmem (range 64 32) (sized 32 (add 192 (mul 2 " + up +
                              "))))} {(setmem (range 64 32) (sized 32 (add 160 " + up + ")))}) (setvar tmp3 (mem (range 64 32))) (stop)}";
        CHECK(least_of(t, "tmp3", kEntry) == V(("(add 160 " + up + ")").c_str()));
    }
    // moved by a length of the calldata, checked: relative to it
    {
        const std::string t = "{(if (gt (calldataload 4) 4096) {(revert None)} {})"
                              " (setmem (range 64 32) (sized 32 (add 160 (mask_shl 251 5 0 (add 31 (calldataload 4))))))"
                              " (setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 0)) (stop)}";
        const Value tr = V(t);
        Vars vars(tr);
        // (the word small: every position it is in is past its check)
        const Value w = V("(calldataload 4)");
        alg::set_variables({}, std::span<const Value>(&w, 1));
        Value got;
        for (const auto& x : simplify::least_values(tr, V(kEntry)))
            if (x.key == V("tmp3")) got = x.least;
        CHECK(got == V("(add 160 (mask_shl 251 5 0 (add 31 (calldataload 4))))"));
    }
    // used as a scratch word, then given back what was read from it
    {
        const std::string t = "{(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 caller))"
                              " (setmem (range 44 32) (sized 32 (mul 0x1000000000000000000000000 (calldataload 4))))"
                              " (call 1 gas 0xdead 0 None (mem (range 28 100))) (setmem (range 64 32) (sized 32 tmp1))"
                              " (setvar tmp2 (mem (range 64 32))) (stop)}";
        CHECK(least_of(t, "tmp2", kEntry) == V("128"));
        // (not the word's at every point of the function)
        CHECK(least_of(t, "(mem (range 64 32))", kEntry).nil());
    }
    // moved by what a call returned, the call made on two paths of which one
    // runs: one word, as where one line makes it
    {
        const std::string up = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))", call = "(call 1 gas 0xdead 0 None None)";
        const std::string moved = " (setmem (range 64 32) (sized 32 (add 160 " + up + "))) (setvar tmp3 (mem (range 64 32))) (stop)}";
        CHECK(least_of("{(if (calldataload 4) {" + call + "} {(setmem (range 0 32) (sized 32 1)) " + call + "})" + moved, "tmp3", kEntry) ==
              V(("(add 160 " + up + ")").c_str()));
        // (made again on the same path: not one word)
        CHECK(least_of("{(if (calldataload 4) {" + call + "} {}) " + call + moved, "tmp3", kEntry) == V("160"));
    }
}

TEST_CASE("r12 least values: a pointer kept in a field of a struct, the field out of the writes' reach") {
    Fixture fx;
    // a struct at 128 + n rounded, its second word the place of an array past it;
    // a loop that writes the array through that word
    const std::string head = "{(setvar tmp1 (add 128 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36))))))"
                             " (setmem (range 64 32) (sized 32 (add 512 tmp1)))"
                             " (setmem (range (add 160 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36))))) 32)"
                             " (sized 32 (add 192 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36)))))))";
    const std::string field = "(mem (range (add 160 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36))))) 32))";
    const auto loop = [&](const std::string& place) {
        return head + " (while (lt loop1 (and 7 (calldataload 4))) {(setmem (range " + place +
               " 32) (sized 32 loop1)) (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])"
               " (setvar tmp2 (mem (range 64 32))) (setvar tmp3 " + field + ") (stop)}";
    };
    {
        const std::string t = loop("(add 32 " + field + " (mul 32 loop1))");
        CHECK(least_of(t, "tmp2", kEntry) == V("(add 640 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36)))))"));
        CHECK(least_of(t, "tmp3", kEntry) == V("(add 192 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36)))))"));
    }
    {
        // (the loop's writes from the field's own place on: the field may be
        // anything after the first, and what is written through it anywhere)
        const std::string t = loop("(add 128 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36)))) (mul 32 loop1))");
        CHECK(least_of(t, "tmp3", kEntry).nil());
        CHECK(least_of(t, "tmp2", kEntry) == V("(add 640 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload 36)))))"));
    }
}

TEST_CASE("r12 least values: the fields of a struct at a pointer of the function, a variable set once") {
    Fixture fx;
    // two objects taken from the free word, whose value no one knows (a loop
    // took some before them): a struct of three words, its last the place of
    // an array taken after it
    const std::string head = "{(while (lt loop1 (and 3 (calldataload 4))) {(setvar tmp0 (mem (range 64 32)))"
                             " (setmem (range 64 32) (sized 32 (add 32 tmp0 (mask_shl 251 5 0 (add 31 (mask_shl 16 0 0 (calldataload (mul 32 loop1))))))))"
                             " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])"
                             " (setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp1)))"
                             " (setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 288 tmp2)))"
                             " (setmem (range (add 64 tmp1) 32) (sized 32 tmp2))";
    const std::string field = "(mem (range (add 64 tmp1) 32))", end = " (setvar tmp5 " + field + ") (stop)}";
    const auto loop = [](const std::string& place) {
        return " (while (lt loop2 (and 7 (calldataload 36))) {(setmem (range " + place +
               " 32) (sized 32 loop2)) (continue 2 [(setvar loop2 (add 1 loop2))])} 2 [(setvar loop2 0)])";
    };
    // (tmp1 is at least 128, the array 96 past it)
    CHECK(least_of(head + end, "tmp5", kEntry) == V("224"));
    // the array written through the field: past the field, which stays what it is
    CHECK(least_of(head + loop("(add 32 " + field + " (mul 32 loop2))") + end, "tmp5", kEntry) == V("224"));
    CHECK(least_of(head + loop("(add 32 " + field + " (mul 32 loop2))") + end, "(mem (range 64 32))", kEntry) == V("128"));
    // the struct's other words, before the field; through a pointer older than it
    CHECK(least_of(head + " (setmem (range (add 32 tmp1) 32) (sized 32 5)) (setmem (range tmp1 64) (calldata_bytes 4 64))" + end, "tmp5",
                   kEntry) == V("224"));
    // a word of the array that holds a pointer: the writes to the struct, all before it
    const std::string item = "(mem (range (add 32 tmp2) 32))";
    CHECK(least_of(head + " (setmem (range (add 32 tmp2) 32) (sized 32 (add 128 tmp2))) (setmem (range tmp1 96) (calldata_bytes 4 96))"
                          " (setvar tmp5 " + item + ") (stop)}",
                   "tmp5", kEntry) == V("352"));
    CHECK(least_of(head + " (setmem (range (add 32 tmp2) 32) (sized 32 (add 128 tmp2))) (setmem (range tmp1 (mask_shl 16 0 0 (calldataload 4)))"
                          " (calldata_bytes 4 (mask_shl 16 0 0 (calldataload 4)))) (setvar tmp5 " + item + ") (stop)}",
                   "tmp5", kEntry)
              .nil());
    // the struct's own words by an index: the field may be one of them
    CHECK(least_of(head + loop("(add tmp1 (mul 32 loop2))") + end, "tmp5", kEntry).nil());
    // two paths, each its object: what both are at least
    CHECK(least_of(head + " (if (calldataload 68) {(setmem (range (add 64 tmp1) 32) (sized 32 (add 32 tmp2)))} {}) (setmem (range (add 64 " + field +
                          ") 32) (sized 32 7))" + end,
                   "tmp5", kEntry) == V("224"));
    // a variable set at each turn of a loop is another each time: its field is
    // the one this turn wrote, none where the turn reads it before
    const auto turn = [&](const std::string& body) {
        return "{(while (lt loop1 (and 3 (calldataload 4))) {(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp1)))" +
               body + " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)]) (stop)}";
    };
    const std::string write = " (setmem (range (add 64 tmp1) 32) (sized 32 (add 160 tmp1)))", read = " (setvar tmp5 " + field + ")";
    CHECK(least_of(turn(write + read), "tmp5", kEntry) == V("288"));
    CHECK(least_of(turn(read + write), "tmp5", kEntry).nil());
}

TEST_CASE("r12 least values: two objects of the function are apart, whatever the path") {
    Fixture fx;
    // three objects taken from the free word one after the other: 96 bytes, an
    // array of as many words as the calldata says, 64 bytes
    const std::string n = "(mask_shl 16 0 0 (calldataload 4))", up = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const Value t = V("{(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp1)))"
                      " (setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 tmp2 " + up + ")))"
                      " (setvar tmp3 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp3)))"
                      " (setmem (range tmp1 32) (sized 32 1)) (setmem (range tmp2 32) (sized 32 2)) (setmem (range tmp3 32) (sized 32 3)) (stop)}");
    Vars vars(t);
    const simplify::FloorScope scope(t);
    const alg::Facts none;
    const auto meet = [&](const std::string& a, const std::string& b) {
        const Tri x = mem::overlaps(V(a), V(b), &none), y = mem::overlaps(V(b), V(a), &none);
        CHECK(x == y);
        return x;
    };
    // an element of the array, a word of the objects beside it
    CHECK(meet("(range (add 32 tmp2 (mul 32 loop2)) 32)", "(range (add 64 tmp1) 32)") == Tri::False);
    CHECK(meet("(range (add 32 tmp2) " + n + ")", "(range tmp3 32)") == Tri::False);
    CHECK(meet("(range (add 32 tmp2) " + n + ")", "(range (add 64 tmp1) 32)") == Tri::False);
    CHECK(meet("(range tmp1 96)", "(range (add 32 tmp3) 32)") == Tri::False);
    // (more than an object has; a place no one knows)
    CHECK(meet("(range tmp1 128)", "(range tmp2 32)") != Tri::False);
    CHECK(meet("(range (add 64 tmp2) " + n + ")", "(range tmp3 32)") != Tri::False);
    CHECK(meet("(range (add 32 tmp2 (mul 32 loop2)) 32)", "(range tmp3 32)") != Tri::False);
    CHECK(meet("(range (calldataload 36) 32)", "(range (add 64 tmp1) 32)") != Tri::False);
    CHECK(meet("(range (add tmp2 (calldataload 36)) 32)", "(range (add 64 tmp1) 32)") != Tri::False);
    CHECK(alg::least_le(V("(add 96 tmp1)"), V("tmp2")));
    CHECK(!alg::least_le(V("(add 97 tmp1)"), V("tmp2")));
    // (the second is where the first ends, told exactly)
    CHECK(alg::least_le(V("tmp2"), V("(add 96 tmp1)")));
    CHECK(!alg::least_le(V("tmp2"), V("(add 95 tmp1)")));
    // (what one difference of the two says is remembered for the others: the
    // same whatever was asked first)
    const auto past = [](int more, bool strict) {
        return alg::least_le(V(("(add " + std::to_string(200 + more) + " tmp1)").c_str()), V("(add 200 tmp3)"), strict);
    };
    for (const int more : {200, 40, 128, 129, 127, 0, 128, 300, 1}) {
        CHECK(past(more, false) == (more <= 128));
        CHECK(past(more, true) == (more < 128));
    }
}

TEST_CASE("r12 least values: what is remembered with one function's is not said of another's") {
    Fixture fx;
    // two functions of the same names: in the first an object, then the next
    // one; in the second both names are the first object's
    const std::string bump = " (setmem (range 64 32) (sized 32 (add 96 tmp1)))", first = " (setvar tmp1 (mem (range 64 32)))",
                      second = " (setvar tmp2 (mem (range 64 32)))", rest = " (setmem (range tmp1 32) (sized 32 5)) (return (mem (range tmp2 32)))}";
    const std::string entry = "{(setmem (range 64 32) (sized 32 128))";
    const Value apart = V(entry + first + bump + second + rest), one = V(entry + first + second + bump + rest);
    // a byte written at tmp1 may be read at tmp2, no floor known
    const auto meets = [](Value t) {
        const simplify::FloorScope scope(t);
        const alg::Facts none;
        const simplify::Known known{&none, nullptr, {}, {}};
        simplify::LiveMemory live;
        live.reads(V("(return (mem (range tmp2 32)))"), known);
        return live.meets(V("(range tmp1 32)"), known);
    };
    for (int again = 0; again < 2; ++again) {
        CHECK_FALSE(meets(apart));
        CHECK(meets(one));
    }
}

TEST_CASE("r12 least values: an array of a struct written through the struct, the free word known past it") {
    Fixture fx;
    // (review c00447's getFee: each lane's struct, its arrays filled through its fields)
    const auto text = [](const std::string& field) {
        return "{(while (lt loop1 (and 3 (calldataload 4))) {(setvar tmp0 (mem (range 64 32)))"
               " (setmem (range 64 32) (sized 32 (add 32 tmp0 (mask_shl 251 5 0 (add 31 (mask_shl 8 0 0 (calldataload (mul 32 loop1))))))))"
               " (setmem (range tmp0 32) (sized 32 3)) (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])"
               " (setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 96 tmp1)))"
               " (setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 288 tmp2)))"
               " (setmem (range (add 64 tmp1) 32) (sized 32 tmp2))"
               " (while (lt loop2 (and 7 (calldataload 36))) {(setmem (range (add 32 (mul 32 loop2) (mem (range " + field +
               " 32))) 32) (sized 32 loop2)) (continue 2 [(setvar loop2 (add 1 loop2))])} 2 [(setvar loop2 0)])"
               " (setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 9)) (setmem (range 64 32) (sized 32 (add 32 tmp3)))"
               " (store 256 0 1 (mem (range tmp3 32))) (log1 (data (mem (range tmp2 32)) (mem (range (mem (range 64 32)) 32))) 5) (stop)}";
    };
    const Value u = after_entry(text("(add 64 tmp1)"));
    const Value st = find_line(u, Op::STORE);
    REQUIRE(!st.nil());
    CHECK_MESSAGE(st[3] == V("9"), dump_trace(u));
    {
        // a job with a time limit: the same text, made in a part of its time (the
        // second trace's: half of what is left); the job's own limit is the
        // thread's again after it
        Budget job{Budget::Limits{.memory = 0, .deadline_ns = platform::monotonic_ns() + 3600 * i64{1'000'000'000}}};
        job.attach_thread();
        {
            const std::unique_ptr<Context> own = Context::create(job);
            const ContextScope scope(*own);
            const Value v = after_entry(text("(add 64 tmp1)"));
            CHECK(find_line(v, Op::STORE)[3] == V("9"));
        }
        CHECK(Budget::current() == &job);
        CHECK(!job.expired());
        job.detach_thread();
    }
}

TEST_CASE("r12 least values: asked last, what the rounds read without them is read") {
    Fixture fx;
    // (review c00480: the arguments a clone reads from its own code, twice.) The
    // buffer's place and the free word past it are sums of a rounded length: known
    // from the first round on, the call's function was read at a place written
    // another way than the word it is in, and stayed memory's
    const std::string n = "(mask_shl 16 0 0 (calldataload 4))", up = "(mask_shl 251 5 0 (add 31 " + n + "))";
    const auto clone = [&](int p, int q, const std::string& id, const std::string& name, const std::string& to) {
        const std::string b = "tmp" + std::to_string(p), a = "tmp" + std::to_string(p + 1), c = "tmp" + std::to_string(q);
        return " (setvar " + b + " (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 " + b + " " + up + ")))"
               " (setmem (range " + b + " 32) (sized 32 " + n + ")) (setmem (range (add 32 " + b + ") " + up + ") (sized " + up + " 0))"
               " (setmem (range (add 32 " + b + ") " + n + ") (calldata_bytes 68 " + n + "))"
               " (setvar " + a + " (mem (range (add 32 " + b + ") 32))) (setvar " + c + " (mem (range 64 32)))"
               " (setmem (range " + c + " 32) (sized 32 0x" + name + std::string(56, '0') + "))"
               " (setmem (range (add 4 " + c + ") 32) (sized 32 (mask_shl 160 0 0 " + a + ")))"
               " (call " + id + " gas " + to + " 0 (mem (range " + c + " 4)) (mem (range (add 4 " + c + ") 32)))";
    };
    const Value u = after_entry("{(if (callvalue) {(setmem (range 64 32) (sized 32 (add 160 " + up + ")))} {})" +
                                clone(13, 16, "1", "f2fde38b", "0x1234") + clone(17, 20, "2", "9ae15ac8", "0x5678") + " (stop)}");
    std::vector<Value> names;
    for (const Value l : u.args())
        if (l.is(Op::CALL)) names.push_back(l[l.size() - 2]);
    REQUIRE(names.size() == 2);
    CHECK_MESSAGE(names[0] == V("(sized 4 0xf2fde38b)"), dump_trace(u));
    CHECK_MESSAGE(names[1] == V("(sized 4 0x9ae15ac8)"), dump_trace(u));
}

TEST_CASE("r12 least values: a hash of a buffer keeps its name where the buffer's pointer is a constant") {
    Fixture fx;
    // (OpenZeppelin's scheduleBatch: the free word known to be 128, the bytes
    // hashed as many as a word there says)
    const auto kept = [](const std::string& range) {
        const Value t = V("{(setmem (range 128 32) (sized 32 (add 64 (mask_shl 5 0 0 (calldataload 4)))))"
                          " (setmem (range 160 128) (calldata_bytes 36 128)) (setvar tmp9 (sha3 (mem " + range + ")))"
                          " (store 256 0 5 tmp9) (log2 (sized 32 1) 7 tmp9) (stop)}");
        Vars vars(t);
        const Value u = simplify::cleanup_vars(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        return !find_line(u, Op::SETVAR).nil();
    };
    CHECK(kept("(range 160 (mem (range 128 32)))"));
    // (the scratch words of a mapping's slot: read as they are)
    CHECK(!kept("(range 0 64)"));
}

TEST_CASE("r12 least values: nothing concluded where a write may be of the word, or lowers it") {
    Fixture fx;
    const std::string read = " (setvar tmp2 (mem (range 64 32))) (stop)}";
    // a place of the calldata
    CHECK(least_of("{(setmem (range (calldataload 4) 32) (sized 32 5))" + read, "tmp2", kEntry).nil());
    CHECK(least_of("{(setmem (range (mask_shl 8 0 0 (calldataload 4)) 32) (sized 32 5))" + read, "tmp2", kEntry).nil());
    // a sum with a word given unchecked may wrap
    CHECK(least_of("{(setmem (range (add 256 (calldataload 4)) 32) (sized 32 5))" + read, "tmp2", kEntry).nil());
    // the word lowered: at least that, no more
    CHECK(least_of("{(if (calldataload 4) {(setmem (range 64 32) (sized 32 32))} {})" + read, "tmp2", kEntry) == V("32"));
    CHECK(least_of("{(if (calldataload 4) {(setmem (range 64 32) (sized 32 0))} {})" + read, "tmp2", kEntry).nil());
    // a part of the word
    CHECK(least_of("{(setmem (range 90 2) (sized 2 0))" + read, "tmp2", kEntry).nil());
    // a pointer that comes down at each iteration
    {
        const std::string t = "{(setvar tmp1 (mem (range 64 32)))"
                              " (while (lt loop2 (and 7 (calldataload 4))) {(setmem (range (add -32 loop1) 32) (sized 32 5))"
                              " (continue 1 [(setvar loop1 (add -32 loop1)) (setvar loop2 (add 1 loop2))])} 1"
                              " [(setvar loop1 (add 32 tmp1)) (setvar loop2 0)])" + read;
        CHECK(least_of(t, "tmp2", kEntry).nil());
        CHECK(least_of(t, "loop1", kEntry).nil());
    }
    // a pointer read from a word a write may have hit
    {
        const std::string t = "{(setmem (range 256 32) (sized 32 512)) (setmem (range (mask_shl 9 0 0 (calldataload 4)) 32) (sized 32 40))"
                              " (setvar tmp1 (mem (range 256 32))) (setmem (range tmp1 32) (sized 32 5))" + read;
        CHECK(least_of(t, "tmp1", kEntry).nil());
        CHECK(least_of(t, "tmp2", kEntry).nil());
    }
    // the word read before the function's first lines give it a value (the
    // passes walk those lines too: it is 0 there)
    CHECK(least_of("{(setvar tmp1 (mem (range 64 32))) (stop)}", "(mem (range 64 32))",
                   "{(setmem (range (mem (range 64 32)) 32) (sized 32 7)) (setmem (range 64 32) (sized 32 128))}").nil());
    // an internal call, which may write anywhere
    CHECK(least_of("{(internal 7 [] [])" + read, "tmp2", kEntry).nil());
    // a value no address can be
    CHECK(least_of("{(setmem (range 64 32) (sized 32 0x4e487b7100000000000000000000000000000000000000000000000000000000))" + read,
                   "tmp2", kEntry).nil());
}

TEST_CASE("r12 least values: a revert's data written at a pointer read where nothing was known of the word") {
    Fixture fx;
    // a loop that allocates; in it, a check whose error is written at the
    // free word's place - the word read again for the revert
    const auto text = [&](const std::string& alloc) {
        return looped("(setvar tmp3 (mem (range 64 32))) " + alloc + " (setmem (range tmp3 32) (sized 32 loop1))"
                      " (if (eq loop1 (and 7 (calldataload 36))) {(setvar tmp5 (mem (range 64 32)))"
                      " (setmem (range tmp5 32) (sized 32 0x89560ca100000000000000000000000000000000000000000000000000000000))"
                      " (setmem (range (add 4 tmp5) 32) (sized 32 loop1))"
                      " (revert (mem (range (mem (range 64 32)) (add 36 tmp5 (mul -1 (mem (range 64 32)))))))} {})",
                      " (stop)");
    };
    {
        const Value u = after_entry(text("(setmem (range 64 32) (sized 32 (add 64 tmp3)))"));
        const Value r = find_line(u, Op::REVERT);
        REQUIRE(!r.nil());
        CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    }
    {
        // (the word written with what the iteration reads from the calldata:
        // the pointer may be of the word itself)
        const Value u = after_entry(text("(setmem (range 64 32) (sized 32 (mask_shl 7 0 0 (calldataload (mul 32 loop1)))))"));
        const Value r = find_line(u, Op::REVERT);
        REQUIRE(!r.nil());
        CHECK_MESSAGE(has_op(r, Op::MEM), dump_trace(u));
    }
}

TEST_CASE("r12 checked words: the free word past a loop that decodes structs with bytes of their own") {
    Fixture fx;
    // an array of structs of the calldata, each at an offset of its own with
    // its length checked at each turn (review c01115's swaps): the word at 64
    // moved by a length no one knows, never back over what is below it
    const auto text = [](const std::string& check) {
        const std::string L = "(calldataload (add 100 (mul 32 loop1)))";
        return "{(setmem (range 128 32) (sized 32 (calldataload 36))) (setmem (range 64 32) (sized 32 160))"
               " (while (lt loop1 (and 3 (calldataload 4))) {" + (check.empty() ? "" : "(if (gt " + L + " " + check + ") {(revert None)} {})") +
               " (setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 tmp1 (mask_shl 251 5 0 (add 31 " + L + ")))))"
               " (setmem (range tmp1 32) (sized 32 " + L + ")) (setmem (range (add 32 tmp1) 32) (sized 32 (calldataload 68)))"
               " (setmem (range (add 32 tmp1 " + L + ") 32) (sized 32 0))"
               " (continue 1 [(setvar loop1 (add 1 loop1))])} 1 [(setvar loop1 0)])"
               " (setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp2))) (setmem (range tmp2 32) (sized 32 7))"
               " (store 256 0 1 (mem (range 128 32))) (setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 9))"
               " (log1 (mem (range tmp2 32)) 5) (stop)}";
    };
    {
        const Value u = after_entry(text("4096"));
        const Value l = find_line(u, Op::LOG1), st = find_line(u, Op::STORE);
        REQUIRE(!l.nil());
        REQUIRE(!st.nil());
        CHECK_MESSAGE(l[0] == V("(sized 32 7)"), dump_trace(u));
        CHECK_MESSAGE(st[3] == V("(calldataload 36)"), dump_trace(u));
    }
    {
        // (no check: a turn's zeroes may be written anywhere)
        const Value u = after_entry(text(""));
        CHECK_MESSAGE(has_op(find_line(u, Op::STORE), Op::MEM), dump_trace(u));
    }
}
