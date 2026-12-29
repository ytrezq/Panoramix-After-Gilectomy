// The objects a function keeps in memory (objects.hpp): what each variable
// that holds a place of memory points to, told from the accesses made
// through it. One walk of the ast gathers them (Gather), each base is then
// an array, bytes, a struct, or nothing (decide).
//
// Nothing here says what a compiler does with memory: a word is an array's
// length because the function compares its index with it, or because a word
// 32 * i further is an element's; the bytes past a range's start are no
// members because the function writes them as a range. Where the accesses
// don't say, memory prints as memory. And nothing can be wrong of a place
// printed one way or another: each form is defined as its bytes.
#include "output/objects.hpp"

#include <algorithm>
#include <bit>
#include <iterator>
#include <map>
#include <ranges>
#include <set>
#include <unordered_set>

#include "analysis/safemath.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "output/print.hpp"

namespace pan::output::detail {

// What a place of memory holds, one thing after another - the place a variable
// says, or a constant one. The writes of the first word there each start
// another content of it, and each line that sets the variable; what was there
// before them is one too. By line: which of them the line may see.
struct Contents {
    static constexpr u32 kNone = 1;              // the set of a line no path comes to
    using Seen = MemoryObjects::Word;            // (a line, a place's number)
    std::unordered_map<u64, u32> index;          // the places with several, by the word that says them: a number each
    std::vector<std::vector<u32>> sets{{}, {}};  // of contents, sorted; 0: a place with one
    std::unordered_map<Seen, u32, MemoryObjects::WordHash> seen;
    // a place, a content that may be there, one that starts there by a write
    struct Next {
        u64 place;
        u32 before, then;
        auto operator<=>(const Next&) const = default;
    };
    std::vector<Next> next;             // sorted
    std::unordered_set<u32> unwritten;  // the contents whose first word no line writes

    // the word: a variable, or the constant itself
    u32 at(Value line, Value word) const
    {
        const auto x = index.find(word.raw());
        if (x == index.end())
            return 0;
        const auto it = seen.find({line.raw(), x->second});
        return it == seen.end() ? kNone : it->second;
    }
};

namespace {

bool is_small(Value v, i64 x) noexcept { return v.is_small() && v.small_val() == x; }

// (the constants of an object's places: past it, a number is no offset)
constexpr i64 kFar = i64(1) << 32;

// ---- an address, as the sum it is ---------------------------------------------------------

struct Sum {
    i64 c = 0;                      // its constant
    std::vector<IndexTerm> scaled;  // its multiples of 32
    std::vector<Value> units;       // its other terms
    bool known = true;              // no constant past kFar, no term times something else
};

Sum sum_of(Value at, i64 k)
{
    Sum s;
    s.c = k;
    const auto term = [&](Value t) {
        if (t.is_int()) {
            const EvmInt x = display_int(EvmInt(t));
            if (x.fits_i64() && x.to_i64() > -kFar && x.to_i64() < kFar)
                s.c += x.to_i64();
            else
                s.known = false;
        } else if (t.is(Op::MUL) && t.size() >= 2 && t[0].is_int()) {
            const EvmInt m = display_int(EvmInt(t[0]));
            if (m.fits_i64() && m.to_i64() % 32 == 0)
                s.scaled.push_back({EvmInt(m.to_i64() / 32), t.args().subspan(1), Value()});
            else
                s.known = false;
        } else if (const i64 up = scaled_bits(t); up >= 5) {
            // (some bits of a value, 32 times or more: 32 * uint8(x))
            s.scaled.push_back({EvmInt::pow2(u64(up - 5)), {}, t});
        } else {
            s.units.push_back(t);
        }
    };
    if (at.is(Op::ADD))
        for (const Value t : at.args())
            term(t);
    else
        term(at);
    return s;
}

// the word at a: MEM(RANGE(a, 32))
bool is_word_at(Value v, Value a) noexcept
{
    return v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && v[0][0] == a && is_small(v[0][1], 32);
}

// a word that can say where an object is: a variable, an internal
// function's param, a word of memory
bool is_base(Value u, bool internal) noexcept
{
    if (u.is_name())
        return u.is_name(NameKind::TMP) || u.is_name(NameKind::LOOP) || (internal && u.is_name(NameKind::PARAM));
    return u.is(Op::MEM, 1) && u[0].is(Op::RANGE, 2) && is_small(u[0][1], 32);
}

// that word of an address; NIL when it has none, or terms besides
Value base_of(const Sum& s, bool internal) noexcept
{
    return s.known && s.units.size() == 1 && is_base(s.units[0], internal) ? s.units[0] : Value();
}

i64 floor32(i64 x) noexcept { return x >= 0 ? x / 32 : -((31 - x) / 32); }

// which loop's the word w is, where the walk is
u32 loop_of(Value w, const LoopNames& names, bool internal)
{
    check_stack();
    if (w.is_name())
        return w.is_name(NameKind::LOOP) ? names.of(w) : 0;
    if (w.is(Op::MEM, 1) && w[0].is(Op::RANGE, 2) && w.has_flags(F_VAR))
        if (const Value b = base_of(sum_of(w[0][0], 0), internal); !b.nil())
            return loop_of(b, names, internal);
    return 0;
}

// what the place the word w says may hold at the line, a set's number; 0:
// the one thing it always does
u32 content_of(Value w, Value line, const Contents* contents, bool internal)
{
    check_stack();
    if (!contents)
        return 0;
    if (w.is_name() || w.is_small())
        return contents->at(line, w);
    if (w.is(Op::MEM, 1) && w[0].is(Op::RANGE, 2))
        if (const Value b = base_of(sum_of(w[0][0], 0), internal); !b.nil())
            return content_of(b, line, contents, internal);
    return 0;
}

// a word written as the 32 bytes it is
Value unsized(Value v) noexcept { return v.is(Op::SIZED, 2) && is_small(v[0], 32) ? v[1] : v; }

// x + 31 of ceil32(x), a value rounded down to words; NIL for another
Value rounded(Value v) noexcept
{
    return v.is(Op::MASK_SHL, 4) && is_small(v[1], 5) && is_small(v[2], 0) && is_small(v[0], 251) ? v[3] : Value();
}

// x of ceil32(x), v itself else
Value unrounded(Value v) noexcept
{
    if (v.is(Op::MASK_SHL, 4) && is_small(v[1], 5) && is_small(v[2], 0) && is_small(v[0], 251) &&
        v[3].is(Op::ADD, 2) && is_small(v[3][0], 31))
        return v[3][1];
    return v;
}

// ---- what a place holds, one thing after another -------------------------------------------------

// The contents of the places, by one walk of the lines: past an IF what either
// side leaves, but for one that ends the path; at a loop's head - and past it,
// where its test ends it - what was there and what its lines start, whichever
// of them comes to it. (Only for a place whose first word two lines write, or
// one where two lines set the variable. The words up to 64 are none's: scratch,
// the free memory's place.)
class Flow {
public:
    Flow(Value ast, bool internal) : internal_(internal)
    {
        count(ast);
        for (const auto& [word, n] : starts_)
            if (n.writes >= 2 || (n.writes == 1 && n.sets >= 2)) {
                to_.index.emplace(word, u32(to_.index.size()));
                if (const Value w = Value::from_raw(word); w.is_small())
                    constants_.push_back(w.small_val());
            }
        if (to_.index.empty())
            return;
        std::ranges::sort(constants_);
        // (what was there before is one)
        State s;
        for (usize i = 0; i < to_.index.size(); ++i)
            s.at.push_back(set_of({unwritten()}));
        lines(ast, s);
        std::ranges::sort(to_.next);
        const auto [last, end] = std::ranges::unique(to_.next);
        to_.next.erase(last, end);
    }

    // (null: none has several)
    std::shared_ptr<const Contents> contents() { return to_.index.empty() ? nullptr : std::make_shared<const Contents>(std::move(to_)); }

    // the places with several that v says, by number, sorted
    std::span<const u32> said(Value v, const Contents& of)
    {
        check_stack();
        if (v.is_name()) {
            const auto it = of.index.find(v.raw());
            return it == of.index.end() ? std::span<const u32>{} : std::span<const u32>(&it->second, 1);
        }
        if (!(v.is_expr() || v.is_list()) || (!internal_ && constants_.empty() && !v.has_flags(F_VAR)))
            return {};
        if (const auto it = said_.find(v.raw()); it != said_.end())
            return it->second;
        poll();
        std::vector<u32> r = v.is(Op::RANGE, 2) ? constant_places(v, of) : std::vector<u32>{}, both;
        for (const Value a : v.args()) {
            const auto x = said(a, of);
            if (x.empty())
                continue;
            both.clear();
            std::ranges::set_union(r, x, std::back_inserter(both));
            r.swap(both);
        }
        return said_.emplace(v.raw(), std::move(r)).first->second;
    }

private:
    struct State {
        std::vector<u32> at;  // each place's set
        bool ends = false;    // no path comes here
    };
    struct Starts {
        u32 writes = 0, sets = 0;
    };

    // The constant places the range may be in, those with several: it, and the
    // nearest before it
    std::vector<u32> constant_places(Value range, const Contents& of) const
    {
        std::vector<u32> r;
        if (constants_.empty())
            return r;
        const Sum s = sum_of(range[0], 0);
        if (!s.known || !s.units.empty())
            return r;
        constexpr usize kNearest = 8;
        for (auto it = std::ranges::upper_bound(constants_, s.c); it != constants_.begin() && r.size() < kNearest;)
            r.push_back(of.index.at(Value::small(*--it).raw()));
        std::ranges::sort(r);
        return r;
    }

    // the word that says the place the line gives another content; NIL: none
    Value started(Value l) const
    {
        const auto variable = [&](Value v) {
            return v.is_name(NameKind::TMP) || v.is_name(NameKind::LOOP) || (internal_ && v.is_name(NameKind::PARAM));
        };
        if (l.is(Op::SETVAR, 2))
            return variable(l[0]) ? l[0] : Value();
        if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2))
            if (const Value at = l[0][0]; variable(at) || (at.is_small() && at.small_val() > 64))
                return at;
        return Value();
    }
    // f(line) for the lines of a block that may start one, those in it too
    template <class F>
    static void each_line(Value block, const F& f)
    {
        check_stack();
        if (!block.is_list())
            return;
        for (const Value l : block.args()) {
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                each_line(l[1], f);
                each_line(l[2], f);
            } else if (l.is(Op::WHILE, 4)) {
                each_line(l[3], f);
                each_line(l[1], f);
            } else if (l.is(Op::CONTINUE, 2)) {
                each_line(l[1], f);
            } else {
                f(l);
            }
        }
    }
    void count(Value ast)
    {
        std::unordered_set<u64> lines;
        each_line(ast, [&](Value l) {
            poll();
            if (const Value x = started(l); !x.nil() && lines.insert(l.raw()).second)
                ++(l.is(Op::SETVAR) ? starts_[x.raw()].sets : starts_[x.raw()].writes);
        });
    }

    u32 set_of(std::vector<u32> v)
    {
        const auto [it, added] = sets_.try_emplace(std::move(v), u32(to_.sets.size()));
        if (added)
            to_.sets.push_back(it->first);
        return it->second;
    }
    u32 both(u32 a, u32 b)
    {
        if (a == b)
            return a;
        std::vector<u32> r;
        std::ranges::set_union(to_.sets[a], to_.sets[b], std::back_inserter(r));
        return set_of(std::move(r));
    }
    // a content no line writes the first word of
    u32 unwritten()
    {
        to_.unwritten.insert(contents_);
        return contents_++;
    }
    // the content the line starts at the place
    u32 content(Value line, u32 place)
    {
        const auto [it, added] = by_line_.try_emplace({line.raw(), place}, contents_);
        if (added) {
            if (line.is(Op::SETVAR))
                to_.unwritten.insert(contents_);
            ++contents_;
        }
        return it->second;
    }

    // the line may see `set` at the place (the same line elsewhere: what it
    // sees there too)
    void sees(Value line, u32 place, u32 set)
    {
        const auto [it, added] = to_.seen.try_emplace({line.raw(), place}, set);
        if (!added)
            it->second = both(it->second, set);
    }
    static constexpr u32 kAll = ~u32(0);
    void says(Value line, Value v, const State& s, u32 but = kAll)
    {
        for (const u32 x : said(v, to_))
            if (x != but)
                sees(line, x, s.at[x]);
    }
    // v reads memory at a distance from the word x, a place of that number
    bool reads_at(Value v, Value x, u32 number)
    {
        std::unordered_set<u64> walked;
        const auto reads = [&](const auto& self, Value e) -> bool {
            check_stack();
            if (!(e.is_expr() || e.is_list()) || !walked.insert(e.raw()).second || !std::ranges::binary_search(said(e, to_), number))
                return false;
            if (e.is(Op::RANGE, 2) && (x.is_small() ? std::ranges::binary_search(constant_places(e, to_), number) : base_of(sum_of(e[0], 0), internal_) == x))
                return true;
            return std::ranges::any_of(e.args(), [&](Value a) { return self(self, a); });
        };
        return reads(reads, v);
    }

    static bool ends_path(Value l) noexcept { return l.is_expr() && (has(l.op(), HALT) || l.is(Op::CONTINUE) || l.is(Op::BREAK)); }

    std::optional<u32> number(Value word) const
    {
        const auto it = word.nil() ? to_.index.end() : to_.index.find(word.raw());
        return it == to_.index.end() ? std::nullopt : std::optional(it->second);
    }

    void lines(Value block, State& s)
    {
        check_stack();
        if (!block.is_list())
            return line(block, s);
        for (const Value l : block.args()) {
            if (s.ends)
                return;
            poll();
            line(l, s);
        }
    }
    // the variables a loop's start or a CONTINUE sets, all at once: what each
    // place is from there on
    void set_all(Value l, Value setvars, State& s)
    {
        if (!setvars.is_list())
            return;
        std::vector<std::pair<u32, u32>> now;
        for (const Value v : setvars.args())
            if (v.is(Op::SETVAR, 2)) {
                says(l, v[1], s);
                if (const auto x = number(v[0]))
                    now.emplace_back(*x, set_of({content(v, *x)}));
            }
        for (const auto& [x, set] : now) {
            sees(l, x, set);
            s.at[x] = set;
        }
    }
    void line(Value l, State& s)
    {
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            says(l, l[0], s);
            State other = s;
            lines(l[1], s);
            lines(l[2], other);
            if (s.ends)
                s = std::move(other);
            else if (!other.ends)
                for (usize i = 0; i < s.at.size(); ++i)
                    s.at[i] = both(s.at[i], other.at[i]);
            return;
        }
        if (l.is(Op::WHILE, 4)) {
            set_all(l, l[3], s);
            each_line(l[1], [&](Value x) {
                if (const auto n = number(started(x)))
                    s.at[*n] = both(s.at[*n], set_of({content(x, *n)}));
            });
            says(l, l[0], s);
            State inside = s;
            lines(l[1], inside);
            return;
        }
        if (l.is(Op::CONTINUE, 2)) {
            set_all(l, l[1], s);
            s.ends = true;
            return;
        }
        const Value word = started(l);
        const auto x = number(word);
        if (!x) {
            says(l, l, s);
            s.ends = ends_path(l);
            return;
        }
        // (a line that reads there what it sets sees both)
        const bool sets = l.is(Op::SETVAR);
        const bool reads = sets ? std::ranges::binary_search(said(l[1], to_), *x) : reads_at(l[1], word, *x) || reads_at(l[0][1], word, *x);
        const u32 started_here = content(l, *x), now = set_of({started_here});
        if (!sets)
            for (const u32 c : to_.sets[s.at[*x]])
                to_.next.push_back({word.raw(), c, started_here});
        sees(l, *x, reads ? both(s.at[*x], now) : now);
        says(l, l, s, *x);
        s.at[*x] = now;
    }

    bool internal_;
    Contents to_;
    std::unordered_map<u64, Starts> starts_;
    std::vector<i64> constants_;  // the constant places with several, sorted
    std::map<std::vector<u32>, u32> sets_{{{}, Contents::kNone}};
    u32 contents_ = 0;  // how many
    std::unordered_map<Contents::Seen, u32, MemoryObjects::WordHash> by_line_;  // those a line starts, at the place
    std::unordered_map<u64, std::vector<u32>> said_;
};

// ---- the accesses of a function's memory, by the word they go through ------------------------

struct Gather {
    using Key = MemoryObjects::Word;
    using KeyHash = MemoryObjects::WordHash;
    // a word, which loop's it is where it is said, and which of what its place
    // holds are there: a set of them (a content's own number and 1, once each
    // base is one content's: by_content), 0 where it is one thing always
    struct Ref {
        Value word;
        u32 loop = 0;
        u32 content = 0;
        bool operator==(const Ref&) const = default;
        Key key() const noexcept { return {word.raw(), loop, content}; }
    };
    struct Element {
        Value at;                      // its address
        std::vector<IndexTerm> terms;  // its index's
        i64 word;                      // the words from the base to it, those left out
        std::vector<u32> loops = {};   // for each term, the loop its variable is of (0: no loop's)
        bool set = false;              // written
    };
    struct Word {
        i64 at;             // (in words)
        bool read = false;  // by some access
        bool set = false;
        bool computed = false;  // ... to something that is no number
    };
    // whole words read together, from the second one on
    struct Span {
        i64 from, n;  // (in words)
        bool operator==(const Span&) const = default;
    };
    // a loop with a pointer that starts one word past the base: `counter` is
    // below `count` in it (starting at 0) - or, `down`, starts at it
    struct Walk {
        Value pointer, counter, count;
        bool down;
    };
    struct Base {
        Ref word;                      // itself
        i64 limit = kFar;              // where the first range (or like it) through it starts
        i64 after = kFar;              // where the code keeps another place after it: the next object
        i64 past_first = kFar;         // ... past the word after its first (an array's words start there)
        bool before = false;           // something before it accessed: not where an object starts
        bool kept = false;             // the word itself is written to memory, or to a variable
        bool sized = false;            // its first word is set to a distance from it: a number of bytes
        bool counted = false;          // the memory after it starts 32 bytes further for each its first word says
        bool read = false;             // something of it is read
        bool whole = false;            // a range from its first word on is read, no word: an encoding's bytes
        i64 written = kFar;            // where the first range past its first word that is written starts
        std::vector<Word> words;       // the words at constant places
        std::vector<Span> spans;
        std::vector<Element> elements;
        std::vector<Element> slices;   // where a whole number of words start that are read or set together
        std::vector<Value> lengths;    // what its first word is set to, what the memory after it is
        std::vector<Value> ranges;     // the lengths of the ranges one word past it
        std::vector<i64> tested;       // the numbers of bytes its first word is compared with
        std::vector<i64> parts;        // where the bytes of a word end that are read without its last
        std::vector<Walk> walks;       // the loops over its words
        Value next;                    // what the word after the first is set to
    };

    Gather(Value ast, bool in_internal, const SafeMathTable* table)
        : internal(in_internal), math(table), flow(ast, in_internal), contents(flow.contents())
    {
        lines(ast);
        for (const auto& [x, n] : tests)
            if (const auto it = read_from.find(x.raw()); it != read_from.end())
                for (const Ref& at : it->second)
                    add_once(of(at).tested, n);
        by_content();
    }

    bool internal;
    const SafeMathTable* math;  // the contract's checked operations (may be null)
    Flow flow;
    std::shared_ptr<const Contents> contents;  // (null: each place holds one thing)
    Value line;                                // the line walked
    std::vector<Base> bases;                   // in the order met
    std::vector<Base> by_set;                  // those of places with several contents: as the lines see them
    std::unordered_map<Key, Base, KeyHash> own;  // ... each content's, from the lines that may see it alone
    std::unordered_map<Key, usize, KeyHash> index;
    LoopNames names;
    Ref ref(Value w) const { return {w, loop_of(w, names, internal), content_of(w, line, contents.get(), internal)}; }
    // f(content) for each of a set's, as a base's key has it
    template <class F>
    void each_content(u32 set, const F& f) const
    {
        if (set == 0)
            return f(u32(0));
        for (const u32 c : contents->sets[set])
            f(c + 1);
    }
    // the bases of a word said somewhere: one for each content it may have there
    template <class F>
    void each(const Ref& w, const F& f)
    {
        each_content(w.content, [&](u32 c) { f(of({w.word, w.loop, c})); });
    }
    // at constant places: the words there, what each content's first one is set
    // to, the elements (and their lines)
    std::unordered_set<i64> constants, constants_read;
    std::unordered_map<Key, std::vector<Value>, KeyHash> constant_lengths;
    std::vector<std::pair<Element, Value>> at_constants;
    struct Range {
        i64 at;
        Value len, line;
    };
    std::vector<Range> constant_ranges;  // those of a computed length
    static constexpr usize kPlaces = 4096;  // (of them kept)
    std::set<std::pair<i64, i64>> at_numbers;  // all of them: where, how many bytes (0: a computed length)
    // one byte a variable past a constant place, `mem[idx + 160 len 1]`: the
    // address, which loop's the variable is
    std::vector<std::pair<Value, u32>> bytes_by_index;
    // the word at x is all or in part of one of them
    bool touched(i64 x) const
    {
        return at_numbers.size() >= kPlaces ||
               std::ranges::any_of(at_numbers, [&](const auto& a) { return a.first < x + 32 && (a.second == 0 || a.first + a.second > x); });
    }
    u32 constant_set(i64 at, Value where) const { return content_of(Value::small(at), where, contents.get(), internal); }
    std::unordered_map<u64, std::vector<Value>> sets;    // what each variable is set to
    std::unordered_map<Key, std::vector<Value>, KeyHash> loop_sets;  // ... a loop's, in that loop
    // What each one is compared with: a loop's in that loop - loops one after
    // the other share their variables' names, and `idx < _118` in one says
    // nothing of the idx of another
    // (past the loop it may be what ended it: no index in its bounds)
    std::unordered_map<Key, std::vector<Value>, KeyHash> bounds;
    std::unordered_set<Key, KeyHash> below;  // those compared with something they may be below
    Key variable(Value name) const { return {name.raw(), names.inside(name)}; }
    std::unordered_set<u64> checked;                     // the variables compared with a number
    std::vector<std::pair<i64, Ref>> number_bounds;      // the words of memory a number is below where the code goes on
    std::unordered_set<u64> valued;                      // the words of memory read for more than a comparison
    std::unordered_map<Key, std::vector<Ref>, KeyHash> held;  // by a word's RANGE: what is written there, what is set to it
    std::unordered_set<u64> moved;                       // the words of memory set to themselves and more
    std::unordered_set<u64> seen;

    static constexpr usize kSets = 16;  // (of the values kept for one word: past it, not all are known)
    template <class T>
    static void add_once(std::vector<T>& to, const T& v)
    {
        if (to.size() < kSets && std::ranges::find(to, v) == to.end())
            to.push_back(v);
    }

    // (in the walk: by the sets the lines see)
    Base& of(Value word) { return of(ref(word)); }
    Base& of(const Ref& word)
    {
        const auto [it, added] = index.try_emplace(word.key(), bases.size());
        if (added) {
            bases.emplace_back();
            bases.back().word = word;
        }
        return bases[it->second];
    }

    // The lines of a block, one by one: what an address says is each one's own
    void lines(Value block)
    {
        check_stack();
        if (!block.is_list())
            return in_line(block);
        if (seen.insert(block.raw()).second)
            for (const Value l : block.args())
                in_line(l);
    }
    void in_line(Value l)
    {
        const Value around = std::exchange(line, l);
        walk(l);
        line = around;
    }
    // v wasn't walked yet - or not where the places it says hold what they do here
    bool first(Value v)
    {
        u64 key = v.raw();
        if (contents)
            for (const u32 x : flow.said(v, *contents)) {
                const auto it = contents->seen.find({line.raw(), x});
                key = (key ^ (u64(x) << 32 | (it == contents->seen.end() ? Contents::kNone : it->second))) * 0x9e3779b97f4a7c15u + 1;
            }
        return seen.insert(key).second;
    }

    void walk(Value v)
    {
        check_stack();
        const bool branches = v.is(Op::IF, 3) || v.is(Op::MERGED_IF, 3);
        if (!(v.is_expr() || v.is_list()) || !(branches || v.is(Op::WHILE, 4) ? seen.insert(v.raw()).second : first(v)))
            return;
        poll();
        if (v.is_expr())
            note(v);
        if (v.is(Op::WHILE, 4))
            return in_loop(v);
        if (branches) {
            if (v[0].is(Op::MEM, 1))
                valued.insert(v[0].raw());
            walk(v[0]);
            lines(v[1]);
            lines(v[2]);
            return;
        }
        const bool compares = v.is_expr() && comparison(v.op());
        for (const Value a : v.args()) {
            if (!compares && a.is(Op::MEM, 1))
                valued.insert(a.raw());
            walk(a);
        }
    }

    // a loop: its starts are read before it; its test and its lines with its
    // own variables, whatever another loop said by the same names
    void in_loop(Value v)
    {
        const Value setvars = v[3];
        std::vector<std::pair<Value, Ref>> starts;
        if (setvars.is_list())
            for (const Value l : setvars.args())
                if (l.is(Op::SETVAR, 2)) {
                    if (l[1].is(Op::MEM, 1))
                        valued.insert(l[1].raw());
                    walk(l[1]);
                    starts.emplace_back(l[0], ref(l[1]));
                }
        names.enter(v);
        for (const auto& [name, start] : starts)
            set_to(name, start);
        std::unordered_set<u64> before;
        before.swap(seen);
        if (v[0].is(Op::MEM, 1))
            valued.insert(v[0].raw());
        walk(v[0]);
        lines(v[1]);
        seen.swap(before);
        for (const auto& [name, start] : starts)
            if (passed.size() < 65536)
                passed.push_back(ref(name));
        names.leave();
    }
    // (past its loop a variable says the object it said in it, if it didn't move)
    std::vector<Ref> passed;
    std::vector<std::pair<Key, Key>> same;  // (each of the contents there, in the loop and past it)
    void note_passed()
    {
        for (const Ref& v : passed)
            if (!cursor(v))
                each_content(v.content, [&](u32 c) { same.push_back({{v.word.raw(), v.loop, c}, {v.word.raw(), v.loop + 1, c}}); });
    }

    static bool comparison(Op op) noexcept
    {
        switch (op) {
            case Op::LT:
            case Op::GT:
            case Op::LE:
            case Op::GE:
            case Op::SLT:
            case Op::SGT:
            case Op::SLE:
            case Op::SGE:
            case Op::EQ: return true;
            default: return false;
        }
    }

    // what is less than what where c holds, or doesn't: f(low, high)
    template <class F>
    static void orders(Value c, bool holds, const F& f)
    {
        check_stack();
        if (c.is(Op::ISZERO, 1))
            return orders(c[0], !holds, f);
        if (c.is(Op::BOOL, 1))
            return orders(c[0], holds, f);
        if ((c.is(Op::LAND, 2) && holds) || (c.is(Op::LOR, 2) && !holds)) {
            orders(c[0], holds, f);
            orders(c[1], holds, f);
            return;
        }
        if (!c.is_expr() || c.size() != 2)
            return;
        if (c.op() == (holds ? Op::LT : Op::GE))
            f(c[0], c[1]);
        else if (c.op() == (holds ? Op::GT : Op::LE))
            f(c[1], c[0]);
    }

    // The code goes on where c holds, or doesn't: a number below a word of
    // memory, `if 0 >= mem[_56]: revert` - an index in its bounds. Not the
    // other way round, `if mem[_415] > 1: revert`: a value in its range
    void goes_on(Value c, bool holds)
    {
        orders(c, holds, [&](Value low, Value high) {
            if (low.is_small() && high.is(Op::MEM, 1) && number_bounds.size() < 4096)
                number_bounds.emplace_back(low.small_val(), ref(high));
        });
    }

    // A loop: the objects its pointers walk through, a word at a time
    // (`s = _5 + 32`, then `s = s + 32`) while a counter goes up to a count or
    // down from it
    void loop(Value c, Value starts)
    {
        if (!starts.is_list())
            return;
        std::vector<Walk> found;
        const auto start = [&](Value name) {
            for (const Value l : starts.args())
                if (l.is(Op::SETVAR, 2) && l[0] == name)
                    return l[1];
            return Value();
        };
        orders(c, true, [&](Value low, Value high) {
            if (is_small(start(low), 0) || starts_past(start(low)))
                found.push_back({Value(), low, high, false});
        });
        const Value left = c.is(Op::BOOL, 1) || (c.is(Op::GT, 2) && is_small(c[1], 0)) ? c[0] : c;
        if (const Value n = left.is_name() ? start(left) : Value(); !n.nil())
            found.push_back({Value(), left, n, true});
        for (const Value l : starts.args())
            if (l.is(Op::SETVAR, 2))
                if (const Value b = starts_past(l[1]) ? base_of(sum_of(l[1], 0), internal) : Value(); !b.nil())
                    for (Walk w : found) {
                        w.pointer = l[0];
                        if (auto& walks = of(b).walks; walks.size() < 64)
                            walks.push_back(w);
                    }
    }
    // x + 32
    bool starts_past(Value v) const
    {
        if (v.nil() || !v.is(Op::ADD, 2) || !is_small(v[0], 32))
            return false;
        return is_base(v[1], internal);
    }
    static bool stops(Value block) noexcept
    {
        return block.is_list() && block.size() && block[block.size() - 1].is_expr() && has(block[block.size() - 1].op(), HALT);
    }

    void note(Value v)
    {
        switch (v.op()) {
            case Op::IF:
            case Op::MERGED_IF:
                if (v.size() == 3) {
                    if (stops(v[1]))
                        goes_on(v[0], false);
                    if (stops(v[2]))
                        goes_on(v[0], true);
                }
                return;
            case Op::REQUIRE:
                if (v.size() >= 1)
                    goes_on(v[0], true);
                return;
            case Op::WHILE:
                if (v.size() == 4)
                    loop(v[0], v[3]);
                return;
            case Op::MEM:
                if (v.size() == 1 && v[0].is(Op::RANGE, 2)) {
                    access(v[0][0], v[0][1], Value());
                    if (v[0][0].is_small() && is_small(v[0][1], 32))
                        constants_read.insert(v[0][0].small_val());
                }
                return;
            case Op::SETMEM:
                if (v.size() == 2 && v[0].is(Op::RANGE, 2)) {
                    const Value val = unsized(v[1]);
                    access(v[0][0], v[0][1], val);
                    if (is_small(v[0][1], 32)) {
                        ++writes[v[0].raw()];
                        stored(v[0][0], val);
                        const Value b = base_of(sum_of(v[0][0], 0), internal);
                        holds_place(v[0], b.nil() ? Ref() : ref(b), ref(val));
                    }
                }
                return;
            case Op::SETVAR:
                if (v.size() == 2 && v[0].is_name())
                    set_to(v[0], ref(v[1]));
                return;
            case Op::INTERNAL:
                for (const Value a : v.args())
                    if (a.is_list())
                        for (const Value x : a.args())
                            if (is_base(x, internal))
                                of(x).kept = true;
                return;
            case Op::LT:
            case Op::GT:
            case Op::LE:
            case Op::GE:
            case Op::SLT:
            case Op::SGT:
            case Op::SLE:
            case Op::SGE:
            case Op::EQ:
                if (v.size() == 2) {
                    bound(v[0], v[1]);
                    bound(v[1], v[0]);
                    size_test(v);
                    if (v.op() != Op::EQ) {
                        for (const auto& [x, y] : {std::pair(v[0], v[1]), std::pair(v[1], v[0])}) {
                            if (x.is_name() && y.is_int())
                                checked.insert(x.raw());
                            // (a place checked before the memory up to it is
                            // taken, `if _8 + 288 > 2^64 - 1: revert`)
                            if (x.is(Op::ADD) && y.is_int() && !(y.is_small() && y.small_val() < kFar))
                                place_kept(Ref(), x);
                        }
                        const bool first = v.op() == Op::LT || v.op() == Op::GE || v.op() == Op::SLT || v.op() == Op::SGE;
                        may_be_below(v[first ? 0 : 1], v[first ? 1 : 0]);
                    }
                }
                return;
            default:
                return;
        }
    }

    // The first word of something compared with the number of bytes some words
    // have, `require _3 >= 96`, or equal to one past 32, `if _3 != 65: revert`:
    // what the code decodes has to be so long. By the word, or a variable set
    // to it (and what is there where it is set)
    std::vector<std::pair<Value, i64>> tests;             // the variables, the numbers
    std::unordered_map<u64, std::vector<Ref>> read_from;  // the words that say where each was read
    static constexpr i64 kTested = 4096;                  // (a number past these says no length)
    bool first_word(Value x) const { return x.is(Op::MEM, 1) && is_base(x, internal) && is_base(x[0][0], internal); }
    void size_test(Value v)
    {
        const bool equal = v.op() == Op::EQ;
        const bool first = v.op() == Op::LT || v.op() == Op::GE || v.op() == Op::SLT || v.op() == Op::SGE;
        for (const u32 i : {0u, 1u}) {
            const Value x = v[i], y = v[1 - i];
            if (!y.is_small())
                continue;
            // (x < y, x >= y: y is the least that passes, or fails; x > y, x <= y: y + 1)
            const i64 n = y.small_val() + (equal || first == (i == 0) ? 0 : 1);
            if (n < 32 || n > kTested || !(equal || n % 32 == 0))
                continue;
            if (first_word(x))
                add_once(of(x[0][0]).tested, n);
            else if (x.is_name(NameKind::TMP) && tests.size() < 4096)
                tests.emplace_back(x, n);
        }
    }

    // the variable `name` is set to v
    void set_to(Value name, const Ref& v)
    {
        const Value x = v.word;
        const Ref at = ref(name);
        add_once(sets[name.raw()], x);
        if (name.is_name(NameKind::TMP) && first_word(x))
            add_once(read_from[name.raw()], ref(x[0][0]));
        if (at.loop != 0)
            add_once(loop_sets[{name.raw(), at.loop}], x);
        if (is_base(x, internal)) {
            of(v).kept = true;
            if (at_constant(x))
                same_reading(at, v);
            else
                same_object(at, v);
        }
        if (x.is(Op::MEM, 1) && x[0].is(Op::RANGE, 2) && is_small(x[0][1], 32))
            holds_place(x[0], v, at);
        place_kept(at, x);
    }
    // what the variable is set to: a loop's, in that loop
    std::span<const Value> set_of(const Ref& v) const
    {
        if (v.loop != 0) {
            const auto it = loop_sets.find({v.word.raw(), v.loop / 2 * 2});
            return it == loop_sets.end() ? std::span<const Value>{} : it->second;
        }
        const auto it = sets.find(v.word.raw());
        return it == sets.end() ? std::span<const Value>{} : it->second;
    }

    // x < y or not, y no number: x may be an index
    void may_be_below(Value x, Value y)
    {
        if (x.is(Op::ADD, 2) && x[0].is_int())
            x = x[1];
        if (x.is_name() && !y.is_int())
            below.insert(variable(x));
        if (x.is_name() && y.is(Op::MEM, 1) && y[0].is(Op::RANGE, 2) && y[0][0].is(Op::ADD) && is_small(y[0][1], 32) && counts.size() < 4096)
            counts.emplace_back(x, y[0][0]);
    }

    // x is compared with y
    void bound(Value x, Value y)
    {
        if (x.is(Op::ADD, 2) && x[0].is_int())  // (i + 1 < n)
            x = x[1];
        if (x.is_name())
            add_once(bounds[variable(x)], y);
    }

    // Two words that say where one object is: a variable set to the other; one
    // written to a place of an object, one read there. (Not through a word that
    // moves; and one at a constant place holds one thing after another:
    // same_reading)
    std::vector<std::pair<Ref, Ref>> aliases;
    void same_object(const Ref& a, const Ref& b)
    {
        if (is_base(a.word, internal) && is_base(b.word, internal) && aliases.size() < 65536)
            aliases.emplace_back(a, b);
    }
    bool at_constant(Value x) const
    {
        return x.is(Op::MEM, 1) && x[0].is(Op::RANGE, 2) && base_of(sum_of(x[0][0], 0), internal).nil();
    }
    // Two variables read from one word at a constant place are of one object
    // where nothing is written there between them - and the word itself, where
    // that is once -, but for one that moves
    struct Reading {
        Ref name, first, word;  // (first: the variable read from it before)
    };
    std::vector<Reading> readings;
    std::unordered_map<u64, u32> writes;               // by its RANGE: how many up to here
    std::unordered_map<Key, Ref, KeyHash> first_read;  // by its RANGE, the writes before
    void same_reading(const Ref& name, const Ref& word)
    {
        const u64 range = word.word[0].raw();
        const auto it = writes.find(range);
        const u32 before = it == writes.end() ? 0 : it->second;
        if (readings.size() < 65536)
            readings.push_back({name, first_read.try_emplace({range, before}, name).first->second, word});
    }
    void note_readings()
    {
        for (const auto& [name, first, word] : readings) {
            if (moved.contains(word.word.raw()))
                continue;
            same_object(first, name);
            if (const auto it = writes.find(word.word[0].raw()); it == writes.end() || it->second <= 1)
                same_object(name, word);
        }
    }
    // (of: the word the range is told from - its loop, what its place holds)
    void holds_place(Value range, const Ref& of, const Ref& x)
    {
        if (is_base(x.word, internal) && !base_of(sum_of(range[0], 0), internal).nil())
            each_content(of.content, [&](u32 c) { add_once(held[{range.raw(), of.loop, c}], x); });
    }

    // Places the code keeps, sums it writes to memory or sets a variable to (a
    // pointer, the free memory's place after an object), or checks to be no
    // number too big for one: another object starts there, or nothing - no
    // member of one before is past it
    struct Kept {
        Ref name;  // the variable it is set to (NIL: memory)
        Value place;
    };
    std::vector<Kept> kept;
    void place_kept(const Ref& name, Value v)
    {
        if ((v.is(Op::ADD) || v.is_name(NameKind::TMP)) && kept.size() < 65536)
            kept.push_back({name, v});
    }

    // A sum with each variable set once written out as the sum it is set to,
    // and a checked sum's as the sum it is where it goes on: equal to another,
    // they are one number (mod 2^256)
    struct Whole {
        EvmInt c;
        std::vector<std::pair<u64, EvmInt>> terms;  // by the term's key, sorted, none 0 times
        std::vector<Value> leaves;                  // those of them that are values
        std::vector<Value> rounded_down;            // those rounded down to words
        bool moves = false;                         // (one is a loop's variable)

        bool same_terms(const Whole& x) const { return terms == x.terms; }
        bool operator==(const Whole& x) const { return c == x.c && terms == x.terms; }

        void add(u64 term, const EvmInt& k)
        {
            const auto it = std::ranges::lower_bound(terms, term, {}, &std::pair<u64, EvmInt>::first);
            if (it == terms.end() || it->first != term) {
                terms.insert(it, {term, k});
                return;
            }
            it->second += k;
            if (it->second.is_zero())
                terms.erase(it);
        }
        void add(const Whole& x, const EvmInt& k)
        {
            c += x.c * k;
            for (const auto& [term, n] : x.terms)
                add(term, n * k);
        }
        EvmInt times(u64 term) const
        {
            const auto it = std::ranges::lower_bound(terms, term, {}, &std::pair<u64, EvmInt>::first);
            return it == terms.end() || it->first != term ? EvmInt(0) : it->second;
        }
        u64 key() const
        {
            u64 h = u64(terms.size());
            for (const auto& [term, n] : terms)
                h = (h ^ term) * 0x9e3779b97f4a7c15u + (h >> 29);
            return h;
        }
    };
    // a term's key: its raw word, a product's its factors' (`32 * a * b` has
    // no node for a * b)
    static u64 term_key(std::span<const Value> factors)
    {
        if (factors.size() == 1)
            return factors[0].raw();
        u64 h = 0x9ae16a3b2f90404fu;
        for (const Value f : factors)
            h = (h ^ f.raw()) * 0xc2b2ae3d27d4eb4fu + (h >> 31);
        return h;
    }
    void write_out(Whole& to, Value v, const EvmInt& k, int depth, int& left) const
    {
        if (--left < 0)
            return;
        if (v.is_int()) {
            to.c += display_int(EvmInt(v)) * k;
        } else if (v.is(Op::ADD)) {
            for (const Value t : v.args())
                write_out(to, t, k, depth, left);
        } else if (v.is(Op::MUL)) {
            const bool scaled = v[0].is_int();
            const std::span<const Value> fs = v.args().subspan(scaled ? 1 : 0);
            const EvmInt n = scaled ? k * display_int(EvmInt(v[0])) : k;
            if (fs.size() == 1)
                write_out(to, fs[0], n, depth, left);
            else
                to.add(term_key(fs), n);
        } else if (v.is(Op::SAFEMATH) && math && v.size() >= 2 && v[0].is_small() && usize(v[0].small_val()) < math->fns.size()) {
            using Arith = SafeMathTable::Arith;
            const Arith op = math->fns[usize(v[0].small_val())].op;
            const bool two = v.size() >= 3;
            if ((op == Arith::Add || op == Arith::Sub) && two) {
                write_out(to, v[1], k, depth, left);
                write_out(to, v[2], op == Arith::Add ? k : -k, depth, left);
            } else if (op == Arith::Mul && two && (v[1].is_int() || v[2].is_int())) {
                const bool first = v[1].is_int();
                write_out(to, v[first ? 2 : 1], k * display_int(EvmInt(v[first ? 1 : 2])), depth, left);
            } else if (op == Arith::Inc || op == Arith::Dec) {
                write_out(to, v[1], k, depth, left);
                to.c += op == Arith::Inc ? k : -k;
            } else {
                to.add(v.raw(), k);
            }
        } else {
            if (v.is_name(NameKind::TMP) && depth < 12)
                if (const auto it = sets.find(v.raw()); it != sets.end() && it->second.size() == 1)
                    if (const Value x = it->second[0]; x.is(Op::ADD) || x.is(Op::MUL) || x.is(Op::SAFEMATH) || x.is_name(NameKind::TMP))
                        return write_out(to, x, k, depth + 1, left);
            if (!rounded(v).nil() && k == 1)
                to.rounded_down.push_back(v);
            to.moves = to.moves || v.is_name(NameKind::LOOP);
            to.leaves.push_back(v);
            to.add(v.raw(), k);
        }
    }
    static constexpr int kSteps = 256;  // (of a sum written out)
    std::optional<Whole> whole(Value v) const
    {
        Whole r;
        int left = kSteps;
        write_out(r, v, EvmInt(1), 0, left);
        return left >= 0 ? std::optional(std::move(r)) : std::nullopt;
    }

    // where the next place the code keeps is, a number of bytes past each
    // base, whatever variables say either (`_5 = _4 + 64`, `mem[64] = _11 +
    // 448`: 64 past _5, where _4 is _11 + 320)
    std::unordered_map<u64, std::vector<Whole>> places;  // the places kept (by key)
    void places_after()
    {
        for (const auto& [name, v] : kept)
            if (name.word.nil() || !cursor(name)) {
                poll();
                if (auto w = whole(v))
                    if (auto& of = places[w->key()]; std::ranges::find(of, *w) == of.end())
                        of.push_back(std::move(*w));
            }
        for (Base& b : bases) {
            poll();
            const auto x = whole(b.word.word);
            const auto it = x ? places.find(x->key()) : places.end();
            if (it == places.end())
                continue;
            for (const Whole& p : it->second) {
                const EvmInt d = p.c - x->c;
                if (!p.same_terms(*x) || d.sign() <= 0 || !d.fits_i64())
                    continue;
                b.after = std::min(b.after, d.to_i64());
                if (d.to_i64() > 32)
                    b.past_first = std::min(b.past_first, d.to_i64());
            }
        }
    }

    // Where the free memory is put: past an object, whatever variables say so.
    // As many bytes after its first word as that word says are bytes, as many
    // words an array's (a number says neither: a struct may start with one)
    std::vector<std::pair<Value, Value>> placed;           // the words set at constant places: where, what
    std::unordered_map<u64, std::vector<Whole>> at_ends;  // where the free memory is put (by key)
    void sized_by_ends()
    {
        for (const auto& [at, v] : placed) {
            if (!free_words.contains(at.raw()))
                continue;
            poll();
            const auto w = whole(v);
            if (!w)
                continue;
            // (rounded up to words, or not)
            for (const Value t : w->rounded_down)
                if (const auto in = whole(rounded(t)); in && w->times(t.raw()) == 1) {
                    Whole r = *w;
                    r.add(t.raw(), EvmInt(-1));
                    r.add(*in, EvmInt(1));
                    r.c -= EvmInt(31);
                    at_ends[r.key()].push_back(std::move(r));
                }
            at_ends[w->key()].push_back(*w);
        }
        if (at_ends.empty())
            return;
        for (Base& b : bases) {
            poll();
            for (const Value n : b.lengths) {
                if (n.is_int())
                    continue;
                const auto x = whole(b.word.word), length = whole(n);
                if (!x || !length)
                    continue;
                const auto ends_there = [&](i64 unit) {
                    Whole e = *x;
                    e.add(*length, EvmInt(unit));
                    e.c += EvmInt(32);
                    const auto it = at_ends.find(e.key());
                    return it != at_ends.end() && std::ranges::find(it->second, e) != it->second.end();
                };
                b.sized = b.sized || ends_there(1);
                b.counted = b.counted || ends_there(32);
            }
        }
    }

    // Where something else starts at a computed distance from what is before
    // it: where the free memory is put, a place the code keeps, a range that is
    // no number of words, a word that bounds an index whose element is after
    // it - another array's length. (Not a place that moves with a loop: an
    // element's)
    std::vector<Value> others;                       // the ranges' addresses
    std::vector<std::pair<Value, Value>> counts;     // an index, the address of the word it may be below
    std::vector<Whole> starts;
    static constexpr usize kStarts = 4096;
    void note_starts()
    {
        const auto add = [&](const Whole& w) {
            if (!w.moves && !w.terms.empty() && starts.size() <= kStarts && std::ranges::find(starts, w) == starts.end())
                starts.push_back(w);
        };
        for (const auto* of : {&at_ends, &places})
            for (const auto& [key, list] : *of)
                std::ranges::for_each(list, add);
        for (const Value at : others)
            if (const auto w = whole(at))
                add(*w);
        // (too many: none, whatever the order they came in)
        if (starts.size() > kStarts)
            starts.clear();
        if (counts.empty() || starts.size() + counts.size() > kStarts)
            return;
        std::unordered_map<u64, std::vector<Whole>> elements;
        for (const Base& b : bases)
            for (const Element& e : b.elements)
                if (auto w = whole(e.at)) {
                    poll();
                    elements[w->key()].push_back(std::move(*w));
                }
        for (const auto& [index, at] : counts) {
            const auto w = whole(at);
            if (!w)
                continue;
            Whole e = *w;
            int left = kSteps;
            write_out(e, index, EvmInt(32), 0, left);
            e.c += EvmInt(32);
            if (const auto it = elements.find(e.key()); it != elements.end() && std::ranges::find(it->second, e) != it->second.end())
                add(*w);
        }
    }
    // a is e and more: as many times each of its terms, nothing taken off
    static bool from_on(const Whole& a, const Whole& e)
    {
        if ((a.c - e.c).sign() < 0)
            return false;
        for (const auto& [term, n] : e.terms)
            if ((a.times(term) - n).sign() < 0)
                return false;
        return std::ranges::all_of(a.terms, [&](const auto& t) { return (t.second - e.times(t.first)).sign() >= 0; });
    }
    // those past the object at x, at a distance that is no number
    std::vector<const Whole*> starts_after(Value x) const
    {
        std::vector<const Whole*> r;
        if (const auto w = whole(x))
            for (const Whole& e : starts)
                if (!e.same_terms(*w) && from_on(e, *w))
                    r.push_back(&e);
        return r;
    }
    bool past_one(Value at, const std::vector<const Whole*>& of) const
    {
        const auto w = of.empty() ? std::nullopt : whole(at);
        return w && std::ranges::any_of(of, [&](const Whole* e) { return from_on(*w, *e); });
    }

    // the word at `at` is set to v
    void stored(Value at, Value v)
    {
        const Sum s = sum_of(v, 0);
        place_kept(Ref(), v);
        if (at.is_small() && !v.is_int() && placed.size() < 65536)
            placed.emplace_back(at, v);
        // (`_140.length = u - _140 - 32`: where the bytes end, less where they start)
        if (v.is(Op::ADD) && is_base(at, internal))
            for (const Value t : v.args())
                if (t.is(Op::MUL, 2) && t[1] == at && t[0].is_int() && display_int(EvmInt(t[0])) == -1)
                    of(at).sized = true;
        // a word that moves on (the free memory's place: set to what it was,
        // or a variable that holds what it was, and more): no object's
        for (const Value u : s.units) {
            const auto was = [&](Value x) {
                if (is_word_at(x, at))
                    moved.insert(x.raw());
            };
            was(u);
            if (u.is_name())
                if (const auto it = sets.find(u.raw()); it != sets.end())
                    for (const Value x : it->second)
                        was(x);
        }
        if (is_base(v, internal) && keeps.size() < 65536)
            keeps.emplace_back(at, ref(v));
        // where the memory after an object starts: 32 bytes for each of its
        // elements after its length, nothing more
        else if (const Value b = base_of(s, internal); !b.nil() && s.c == 32 && s.scaled.size() == 1)
            if (const IndexTerm& t = s.scaled[0]; t.fs.size() == 1 && t.k == 1)
                ends.push_back({at, ref(b), t.fs[0]});
    }

    std::vector<u32> loops_of(const std::vector<IndexTerm>& terms) const
    {
        std::vector<u32> r;
        for (const IndexTerm& t : terms)
            r.push_back(t.fs.size() == 1 && t.fs[0].is_name() ? variable(t.fs[0]).loop : 0);
        return r;
    }

    // n bytes at `at` read, or set to `val`
    void access(Value at, Value len, Value val)
    {
        const Sum s = sum_of(at, 0);
        if (!s.known)
            return;
        const i64 n = len.is_small() ? std::min(len.small_val(), kFar) : 0;  // (0: a computed length)
        const i64 word = floor32(s.c);
        const bool in_word = n >= 1 && s.c - 32 * word + n <= 32;
        if (s.units.empty()) {
            if (s.scaled.empty()) {
                if (at_numbers.size() < kPlaces)
                    at_numbers.emplace(s.c, n);
                if (n == 32) {
                    constants.insert(s.c);
                    if (!val.nil())
                        each_content(constant_set(s.c, line), [&](u32 c) { add_once(constant_lengths[{Value::small(s.c).raw(), 0, c}], val); });
                } else if (n == 0 && s.c >= 32 && constant_ranges.size() < 4096) {
                    constant_ranges.push_back({s.c, len, line});
                }
            } else if (n >= 1 && n <= 32 && at_constants.size() < 4096) {
                // (its low bytes: where its word is)
                at_constants.emplace_back(Element{at, s.scaled, s.c + n - 32, loops_of(s.scaled)}, line);
            }
            return;
        }
        if (n == 1 && s.units.size() == 1 && s.scaled.empty() && s.units[0].is_name() && s.c > 96 && bytes_by_index.size() < 4096)
            bytes_by_index.emplace_back(at, variable(s.units[0]).loop);
        const Value b = base_of(s, internal);
        if (b.nil())
            return;
        Base& x = of(b);
        x.read = x.read || val.nil();
        x.whole = x.whole || (val.nil() && n != 32 && s.c == 0 && s.scaled.empty() && !in_word);
        if (!val.nil() && !in_word && s.c >= 32)
            x.written = std::min(x.written, s.c);
        if (!s.scaled.empty()) {
            if (in_word && x.elements.size() < 4096) {
                x.elements.push_back({at, s.scaled, word, loops_of(s.scaled), !val.nil()});
                return;
            }
            x.limit = std::min(x.limit, std::max<i64>(0, 32 * word));
            // (not a part of the array: some of its words)
            const Sum size = sum_of(len, 0);
            if (size.units.empty() && size.c % 32 == 0) {
                if (x.slices.size() < 4096)
                    x.slices.push_back({at, s.scaled, word, loops_of(s.scaled), !val.nil()});
            } else if (others.size() < 4096) {
                others.push_back(at);
            }
            return;
        }
        if (s.c < 0) {
            x.before = true;
            return;
        }
        // (fewer bytes than a word written there: an encoding's - a
        // selector -, no member's)
        if (!in_word || (!val.nil() && n < 32)) {
            if (s.c == 32)
                add_once(x.ranges, len);
            if (val.nil() && word >= 1 && s.c == 32 * word && n % 32 == 0 && n > 32 && n <= 2048 && x.spans.size() < kSets)
                add_once(x.spans, {word, n / 32});  // (members_read)
            else
                x.limit = std::min(x.limit, 32 * word);
            return;
        }
        if (val.nil() && (s.c + n) % 32 != 0)
            add_once(x.parts, s.c + n);
        auto it = std::ranges::find(x.words, word, &Word::at);
        if (it == x.words.end() && x.words.size() < 1024)
            it = x.words.insert(it, {word});
        if (it != x.words.end()) {
            (val.nil() ? it->read : it->set) = true;
            it->computed = it->computed || !(val.nil() || val.is_int());
        }
        if (n == 32 && !val.nil()) {
            if (word == 0)
                add_once(x.lengths, val);
            else if (word == 1)
                x.next = val;
        }
    }

    // Members read together - the arguments of a call that are next to each
    // other - are words the code writes one by one; another range is no
    // member's (nor is one from the first word on: a buffer's, read whole)
    void members_read()
    {
        for (Base& b : bases) {
            poll();
            for (const Span& s : b.spans)
                for (i64 i = s.from; i < s.from + s.n; ++i)
                    if (const auto it = std::ranges::find(b.words, i, &Word::at); it == b.words.end() || !it->set) {
                        b.limit = std::min(b.limit, 32 * s.from);
                        break;
                    }
        }
    }

    // the words written to memory that may say where an object is: where, which
    std::vector<std::pair<Value, Ref>> keeps;
    // (the free memory's place is what a buffer has too: `mem[64] = _5` keeps
    // no object; nor does a word at a constant place that nothing reads)
    void note_kept()
    {
        for (const auto& [at, v] : keeps)
            if (!free_words.contains(at.raw()) && (!at.is_small() || constants_read.contains(at.small_val())))
                each(v, [](Base& b) { b.kept = true; });
    }

    // the places of the words that move (the free memory's)
    std::unordered_set<u64> free_words;
    void note_free_words()
    {
        // (`_97 = mem[64]`, `_2 = _97 + 32 * n + 32`, `mem[64] = _2`: it moves
        // by other variables)
        for (const auto& [at, v] : placed) {
            poll();
            const auto w = whole(v);
            const auto was = [&, at = at](Value x) {
                if (is_word_at(x, at))
                    moved.insert(x.raw());
            };
            if (w && !is_word_at(v, at))
                for (const Value u : w->leaves) {
                    was(u);
                    if (u.is_name())
                        if (const auto it = sets.find(u.raw()); it != sets.end())
                            std::ranges::for_each(it->second, was);
                }
        }
        for (const u64 raw : moved)
            free_words.insert(Value::from_raw(raw)[0][0].raw());
    }

    // ends: (the word that is set, the base the memory after it is told from,
    // the elements it leaves before it)
    struct End {
        Value at;
        Ref base;
        Value count;
    };
    std::vector<End> ends;

    // Each content of a place by itself: what the lines that may see it say.
    // (A line that may see several says it of each)
    void by_content()
    {
        std::vector<Base> all = std::move(bases);
        bases.clear();
        index.clear();
        for (Base& b : all) {
            if (b.word.content == 0) {
                index.emplace(b.word.key(), bases.size());
                bases.push_back(std::move(b));
                continue;
            }
            poll();
            each(b.word, [&](Base& one) {
                add(one, b);
                if (contents->sets[b.word.content].size() == 1) {
                    Base& alone = own[one.word.key()];
                    alone.word = one.word;
                    add(alone, b);
                }
            });
            by_set.push_back(std::move(b));
        }
    }
    static void add(Base& to, const Base& b)
    {
        to.limit = std::min(to.limit, b.limit);
        to.before = to.before || b.before;
        to.kept = to.kept || b.kept;
        to.sized = to.sized || b.sized;
        to.read = to.read || b.read;
        to.whole = to.whole || b.whole;
        to.written = std::min(to.written, b.written);
        for (const Word& w : b.words) {
            const auto it = std::ranges::find(to.words, w.at, &Word::at);
            if (it == to.words.end()) {
                to.words.push_back(w);
                continue;
            }
            it->read = it->read || w.read;
            it->set = it->set || w.set;
            it->computed = it->computed || w.computed;
        }
        for (const Span& x : b.spans)
            add_once(to.spans, x);
        for (const Value x : b.lengths)
            add_once(to.lengths, x);
        for (const Value x : b.ranges)
            add_once(to.ranges, x);
        for (const i64 x : b.tested)
            add_once(to.tested, x);
        for (const i64 x : b.parts)
            add_once(to.parts, x);
        for (const Walk& w : b.walks)
            if (to.walks.size() < 64)
                to.walks.push_back(w);
        for (const Element& e : b.elements)
            if (to.elements.size() < 4096)
                to.elements.push_back(e);
        for (const Element& e : b.slices)
            if (to.slices.size() < 4096)
                to.slices.push_back(e);
        if (to.next.nil())
            to.next = b.next;
    }
    // The lines that may see this content alone read it whole from its first
    // word on - an event's data, a hash's - and none of them as an object: where
    // others may see it too, those say nothing of it
    bool buffer(const Base& b) const
    {
        const auto it = own.find(b.word.key());
        return it != own.end() && it->second.whole && !array(it->second) && !bytes(it->second) && !indexed(it->second);
    }
    // They read words past the first that this content doesn't write: those of
    // the object there before, its first word (its length) alone another
    bool goes_on_from_before(const Base& b) const
    {
        const auto it = own.find(b.word.key());
        if (it == own.end())
            return false;
        const Base& x = it->second;
        if (std::ranges::any_of(x.words, [&](const Word& w) { return w.at >= 1 && w.read && !w.set && 32 * w.at < x.written; }))
            return true;
        return x.written == kFar && std::ranges::any_of(x.elements, [](const Element& e) { return !e.set; }) &&
               std::ranges::none_of(x.elements, &Element::set);
    }
    // y, said somewhere, may be the base's word where it holds this
    bool may_be(const Ref& y, const Base& b) const
    {
        if (y.loop != b.word.loop || !is_word_at(y.word, b.word.word))
            return false;
        bool in = false;
        each_content(y.content, [&](u32 c) { in = in || c == b.word.content; });
        return in;
    }

    // ---- what they say -------------------------------------------------------------------

    // the variable moves through memory (s = s + 32): no object's - in its
    // loop
    bool cursor(const Ref& v) const
    {
        return v.loop % 2 == 0 && std::ranges::any_of(set_of(v), [&](Value x) {
            return x.is(Op::ADD) && std::ranges::find(x.args(), v.word) != x.args().end();
        });
    }

    // A variable that was read - from memory, from what a call returned - and
    // is checked to be in a range is a distance in data someone else encoded,
    // `_1 = mem[128]`, `require _1 <= 2^64 - 1`, `mem[_1 + 128]`: no place the
    // code keeps
    bool offset(const Ref& v) const
    {
        if (!v.word.is_name(NameKind::TMP) || !checked.contains(v.word.raw()))
            return false;
        const auto of = set_of(v);
        return !of.empty() && std::ranges::none_of(of, [&](Value x) {
            return x.is_int() || x.is(Op::ADD) || x.is_name() || moved.contains(x.raw());
        });
    }

    // v is the word at the base, or what it was set to. A variable: `always`,
    // when it is set to nothing else (a loop's counter, set to the length once
    // to count down, is an index in the next loop: no element is past the end
    // for it) - else when it is once (what an index is compared with)
    bool is_length(const Base& b, Value v, bool always, int depth = 0) const
    {
        if (is_word_at(v, b.word.word) || std::ranges::find(b.lengths, v) != b.lengths.end())
            return true;
        // (a name that is always v: a value written out here, by its name there)
        if (!v.is_int() && std::ranges::any_of(b.lengths, [&](Value n) {
                const auto it = n.is_name(NameKind::TMP) ? sets.find(n.raw()) : sets.end();
                return it != sets.end() && it->second.size() == 1 && it->second[0] == v;
            }))
            return true;
        if (!v.is_name() || depth >= 2)
            return false;
        const auto it = sets.find(v.raw());
        if (it == sets.end())
            return false;
        const auto is = [&](Value x) { return is_length(b, x, always, depth + 1); };
        return always ? it->second.size() < kSets && std::ranges::all_of(it->second, is) : std::ranges::any_of(it->second, is);
    }

    // the index is the length n and more, nothing taken off it
    bool reaches(const Element& e, Value n) const
    {
        const auto length = whole(n);
        if (!length || length->terms.empty())
            return false;
        Whole index;
        index.c = EvmInt(e.word - 1);
        int left = kSteps;
        for (const IndexTerm& t : e.terms) {
            if (t.fs.size() == 1)
                write_out(index, t.fs[0], t.k, 0, left);
            else
                index.add(t.fs.empty() ? t.masked.raw() : term_key(t.fs), t.k);
        }
        return left >= 0 && from_on(index, *length);
    }

    static bool same_index(const std::vector<IndexTerm>& a, const std::vector<IndexTerm>& b)
    {
        return std::ranges::equal(a, b, [](const IndexTerm& x, const IndexTerm& y) {
            return x.k == y.k && x.masked == y.masked && std::ranges::equal(x.fs, y.fs);
        });
    }

    // the element is past the array's last one: its index has the length
    // itself, and nothing taken off it (the next object's word) - but one the
    // code compares with it: it may be the length a later line sets
    bool past_end(const Base& b, const Element& e) const
    {
        if (e.terms.size() == 1 && e.word == 1 && bounded(e, [&](Value v) { return is_word_at(v, b.word.word); }))
            return false;
        if (std::ranges::any_of(b.lengths, [&](Value n) { return reaches(e, n); }))
            return true;
        // (a variable that holds the length, and no less: not `_5[_8 - idx]`)
        return e.word >= 1 && std::ranges::all_of(e.terms, [](const IndexTerm& t) { return t.k.sign() > 0; }) &&
               std::ranges::any_of(e.terms, [&](const IndexTerm& t) { return t.fs.size() == 1 && is_length(b, t.fs[0], true); });
    }

    // its index is compared with the length
    template <class IsLength>
    bool bounded(const Element& e, IsLength&& length) const
    {
        for (usize i = 0; i < e.terms.size(); ++i) {
            const IndexTerm& t = e.terms[i];
            if (t.fs.size() == 1 && t.fs[0].is_name() && t.k == 1)
                if (const auto it = bounds.find({t.fs[0].raw(), i < e.loops.size() ? e.loops[i] : 0}); it != bounds.end())
                    if (std::ranges::any_of(it->second, length))
                        return true;
        }
        return false;
    }

    // its index is a variable the code tests against a count (no number), a
    // loop's from 0 on
    bool counts_up(const Element& e) const
    {
        const auto& t = e.terms;
        return t.size() == 1 && t[0].k == 1 && t[0].fs.size() == 1 && t[0].fs[0].is_name() &&
               below.contains({t[0].fs[0].raw(), e.loops.empty() ? 0 : e.loops[0]}) && (!t[0].fs[0].is_name(NameKind::LOOP) || from_zero(e));
    }

    // its index is a variable that is 0 at some time: a loop counts up from there
    bool from_zero(const Element& e) const
    {
        if (e.terms.size() != 1 || e.terms[0].fs.size() != 1 || !e.terms[0].fs[0].is_name())
            return false;
        const auto of = set_of({e.terms[0].fs[0], e.loops.empty() ? 0 : e.loops[0]});
        return std::ranges::any_of(of, [](Value x) { return is_small(x, 0); });
    }

    // n of a range of 32 * n bytes, where the element's index is tested against
    // n; NIL
    Value counted_by(Value len, const Element& e) const
    {
        const Sum s = sum_of(len, 0);
        if (!s.known || s.c != 0 || !s.units.empty() || s.scaled.size() != 1 || s.scaled[0].k != 1 || s.scaled[0].fs.size() != 1)
            return Value();
        Base b;
        b.lengths.push_back(s.scaled[0].fs[0]);
        return bounded(e, [&](Value v) { return is_length(b, v, false); }) ? b.lengths[0] : Value();
    }
    // A length no line shows - its write is read by nothing, each read of it is
    // the value it had -: as many words as an index of theirs (or one more, one
    // less) is tested against, set or read together
    void lengths_by_counts()
    {
        for (Base& b : bases) {
            if (!b.lengths.empty() || b.ranges.empty() || std::ranges::find(b.words, 0, &Word::at) != b.words.end())
                continue;
            poll();
            for (const Element& e : b.elements) {
                if (e.word < 0 || e.word > 3 || (e.word == 0 && from_zero(e)))
                    continue;
                for (const Value len : b.ranges)
                    if (const Value n = counted_by(len, e); !n.nil()) {
                        b.lengths.push_back(n);
                        break;
                    }
                if (!b.lengths.empty())
                    break;
            }
        }
    }

    // v is set to itself and k
    bool moves(Value v, i64 k) const
    {
        const auto it = sets.find(v.raw());
        return it != sets.end() && std::ranges::any_of(it->second, [&](Value x) {
                   return x.is(Op::ADD, 2) && x[0].is_int() && display_int(EvmInt(x[0])) == k && x[1] == v;
               });
    }

    // a loop reads its words one after another, as many as its first one says
    bool walked(const Base& b) const
    {
        return std::ranges::any_of(b.walks, [&](const Walk& w) {
            if (!moves(w.pointer, 32))
                return false;
            if (w.counter != w.pointer)
                return moves(w.counter, w.down ? -1 : 1) && is_length(b, w.count, false);
            // (until the pointer is where they end: _5 + 32 * n + 32)
            const Sum end = sum_of(w.count, 0);
            return !w.down && end.c == 32 && base_of(end, internal) == b.word.word && end.scaled.size() == 1 &&
                   end.scaled[0].k == 1 && end.scaled[0].fs.size() == 1 && is_length(b, end.scaled[0].fs[0], false);
        });
    }

    // 32 bytes for each its first word says, read or set together
    bool filled(const Base& b) const
    {
        return std::ranges::any_of(b.ranges, [&](Value n) {
            const Sum s = sum_of(n, 0);
            return s.known && s.c == 0 && s.units.empty() && s.scaled.size() == 1 && s.scaled[0].k == 1 &&
                   s.scaled[0].fs.size() == 1 && is_length(b, s.scaled[0].fs[0], false);
        });
    }

    // its first word is set to nothing that may be a length (a call's data
    // starts with its selector, 0xa9059cbb000..., an event's with an address).
    // To a length too, by another name of the place: the memory was that once
    static bool too_long(const Base& b)
    {
        return !b.lengths.empty() && std::ranges::all_of(b.lengths, no_length);
    }

    // ... to something that is none, by the lines that may see it: no length is
    // what they all see
    static bool no_lengths(const Base& b) { return std::ranges::any_of(b.lengths, no_length); }

    // its first word is its length: as many words, or an index below it
    bool array(const Base& b) const
    {
        if (no_lengths(b))
            return false;
        if (b.counted || walked(b) || filled(b))
            return true;
        const auto length = [&](Value v) { return is_length(b, v, false); };
        if (std::ranges::any_of(b.elements, [&](const Element& e) { return e.word >= 1 && bounded(e, length) && !past_end(b, e); }))
            return true;
        // a number in the bounds the word at the base says, that element read
        // (a[0]) - the word read for nothing else: a struct's first member is
        for (const Word& w : b.words)
            if (w.at >= 1)
                for (const auto& [i, y] : number_bounds)
                    if (i == w.at - 1 && may_be(y, b) && !valued.contains(y.word.raw()))
                        return true;
        return false;
    }

    // words of it by an index, from the second on - and none from the first
    // on (32 * i past the base itself: words with no length)
    bool indexed(const Base& b) const
    {
        const auto from_base = [&](const Element& e) {
            return std::ranges::any_of(b.elements, [&](const Element& x) { return x.word == 0 && same_index(x.terms, e.terms); });
        };
        // (a loop's variable, one checked to be below something, some bits of
        // a value: not the sum of two sizes)
        const auto by_index = [&](const Element& e) {
            for (usize i = 0; i < e.terms.size(); ++i) {
                if (!e.terms[i].masked.nil())
                    return true;
                for (const Value f : e.terms[i].fs)
                    if (f.is_name(NameKind::LOOP) || (f.is_name() && below.contains({f.raw(), i < e.loops.size() ? e.loops[i] : 0})))
                        return true;
            }
            return false;
        };
        return !no_lengths(b) && std::ranges::any_of(b.elements, [&](const Element& e) {
            return e.word == 1 && !past_end(b, e) && !from_base(e) && by_index(e);
        });
    }

    // a literal written after its length: text, or as many bytes as it says -
    // none of them past it, the first and the last not 0
    static bool literal(Value n, Value word)
    {
        if (!n.is_small() || n.small_val() < 1 || n.small_val() > 4096 || !word.is_int())
            return false;
        u8 b[32];
        EvmInt(word).to_be32(b);
        const usize len = usize(std::min<i64>(32, n.small_val()));
        if (!std::all_of(b + len, b + 32, [](u8 x) { return x == 0; }))
            return false;
        return (n.small_val() < 32 && b[0] != 0 && b[len - 1] != 0) ||
               pretty_text(std::span<const u8>(b, len), true).has_value();
    }

    // its first word is the number of bytes from there to the next place the
    // code keeps, each word of them written, none read: a list of values
    // encoded, for a hash (whose value is known without it) - a struct's
    // members are read, or it starts with something else. (All numbers: a
    // struct as it is made, 96 a pointer to nothing)
    static bool encoded(const Base& b)
    {
        if (b.kept || b.lengths.size() != 1 || !b.lengths[0].is_small())
            return false;
        const i64 n = b.lengths[0].small_val();
        if (n < 32 || n % 32 != 0 || n > 2048 || b.after != 32 + n)
            return false;
        i64 words = 0;
        bool computed = false;
        for (const Word& w : b.words)
            if (w.at >= 1 && 32 * w.at < b.after) {
                if (w.read || !w.set)
                    return false;
                ++words;
                computed = computed || w.computed;
            }
        return 32 * words == n && computed;
    }

    // Its first word is compared with as many bytes as some words have, those
    // past it the code reads are among them, and it reads one: the length of
    // data it decodes, `require _5 >= 96` and then the three values. Or with
    // where the last bytes read of it end, 65 for a signature's r, s and v. (A
    // struct's first member may be compared with 96 too - of a struct with no
    // more than three others. Not where a range starts at the first word
    // itself: what a call returned, its values)
    static bool decoded(const Base& b)
    {
        if (b.limit == 0)
            return false;
        i64 most = 0;
        bool says = false;
        for (const i64 n : b.tested) {
            most = std::max(most, (n + 31) / 32);
            says = says || n % 32 == 0 || std::ranges::find(b.parts, 32 + n) != b.parts.end();
        }
        return says && std::ranges::none_of(b.words, [&](const Word& w) { return w.at > most; }) &&
               std::ranges::any_of(b.words, [](const Word& w) { return w.at >= 1 && w.read; });
    }

    bool bytes(const Base& b) const
    {
        if (no_lengths(b))
            return false;
        if (b.sized || encoded(b) || decoded(b))
            return true;
        for (const Value n : b.ranges)
            if (is_length(b, n, false) || is_length(b, unrounded(n), false))
                return true;
        for (const Value n : b.lengths) {
            if (!b.next.nil() && literal(n, b.next))
                return true;
            // (100, then the next place 132 on: no struct is 132 bytes, nor
            // does one of 128 have a range in it)
            if (n.is_small() && n.small_val() > 0 && b.after == 32 + n.small_val() && (n.small_val() % 32 != 0 || b.limit < b.after))
                return true;
        }
        return false;
    }

    // where a struct's members end; the elements of an array whose length is
    // a number
    static i64 end_of(const Base& b)
    {
        i64 limit = std::min(b.limit, b.after);
        for (const Element& e : b.elements)
            limit = std::min(limit, std::max<i64>(0, 32 * e.word));
        return limit;
    }
    static i64 elements_end(const Base& b)
    {
        i64 most = -1;
        for (const Value n : b.lengths) {
            if (!n.is_small())
                return b.past_first;
            most = std::max(most, n.small_val());
        }
        return most < 0 ? b.past_first : std::min(b.past_first, 32 * (std::min(most, kFar / 64) + 1));
    }

    // ... the bytes of a length that is a number, rounded up to words
    static i64 bytes_end(const Base& b)
    {
        i64 most = 0;
        for (const Value n : b.lengths) {
            if (!n.is_small() || n.small_val() < 0 || n.small_val() >= kFar)
                return b.past_first;
            most = std::max(most, (n.small_val() + 31) / 32 * 32);
        }
        return b.lengths.empty() ? b.past_first : std::min(b.past_first, 32 + most);
    }

    // the word says where something is by itself: one of memory, a param, a
    // variable set to one (the free memory's place says nothing is there yet)
    bool loaded(const Ref& w) const
    {
        if (!w.word.is_name() || w.word.is_name(NameKind::PARAM))
            return true;
        return std::ranges::any_of(set_of(w), [&](Value x) { return is_base(x, internal) && !moved.contains(x.raw()); });
    }

    // the words at constant places before anything else say a struct: two or
    // more, and the code reads one, keeps the place, or leaves exactly their
    // room before the next one; or one past the first, of what was kept
    bool record(const Base& b, i64 limit) const
    {
        bool read = false, other = false;
        i64 n = 0;
        for (const Word& w : b.words)
            if (32 * (w.at + 1) <= limit) {
                ++n;
                read = read || w.read;
                other = other || w.at != 0;
            }
        if (!other)
            return false;
        if (n == 1)
            return b.kept || loaded(b.word);
        return read || b.kept || (limit == b.after && 32 * n == limit);
    }
};

}  // namespace

// ---- the loops' names ------------------------------------------------------------------------

void LoopNames::enter(Value loop)
{
    const u32 id = ids_.try_emplace(loop[2].raw(), u32(ids_.size()) + 1).first->second;
    Open& o = open_.emplace_back(id);
    const Value starts = loop[3];
    if (starts.is_list())
        for (const Value l : starts.args())
            if (l.is(Op::SETVAR, 2)) {
                u32& of = now_[l[0].raw()];
                o.before.emplace_back(l[0].raw(), of);
                of = id;
            }
}

void LoopNames::leave()
{
    const Open o = std::move(open_.back());
    open_.pop_back();
    // (a loop around has the name again)
    for (const auto& [name, was] : std::views::reverse(o.before))
        if (std::ranges::find(open_, was, &Open::id) != open_.end())
            now_[name] = was;
}

u32 LoopNames::of(Value name) const noexcept
{
    const auto it = now_.find(name.raw());
    if (it == now_.end() || it->second == 0)
        return 0;
    return 2 * it->second + (std::ranges::find(open_, it->second, &Open::id) == open_.end());
}

u32 LoopNames::inside(Value name) const noexcept
{
    const u32 at = of(name);
    return at % 2 == 0 ? at : 0;
}

LoopNames LoopNames::restarted() const
{
    LoopNames r;
    r.ids_ = ids_;
    return r;
}

// ---- the objects -----------------------------------------------------------------------------

bool no_length(Value v) noexcept
{
    if (v.is_int())
        return !(v.is_small() && v.small_val() >= 0 && v.small_val() < kFar);
    switch (v.op()) {
        case Op::DATA:
        case Op::SHA3:
        case Op::CALLER:
        case Op::ORIGIN:
        case Op::ADDRESS:
        case Op::COINBASE:
        case Op::ISZERO:
        case Op::BOOL:
        case Op::EQ:
        case Op::LT:
        case Op::GT:
        case Op::LE:
        case Op::GE:
        case Op::SLT:
        case Op::SGT:
        case Op::SLE:
        case Op::SGE: return true;
        case Op::MASK_SHL: return v.size() == 4 && is_small(v[0], 160) && is_small(v[1], 0) && is_small(v[2], 0);
        default: return false;
    }
}

i64 scaled_bits(Value t) noexcept
{
    if (!t.is(Op::MASK_SHL, 4) || !t[0].is_small() || !t[1].is_small() || !t[2].is_small() || is_small(t[2], 0))
        return -1;
    const i64 size = t[0].small_val(), off = t[1].small_val(), up = off + t[2].small_val();
    return size > 0 && off >= 0 && up >= 0 && up < 40 && size + up <= 256 ? up : -1;
}

MemoryObjects::MemoryObjects(Value ast, const FunctionInfo* fn, const SafeMathTable* math)
    : internal_(fn && fn->kind == FunctionInfo::Kind::Internal)
{
    if (!(ast.is_list() || ast.is_expr()))
        return;
    Gather g(ast, internal_, math);
    contents_ = g.contents;
    g.note_free_words();
    g.note_kept();
    g.note_readings();
    g.note_passed();
    g.members_read();
    // (the memory after an object, where a word that moves says it: the free memory's)
    for (const auto& [at, base, count] : g.ends)
        if (g.free_words.contains(at.raw()))
            g.each(base, [&, count = count](Gather::Base& b) {
                b.counted = b.counted || g.is_length(b, count, false);
                // (where the word itself isn't written in sight)
                if (b.lengths.empty())
                    b.lengths.push_back(count);
            });
    g.lengths_by_counts();
    g.sized_by_ends();
    g.places_after();
    g.note_starts();
    // what each shows of itself
    const usize n = g.bases.size();
    std::vector<std::optional<Kind>> kinds(n);
    std::vector<bool> none(n);  // (it moves, or isn't where an object starts)
    for (usize i = 0; i < n; ++i) {
        poll();
        const Gather::Base& b = g.bases[i];
        none[i] = g.moved.contains(b.word.word.raw()) || g.offset(b.word);
        if (none[i])
            continue;
        const bool buffer = g.buffer(b);
        if (!buffer && g.array(b)) {
            kinds[i] = Kind::array;
            continue;
        }
        none[i] = b.before || buffer || g.cursor(b.word);
        if (none[i])
            continue;
        if (g.bytes(b))
            kinds[i] = Kind::bytes;
        else if (g.indexed(b))
            kinds[i] = Kind::words;
        else if (g.record(b, g.end_of(b)))
            kinds[i] = Kind::record;
    }
    // What one name of an object shows, its other names have: the class of
    // each, by a union of those that say one place (g.aliases)
    for (const auto& [range, words] : g.held)
        for (const Gather::Ref& w : words)
            g.aliases.emplace_back(words.front(), w);
    std::vector<std::pair<usize, Gather::Ref>> read_there;  // (of one content)
    for (usize i = 0; i < n; ++i)
        if (const Gather::Ref& w = g.bases[i].word; w.word.is(Op::MEM, 1))
            if (const auto it = g.held.find({w.word[0].raw(), w.loop, w.content}); it != g.held.end())
                read_there.emplace_back(i, it->second.front());
    std::vector<usize> root(n);
    for (usize i = 0; i < n; ++i)
        root[i] = i;
    const auto find = [&](usize i) {
        while (root[i] != i)
            i = root[i] = root[root[i]];
        return i;
    };
    std::vector<std::pair<usize, std::vector<usize>>> goes_on;
    const auto bases_of = [&](const Gather::Ref& w) {
        std::vector<usize> r;
        g.each_content(w.content, [&](u32 c) {
            if (const auto it = g.index.find({w.word.raw(), w.loop, c}); it != g.index.end())
                r.push_back(it->second);
        });
        return r;
    };
    // (a first word written anew, the others read as they were: one object)
    if (contents_)
        for (usize i = 0; i < n; ++i) {
            const Gather::Ref w = g.bases[i].word;
            if (w.content == 0 || none[i] || !g.goes_on_from_before(g.bases[i]))
                continue;
            std::vector<usize> before;
            for (const Contents::Next& x : contents_->next)
                if (x.place == w.word.raw() && x.then + 1 == w.content)
                    if (const auto it = g.index.find({x.place, w.loop, x.before + 1}); it != g.index.end())
                        before.push_back(it->second);
            goes_on.emplace_back(i, std::move(before));
        }
    // (where a place may hold one of several, a name set to it says what they
    // all are: no class of theirs)
    std::vector<std::pair<std::vector<usize>, std::vector<usize>>> several;
    const auto one_object = [&](std::vector<usize> a, std::vector<usize> b) {
        if (a.empty() || b.empty())
            return;
        if (a.size() > 1 || b.size() > 1)
            several.emplace_back(std::move(a), std::move(b));
        else if (!none[a[0]] && !none[b[0]])
            root[std::max(find(a[0]), find(b[0]))] = std::min(find(a[0]), find(b[0]));
    };
    for (const auto& [x, y] : g.aliases)
        one_object(bases_of(x), bases_of(y));
    for (const auto& [i, w] : read_there)
        one_object({i}, bases_of(w));
    for (auto& [i, before] : goes_on)
        one_object({i}, std::move(before));
    for (const auto& [x, y] : g.same)
        if (const auto i = g.index.find(x), j = g.index.find(y); i != g.index.end() && j != g.index.end())
            one_object({i->second}, {j->second});
    std::vector<unsigned> shown(n);  // (of each class: a bit for each kind)
    for (usize i = 0; i < n; ++i)
        if (kinds[i])
            shown[find(i)] |= 1u << unsigned(*kinds[i]);
    // (and what its first word is set to, by whichever name)
    std::vector<std::vector<Value>> lengths(n);
    for (usize i = 0; i < n; ++i)
        if (!none[i])
            for (const Value v : g.bases[i].lengths)
                Gather::add_once(lengths[find(i)], v);
    for (usize i = 0; i < n; ++i)
        if (!none[i])
            g.bases[i].lengths = lengths[find(i)];
    for (usize i = 0; i < n; ++i) {
        poll();
        if (none[i])
            continue;
        const unsigned of = shown[find(i)];
        const auto has_kind = [&](Kind k) { return (of >> unsigned(k) & 1) != 0; };
        // (an array's index or its bound, the number of bytes: they say more
        // than words at numbers do; two that disagree say nothing of a third)
        if ((has_kind(Kind::array) || has_kind(Kind::words)) && !has_kind(Kind::bytes))
            kinds[i] = has_kind(Kind::array) ? Kind::array : Kind::words;
        else if (has_kind(Kind::bytes) && !has_kind(Kind::array) && !has_kind(Kind::words) && !Gather::no_lengths(g.bases[i]))
            kinds[i] = Kind::bytes;
        else if (!kinds[i] && std::popcount(of) == 1)
            kinds[i] = has_kind(Kind::bytes) ? Kind::bytes : Kind::record;
        if (kinds[i] && *kinds[i] != Kind::record && Gather::too_long(g.bases[i]))
            kinds[i].reset();
    }
    // the kind all of them are; nullopt: they aren't, or are nothing
    const auto kind_of = [&](const std::vector<usize>& of) {
        const auto is_array = [](Kind k) { return k == Kind::array || k == Kind::words; };
        std::optional<Kind> k;
        for (const usize i : of) {
            if (none[i] || !kinds[i] || (k && *k != *kinds[i] && !(is_array(*k) && is_array(*kinds[i]))))
                return std::optional<Kind>();
            k = k && *k != *kinds[i] ? Kind::words : *kinds[i];
        }
        return k;
    };
    for (bool more = !several.empty(); more;) {
        more = false;
        const auto say = [&](const std::vector<usize>& from, const std::vector<usize>& to) {
            if (const auto k = kind_of(from))
                for (const usize i : to)
                    if (!none[i] && !kinds[i] && (*k == Kind::record || !Gather::no_lengths(g.bases[i]))) {
                        kinds[i] = k;
                        more = true;
                    }
        };
        for (const auto& [a, b] : several) {
            poll();
            say(a, b);
            say(b, a);
        }
    }
    // the words written before the first one are of what starts with it, where
    // that is one kind whichever comes and nothing reads them before
    if (contents_)
        for (auto it = contents_->next.begin(); it != contents_->next.end();) {
            const auto [variable, before, _] = *it;
            if (!contents_->unwritten.contains(before)) {
                ++it;
                continue;
            }
            std::vector<usize> then;
            bool all = true;
            for (; it != contents_->next.end() && it->place == variable && it->before == before; ++it) {
                const auto x = g.index.find({variable, 0, it->then + 1});
                all = all && x != g.index.end();
                if (all)
                    then.push_back(x->second);
            }
            const auto x = g.index.find({variable, 0, before + 1});
            if (all && x != g.index.end() && !none[x->second] && !kinds[x->second] && !g.bases[x->second].read)
                kinds[x->second] = kind_of(then);
        }
    // b: a word as lines say it; of: what is there then, one of those
    const auto put = [&](const Gather::Base& b, const std::vector<usize>& of) {
        const auto kind = kind_of(of);
        if (!kind)
            return;
        i64 limit = kFar;
        for (const usize i : of)
            limit = std::min(limit, *kind == Kind::record  ? g.end_of(g.bases[i])
                                    : *kind == Kind::bytes ? g.bytes_end(g.bases[i])
                                                           : g.elements_end(g.bases[i]));
        objects_.emplace(b.word.key(), Object{*kind, limit});
        if (*kind != Kind::array && *kind != Kind::words)
            return;
        const auto after = g.starts_after(b.word.word);
        for (const auto* accesses : {&b.elements, &b.slices})
            for (const Gather::Element& e : *accesses) {
                poll();
                // (nor is the word before the first one an element, `x[-1]`)
                const bool before = e.word == 0 && g.from_zero(e);
                if (before || g.past_one(e.at, after) || std::ranges::any_of(of, [&](usize i) { return g.past_end(g.bases[i], e); })) {
                    raw_.insert({e.at.raw(), b.word.loop, b.word.content});
                    if (b.word.loop == 0 && !before)
                        past_.insert(e.at.raw());
                }
            }
    };
    for (usize i = 0; i < n; ++i)
        if (g.bases[i].word.content == 0)
            put(g.bases[i], {i});
    for (const Gather::Base& b : g.by_set)
        if (const auto of = bases_of(b.word); !of.empty())
            put(b, of);
    // The arrays at constant places: their index compared with the word before
    // their first element. By content, then by what the lines may see
    const auto object_at = [&](i64 at, u32 set) {
        Gather::Base b;
        b.word.word = Value::small(at);
        g.each_content(set, [&](u32 c) {
            if (const auto it = g.constant_lengths.find({b.word.word.raw(), 0, c}); it != g.constant_lengths.end())
                for (const Value v : it->second)
                    Gather::add_once(b.lengths, v);
        });
        return b;
    };
    std::unordered_set<Word, WordHash> arrays;  // (the contents that are)
    for (const auto& [e, line] : g.at_constants) {
        const i64 at = e.word - 32;
        if (!g.constants.contains(at))
            continue;
        poll();
        g.each_content(g.constant_set(at, line), [&, &e = e](u32 c) {
            Gather::Base b;
            b.word.word = Value::small(at);
            const Word key{b.word.word.raw(), 0, c};
            if (arrays.contains(key))
                return;
            if (const auto it = g.constant_lengths.find(key); it != g.constant_lengths.end())
                b.lengths = it->second;
            if (!Gather::no_lengths(b) && g.bounded(e, [&](Value v) { return g.is_length(b, v, false); }))
                arrays.insert(key);
        });
    }
    // (or as many words after it as it says, read or set together)
    for (const auto& [first, len, line] : g.constant_ranges) {
        const i64 at = first - 32;
        if (!g.constants.contains(at))
            continue;
        poll();
        g.each_content(g.constant_set(at, line), [&, len = len](u32 c) {
            const Word key{Value::small(at).raw(), 0, c};
            Gather::Base b;
            b.word.word = Value::small(at);
            b.ranges.push_back(len);
            if (const auto it = g.constant_lengths.find(key); it != g.constant_lengths.end())
                b.lengths = it->second;
            if (!Gather::no_lengths(b) && g.filled(b))
                arrays.insert(key);
        });
    }
    const auto place_all = [&] {
        for (const Word& w : arrays)
            constants_.push_back(Value::from_raw(w.raw).small_val());
        std::ranges::sort(constants_);
        const auto [last, end] = std::ranges::unique(constants_);
        constants_.erase(last, end);
    };
    place_all();
    // (or no line shows its length, nor anything else of the word before the
    // first element: as many words as an index of theirs is tested against, set
    // or read together, or an index tested against a count. Past 96: up to there
    // memory is scratch, the free memory's place, zero)
    std::map<i64, Value> unsaid;  // (where, its length: NIL, none known)
    const auto may_start = [&](i64 at) { return at > 96 && at % 32 == 0 && !g.touched(at); };
    for (const auto& [first, len, line] : g.constant_ranges) {
        const i64 at = first - 32;
        if (!may_start(at) || unsaid.contains(at))
            continue;
        poll();
        for (const auto& [e, where] : g.at_constants)
            if (e.word >= at && e.word <= at + 96 && (e.word - at) % 32 == 0 && !(e.word == at && g.from_zero(e)))
                if (const Value n = g.counted_by(len, e); !n.nil()) {
                    unsaid.emplace(at, n);
                    break;
                }
    }
    for (const auto& [e, line] : g.at_constants)
        if (const i64 at = e.word - 32; may_start(at) && g.counts_up(e) && !array_before(e.word))
            unsaid.try_emplace(at, Value());
    std::unordered_set<i64> no_length_said;
    i64 before = -kFar;
    for (const auto& [at, n] : unsaid) {
        if (at - before <= 64)  // (its next elements, `x[i + 1]`)
            continue;
        before = at;
        const Word key{Value::small(at).raw(), 0, 0};
        if (n.nil())
            no_length_said.insert(at);
        else
            g.constant_lengths[key].push_back(n);
        arrays.insert(key);
    }
    place_all();
    // Bytes at constant places: as many as the word before the first of them
    // says, set or read together
    std::unordered_set<Word, WordHash> strings;
    for (const auto& [first, len, line] : g.constant_ranges) {
        const i64 at = first - 32;
        if (at <= 96 || !g.constants.contains(at))
            continue;
        poll();
        g.each_content(g.constant_set(at, line), [&, len = len](u32 c) {
            const Word key{Value::small(at).raw(), 0, c};
            Gather::Base b;
            b.word.word = Value::small(at);
            if (const auto it = g.constant_lengths.find(key); it != g.constant_lengths.end())
                b.lengths = it->second;
            if (!arrays.contains(key) && !Gather::no_lengths(b) && (g.is_length(b, len, false) || g.is_length(b, unrounded(len), false)))
                strings.insert(key);
        });
    }
    for (const Word& w : strings)
        constant_bytes_.push_back(Value::from_raw(w.raw).small_val());
    std::ranges::sort(constant_bytes_);
    const auto [last_bytes, end_bytes] = std::ranges::unique(constant_bytes_);
    constant_bytes_.erase(last_bytes, end_bytes);
    // (or no line shows their length, nor anything else of the word before
    // them: as many set or read together as an index of theirs is tested
    // against, a number - `if idx >= 42: revert`, `mem[idx + 160 len 1]`)
    for (const auto& [place, loop] : g.bytes_by_index) {
        poll();
        const Sum s = sum_of(place, 0);
        const i64 at = s.c - 32;
        const auto of = g.bounds.find({s.units[0].raw(), loop});
        if (of == g.bounds.end() || !may_start(at) || unsaid.contains(at))
            continue;
        i64 most = 0;
        for (const Value n : of->second)
            if (n.is_small() && n.small_val() > 1 && g.at_numbers.contains({s.c, n.small_val()}))
                most = std::max(most, n.small_val());
        if (most == 0)
            continue;
        Object& b = objects_.try_emplace(Word{Value::small(at).raw(), 0, 0}, Object{Kind::buffer, 0}).first->second;
        b.limit = std::max(b.limit, most);
        buffers_.push_back(at);
        by_index_.insert({place.raw(), loop, 0});
    }
    std::ranges::sort(buffers_);
    // put(set, its length where that is one number, else 0) for each set of
    // contents a line may see at the place, all of them in `of`
    const auto each_set = [&](i64 at, const std::unordered_set<Word, WordHash>& of, const auto& put) {
        const Value word = Value::small(at);
        const auto one = [&](u32 set) {
            bool all = set != Contents::kNone;
            g.each_content(set, [&](u32 c) { all = all && of.contains({word.raw(), 0, c}); });
            if (!all)
                return;
            const Gather::Base b = object_at(at, set);
            put(set, b.lengths.size() == 1 && b.lengths[0].is_small() ? std::min(b.lengths[0].small_val(), kFar / 64) : i64(0));
        };
        const auto x = contents_ ? contents_->index.find(word.raw()) : std::unordered_map<u64, u32>::const_iterator();
        if (!contents_ || x == contents_->index.end())
            return one(0);
        std::unordered_set<u32> done;
        for (const auto& [where, set] : contents_->seen)
            if (where.loop == x->second && done.insert(set).second)
                one(set);
    };
    for (usize i = 0; i < constants_.size(); ++i) {
        const i64 at = constants_[i];
        // (an array's words: up to the next one)
        const i64 most = i + 1 < constants_.size() ? (constants_[i + 1] - at) / 32 - 1 : kFar;
        each_set(at, arrays, [&](u32 set, i64 n) {
            objects_.emplace(Word{Value::small(at).raw(), 0, set}, Object{no_length_said.contains(at) ? Kind::words : Kind::array, std::min(n, most)});
        });
    }
    for (const i64 at : constant_bytes_)
        each_set(at, strings, [&](u32 set, i64 n) { objects_.emplace(Word{Value::small(at).raw(), 0, set}, Object{Kind::bytes, n}); });
    for (const auto& [e, line] : g.at_constants) {
        poll();
        if (const auto a = array_before(e.word)) {
            const u32 set = g.constant_set(*a, line);
            const bool before_first = e.word == *a && g.from_zero(e);
            if (before_first || g.past_end(object_at(*a, set), {e.at, e.terms, (e.word - *a) / 32}) || g.past_one(e.at, g.starts_after(Value::small(*a)))) {
                raw_.insert({e.at.raw(), 0, set});
                if (!before_first)
                    past_.insert(e.at.raw());
            }
        }
    }
    now_ = g.names.restarted();
}

bool MemoryObjects::is_bytes(Value x) const
{
    const auto it = objects_.find({x.raw(), loop_of(x, now_, internal_), content_of(x, line_, contents_.get(), internal_)});
    return it != objects_.end() && it->second.kind == Kind::bytes;
}

// Bytes at a constant place whose length no line shows: some of them, at a
// number - no word, which may be another thing's on another path -, or the one
// by an index tested against how many they are
std::optional<MemoryBytes> MemoryObjects::buffer(Value at, i64 k, i64 n) const
{
    if (n < 1)
        return std::nullopt;
    if (k == 0 && n == 1 && at.is(Op::ADD, 2) && at[0].is_small() && at[1].is_name() && by_index_.contains({at.raw(), now_.inside(at[1]), 0}))
        return MemoryBytes{Value(), 0, at[1], at[0].small_val() - 32};
    if (!at.is_small())
        return std::nullopt;
    const i64 first = at.small_val() + k - 32;
    const auto it = std::ranges::upper_bound(buffers_, first);
    if (it == buffers_.begin())
        return std::nullopt;
    const i64 a = *std::prev(it), size = objects_.at({Value::small(a).raw(), 0, 0}).limit;
    return first - a + n <= size && (n != 32 || size == 32) ? std::optional(MemoryBytes{Value(), first - a, Value(), a}) : std::nullopt;
}

std::optional<MemoryBytes> MemoryObjects::data(Value at, i64 k, Value len) const
{
    if (objects_.empty())
        return std::nullopt;
    if (!buffers_.empty() && len.is_small())
        if (const auto b = buffer(at, k, len.small_val()))
            return b;
    const Sum s = sum_of(at, k);
    if (!s.known || !s.scaled.empty() || s.units.size() > 2 || s.c < 32)
        return std::nullopt;
    if (s.units.empty()) {
        // (at a constant place: from its first byte on, or those its length has)
        const auto it = std::ranges::upper_bound(constant_bytes_, s.c - 32);
        if (it == constant_bytes_.begin())
            return std::nullopt;
        const i64 a = *std::prev(it), from = s.c - 32 - a, n = len.is_small() ? len.small_val() : 0;
        u32 set = 0;
        const Object* of = object_at(a, set);
        if (!of || of->kind != Kind::bytes || (from != 0 && (n < 1 || from + n > of->limit)))
            return std::nullopt;
        return MemoryBytes{Value(), from, Value(), a};
    }
    // (the length's bytes, and a loop's variable: how many of them are before)
    for (usize i = 0; i < s.units.size(); ++i) {
        const Value b = s.units[i], index = s.units.size() == 2 ? s.units[1 - i] : Value();
        if (!is_base(b, internal_) || !(index.nil() || index.is_name(NameKind::LOOP)))
            continue;
        const auto it = objects_.find({b.raw(), loop_of(b, now_, internal_), content_of(b, line_, contents_.get(), internal_)});
        if (it == objects_.end() || it->second.kind != Kind::bytes)
            continue;
        if (len.is_small() && (len.small_val() < 1 || s.c + len.small_val() > it->second.limit))
            return std::nullopt;
        return s.c < it->second.limit ? std::optional(MemoryBytes{b, s.c - 32, index}) : std::nullopt;
    }
    return std::nullopt;
}

std::optional<i64> MemoryObjects::array_before(i64 word) const
{
    // (`x[i]`, `x[i + 1]`, `x[i + 2]`; `x[i - 1]`)
    for (const i64 before : {32, 64, 96, 0})
        if (std::ranges::binary_search(constants_, word - before))
            return word - before;
    return std::nullopt;
}

std::optional<MemoryPlace> MemoryObjects::place(Value at, i64 k, Value len) const
{
    if (objects_.empty())
        return std::nullopt;
    if (!len.is_small() || len.small_val() < 1 || len.small_val() > 32)
        return std::nullopt;
    const i64 n = len.small_val();
    Sum s = sum_of(at, k);
    if (!s.known)
        return std::nullopt;
    MemoryPlace p;
    p.bits = 8 * n;
    if (s.units.empty()) {
        u32 set = 0;
        if (s.scaled.empty()) {
            const i64 word = s.c + n - 32;
            if (n == 32 && std::ranges::binary_search(constant_bytes_, word))
                if (const Object* of = object_at(word, set); of && of->kind == Kind::bytes) {
                    p.at = word;
                    return p;
                }
            const auto it = std::ranges::upper_bound(constants_, word);
            if (it == constants_.begin())
                return std::nullopt;
            const i64 a = *std::prev(it);
            const Object* array = array_at(a, set);
            if (!array)
                return std::nullopt;
            p.at = a;
            if (a == word)
                return n == 32 ? std::optional(p) : std::nullopt;
            // (an element at a number, below the length)
            if ((word - a) % 32 != 0 || (word - a) / 32 > array->limit)
                return std::nullopt;
            p.kind = MemoryPlace::Kind::element;
            p.n = (word - a) / 32 - 1;
            return p;
        }
        const i64 word = s.c + n - 32;
        const auto of = array_before(word);
        if (!of || !array_at(*of, set) || raw_.contains({at.raw(), 0, set}))
            return std::nullopt;
        const i64 a = *of;
        p.kind = MemoryPlace::Kind::element;
        p.at = a;
        p.n = (word - a) / 32 - 1;
        p.terms = std::move(s.scaled);
        return p;
    }
    const Value b = base_of(s, internal_);
    if (b.nil())
        return std::nullopt;
    const u32 loop = loop_of(b, now_, internal_), content = content_of(b, line_, contents_.get(), internal_);
    const auto it = objects_.find({b.raw(), loop, content});
    if (it == objects_.end())
        return std::nullopt;
    p.base = b;
    const i64 word = floor32(s.c), from = s.c - 32 * word;
    if (from + n > 32)
        return std::nullopt;
    const i64 low = 8 * (32 - from - n);  // (its lowest bit)
    if (it->second.kind != Kind::record && word == 0 && s.scaled.empty())
        return n == 32 ? std::optional(p) : std::nullopt;
    switch (it->second.kind) {
        case Kind::array:
        case Kind::words:
            if (low != 0 || (s.scaled.empty() && (word < 1 || 32 * (word + 1) > it->second.limit)) ||
                (k == 0 && raw_.contains({at.raw(), loop, content})))
                return std::nullopt;
            p.kind = MemoryPlace::Kind::element;
            p.n = word - 1;
            p.terms = std::move(s.scaled);
            return p;
        case Kind::bytes:
        case Kind::buffer:
            return std::nullopt;
        case Kind::record:
            if (!s.scaled.empty() || word < 0 || 32 * (word + 1) > it->second.limit)
                return std::nullopt;
            p.kind = MemoryPlace::Kind::member;
            p.n = 256 * word + low;
            p.width = 256 - low;
            return p;
    }
    return std::nullopt;
}

const MemoryObjects::Object* MemoryObjects::object_at(i64 at, u32& set) const
{
    const Value w = Value::small(at);
    set = content_of(w, line_, contents_.get(), internal_);
    const auto it = objects_.find({w.raw(), 0, set});
    return it == objects_.end() ? nullptr : &it->second;
}

const MemoryObjects::Object* MemoryObjects::array_at(i64 at, u32& set) const
{
    const Object* of = object_at(at, set);
    return of && (of->kind == Kind::array || of->kind == Kind::words) ? of : nullptr;
}

std::optional<MemoryWords> MemoryObjects::words(Value at, Value len) const
{
    if (objects_.empty())
        return std::nullopt;
    Sum n = sum_of(len, 0), s = sum_of(at, 0);
    if (!n.known || !n.units.empty() || n.c % 32 != 0 || !s.known || s.c % 32 != 0)
        return std::nullopt;
    MemoryWords w;
    w.count = n.c / 32;
    w.count_terms = std::move(n.scaled);
    if (w.count_terms.empty() && w.count < 2)  // (one: an element)
        return std::nullopt;
    if (s.units.empty()) {
        // (at a number: from its first word on, no more than it has)
        const auto a = !s.scaled.empty()                                    ? array_before(s.c)
                       : std::ranges::binary_search(constants_, s.c - 32) ? std::optional(s.c - 32)
                                                                            : std::nullopt;
        u32 set = 0;
        const Object* array = a ? array_at(*a, set) : nullptr;
        if (!array || array->kind != Kind::array || raw_.contains({at.raw(), 0, set}) ||
            (s.scaled.empty() && w.count_terms.empty() && w.count > array->limit))
            return std::nullopt;
        w.at = *a;
        w.from = (s.c - *a) / 32 - 1;
        w.from_terms = std::move(s.scaled);
        return w;
    }
    const Value b = base_of(s, internal_);
    if (b.nil())
        return std::nullopt;
    const u32 loop = loop_of(b, now_, internal_), content = content_of(b, line_, contents_.get(), internal_);
    const auto it = objects_.find({b.raw(), loop, content});
    if (it == objects_.end() || it->second.kind != Kind::array || raw_.contains({at.raw(), loop, content}))
        return std::nullopt;
    if (s.scaled.empty() && (s.c < 32 || (w.count_terms.empty() ? s.c + 32 * w.count : s.c + 32) > it->second.limit))
        return std::nullopt;
    w.base = b;
    w.from = s.c / 32 - 1;
    w.from_terms = std::move(s.scaled);
    return w;
}

}  // namespace pan::output::detail
