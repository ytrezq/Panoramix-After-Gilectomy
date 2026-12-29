// Round 12, T15: random loops of one write - to memory or to the storage, whole
// words or the low bits of a slot, up or down, by every test a counter ends with,
// signed or not, to bounds that are small, negative or anything - and what the loop
// passes make of them, run in the trace machine on the same worlds: the same end,
// data and effects, and no end where the loop has none. Deterministic (fixed seeds);
// PANORAMIX_LOOPS_FUZZ=N for more.
#include <cstdlib>

#include "r12_loops_support.hpp"

namespace {
namespace random_loops {

using namespace pan;
using r12::Fixture;
using r12::has_op;
using r12::mix;
using r12::Vars;
using r12::World;

struct Dice {
    u64 s;
    u32 next(u32 n) {
        s = mix(s + 0x9e3779b97f4a7c15ull);
        return u32(s % n);
    }
    bool one_in(u32 n) { return next(n) == 0; }
    template <class T, usize N>
    const T& of(const T (&xs)[N]) {
        return xs[next(u32(N))];
    }
};

std::string str(i64 x) { return std::to_string(x); }

// a number of the worlds: 0 to 11, known so or not; less five - the numbers just
// below 2^256 among them -; any word
std::string number(Dice& d) {
    const char* const small[] = {"(calldataload 4)", "(calldataload 36)", "(mask_shl 4 0 0 (calldataload 4))", "(mask_shl 3 0 0 (calldataload 36))"};
    switch (d.next(8)) {
        case 0: return "(add -5 " + std::string(d.of(small)) + ")";
        case 1: return str(d.next(6));
        case 2: return d.one_in(4) ? "(calldataload 100)" : d.of(small);
        default: return d.of(small);
    }
}

struct Loop {
    std::string text;
    bool memory;  // (its write)
};

// loop0 the counter, from `start` by `step`; loop1 a second variable, a slot's number
Loop loop(Dice& d) {
    const char* const tests[] = {"lt", "lt", "lt", "gt", "gt", "slt", "sgt", "le", "ge", "sle", "sge", "xor"};
    const i64 steps[] = {32, 32, 32, 1, 8};
    const bool up = !d.one_in(3);
    const i64 step = d.of(steps);
    // the bound and the start: numbers of steps, or off them
    auto place = [&](i64 base) {
        const std::string n = number(d);
        const std::string scaled = d.one_in(5) ? n : "(mul " + str(step) + " " + n + ")";
        return base == 0 ? scaled : "(add " + str(base) + " " + scaled + ")";
    };
    const i64 base = d.one_in(3) ? 0 : 32 * d.next(4) + (d.one_in(5) ? 3 : 0), before = d.one_in(3) ? step : 0;
    // (what both ends have, an array's place)
    const bool placed = d.one_in(4);
    auto at_place = [&](const std::string& e) { return placed ? "(add (mask_shl 5 0 0 (calldataload 132)) " + e + ")" : e; };
    const std::string bound = at_place(up ? place(base + 32 * d.next(2)) : (d.one_in(2) ? str(base) : place(base)));
    const std::string start = at_place(up ? (d.one_in(3) ? place(base) : str(base)) : place(base + 32 * d.next(2)));
    const std::string counter = before ? "(add " + str(up ? before : -before) + " loop0)" : "loop0";
    // the test: the way round it is written too
    std::string test = d.of(tests);
    if (!d.one_in(6) && test != "xor") {
        // (mostly one that lets it run)
        const bool below = test == "lt" || test == "slt" || test == "le" || test == "sle";
        if (below != up) test = test == "lt" ? "gt" : test == "gt" ? "lt" : test == "slt" ? "sgt" : test == "sgt" ? "slt" : test == "le" ? "ge" : test == "ge" ? "le" : test == "sle" ? "sge" : "sle";
    }
    const std::string cond = "(" + test + " " + counter + " " + bound + ")";
    const bool memory = d.one_in(2) || step != 32;
    const i64 to = 1024 + 32 * d.next(8) + (d.one_in(6) ? 5 : 0), from = 512 + 32 * d.next(30) + (d.one_in(6) ? 3 : 0);
    std::string value;
    const std::string at = "(add " + str(from) + " loop0)", word = "(mem (range " + at + " 32))";
    std::string write;
    if (memory) {
        switch (d.next(6)) {
            case 0: value = "0"; break;
            case 1: value = "(calldataload (add " + str(4 + 32 * d.next(3)) + " loop0))"; break;
            case 2: value = "(mask_shl 160 0 0 " + word + ")"; break;
            case 3: value = "(storage 256 0 (add 9 loop1))"; break;
            default: value = word; break;
        }
        if (step != 32) value = "(mem (range " + at + " " + str(step) + "))";
        write = "(setmem (range (add " + str(to) + " loop0) " + str(step) + ") " + (step == 32 ? value : value) + ")";
    } else {
        const i64 bits = d.one_in(2) ? 256 : 160;
        switch (d.next(5)) {
            case 0: value = "0"; break;
            case 1: value = "(calldataload (add " + str(4 + 32 * d.next(3)) + " loop0))"; break;
            case 2: value = "(storage " + str(bits) + " 0 (add " + str(100 + i64(d.next(4)) - 1) + " loop1))"; break;
            case 3: value = bits == 160 ? "(mem (range (add 12 " + at + ") 20))" : word; break;
            default: value = word; break;
        }
        write = "(store " + str(bits) + " 0 (add " + str(d.one_in(4) ? 100 : 40) + " loop1) " + value + ")";
    }
    const std::string sets = "{(setvar loop0 (add " + str(up ? step : -step) + " loop0)) (setvar loop1 (add " + str(up ? 1 : -1) + " loop1))}";
    // (a word written beside the copy: before it, after it, its first bytes read before)
    const std::string beside = "(setmem (range " + str(to + (up ? -32 : 32 * i64(d.next(6)))) + " 32) " + (d.one_in(2) ? "tmp1" : "(calldataload 132)") + ") ";
    // (a test before it: of a number; the loop's own, of the step before its first)
    std::string guard, close = "})";
    switch (d.next(6)) {
        case 0:
        case 1: guard = "(if (ge " + number(d) + " 3) {(stop)} {"; break;
        case 2: guard = std::string("(if ") + (up ? "(lt " : "(gt ") + "(add " + str(up ? -step : step) + " " + start + ") " + bound + ") {"; close = "} {(stop)})"; break;
        default: close = ""; break;
    }
    const u32 where = d.next(3);
    Loop r;
    r.memory = memory;
    r.text = "{(setmem (range 0 1600) (calldata_bytes 4 1600)) (setmem (range 512 192) (calldata_bytes 4 192)) (setvar tmp1 (mem (range " + str(from) + " 32))) " + guard +
             (where == 0 ? beside : "") + "(while " + cond + " {" + write + " (continue loopid1 " + sets + ")} loopid1 {(setvar loop0 " + start + ") (setvar loop1 " + str(d.next(3)) + ")}) " +
             (where == 1 ? beside : "") + (memory ? "" : "(setmem (range 0 32) (storage 256 0 41)) ") + "(return (data (mem (range 0 2048)) (sized 32 loop0) (sized 32 loop1)))" + close + "}";
    return r;
}

// whether the two end alike in n worlds; a loop that doesn't end stays one - but where
// it is the memory it touches that ends the run: what a run that pays for its memory
// does is what the passes keep (a copy over itself, of any length, is none)
bool alike(Value t, Value u, int n, int& compared) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    exec::MachineLimits lim;
    lim.steps = 3000;
    m.set_limits(lim);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("world " << s << ": " << a.note << " / " << b.note);
            return false;
        }
        if (a.status == exec::Status::Exhausted && (b.status == exec::Status::Exhausted || a.note.find("memory") != std::string::npos)) continue;
        ++compared;
        // (slots written once each, the last one first or not: nothing reads them between)
        if (a.status != b.status || a.data != b.data || !std::is_permutation(w1.effects.begin(), w1.effects.end(), w2.effects.begin(), w2.effects.end())) {
            MESSAGE("world " << s << ": " << std::string(exec::status_name(a.status)) << " " << a.note << " / " << std::string(exec::status_name(b.status)) << " " << b.note);
            return false;
        }
    }
    return true;
}

void check() {
    Fixture f;
    const char* env = std::getenv("PANORAMIX_LOOPS_FUZZ");
    const int count = env ? std::atoi(env) : 1500;
    int failed = 0, compared = 0, gone_memory = 0, gone_storage = 0, words = 0;
    for (int k = 0; k < count && failed < 3; ++k) {
        Dice d{u64(k) * 2654435761u + 66};
        World::full_words = d.one_in(2);
        const Loop l = loop(d);
        const Value t = V(l.text.c_str());
        Value u, w;
        {
            Vars vars(t);
            const Value s = simplify::simplify_exps(t);
            u = loops::joined_copies(loops::loops_to_setmems(s), true);
            loops::RewriteOptions o;
            o.in_words = true;
            w = loops::loops_to_setmems(s, o);
        }
        if (!has_op(u, Op::WHILE)) ++(l.memory ? gone_memory : gone_storage);
        if (has_op(u, Op::WHILE) && !has_op(w, Op::WHILE)) ++words;
        for (const Value made : {u, w})
            if (!alike(t, made, 12, compared)) {
                ++failed;
                FAIL_CHECK("loop " << k << ":\n" << l.text << "\n->\n" << dump_trace(made));
            }
    }
    World::full_words = false;
    MESSAGE("of " << count << " loops, one line: " << gone_memory << " of memory, " << gone_storage << " of the storage, " << words << " word by word; " << compared << " runs compared");
    CHECK(failed == 0);
    CHECK(compared > count);
    CHECK(gone_memory > count / 10);
    CHECK(gone_storage > count / 10);
}

}  // namespace random_loops
}  // namespace

TEST_CASE("r12 random: loops of one write and what the passes make of them, checked by execution") { random_loops::check(); }
