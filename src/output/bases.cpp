// The places of memory's objects, named (round 12): a pass of an ast before
// its text (output.hpp: name_bases).
//
// The text prints an object of memory as the variable that holds its place
// (objects.hpp) - where there is one. Where the code writes the place out at
// each access, the sum of what it allocated before,
//
//     mem[ceil32(cd[_param1 + 4]) + 32 * cd[_param1 + 68] + 416] = _39
//     ...
//     if idx >= mem[mem[ceil32(cd[_param1 + 4]) + 32 * cd[_param1 + 68] + 416]]:
//
// the sum gets a name right before the first line that says it:
//
//     _501 = ceil32(cd[_param1 + 4]) + 32 * cd[_param1 + 68] + 384
//     _501.field_256 = _39
//     ...
//     if idx >= _501.field_256.length:
//
// The sums tried: those the code itself keeps as places - what it writes to
// a word of memory (a pointer; the free memory's place, where the next
// object starts), what it sets a variable to -, and the first word accessed
// of those that have the same terms, where no variable has them for itself or
// they are past the end of its array - or the word before it, where that first
// one is by an index tested against a count: an array whose length no line
// shows (nothing reads it: its write is gone); such an array too at a variable and
// a number, where the variable says no object's place. Each address goes with the sum that
// leaves the least of it: a number, 32 times an index. A name stays when the
// text then has an object of it (MemoryObjects), three accesses or more, two
// where one is an element's.
//
// Why it holds for every execution: the name is a SETVAR of the sum, set in
// the block all its reads are in, before the first of them; every variable
// and every call's result the sum reads is set by then on every path
// (Known); and no line from there to the last read may change what the sum
// reads (changes.hpp: may_change - a loop as the union of its lines). So at each
// read the name is what the sum is there. A sum that may fail, or that reads
// the gas or the memory's size, gets none.
#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "output/changes.hpp"
#include "output/fold.hpp"
#include "output/objects.hpp"
#include "output/output.hpp"
#include "output/print.hpp"
#include "simplify/effects.hpp"

namespace pan::output {

namespace {

using detail::call_line_id;
using detail::display_int;
using detail::may_change;
using detail::MemoryObjects;
using detail::MemoryPlace;
using detail::result_id;

bool is_small(Value v, i64 x) noexcept { return v.is_small() && v.small_val() == x; }

// ---- a sum: its terms, each with how many times it is there ---------------------------------

struct Lin {
    EvmInt c;                                        // its constant
    std::vector<std::pair<Value, EvmInt>> terms;     // sorted by the term
};

Lin lin_of(Value v)
{
    Lin s;
    const auto term = [&](Value t) {
        if (t.is_int()) {
            s.c += display_int(EvmInt(t));
            return;
        }
        Value part = t;
        EvmInt k(1);
        if (t.is(Op::MUL) && t.size() >= 2 && t[0].is_int()) {
            k = display_int(EvmInt(t[0]));
            part = t.size() == 2 ? t[1] : mk(Op::MUL, t.args().subspan(1));
        } else if (const i64 up = detail::scaled_bits(t); up >= 5) {
            // (some bits of a value, 32 times or more)
            k = EvmInt::pow2(u64(up));
            part = mk(Op::MASK_SHL, t[0], t[1], Value::small(-t[1].small_val()), t[3]);
        }
        for (auto& [p, n] : s.terms)
            if (p == part) {
                n += k;
                return;
            }
        s.terms.emplace_back(part, k);
    };
    if (v.is(Op::ADD))
        for (const Value t : v.args())
            term(t);
    else
        term(v);
    std::ranges::sort(s.terms, {}, [](const auto& t) { return t.first.raw(); });
    return s;
}

// What an address is past a base: a number of bytes and 32 times something,
// `n` terms of it
struct Past {
    usize n = 0;
    i64 c = 0;
    auto operator<=>(const Past&) const = default;
};

constexpr i64 kObject = i64(1) << 20;  // (an object's places at constant offsets: below it)

std::optional<Past> past(const Lin& a, const Lin& base)
{
    const EvmInt c = a.c - base.c;
    if (!c.fits_i64() || c.to_i64() < 0 || c.to_i64() >= kObject)
        return std::nullopt;
    Past r;
    r.c = c.to_i64();
    usize i = 0;
    for (const auto& [part, k] : a.terms) {
        EvmInt left = k;
        if (i < base.terms.size() && base.terms[i].first == part)
            left -= base.terms[i++].second;
        if (left.is_zero())
            continue;
        if (left.sign() < 0 || !pymod(left, EvmInt(32)).is_zero())
            return std::nullopt;
        ++r.n;
    }
    if (i != base.terms.size())
        return std::nullopt;
    return r;
}

// ---- the pass ---------------------------------------------------------------------------------

class NameBases {
public:
    NameBases(const FunctionInfo* fn, const SafeMathTable* math)
        : fn_(fn), math_(math), internal_(fn && fn->kind == FunctionInfo::Kind::Internal)
    {
    }

    Value run(Value ast)
    {
        gather(ast);
        candidates(ast);
        if (bases_.empty())
            return ast;
        // A name whose accesses the text prints as no object goes, and its
        // addresses to the next best one: each round has fewer. Past kRounds
        // the addresses of those that go are written out instead, so what is
        // left has the accesses it had
        for (int round = 0; round < 2 * kRounds; ++round) {
            if (!(round < kRounds ? choose() : keep_left()))
                return ast;
            const std::vector<Value> names = detail::fresh_tmps(
                ast, usize(std::ranges::count_if(bases_, [](const Base& b) { return b.chosen && b.on; })));
            usize next = 0;
            for (Base& b : bases_)
                b.name = b.chosen && b.on ? names[next++] : Value();
            Known known;
            const Value r = place(ast, known, pending_of(ast));
            if (!drop_unused(r))
                return r;
        }
        return ast;
    }

private:
    struct Base {
        Value sum;
        Lin lin;
        bool on = true;      // tried still
        bool chosen = false;
        bool placed = false;
        bool ready = false;  // (while placing) defined where the walk is
        Value name;
        usize uses = 0;
        usize elements = 0;
    };
    struct Address {
        Value at;
        i64 len = 0;         // 0: a computed length
        usize lines = 0;     // that say it
        bool words = false;  // (a computed number of words)
        bool zero = false;   // (by an index that is 0 at first)
        bool read = false;
    };
    static constexpr usize kMost = 4096;
    static constexpr int kRounds = 8;

    // ---- what the ast says ----

    void gather(Value ast)
    {
        std::unordered_set<u64> seen;
        lines(ast, seen);
    }

    void lines(Value block, std::unordered_set<u64>& seen)
    {
        check_stack();
        if (!block.is_list() || !seen.insert(block.raw()).second)
            return;
        for (const Value l : block.args()) {
            poll();
            std::unordered_set<u64> mine;
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                line(l[0], mine);
                lines(l[1], seen);
                lines(l[2], seen);
            } else if (l.is(Op::WHILE, 4)) {
                line(l[3], mine);
                // (its variables, those that start at 0)
                const std::unordered_set<u64> around = zero_;
                if (const Value starts = l[3]; starts.is_list())
                    for (const Value s : starts.args())
                        if (s.is(Op::SETVAR, 2)) {
                            if (is_small(s[1], 0))
                                zero_.insert(s[0].raw());
                            else
                                zero_.erase(s[0].raw());
                        }
                line(l[0], mine);
                lines(l[1], seen);
                zero_ = around;
            } else {
                line(l, mine);
            }
        }
    }

    // a multiple of 32 in it is an index that may be 0: a variable of no
    // loop's, or one of a loop's that starts there
    bool from_zero(Value at) const
    {
        const Lin s = lin_of(at);
        return std::ranges::any_of(s.terms, [&](const auto& t) {
            return t.second == 32 && t.first.is_name() && (!t.first.is_name(NameKind::LOOP) || zero_.contains(t.first.raw()));
        });
    }

    // the addresses a line says, what it keeps
    void line(Value v, std::unordered_set<u64>& mine)
    {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || !mine.insert(v.raw()).second)
            return;
        if ((v.is(Op::MEM, 1) || v.is(Op::SETMEM, 2)) && v[0].is(Op::RANGE, 2)) {
            const Value at = v[0][0], len = v[0][1];
            if (at.is(Op::ADD) || at.is(Op::MUL)) {
                const auto [it, added] = index_.try_emplace(at.raw(), addresses_.size());
                if (added)
                    addresses_.push_back({at, 0, 0});
                Address& a = addresses_[it->second];
                ++a.lines;
                a.len = std::max(a.len, len.is_small() ? len.small_val() : 0);
                a.words = a.words || (!len.is_int() && whole_words(len));
                a.zero = a.zero || from_zero(at);
                a.read = a.read || v.op() == Op::MEM;
            }
            if (v.op() == Op::SETMEM && is_small(len, 32))
                keep(v[1].is(Op::SIZED, 2) ? v[1][1] : v[1]);
        } else if (v.is(Op::SETVAR, 2) && v[0].is_name()) {
            if (v[1].is(Op::ADD) && std::ranges::find(v[1].args(), v[0]) != v[1].args().end())
                moving_.insert(v[0].raw());
            set_.emplace_back(v[0], v[1]);
        } else if (v.is_expr() && v.size() == 2 && orders(v.op())) {
            for (const auto& [x, y] : {std::pair(v[0], v[1]), std::pair(v[1], v[0])})
                if (!y.is_int())
                    if (const Value i = x.is(Op::ADD, 2) && x[0].is_int() ? x[1] : x; i.is_name())
                        counted_.insert(i.raw());
        }
        for (const Value a : v.args())
            line(a, mine);
    }

    static bool orders(Op op) noexcept
    {
        switch (op) {
            case Op::LT:
            case Op::GT:
            case Op::LE:
            case Op::GE:
            case Op::SLT:
            case Op::SGT:
            case Op::SLE:
            case Op::SGE: return true;
            default: return false;
        }
    }

    // a sum of multiples of 32
    static bool whole_words(Value len)
    {
        const auto words = [](const EvmInt& k) { return pymod(k, EvmInt(32)).is_zero(); };
        const Lin n = lin_of(len);
        return words(n.c) && std::ranges::all_of(n.terms, [&](const auto& t) { return words(t.second); });
    }

    void keep(Value sum)
    {
        if (sum.is(Op::ADD) && kept_.size() < kMost && std::ranges::find(kept_, sum) == kept_.end())
            kept_.push_back(sum);
    }

    // a word that can say where an object is by itself (objects.hpp)
    bool is_word(Value v) const noexcept
    {
        if (v.is_name())
            return v.is_name(NameKind::TMP) || v.is_name(NameKind::LOOP) || (internal_ && v.is_name(NameKind::PARAM));
        return v.is(Op::MEM, 1) && v[0].is(Op::RANGE, 2) && is_small(v[0][1], 32);
    }

    // that word of a sum, when all else in it is a multiple of 32; how many
    // terms those are
    std::optional<usize> own_word(const Lin& a) const
    {
        usize units = 0, others = 0;
        for (const auto& [part, k] : a.terms) {
            if (k == 1 && is_word(part))
                ++units;
            else if (pymod(k, EvmInt(32)).is_zero())
                ++others;
            else
                return std::nullopt;
        }
        return units == 1 ? std::optional(others) : std::nullopt;
    }

    // nothing of the sum moves with a loop
    bool still(const Lin& a) const
    {
        return std::ranges::none_of(a.terms, [&](const auto& t) {
            return t.first.is_name(NameKind::LOOP) || (t.first.is_name() && moving_.contains(t.first.raw()));
        });
    }

    static bool sound(Value v, std::unordered_set<u64>& seen)
    {
        check_stack();
        if (v.is_leaf())
            return v.op() != Op::GAS && v.op() != Op::MSIZE;
        if (v.is_name())
            return !v.is_name(NameKind::MSIZE_VAR);
        if (!(v.is_expr() || v.is_list()) || !seen.insert(v.raw()).second)
            return true;
        if (v.is(Op::SAFEMATH))
            return false;
        return std::ranges::all_of(v.args(), [&](Value a) { return sound(a, seen); });
    }

    void add_base(Value sum, bool kept)
    {
        if (bases_.size() >= kMost || known_sums_.contains(sum.raw()))
            return;
        known_sums_.insert(sum.raw());
        std::unordered_set<u64> seen;
        if (!sound(sum, seen))
            return;
        Base b;
        b.sum = sum;
        b.lin = lin_of(sum);
        if (b.lin.terms.empty() || b.lin.c.sign() < 0)
            return;
        // (a variable and a number: inside its object, which has its name -
        // but where the code keeps the place: another object's, `_11 + 320`
        // that a word of _11's points to. The word after a variable's, an
        // array's first element, is no object's)
        if (const auto n = own_word(b.lin); n && *n == 0 && !(kept && b.lin.c >= EvmInt(64)))
            return;
        bases_.push_back(std::move(b));
    }

    void candidates(Value ast)
    {
        for (const auto& [name, v] : set_)
            if (!moving_.contains(name.raw()))
                keep(v);
        for (const Value s : kept_)
            add_base(s, true);
        // the first word accessed of those with the same terms, where no
        // variable has them for itself (or past its array's end: the next
        // object's) and none moves with a loop. (Fewer bytes than a word: the
        // word they are in, where the whole words accessed say where those
        // start - the one they end, an address's low 20 bytes, where there are
        // none)
        struct First {
            Lin sum;
            Value at;
            bool whole;
            bool words = false;  // (as many words as something says)
        };
        std::vector<First> firsts;
        std::optional<MemoryObjects> objects;
        const auto others = [&](const Lin& s, Value at) {
            const auto n = own_word(s);
            if (!n)
                return true;
            if (*n == 0)
                return false;
            if (!objects)
                objects.emplace(ast, fn_, math_);
            return objects->is_past(at);
        };
        for (const bool whole : {true, false})
            for (const Address& a : addresses_) {
                if (whole != (a.len == 0 || a.len >= 32))
                    continue;
                poll();
                First f{lin_of(a.at), a.at, whole, a.words && a.len == 0};
                if (f.sum.terms.empty() || !still(f.sum) || !others(f.sum, a.at))
                    continue;
                const auto it = std::ranges::find_if(firsts, [&](const First& x) { return x.sum.terms == f.sum.terms; });
                if (!whole) {
                    const EvmInt past = it != firsts.end() && it->whole ? pymod(f.sum.c - it->sum.c, EvmInt(32)) : EvmInt(32 - a.len);
                    f.sum.c -= past;
                    f.at = alg::add(a.at, Value::small(-past.to_i64()));
                }
                if (f.sum.c.sign() < 0)
                    continue;
                if (it == firsts.end())
                    firsts.push_back(std::move(f));
                else if (f.sum.c < it->sum.c)
                    *it = std::move(f);
                else if (f.sum.c == it->sum.c)
                    it->words = it->words || f.words;
            }
        // the words by an index tested against a count - from where on, when it is
        // 0 at first; or from where as many as something says are set or read
        // together, the index a few more or one less (`x[i + 1]`, `x[i - 1]`) -,
        // where none before them is accessed: an array starts a word before
        struct Counted {
            std::vector<std::pair<Value, EvmInt>> terms;
            std::vector<EvmInt> starts;  // where its words are for an index 0
            std::optional<First> zero;   // ... the first of those by one that is
        };
        std::vector<Counted> counted;
        // (those at a variable and a number)
        struct Inside {
            Value variable;
            First start;
            bool zero, read;
        };
        std::vector<Inside> inside;
        for (const Address& a : addresses_) {
            if (a.len < 1 || a.len > 32)
                continue;
            poll();
            First f{lin_of(a.at), a.at, true};
            const auto i = std::ranges::find_if(f.sum.terms, [&](const auto& t) { return t.second == 32 && t.first.is_name() && counted_.contains(t.first.raw()); });
            if (i == f.sum.terms.end())
                continue;
            f.at = alg::sub(a.at, alg::mul(Value::small(32), i->first));
            f.sum.terms.erase(i);
            const i64 low = 32 - a.len;  // (to its word)
            if (f.sum.terms.empty() || !still(f.sum))
                continue;
            f.sum.c -= EvmInt(low);
            f.at = alg::add(f.at, Value::small(-low));
            if (const auto own = own_word(f.sum); own && *own == 0) {
                if (inside.size() < kMost)
                    inside.push_back({f.sum.terms[0].first, std::move(f), a.zero, a.read});
                continue;
            }
            if (!others(f.sum, a.at))
                continue;
            auto it = std::ranges::find(counted, f.sum.terms, &Counted::terms);
            if (it == counted.end())
                it = counted.insert(it, Counted{f.sum.terms, {}, {}});
            it->starts.push_back(f.sum.c);
            if (a.zero && (!it->zero || f.sum.c < it->zero->sum.c))
                it->zero = std::move(f);
        }
        for (const Counted& g : counted) {
            const auto it = std::ranges::find_if(firsts, [&](const First& x) { return x.sum.terms == g.terms; });
            const auto at_word = [&](i64 k) {  // (some k words past the first access)
                return std::ranges::any_of(g.starts, [&](const EvmInt& c) { return c - it->sum.c == EvmInt(32 * k); });
            };
            First f;
            if (it != firsts.end() && it->words && (at_word(0) || at_word(1) || at_word(2) || at_word(-1)))
                f = *it;
            else if (g.zero && (it == firsts.end() || g.zero->sum.c < it->sum.c || (g.zero->sum.c == it->sum.c && !at_word(1))))
                f = *g.zero;
            else
                continue;
            f.sum.c -= EvmInt(32);
            f.at = alg::add(f.at, Value::small(-32));
            if (f.sum.c.sign() < 0)
                continue;
            if (it == firsts.end())
                firsts.push_back(std::move(f));
            else  // (no object starts at its first element)
                *it = std::move(f);
        }
        for (const First& f : firsts)
            add_base(f.at, false);
        // A variable and a number is a place in its object - but where nothing
        // says the variable is one's: a sum of what was allocated before, named,
        // `_24 = _19 + 32 * n`, and an array after it, at `_24 + 480`. One whose
        // elements are read (an encoder's are written alone)
        std::vector<First> ranges;  // (as many words as something says)
        if (!inside.empty())
            for (const Address& a : addresses_)
                if (a.words && a.len == 0)
                    ranges.push_back({lin_of(a.at), a.at, true});
        for (const Inside& x : inside) {
            poll();
            if (!objects)
                objects.emplace(ast, fn_, math_);
            if (objects->holds(x.variable))
                continue;
            Value start = x.zero ? x.start.at : Value();
            for (const First& r : ranges)
                if (r.sum.terms == x.start.sum.terms)
                    if (const EvmInt on = x.start.sum.c - r.sum.c; on >= EvmInt(-32) && on <= EvmInt(64) && pymod(on, EvmInt(32)).is_zero())
                        start = r.at;
            const auto same = [&](const Inside& y) { return y.read && y.start.sum.terms == x.start.sum.terms && y.start.sum.c == x.start.sum.c; };
            if (!start.nil() && std::ranges::any_of(inside, same))
                add_base(alg::add(start, Value::small(-32)), true);
        }
        for (usize i = 0; i < bases_.size(); ++i)
            by_term_[bases_[i].lin.terms[0].first.raw()].push_back(u32(i));
    }

    // the base an address goes with: the one that leaves the least of it
    std::optional<u32> best(const Lin& a, bool chosen) const
    {
        std::optional<Past> least;
        std::optional<u32> r;
        if (const auto n = own_word(a); n && a.c.fits_i64())
            least = Past{*n, std::max<i64>(0, a.c.to_i64())};  // (its own variable's)
        for (const auto& [part, k] : a.terms) {
            const auto it = by_term_.find(part.raw());
            if (it == by_term_.end())
                continue;
            for (const u32 i : it->second) {
                const Base& b = bases_[i];
                if (chosen ? !b.chosen : !b.on)
                    continue;
                const auto p = past(a, b.lin);
                // (of two that leave as much, the first met: the terms' order
                // is their words', no order of the text)
                if (p && (!least || *p < *least || (r && *p == *least && i < *r))) {
                    least = p;
                    r = i;
                }
            }
        }
        return r;
    }

    // the bases enough accesses go with; false when there are none
    bool choose()
    {
        for (Base& b : bases_) {
            b.chosen = b.placed = b.ready = false;
            b.uses = b.elements = 0;
        }
        for (const Address& a : addresses_) {
            poll();
            const Lin s = lin_of(a.at);
            const auto i = best(s, false);
            if (!i)
                continue;
            const Past p = *past(s, bases_[*i].lin);
            if (!(a.words && p.c >= 32 && p.c % 32 == 0) && (a.len < 1 || p.c % 32 + a.len > 32))
                continue;
            bases_[*i].uses += a.lines;
            bases_[*i].elements += p.n != 0 || a.words;
        }
        bool any = false;
        for (Base& b : bases_)
            any |= b.chosen = b.on && (b.uses >= 3 || (b.uses >= 2 && b.elements != 0));
        picks_.clear();
        said_.clear();
        return any;
    }

    // those chosen before that stay, the addresses of the others' no other's
    bool keep_left()
    {
        bool any = false;
        for (Base& b : bases_) {
            b.placed = b.ready = false;
            any |= b.chosen && b.on;
        }
        picks_.clear();
        said_.clear();
        return any;
    }

    // ---- the reads of the bases ----

    // the base v is read through (place: v is an address): its sum, or it and
    // what an address has past it
    std::optional<u32> pick(Value v, bool is_place)
    {
        if (!v.is(Op::ADD) && !(is_place && v.is(Op::MUL)))
            return std::nullopt;
        const u64 key = v.raw() * 2 + is_place;
        if (const auto it = picks_.find(key); it != picks_.end())
            return it->second;
        std::optional<u32> r = best(lin_of(v), true);
        if (r && !is_place && bases_[*r].sum != v && bases_[*r].lin.terms.size() < 2)
            r.reset();  // (a multiple of 32 and a number: any word may be one)
        if (r && !bases_[*r].on)
            r.reset();  // (keep_left: written out)
        picks_.emplace(key, r);
        return r;
    }

    // the bases v says (as a line, an expression; is_place: an address)
    const std::vector<u32>& said(Value v, bool is_place = false)
    {
        static const std::vector<u32> none;
        check_stack();
        if (!(v.is_expr() || v.is_list()))
            return none;
        const u64 key = v.raw() * 2 + is_place;
        if (const auto it = said_.find(key); it != said_.end())
            return it->second;
        poll();
        std::vector<u32> r;
        if (const auto i = pick(v, is_place))
            r.push_back(*i);
        const bool range = v.is(Op::RANGE, 2);
        for (u32 i = 0; i < v.size(); ++i) {
            const auto& x = said(v[i], range && i == 0);
            r.insert(r.end(), x.begin(), x.end());
        }
        std::ranges::sort(r);
        r.erase(std::unique(r.begin(), r.end()), r.end());
        return said_.emplace(key, std::move(r)).first->second;
    }

    // v with the names of the bases defined where it is
    Value named(Value v, bool is_place = false)
    {
        check_stack();
        if (said(v, is_place).empty())
            return v;
        if (const auto i = pick(v, is_place); i && bases_[*i].ready) {
            const Base& b = bases_[*i];
            if (v == b.sum)
                return b.name;
            return alg::add(b.name, named(alg::sub(v, b.sum)));
        }
        std::vector<Value> args;
        args.reserve(v.size());
        const bool range = v.is(Op::RANGE, 2);
        bool same = true;
        for (u32 i = 0; i < v.size(); ++i) {
            args.push_back(named(v[i], range && i == 0));
            same = same && args.back() == v[i];
        }
        if (same)
            return v;
        const Value r = v.is(Op::ADD) ? alg::add(args) : mk_like(v, args);
        if (v.is_expr() && has(v.op(), LINE))
            cx().pcs.inherit(r, v);
        return r;
    }

    // ---- where each is defined ----

    // what every path to a line has set: variables, calls' results
    struct Known {
        std::unordered_set<u64> names;
        std::unordered_set<u32> calls;
        bool ends = false;
    };
    static void meet(Known& a, const Known& b)
    {
        if (b.ends)
            return;
        if (a.ends) {
            a = b;
            return;
        }
        std::erase_if(a.names, [&](u64 n) { return !b.names.contains(n); });
        std::erase_if(a.calls, [&](u32 c) { return !b.calls.contains(c); });
    }
    static void note(Known& k, Value l)
    {
        const simplify::EffectSummary& s = simplify::summary(l);
        if (s.var_writes.is_list())
            for (const Value n : s.var_writes.args())
                k.names.insert(n.raw());
        if (const auto id = call_line_id(l))
            k.calls.insert(*id);
        k.ends = k.ends || s.always_ends();
    }
    static void set_all(Known& k, Value setvars)
    {
        if (setvars.is_list())
            for (const Value l : setvars.args())
                if (l.is(Op::SETVAR, 2))
                    k.names.insert(l[0].raw());
    }
    static bool set_by(const Known& k, Value v, std::unordered_set<u64>& seen)
    {
        check_stack();
        if (v.is_name())  // (the others are none a line sets: a param, a storage variable's name)
            return !(v.is_name(NameKind::TMP) || v.is_name(NameKind::LOOP) || v.is_name(NameKind::PRECOMPILE)) ||
                   k.names.contains(v.raw());
        if (const auto id = result_id(v); id && *id != 0 && !k.calls.contains(*id))
            return false;
        if (!(v.is_expr() || v.is_list()) || !seen.insert(v.raw()).second)
            return true;
        return std::ranges::all_of(v.args(), [&](Value a) { return set_by(k, a, seen); });
    }

    std::vector<u32> pending_of(Value block)
    {
        std::vector<u32> r;
        for (const u32 i : said(block))
            if (bases_[i].chosen)
                r.push_back(i);
        return r;
    }
    static bool in(const std::vector<u32>& v, u32 i) { return std::ranges::binary_search(v, i); }

    // the lines of a block with the names of `pending` defined in it: each
    // before the first line that says it, or in the one branch that does
    Value place(Value block, Known& known, const std::vector<u32>& pending)
    {
        check_stack();
        if (!block.is_list())
            return block;
        struct Span {
            u32 base;
            usize first, last;
            bool deeper = false;  // (its first line's blocks have it)
        };
        std::vector<Span> spans;
        for (const u32 b : pending) {
            std::optional<Span> s;
            for (usize i = 0; i < block.size(); ++i)
                if (in(said(block[u32(i)]), b)) {
                    if (!s)
                        s = Span{b, i, i};
                    s->last = i;
                }
            if (!s)
                continue;
            const Value l = block[u32(s->first)];
            if (s->first == s->last) {
                if ((l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) && !in(said(l[0]), b))
                    s->deeper = !in(said(l[1]), b) || !in(said(l[2]), b);
                // (a loop: outside it where the sum doesn't change in it)
                if (l.is(Op::WHILE, 4) && !in(said(l[0]), b) && !in(said(l[3]), b))
                    s->deeper = may_change(l, bases_[b].sum);
            }
            spans.push_back(*s);
        }
        std::vector<Value> out;
        out.reserve(block.size() + spans.size());
        std::vector<u32> here;
        for (usize i = 0; i < block.size(); ++i) {
            poll();
            const Value l = block[u32(i)];
            for (const Span& s : spans) {
                if (s.first != i || s.deeper)
                    continue;
                Base& b = bases_[s.base];
                std::unordered_set<u64> seen;
                bool holds = set_by(known, b.sum, seen);
                for (usize j = i; j <= s.last && holds; ++j)
                    holds = !may_change(block[u32(j)], b.sum);
                if (!holds)
                    continue;
                // (said by those before it: `_502 = _501 + 224`)
                const Value line = mk(Op::SETVAR, b.name, inner(b));
                cx().pcs.inherit(line, l);
                out.push_back(line);
                known.names.insert(b.name.raw());
                b.ready = b.placed = true;
                here.push_back(s.base);
            }
            std::vector<u32> deeper;
            for (const Span& s : spans)
                if (s.first == i && s.deeper)
                    deeper.push_back(s.base);
            std::ranges::sort(deeper);
            out.push_back(line_with(l, known, deeper));
        }
        for (const u32 b : here)
            bases_[b].ready = false;
        return mk_like(block, out);
    }

    // a base's sum by the names of the others defined before it
    Value inner(const Base& b)
    {
        std::optional<Past> least;
        const Base* by = nullptr;
        for (const Base& x : bases_)
            if (x.ready && &x != &b)
                if (const auto p = past(b.lin, x.lin); p && p->n < b.lin.terms.size() && (!least || *p < *least)) {
                    least = p;
                    by = &x;
                }
        return by ? alg::add(by->name, alg::sub(b.sum, by->sum)) : b.sum;
    }

    Value line_with(Value l, Known& known, const std::vector<u32>& deeper)
    {
        Value r = l;
        if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            Known other = known;
            const auto of = [&](Value side) {
                std::vector<u32> p;
                for (const u32 b : deeper)
                    if (in(said(side), b))
                        p.push_back(b);
                return p;
            };
            const Value c = named(l[0]), t = place(l[1], known, of(l[1])), f = place(l[2], other, of(l[2]));
            meet(known, other);
            const Value args[] = {c, t, f};
            r = mk_like(l, args);
        } else if (l.is(Op::WHILE, 4)) {
            set_all(known, l[3]);
            Known inside = known;
            const Value args[] = {named(l[0]), place(l[1], inside, deeper), l[2], named(l[3])};
            r = mk_like(l, args);
        } else {
            r = named(l);
            note(known, l);
        }
        if (r != l)
            cx().pcs.inherit(r, l);
        return r;
    }

    // the names the text has no object of, or too few accesses to, tried no
    // more; true when there are some
    bool drop_unused(Value ast)
    {
        const MemoryObjects objects(ast, fn_, math_);
        Uses uses;
        std::unordered_set<u64> blocks;
        count_lines(ast, objects, uses, blocks);
        bool any = false;
        for (Base& b : bases_) {
            if (!b.chosen || !b.on)
                continue;
            const auto it = uses.find(b.name.raw());
            const auto [n, elements] = it == uses.end() ? std::pair<usize, usize>{} : it->second;
            if (!b.placed || !(n >= 3 || (n >= 2 && elements != 0))) {
                b.on = false;
                any = true;
            }
        }
        return any;
    }
    // by the name: the lines that access its object, one of its elements
    using Uses = std::unordered_map<u64, std::pair<usize, usize>>;
    static void count_lines(Value block, const MemoryObjects& objects, Uses& uses, std::unordered_set<u64>& seen)
    {
        check_stack();
        if (!block.is_list() || !seen.insert(block.raw()).second)
            return;
        for (const Value l : block.args()) {
            poll();
            std::unordered_set<u64> mine;
            objects.at_line(l);
            if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
                count(l[0], objects, uses, mine);
                count_lines(l[1], objects, uses, seen);
                count_lines(l[2], objects, uses, seen);
            } else if (l.is(Op::WHILE, 4)) {
                count(l[0], objects, uses, mine);
                count(l[3], objects, uses, mine);
                count_lines(l[1], objects, uses, seen);
            } else {
                count(l, objects, uses, mine);
            }
        }
    }
    static void count(Value v, const MemoryObjects& objects, Uses& uses, std::unordered_set<u64>& mine)
    {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || !mine.insert(v.raw()).second)
            return;
        if ((v.is(Op::MEM, 1) || v.is(Op::SETMEM, 2)) && v[0].is(Op::RANGE, 2)) {
            if (const auto p = objects.place(v[0][0], 0, v[0][1]); p && p->base.is_name()) {
                auto& [n, elements] = uses[p->base.raw()];
                ++n;
                elements += p->kind == MemoryPlace::Kind::element;
            } else if (const auto w = p ? std::nullopt : objects.words(v[0][0], v[0][1]); w && w->base.is_name()) {
                auto& [n, elements] = uses[w->base.raw()];
                ++n;
                ++elements;
            } else if (const auto b = p ? std::nullopt : objects.data(v[0][0], 0, v[0][1]); b && !b->base.nil() && b->base.is_name()) {
                ++uses[b->base.raw()].first;
            }
        }
        for (const Value a : v.args())
            count(a, objects, uses, mine);
    }

    const FunctionInfo* fn_;
    const SafeMathTable* math_;
    bool internal_;
    std::vector<Address> addresses_;
    std::unordered_map<u64, usize> index_;
    std::vector<std::pair<Value, Value>> set_;  // the SETVARs
    std::unordered_set<u64> moving_;            // the variables set to themselves and more
    std::unordered_set<u64> counted_;           // those tested against something that is no number
    std::unordered_set<u64> zero_;              // (while gathering) the loops' around that start at 0
    std::vector<Value> kept_;
    std::unordered_set<u64> known_sums_;
    std::vector<Base> bases_;
    std::unordered_map<u64, std::vector<u32>> by_term_;
    std::unordered_map<u64, std::optional<u32>> picks_;
    std::unordered_map<u64, std::vector<u32>> said_;
};

}  // namespace

Value name_bases(Value ast, const FunctionInfo* fn, const SafeMathTable* math)
{
    if (!ast.is_list())
        return ast;
    return NameBases{fn, math}.run(ast);
}

}  // namespace pan::output
