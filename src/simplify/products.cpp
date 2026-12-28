// (round 12) The product of two words whole, and a quotient of it
// (internal.hpp whole_products).
//
// x * y has 512 bits: lo, the word x * y, and hi, its high word. Code that
// divides the whole product by d - a price times an amount, a share of a
// total - reads hi from the remainder by 2^256 - 1, fails where the quotient
// is no word (d <= hi; or knows that it is one), and else divides by hand:
// the remainder taken off, the power of two in d taken out of both, the rest
// of d inverted modulo 2^256: ten lines of polynomials at each division. This
// pass reads them for the numbers they are,
//
//     mulhi(x, y)      floor(x y / 2^256)
//     muldiv(x, y, d)  floor(x y / d), its low word; 0 where d is 0
//
// and nothing in it knows a library's text: each part of the code is shown to
// be the number the theorem needs, by its polynomial. W is 2^256, p = x y =
// hi W + lo.
//
// 1. hi. hi <= W - 2. Let mm = mulmod(x, y, W - 1): p = hi (W - 1) + (hi +
//    lo), so mm is hi + lo where that is below W - 1, else hi + lo - (W - 1).
//    In the first case mm >= lo and mm - lo is hi; in the second mm - lo is
//    hi - (W - 1) < 0, so mm < lo, and mm - lo - 1 is hi - W. Both ways hi is
//    mm - lo - (mm < lo) mod W.
// 2. The quotient. For d not 0, q = floor(p / d). With rem = mulmod(x, y, d),
//    q d = p - rem = h W + l where l = lo - rem mod W and h = hi - (rem > lo),
//    0 or more (rem <= p). Let t = 2^k be the power of two in d (d & -d) and
//    o = d / t, odd. t divides W and q d, so it divides l, and q o = h (W /
//    t) + l / t; l / t < W / t, which the first term is a multiple of: their
//    sum mod W is their OR. With J the inverse of o mod W, q mod W - q
//    itself where hi < d - is (l / t + h (W / t)) J mod W. And W / t mod W is
//    -t / t + 1 (that is (W - t) / t + 1; 0 for t = 1).
//    q is no word where p >= d W, that is hi >= d - and as d divides p - rem,
//    where p - rem >= d W too, that is h >= d. And where h is 0, q is l / d.
//    rem is also (lo + (hi (W mod d) mod d)) mod d. For d = 2^k, q mod W is
//    (lo >> k) + 2^(256 - k) hi, no remainder taken off.
// 3. J. A number is an inverse of a number where their product is 1. For a
//    word o the code makes J a polynomial in o and in a first guess s, by
//    rounds J' = J (2 - o J), where 1 - o J' = (1 - o J)^2: 1 - o J is (1 -
//    o s)^m, compared coefficient by coefficient. s is made of o and numbers
//    by + * ^ & | ~ alone, so its low bits depend on the same low bits of o:
//    1 - o s is a multiple of 2^b for every odd o, b <= 8, when it is for the
//    odd o below 2^8, which are tried (1 for the guess 1). Where m b >= 256,
//    1 - o J is 0 mod W.
// 4. A word two ways of an if give, e where c holds and e + k where it doesn't,
//    is (e + k) - k c: `if mm < lo: v = mm - lo - 1 else: v = mm - lo` is hi.
//
// Two expressions with one polynomial over the same atoms, its coefficients
// taken mod W, are the same word whatever the atoms are: how a sum was
// distributed, and what it names, doesn't matter.
#include <algorithm>
#include <array>
#include <iterator>
#include <unordered_map>
#include <utility>
#include <vector>

#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "algebra/masks.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "core/evmint.hpp"
#include "core/order.hpp"

namespace pan::simplify {

namespace {

constexpr usize kMaxTerms = 2048;  // of a polynomial: a longer one isn't compared
constexpr usize kMaxProducts = 1u << 16;  // of terms, in one product (Newton's last round has 2^14)
constexpr usize kMaxHeldTerms = 1u << 19;  // of the polynomials remembered together (50 MB)
constexpr usize kMaxKnown = 64;    // the conditions kept on a path (the newest)
constexpr u32 kGuessBits = 8;      // the low bits a first guess is tried on
constexpr usize kMaxInverses = 256;  // the rounds remembered

Value small(i64 x) { return Value::small(x); }
Value word(const EvmInt& x) { return x.word().value(); }

// a sum of products of atoms (values, by their identity), the coefficients
// words other than 0. Newton's rounds take a divisor to its 255th power: the
// terms are one sorted array, a product's are met in a table.
class Poly {
public:
    struct Power {
        u64 first;  // the atom
        u32 second;
        auto operator<=>(const Power&) const = default;
    };
    using Mono = SmallVec<Power, 3>;  // by the atom
    struct Term {
        Mono m;
        Word256 k;
        bool operator==(const Term& o) const { return k == o.k && std::equal(m.begin(), m.end(), o.m.begin(), o.m.end()); }
    };

    static Poly number(const Word256& k) {
        Poly p;
        if (!k.is_zero()) p.terms.push_back(Term{Mono{}, k});
        return p;
    }
    static Poly atom(Value v) {
        Poly p;
        p.terms.push_back(Term{Mono{{v.raw(), 1}}, Word256::of(1)});
        return p;
    }
    // (terms each with atoms of their own)
    static Poly of(std::vector<Term> ts) {
        Poly p;
        p.terms = std::move(ts);
        std::sort(p.terms.begin(), p.terms.end(), [](const Term& a, const Term& b) { return before(a.m, b.m); });
        return p;
    }
    bool operator==(const Poly& o) const { return terms == o.terms; }
    bool empty() const { return terms.empty(); }

    Poly& add(const Poly& o, const Word256& k = Word256::of(1)) {
        std::vector<Term> r;
        r.reserve(terms.size() + o.terms.size());
        usize i = 0;
        for (const Term& t : o.terms) {
            for (; i < terms.size() && before(terms[i].m, t.m); ++i) r.push_back(terms[i]);
            Word256 c = pan::mul(t.k, k);
            if (i < terms.size() && !before(t.m, terms[i].m)) c = pan::add(c, terms[i++].k);
            if (!c.is_zero()) r.push_back(Term{t.m, c});
        }
        r.insert(r.end(), terms.begin() + isize(i), terms.end());
        terms = std::move(r);
        capped();
        return *this;
    }
    Poly& sub(const Poly& o) { return add(o, Word256::from_int(word_max())); }
    friend Poly operator*(const Poly& a, const Poly& b) {
        if (a.terms.size() * b.terms.size() > kMaxProducts) throw SizeLimit("products: a product of too many terms");
        std::vector<Term> met;
        if (a.terms.size() <= 1 || b.terms.size() <= 1) {
            // (one term's: no two of them alike)
            for (const Term& x : a.terms)
                for (const Term& y : b.terms)
                    if (const Word256 k = pan::mul(x.k, y.k); !k.is_zero()) met.push_back(Term{joined(x.m, y.m), k});
            Poly r = of(std::move(met));
            r.capped();
            return r;
        }
        // (the terms met, in their order; the table: a term's place there, 1
        // for the first, by its atoms)
        usize room = 16;
        while (room < 2 * std::min(a.terms.size() * b.terms.size(), 2 * kMaxTerms)) room *= 2;
        std::vector<u32> table(room, 0);
        for (const Term& x : a.terms)
            for (const Term& y : b.terms) {
                const Mono m = joined(x.m, y.m);
                const Word256 k = pan::mul(x.k, y.k);
                usize at = mixed(m) & (room - 1);
                while (table[at] && !std::equal(m.begin(), m.end(), met[table[at] - 1].m.begin(), met[table[at] - 1].m.end()))
                    at = (at + 1) & (room - 1);
                if (table[at]) {
                    Word256& sum = met[table[at] - 1].k;
                    sum = pan::add(sum, k);
                    continue;
                }
                if (met.size() >= 2 * kMaxTerms) throw SizeLimit("products: a polynomial of too many terms");
                met.push_back(Term{m, k});
                table[at] = u32(met.size());
            }
        std::erase_if(met, [](const Term& t) { return t.k.is_zero(); });
        Poly r = of(std::move(met));
        r.capped();
        return r;
    }
    // the highest power of the atom a
    u32 degree(u64 a) const {
        u32 n = 0;
        for (const auto& [m, c] : terms)
            for (const auto& [x, k] : m)
                if (x == a) n = std::max(n, k);
        return n;
    }

    std::vector<Term> terms;  // by their atoms (before)

private:
    void capped() const {
        if (terms.size() > kMaxTerms) throw SizeLimit("products: a polynomial of too many terms");
    }
    static bool before(const Mono& a, const Mono& b) {
        return a.size() != b.size() ? a.size() < b.size() : std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
    }
    static usize mixed(const Mono& m) {
        u64 h = m.size();
        for (const auto& [x, k] : m) h = (h ^ x ^ (u64(k) << 48)) * 0x9e3779b97f4a7c15ull, h ^= h >> 29;
        return usize(h);
    }
    static Mono joined(const Mono& a, const Mono& b) {
        Mono r;
        usize i = 0, j = 0;
        while (i < a.size() || j < b.size()) {
            if (j == b.size() || (i < a.size() && a[i].first < b[j].first)) r.push_back(a[i++]);
            else if (i == a.size() || b[j].first < a[i].first) r.push_back(b[j++]);
            else {
                r.push_back({a[i].first, a[i].second + b[j].second});
                ++i, ++j;
            }
        }
        return r;
    }
};

// a whole product divided: x y / d
struct Quotient {
    Value x, y, d;
};

bool has_op(Value v, Op op, MemoSet<Value>& seen);

class Products {
public:
    Value run(Value t) {
        widths_of(t);
        return block(t);
    }
    bool made() const { return made_; }

private:
    // ---- the variables narrower than a word ----

    // A variable is below 2^n wherever it is read where every line that sets
    // it sets it to such a value - a field, a cast, another such variable
    // (both arms of an if set `_5 = uint128(..)`: `uint128(_5) << 96` is
    // 2^96 _5). Found from below: 0 bits each, more while a line sets one
    // to more. One another line sets - a call's, an unknown one's - has any.
    void widths_of(Value t) {
        std::unordered_map<u64, std::vector<Value>> sets;
        std::unordered_map<u64, bool> any;
        MemoSet<Value> seen;
        const auto walk = [&](auto&& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
            check_stack();
            if (v.is(Op::SETVAR, 2)) {
                sets[v[0].raw()].push_back(v[1]);
            } else if (v.is_expr() && pan::has(v.op(), LINE)) {
                bool within = false;  // (the SETVARs in it say what it sets)
                for (u32 k = 0; k < v.size(); ++k)
                    within = within || arg_kind(v.op(), k) == Arg::Trace || arg_kind(v.op(), k) == Arg::Setvars;
                if (const Value w = summary(v).var_writes; !within && !w.nil())
                    for (Value n : w.args()) any[n.raw()] = true;
            }
            for (Value a : v.args()) self(self, a);
        };
        walk(walk, t);
        for (const auto& [raw, values] : sets)
            if (!any[raw]) bits_[raw] = 0;
        for (bool again = true; again;) {
            again = false;
            for (const auto& [raw, values] : sets) {
                const auto it = bits_.find(raw);
                if (it == bits_.end()) continue;
                u32 most = it->second;
                for (Value v : values) most = std::max(most, bits_of(v));
                if (most > it->second) {
                    it->second = most;
                    again = true;
                }
            }
        }
    }
    u32 bits_of(Value v) const {
        if (!v.is_name()) return std::min(256u, alg::word_bits(v));
        const auto it = bits_.find(v.raw());
        return it == bits_.end() ? 256 : it->second;
    }

    // ---- what is known where a line is ----

    // the variables' values (by the variable) and the conditions of the path,
    // each while no line since may have changed what it reads
    struct State {
        std::vector<std::pair<Value, Value>> values;
        std::vector<Value> known;
    };
    template <class F>
    void drop(F&& gone) {
        std::erase_if(at_.known, [&](Value c) { return gone(c); });
        std::erase_if(at_.values, [&](const auto& p) { return gone(p.first) || gone(p.second); });
    }
    void changed_by(Value line) {
        if (!summary(line).writes) return;
        drop([&](Value e) { return affects(line, e); });
    }
    void assume(Value cond) {
        if (cond.is_int() || cond.has_flags(F_MSIZE)) return;
        at_.known.push_back(cond);
        if (at_.known.size() > kMaxKnown) at_.known.erase(at_.known.begin());
    }
    auto place_of(u64 name) const {
        return std::lower_bound(at_.values.begin(), at_.values.end(), name, [](const auto& p, u64 n) { return p.first.raw() < n; });
    }
    void holds(Value name, Value value) {
        const auto it = at_.values.begin() + (place_of(name.raw()) - at_.values.begin());
        if (it != at_.values.end() && it->first == name) it->second = value;
        else at_.values.emplace(it, name, value);
    }
    void enter(State s) { at_ = std::move(s); }

    Value held(u64 name) const {
        const auto it = place_of(name);
        return it != at_.values.end() && it->first.raw() == name ? it->second : Value();
    }
    Value value_of(Value name) {
        const Value v = held(name.raw());
        note(Held{name.raw(), v.nil() ? 0 : v.raw()});
        return v;
    }

    // What is remembered of an expression - as it is with the values written in
    // it, its polynomial (a division's is a thousand terms), none past the
    // caps -, with the variables it was opened through and what each held then
    // (0: nothing known): it is that while they hold the same, whatever
    // changed since.
    struct Held {
        u64 name, value;
    };
    template <class T>
    struct Kept {
        T what;
        std::vector<Held> by;
    };
    void note(const Held& h) {
        if (reads_ && std::none_of(reads_->begin(), reads_->end(), [&](const Held& r) { return r.name == h.name; })) reads_->push_back(h);
    }
    template <class T, class F>
    const T& kept(std::unordered_map<u64, Kept<T>>& of, Value e, F&& make) {
        if (const auto it = of.find(e.raw()); it != of.end()) {
            const std::vector<Held>& by = it->second.by;
            if (std::all_of(by.begin(), by.end(), [&](const Held& h) {
                    const Value v = held(h.name);
                    return h.value == (v.nil() ? 0 : v.raw());
                })) {
                for (const Held& h : by) note(h);
                return it->second.what;
            }
        }
        check_stack();
        poll();
        Kept<T> made;
        {
            struct Reading {  // (what is read from here on is this one's)
                std::vector<Held>*& at;
                std::vector<Held>* outer;
                ~Reading() { at = outer; }
            } reading{reads_, std::exchange(reads_, &made.by)};
            made.what = make();
        }
        for (const Held& h : made.by) note(h);
        return of.insert_or_assign(e.raw(), std::move(made)).first->second.what;
    }

    // e, a variable's value where that is known
    Value opened(Value e) {
        for (int k = 0; k < 16 && e.is_name(); ++k) {
            const Value v = value_of(e);
            if (v.nil()) break;
            e = v;
        }
        return e;
    }
    // e with the values of its variables written in it, a > b as b < a, ~a as
    // -1 - a, the two factors of a whole product in one order, a remainder
    // made of the product's two words as the product's: the atoms of a
    // polynomial
    Value full(Value e) {
        if (e.is_name()) {
            const Value v = value_of(e);
            return v.nil() ? e : full(v);
        }
        if (!e.is_expr()) return e;
        return kept(full_, e, [&] { return written_out(e); });
    }
    Value written_out(Value e) {
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value b = full(a);
            changed |= b != a;
            args.push_back(b);
        }
        Op op = e.op();
        if (op == Op::GT || op == Op::GE) {
            std::swap(args[0], args[1]);
            op = op == Op::GT ? Op::LT : Op::LE;
            changed = true;
        }
        if ((op == Op::MULMOD || op == Op::MULHI || op == Op::MULDIV) && compare(args[1], args[0]) < 0) {
            std::swap(args[0], args[1]);
            changed = true;
        }
        Value r = op == Op::NOT ? alg::sub(small(-1), args[0])
                  : !changed    ? e
                  : alg::is_pure(op) ? alg::apply(op, args.span())
                                     : mk_like(e, args.span());
        if (r.is(Op::ADDMOD, 3))
            if (const auto q = remainder(r)) r = full(alg::mulmod(q->x, q->y, q->d));
        // (a cast of a variable, of a slice that is as narrow)
        if (r.is(Op::MASK_SHL, 4) && r[0].is_small() && r[1] == small(0) && r[2] == small(0) && i64(bits_of(r[3])) <= r[0].small_val())
            r = r[3];
        return r;
    }

    // ---- polynomials ----

    const Poly& poly(Value e) {
        const std::optional<Poly>& p = kept(polys_, e, [&]() -> std::optional<Poly> {
            try {
                Poly r = made_of(e);
                terms_ += r.terms.size();
                return r;
            } catch (const SizeLimit&) {
                return std::nullopt;
            }
        });
        if (!p) throw SizeLimit("products: a polynomial of too many terms");
        return *p;
    }
    // e is a field moved to bit n, its place e[1] and as far as e[2]: the field,
    // e 2^n times it (x << n: x, the bits past the word are past W); NIL
    static Value moved_up(Value e) {
        if (!e.is(Op::MASK_SHL, 4) || !e[0].is_small() || !e[1].is_small() || !e[2].is_small()) return Value();
        const i64 size = e[0].small_val(), off = e[1].small_val(), at = off + e[2].small_val();
        if (size <= 0 || off < 0 || at <= 0 || size + at > 256 || size + off > 256) return Value();
        return size + at == 256 && off == 0 ? e[3] : alg::mask(e[0], e[1], small(-off), e[3]);
    }
    Poly made_of(Value e) {
        if (e.is_int()) return Poly::number(Word256::from_value(e));
        if (e.is_name()) {
            const Value v = value_of(e);
            return v.nil() ? Poly::atom(e) : poly(v);
        }
        if (e.is(Op::ADD)) {
            Poly p;
            for (Value a : e.args()) p.add(Poly(poly(a)));
            return p;
        }
        if (e.is(Op::MUL)) {
            Poly p = poly(e[0]);
            for (u32 k = 1; k < e.size(); ++k) p = p * Poly(poly(e[k]));
            return p;
        }
        if (const Value v = moved_up(e); !v.nil())
            return Poly::number(Word256::from_int(EvmInt::pow2(u64(e[1].small_val() + e[2].small_val())))) * Poly(poly(v));
        const Value f = full(e);
        if (f != e && (f.is_int() || f.is(Op::ADD) || f.is(Op::MUL))) return poly(f);
        return Poly::atom(f);
    }

    // ---- 1: the high word ----

    // m is the remainder of a whole product by W - 1
    bool by_max(Value m) const { return m.is(Op::MULMOD, 3) && m[2].is_int() && EvmInt(m[2]).word() == word_max(); }

    // the sum e with a high word in it, c (mm - lo - (mm < lo)) for a number c
    // (2^128 (hi), the product's bits from 128 on), made that number's; e
    // itself for none
    Value high_words(Value e) {
        for (int tries = 0; tries < 4 && e.is(Op::ADD); ++tries) {
            Value next;
            for (Value t : e.args()) {
                const bool times = t.is(Op::MUL, 2) && t[0].is_int();
                const Value b = times ? t[1] : t, less = opened(b);
                if (!less.is(Op::LT, 2) && !less.is(Op::GT, 2)) continue;
                const Value p = less[less.is(Op::LT) ? 0 : 1], lo = less[less.is(Op::LT) ? 1 : 0], mm = opened(p);
                if (!by_max(mm) || !(poly(lo) == Poly(poly(mm[0])) * Poly(poly(mm[1])))) continue;
                const Value c = times ? (-EvmInt(t[0])).value() : small(-1);
                // (e less c hi: without the comparison and the remainder)
                Value rest = alg::sub(e, alg::mul(c, alg::add({p, alg::neg(lo), alg::neg(b)})));
                if (!rest.is_int() && poly(rest).empty()) rest = small(0);  // (lo in a variable)
                if (has(rest, b) || has(rest, p) || exp_size(rest, 1u << 16) >= exp_size(e, 1u << 16)) continue;
                next = alg::add(rest, alg::mul(c, alg::mulhi(mm[0], mm[1])));
                break;
            }
            if (next.nil()) break;
            made_ = true;
            e = next;
        }
        return e;
    }
    // `mm == lo + (mm < lo)`: hi is 0
    Value no_high_word(Value e) {
        MemoSet<Value> seen;
        if (!has_op(e, Op::MULMOD, seen)) {
            const auto by = [&](Value a) { return by_max(opened(a)); };
            const auto in = [&](Value a) {
                a = opened(a);
                return by(a) || (a.is(Op::ADD) && std::any_of(a.begin(), a.end(), by));
            };
            if (!in(e[0]) && !in(e[1])) return e;
        }
        const Value d = alg::sub(e[0], e[1]);
        if (!d.is(Op::ADD)) return e;
        const bool was = std::exchange(made_, false);
        Value h = high_words(d);
        const bool here = std::exchange(made_, was || made_);
        if (!here) return e;
        // (the same word as their difference; -h is 0 where h is)
        if (h.is(Op::MUL, 2) && h[0].is_int() && EvmInt(h[0]) == -1) h = h[1];
        return alg::iszero(h);
    }
    // x is a term of the sum e (some times)
    static bool has(Value e, Value x) {
        const auto term = [&](Value t) { return t == x || (t.is(Op::MUL) && std::find(t.begin(), t.end(), x) != t.end()); };
        return e.is(Op::ADD) ? std::any_of(e.begin(), e.end(), term) : term(e);
    }

    // ---- 3: an inverse ----

    // v is made of o and numbers by operations whose low bits depend on the
    // same low bits of their operands
    static bool low_bits(Value v, Value o) {
        if (v == o || v.is_int()) return true;
        if (!v.is_expr()) return false;
        check_stack();
        switch (v.op()) {
            case Op::ADD:
            case Op::MUL:
            case Op::XOR:
            case Op::AND:
            case Op::OR:
            case Op::NOT: return std::all_of(v.begin(), v.end(), [&](Value a) { return low_bits(a, o); });
            default: return false;
        }
    }
    static Word256 at(Value v, Value o, const Word256& x) {
        if (v == o) return x;
        if (v.is_int()) return Word256::from_value(v);
        std::vector<Word256> args;
        for (Value a : v.args()) args.push_back(at(a, o, x));
        return alg::eval_op(v.op(), args).value_or(Word256{});
    }
    // the polynomial j of o and s, where o is x
    static Word256 at(const Poly& j, Value o, Value s, const Word256& x) {
        const Word256 g = at(s, o, x);
        Word256 sum{};
        for (const auto& [m, c] : j.terms) {
            Word256 t = c;
            for (const auto& [a, n] : m) t = pan::mul(t, pan::exp(a == o.raw() ? x : g, Word256::of(n)));
            sum = pan::add(sum, t);
        }
        return sum;
    }
    // 2^this divides 1 - o s for every odd o (at most kGuessBits)
    static u32 guessed(Value s, Value o) {
        u32 bits = kGuessBits;
        for (u64 r = 1; r < (u64(1) << kGuessBits) && bits; r += 2) {
            const Word256 e = pan::sub(Word256::of(1), pan::mul(Word256::of(r), at(s, o, Word256::of(r))));
            u32 n = 0;
            while (n < bits && !((e.limb[0] >> n) & 1)) ++n;
            bits = n;
        }
        return bits;
    }
    // j is the inverse of o for every odd o: 1 - o j is (1 - o s)^m, m times
    // the bits of the guess s past 256
    bool inverse(const Poly& j, Value o) {
        const Poly one = Poly::number(Word256::of(1)), of = Poly::atom(o);
        Poly e = one;
        e.sub(of * j);
        std::vector<u64> guesses;
        for (const auto& [m, c] : j.terms)
            for (const auto& [a, n] : m)
                if (a != o.raw() && std::find(guesses.begin(), guesses.end(), a) == guesses.end()) guesses.push_back(a);
        if (guesses.size() > 1) return false;
        // (no guess of its own: 1, the rounds started from it)
        const Value s = guesses.empty() ? small(1) : Value::from_raw(guesses[0]);
        // (as a number of o = 3: what a part of the rounds makes is no inverse)
        if (!(pan::mul(Word256::of(3), at(j, o, s, Word256::of(3))) == Word256::of(1))) return false;
        const u32 m = e.degree(guesses.empty() ? o.raw() : guesses[0]);
        if (!m || m > 256 || !low_bits(s, o) || u64(m) * guessed(s, o) < 256) return false;
        // (its term in (o s)^k: (-1)^k times m choose k)
        std::vector<Poly::Term> power;
        EvmInt choose = 1;
        for (u32 k = 0; k <= m; ++k) {
            Poly::Mono z;
            if (k) z.push_back({o.raw(), k});
            if (k && !guesses.empty()) z.push_back({guesses[0], k});
            std::sort(z.begin(), z.end());
            if (const Word256 c = Word256::from_int(k & 1 ? -choose : choose); !c.is_zero()) power.push_back(Poly::Term{z, c});
            choose = floordiv(choose * EvmInt(i64(m - k)), EvmInt(i64(k + 1)));
        }
        return Poly::of(std::move(power)) == e;
    }

    // ---- 2: the quotient ----

    void factors(Value e, SmallVec<Value, 8>& out) {
        if (e.is(Op::MUL)) {
            for (Value a : e.args()) factors(a, out);
            return;
        }
        const Value v = opened(e);
        if (v != e && v.is(Op::MUL) && std::any_of(v.begin(), v.end(), [&](Value a) { return opened(a).is(Op::OR, 2); }))
            factors(v, out);
        else out.push_back(e);
    }

    // the sum e a product by an OR a that the algebra spread over a's factor, J
    // of its last round written out, 2 a j - a o j^2: a, and what it multiplies
    bool spread_over(Value e, SmallVec<Value, 8>& fs) {
        const Value first = e.is(Op::ADD) ? e[0] : e;
        if (!e.is(Op::ADD) || !first.is(Op::MUL)) return false;
        for (Value a : first.args()) {
            if (!opened(a).is(Op::OR, 2)) continue;
            SmallVec<Value, 8> sum;
            for (Value t : e.args()) {
                if (!t.is(Op::MUL)) break;
                SmallVec<Value, 8> rest;
                bool one = false;
                for (Value f : t.args()) {
                    if (f == a && !one) one = true;
                    else rest.push_back(f);
                }
                if (!one) break;
                sum.push_back(rest.empty() ? small(1) : rest.size() == 1 ? rest[0] : alg::mul(rest.span()));
            }
            if (sum.size() != e.size()) continue;
            fs.push_back(a);
            fs.push_back(alg::add(sum.span()));
            return true;
        }
        return false;
    }

    // the word e (a product by an OR, that spread over a sum, or an OR) as a
    // whole product divided, where hi < d is known: e less the factors that
    // are no part of it
    std::optional<Quotient> quotient(Value e, SmallVec<Value, 8>& others) {
        SmallVec<Value, 8> fs;
        if (!spread_over(e, fs)) factors(e, fs);
        for (usize i = 0; i < fs.size(); ++i) {
            const Value o = opened(fs[i]);
            if (!o.is(Op::OR, 2)) continue;
            for (u32 k = 0; k < 2; ++k) {
                SmallVec<Value, 8> rest;
                for (usize j = 0; j < fs.size(); ++j)
                    if (j != i) rest.push_back(fs[j]);
                others = SmallVec<Value, 8>{};
                if (auto q = divided(opened(o[k]), o[1 - k], rest, others)) return q;
            }
        }
        return std::nullopt;
    }
    // a: l / t; b: h (W / t); rest: the factors of J, and others
    std::optional<Quotient> divided(Value a, Value b, const SmallVec<Value, 8>& rest, SmallVec<Value, 8>& others) {
        const auto p = low_part(a);
        if (!p || !high_part(*p, poly(b))) return std::nullopt;
        // J: the factors made of o - numbers for a number o; the others
        // multiply the quotient
        Poly j = Poly::number(Word256::of(1));
        for (Value f : rest) {
            if (f.is_int() && !p->odd.is_int()) {
                others.push_back(f);
                continue;
            }
            const Poly& q = poly(f);
            const bool of_odd = std::all_of(q.terms.begin(), q.terms.end(), [&](const auto& t) {
                return std::all_of(t.m.begin(), t.m.end(), [&](const auto& x) { return low_bits(Value::from_raw(x.first), p->odd); });
            });
            if (of_odd) j = j * Poly(q);
            else others.push_back(f);
        }
        // (the quotient taken away: -J)
        const bool minus = p->odd.is_int() && !inverts(j, p->odd);
        if (minus) {
            j = Poly().sub(j);
            others.push_back(small(-1));
        }
        if (!inverts(j, p->odd) || !not_zero(p->q)) return std::nullopt;
        return p->q;
    }
    // A sum's polynomial at a point, for the low part a = 0 and a = 1: o an odd
    // word, what the code makes of o's low bits that word of it, any other atom a
    // word of its own. Where e is J a + b with J the inverse of o for every odd o
    // (summed), the two are that word's inverse apart; most sums a stands in - the
    // rounds' own - aren't, and their thousands of terms needn't be written out.
    struct Two {
        Word256 a0, a1;
    };
    struct Point {
        u64 low;
        Value odd;
        Word256 o;
        std::unordered_map<u64, Two> memo;
    };
    static Two both(const Word256& x) { return Two{x, x}; }
    Two at_point(Value e, Point& p) {
        if (e.is_int()) return both(Word256::from_value(e));
        if (const auto it = p.memo.find(e.raw()); it != p.memo.end()) return it->second;
        check_stack();
        poll();
        const auto atom = [&](Value f) {
            if (f.raw() == p.low) return Two{Word256{}, Word256::of(1)};
            if (f == p.odd) return both(p.o);
            if (!p.odd.is_int() && low_bits(f, p.odd)) return both(at(f, p.odd, p.o));
            u64 h = f.raw();
            const auto next = [&] { return h = (h ^ (h >> 29)) * 0x9e3779b97f4a7c15ull + 0x632be59bd9b4e019ull; };
            return both(Word256{{next(), next(), next(), next()}});
        };
        Two r;
        if (e.is_name()) {
            const Value v = value_of(e);
            r = v.nil() ? atom(e) : at_point(v, p);
        } else if (e.is(Op::ADD) || e.is(Op::MUL)) {
            const bool sum = e.is(Op::ADD);
            r = both(Word256::of(sum ? 0 : 1));
            for (Value a : e.args()) {
                const Two x = at_point(a, p);
                r = sum ? Two{pan::add(r.a0, x.a0), pan::add(r.a1, x.a1)} : Two{pan::mul(r.a0, x.a0), pan::mul(r.a1, x.a1)};
            }
        } else if (const Value v = moved_up(e); !v.nil()) {
            const Two x = at_point(v, p);
            const Word256 up = Word256::from_int(EvmInt::pow2(u64(e[1].small_val() + e[2].small_val())));
            r = Two{pan::mul(up, x.a0), pan::mul(up, x.a1)};
        } else {
            const Value f = full(e);
            r = f != e && (f.is_int() || f.is(Op::ADD) || f.is(Op::MUL)) ? at_point(f, p) : atom(f);
        }
        p.memo.emplace(e.raw(), r);
        return r;
    }
    // A polynomial with fewer terms: what is made of the divisor o alone, a
    // variable's value or a sum that is a factor, is an atom of its own - the
    // rounds' J before the last, 2 A J - o A J^2 for A the numerator, where o and
    // the guess would give each of A's terms sixty. The same word for the same
    // atoms, so equal polynomials are equal words; J's own is written out after
    // (written), for what it is an inverse of.
    struct Rounds {
        Value o;
        std::unordered_map<u64, bool> low;
        std::unordered_map<u64, Poly> polys;
    };
    bool made_of_low(Value v, Rounds& r) {
        if (v == r.o || v.is_int()) return true;
        if (!v.is_expr()) return false;
        if (const auto it = r.low.find(v.raw()); it != r.low.end()) return it->second;
        check_stack();
        bool is = v.is(Op::ADD) || v.is(Op::MUL) || v.is(Op::XOR) || v.is(Op::AND) || v.is(Op::OR) || v.is(Op::NOT);
        for (u32 k = 0; is && k < v.size(); ++k) is = made_of_low(v[k], r);
        r.low.emplace(v.raw(), is);
        return is;
    }
    Poly coarse(Value e, Rounds& r) {
        if (e.is_int()) return Poly::number(Word256::from_value(e));
        if (const auto it = r.polys.find(e.raw()); it != r.polys.end()) return it->second;
        check_stack();
        poll();
        Poly p;
        const Value f = e.is_name() || e.is(Op::ADD) ? full(e) : Value();
        if (!f.nil() && !f.is_int() && made_of_low(f, r)) {
            p = Poly::atom(f);
        } else if (e.is_name()) {
            const Value v = value_of(e);
            p = v.nil() ? Poly::atom(e) : coarse(v, r);
        } else if (e.is(Op::ADD)) {
            for (Value a : e.args()) p.add(coarse(a, r));
        } else if (e.is(Op::MUL)) {
            p = coarse(e[0], r);
            for (u32 k = 1; k < e.size(); ++k) p = p * coarse(e[k], r);
        } else if (const Value v = moved_up(e); !v.nil()) {
            p = Poly::number(Word256::from_int(EvmInt::pow2(u64(e[1].small_val() + e[2].small_val())))) * coarse(v, r);
        } else {
            const Value g = full(e);
            p = g != e && (g.is_int() || g.is(Op::ADD) || g.is(Op::MUL)) ? coarse(g, r) : Poly::atom(g);
        }
        return r.polys.emplace(e.raw(), std::move(p)).first->second;
    }
    // j with its atoms' own polynomials in their places
    Poly written(const Poly& j) {
        Poly sum;
        for (const auto& [m, c] : j.terms) {
            Poly t = Poly::number(c);
            for (const auto& [x, n] : m)
                for (u32 k = 0; k < n; ++k) t = t * Poly(poly(Value::from_raw(x)));
            sum.add(t);
        }
        return sum;
    }
    // (the same rounds stand in many paths: asked once)
    bool rounds_invert(const Poly& j, Value o) {
        for (const Inverse& k : inverses_)
            if (k.o == o && k.j == j) return k.is;
        const bool is = inverts(written(j), o);
        if (inverses_.size() >= kMaxInverses) inverses_.clear();
        inverses_.push_back(Inverse{o, j, is});
        return is;
    }
    // e as (l / t + h (W / t)) J, a sum, whatever the algebra spread over what
    std::optional<Quotient> summed(Value e) {
        const Value a = low_in(e, 0);
        if (a.nil()) return exact(e);
        const auto p = low_part(a);
        if (!p) return std::nullopt;
        const Poly pa = poly(a);
        if (pa.terms.size() != 1) return std::nullopt;
        const auto& [one, k] = *pa.terms.begin();
        if (one.size() != 1 || one[0].second != 1 || !(k == Word256::of(1))) return std::nullopt;
        // (what multiplies l / t is J, the rest J h (W / t))
        const auto parts = [&](const Poly& of, Poly& j, Poly& rest) {
            std::vector<Poly::Term> by;
            for (const auto& [m, c] : of.terms) {
                Poly::Mono n;
                u32 times = 0;
                for (const auto& x : m)
                    if (x.first == one[0].first) times = x.second;
                    else n.push_back(x);
                if (times > 1) return false;
                if (times) by.push_back(Poly::Term{n, c});
                else rest.terms.push_back(Poly::Term{m, c});
            }
            j = Poly::of(std::move(by));
            return !j.empty();
        };
        if (!p->odd.is_int()) {
            // (the round before the last an atom: a hundredth of the terms)
            Rounds r{p->odd, {}, {}};
            Poly j, rest;
            if (parts(coarse(e, r), j, rest) && high_part(*p, rest, &j) && rounds_invert(j, p->odd)) {
                if (!not_zero(p->q)) return std::nullopt;
                return p->q;
            }
        }
        {
            Point at{one[0].first, p->odd, p->odd.is_int() ? Word256::from_value(p->odd) : Word256{{0x9e3779b97f4a7c15ull, 7, 11, 13}}, {}};
            const Two x = at_point(e, at);
            if (!(pan::mul(pan::sub(x.a1, x.a0), at.o) == Word256::of(1))) return std::nullopt;
        }
        Poly j, rest;
        if (!parts(poly(e), j, rest) || !inverts(j, p->odd) || !high_part(*p, rest, &j) || !not_zero(p->q)) return std::nullopt;
        return p->q;
    }
    // (d a number and odd: q is (lo - rem) J, nothing of h left)
    std::optional<Quotient> exact(Value e) {
        if (!e.is(Op::ADD)) return std::nullopt;
        for (Value t : e.args()) {
            const auto q = remainder(opened(t.is(Op::MUL, 2) && t[0].is_int() ? t[1] : t));
            if (!q) continue;
            const Value d = full(q->d);
            if (!d.is_int() || !EvmInt(d).word().test_bit(0)) continue;
            const Whole w = whole_of(*q);
            Poly l = w.low;
            l.sub(Poly::atom(w.rem));
            if (Poly(poly(e)) * Poly::number(Word256::from_value(d)) == l) return q;
        }
        return std::nullopt;
    }
    // l / t in the sums and products e is, its variables' values too
    Value low_in(Value e, u32 depth) {
        e = opened(e);
        if (!e.is_expr() || depth > 32) return Value();
        return kept(lows_, e, [&] {
            if (e.is(Op::ADD) || e.is(Op::MUL)) {
                for (Value a : e.args())
                    if (const Value r = low_in(a, depth + 1); !r.nil()) return r;
            } else if (const Value l = halved(e); !l.nil() && l.is(Op::ADD)) {
                for (Value t : l.args())
                    if (t.is(Op::MUL, 2) && t[0].is_int() && EvmInt(t[0]) == -1 && remainder(opened(t[1]))) return e;
            }
            return Value();
        });
    }
    // what e divides by a word, or shifts right; none
    Value halved(Value e) {
        if (e.is(Op::DIV, 2)) return opened(e[0]);
        return shifts(e) ? opened(e[3]) : Value();
    }
    static bool shifts(Value e) {
        return e.is(Op::MASK_SHL, 4) && e[0].is_small() && e[1].is_small() && e[2].is_small() && e[1].small_val() > 0 &&
               e[2].small_val() == -e[1].small_val() && e[0].small_val() + e[1].small_val() == 256;
    }

    // hi (W / 2^k) and lo >> k, or-ed or added: the product divided by 2^k (its
    // bits from k on)
    std::optional<Quotient> shifted(Value e) {
        for (u32 k = 0; k < 2; ++k) {
            const Value a = opened(e[k]);
            if (!shifts(a)) continue;
            const u32 bits = u32(a[1].small_val());
            const Poly up = poly(e[1 - k]);
            if (up.terms.size() != 1) continue;
            const auto& [m, c] = *up.terms.begin();
            if (m.size() != 1 || m[0].second != 1 || !(c == Word256::from_int(EvmInt::pow2(256 - bits)))) continue;
            const Value hi = Value::from_raw(m[0].first);
            if (!hi.is(Op::MULHI, 2) || !(poly(a[3]) == Poly(poly(hi[0])) * Poly(poly(hi[1])))) continue;
            // (its operands as the code names them)
            const Value h = high_in(e[1 - k]), n = h.nil() || full(h) != hi ? hi : h;
            return Quotient{n[0], n[1], EvmInt::pow2(bits).value()};
        }
        return std::nullopt;
    }
    Value high_in(Value v) {
        v = opened(v);
        if (v.is(Op::MULHI, 2)) return v;
        if (v.is(Op::MUL, 2)) return high_in(v[1]);
        return v.is(Op::MASK_SHL, 4) ? high_in(v[3]) : Value();
    }

    // the remainder r of a whole product by d: mulmod(x, y, d), or made of the
    // product's words, addmod(lo, mulmod(hi, W mod d, d), d)
    std::optional<Quotient> remainder(Value r) {
        if (r.is(Op::MULMOD, 3) && !by_max(r)) return Quotient{r[0], r[1], r[2]};
        if (!r.is(Op::ADDMOD, 3)) return std::nullopt;
        for (u32 k = 0; k < 2; ++k) {
            const Value m = opened(r[1 - k]);
            if (!m.is(Op::MULMOD, 3) || full(m[2]) != full(r[2])) continue;
            for (u32 j = 0; j < 2; ++j) {
                const Value hi = opened(m[j]);
                if (hi.is(Op::MULHI, 2) && rest_of_w(full(m[1 - j]), full(r[2])) &&
                    poly(r[k]) == Poly(poly(hi[0])) * Poly(poly(hi[1])))
                    return Quotient{hi[0], hi[1], r[2]};
            }
        }
        return std::nullopt;
    }
    // k is W modulo d, a factor modulo d
    static bool rest_of_w(Value k, Value d) {
        if (k.is_int() && d.is_int()) {
            const EvmInt n = EvmInt(d).word();
            return !n.is_zero() && pymod(EvmInt::pow2(256) - EvmInt(k).word(), n).is_zero();
        }
        return alg::add(k, d) == small(0);
    }

    // the numbers of the division x y / d, full
    struct Whole {
        Value lo, rem, mm;
        Poly low;
    };
    Whole whole_of(const Quotient& q) {
        const Value x = full(q.x), y = full(q.y);
        Whole w;
        w.lo = alg::mul(x, y);
        w.rem = full(alg::mulmod(x, y, full(q.d)));
        w.mm = full(alg::mulmod(x, y, word(word_max())));
        w.low = Poly(poly(x)) * Poly(poly(y));
        return w;
    }
    // h = hi - (rem > lo) as the code may have it: hi a number of its own or
    // written out, the comparison as it stands or what is known of it
    std::vector<Poly> highs(const Quotient& q, const Whole& w) {
        const Value less = full(alg::cmp(Op::LT, w.lo, w.rem));
        std::vector<Poly> over{Poly(poly(less))};
        if (!less.is_int())
            if (const Tri k = known(less); k != Tri::None) over.push_back(Poly::number(Word256::of(k == Tri::True)));
        Poly spread = Poly(poly(w.mm));
        spread.sub(w.low).sub(Poly(poly(full(alg::cmp(Op::LT, w.mm, w.lo)))));
        std::vector<Poly> r;
        for (const Poly& o : over) {
            r.push_back(Poly(poly(alg::mulhi(full(q.x), full(q.y)))).sub(o));
            r.push_back(Poly(spread).sub(o));
        }
        return r;
    }

    // l / t, what it says of the quotient it is a part of: the product and the
    // divisor (the remainder in l), o, W / t
    struct Low {
        Quotient q;
        Whole w;
        Value odd;
        Poly scale;
    };
    std::optional<Low> low_part(Value a) {
        const Value l = halved(a);
        if (l.nil() || !l.is(Op::ADD)) return std::nullopt;
        // t = 2^bits a number, or the word tw
        const Value tw = a.is(Op::DIV) ? a[1] : Value();
        const u32 bits = tw.nil() ? u32(a[1].small_val()) : 0;
        // l = lo - rem
        Low p;
        for (Value t : l.args())
            if (t.is(Op::MUL, 2) && t[0].is_int() && EvmInt(t[0]) == -1)
                if (const auto q = remainder(opened(t[1]))) p.q = *q;
        if (p.q.d.nil()) return std::nullopt;
        p.w = whole_of(p.q);
        if (!(Poly(poly(l)).add(Poly::atom(p.w.rem)) == p.w.low)) return std::nullopt;
        // o = d / t and W / t
        const Value d = full(p.q.d);
        if (d.is_int()) {
            const EvmInt n = EvmInt(d).word();
            if (n.is_zero() || !tw.nil()) return std::nullopt;
            for (u32 k = 0; k < bits; ++k)
                if (n.test_bit(k)) return std::nullopt;
            if (!n.test_bit(bits)) return std::nullopt;
            p.odd = (n >> bits).value();
            p.scale = Poly::number(Word256::from_int(EvmInt::pow2(256 - bits)));
            return p;
        }
        if (tw.nil()) return std::nullopt;
        const Value t = full(tw), minus = alg::neg(d);
        if (t != full(alg::band(d, minus)) && t != full(alg::band(minus, d))) return std::nullopt;
        p.odd = full(alg::div(d, t));
        p.scale = Poly(poly(alg::div(alg::neg(t), t))).add(Poly::number(Word256::of(1)));
        return p;
    }
    // got is h (W / t), times j
    bool high_part(const Low& p, const Poly& got, const Poly* j = nullptr) {
        for (const Poly& h : highs(p.q, p.w)) {
            const Poly want = p.scale * h;
            if (got == (j ? *j * want : want)) return true;
        }
        return false;
    }
    bool inverts(const Poly& j, Value odd) {
        return odd.is_int() ? j * Poly::number(Word256::from_value(odd)) == Poly::number(Word256::of(1)) : inverse(j, odd);
    }

    // what is known of a condition where the line is
    Tri known(Value c) {
        alg::Facts facts;
        for (Value k : at_.known) facts = facts.with_cond(full(k));
        return alg::eval_bool(full(c), &facts);
    }
    // hi < d
    bool known_below(Value hi, Value d) { return known(alg::cmp(Op::LT, hi, d)) == Tri::True; }
    bool not_zero(const Quotient& q) {
        const Value d = full(q.d);
        if (d.is_int()) return !EvmInt(d).word().is_zero();
        return known(alg::iszero(d)) == Tri::False || known_below(alg::mulhi(q.x, q.y), d);
    }

    // c, where it isn't 0, says that h is 0 for q's division
    bool no_high(Value c, const Quotient& q) {
        while (c.is(Op::BOOL, 1)) c = c[0];
        Value z;
        if (c.is(Op::ISZERO, 1)) z = c[0];
        else if (c.is(Op::EQ, 2)) z = alg::sub(c[0], c[1]);
        else return (c.is(Op::AND) || c.is(Op::MUL)) && std::any_of(c.begin(), c.end(), [&](Value a) { return no_high(a, q); });
        const Poly p = poly(z), minus = Poly().sub(p);
        for (const Poly& h : highs(q, whole_of(q)))
            if (p == h || minus == h) return true;
        return false;
    }
    // l / d where h is 0: the quotient
    std::optional<Quotient> low_quotient(Value v) {
        const Value l = halved(v);
        if (l.nil() || !l.is(Op::ADD)) return std::nullopt;
        for (Value t : l.args()) {
            if (!t.is(Op::MUL, 2) || !t[0].is_int() || !(EvmInt(t[0]) == -1)) continue;
            const auto q = remainder(opened(t[1]));
            if (!q || full(q->d) != full(v.is(Op::DIV) ? v[1] : EvmInt::pow2(u64(v[1].small_val())).value())) continue;
            const Whole w = whole_of(*q);
            if (!(Poly(poly(l)).add(Poly::atom(w.rem)) == w.low)) continue;
            for (usize k = at_.known.size(); k-- > 0;)
                if (no_high(at_.known[k], *q) || one_word(at_.known[k], q->x, q->y)) return q;
        }
        return std::nullopt;
    }
    // `h >= d`, `h < d` said of hi (h >= d where hi >= d alone; not `h > d`)
    Value compared(Value c) {
        for (u32 k = 0; k < 2; ++k) {
            if (k == 0 ? !c.is(Op::LT) && !c.is(Op::GE) : !c.is(Op::GT) && !c.is(Op::LE)) continue;
            const Value sum = opened(c[k]);
            if (!sum.is(Op::ADD) || sum.size() > 8) continue;
            for (Value t : sum.args()) {
                // (x >> n: the high word of x 2^(256 - n))
                const Value hi = opened(t);
                if (!hi.is(Op::MULHI, 2) && !shifts(hi)) continue;
                const Quotient q = shifts(hi) ? Quotient{hi[3], EvmInt::pow2(u64(256 - hi[1].small_val())).value(), c[1 - k]} : Quotient{hi[0], hi[1], c[1 - k]};
                const Poly& p = poly(sum);
                const Whole w = whole_of(q);
                for (const Poly& h : highs(q, w))
                    if (p == h) return mk(c.op(), k ? c[0] : t, k ? t : c[1]);
            }
        }
        return c;
    }

    // ---- the expressions of a line ----

    Value expr(Value e, std::unordered_map<u64, Value>& memo) {
        if (!(e.is_expr() || e.is_list())) return e;
        if (const auto it = memo.find(e.raw()); it != memo.end()) return it->second;
        check_stack();
        poll();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value b = expr(a, memo);
            changed |= b != a;
            args.push_back(b);
        }
        Value r = !changed ? e : e.is_expr() && alg::is_pure(e.op()) ? alg::apply(e.op(), args.span())
                                                                    : mk_like_checked(e, args.span());
        try {
            if (r.is(Op::ADD)) r = high_words(r);
            if (r.is(Op::ADD) || r.is(Op::MUL) || r.is(Op::OR, 2)) {
                SmallVec<Value, 8> others;
                auto q = quotient(r, others);
                if (!q) others = SmallVec<Value, 8>{};
                if (!q && !r.is(Op::MUL) && r.size() == 2) q = shifted(r);
                if (!q && !r.is(Op::OR)) q = summed(r);
                if (q) {
                    others.push_back(alg::muldiv(q->x, q->y, q->d));
                    r = alg::mul(others.span());
                    made_ = true;
                }
            } else if (r.is(Op::DIV, 2) || shifts(r)) {
                if (const auto q = low_quotient(r)) {
                    r = alg::muldiv(q->x, q->y, q->d);
                    made_ = true;
                }
            } else if (r.is(Op::LT, 2) || r.is(Op::GT, 2) || r.is(Op::LE, 2) || r.is(Op::GE, 2)) {
                if (const Value c = compared(r); c != r) {
                    r = c;
                    made_ = true;
                }
            } else if (r.is(Op::EQ, 2)) {
                r = no_high_word(r);
            } else if (r.is(Op::MULDIV, 3) && r == e) {
                // (once the other way to it is joined: x d / d is x where hi < d,
                // d is no 0 then)
                const Value d = full(r[2]), one = full(r[1]) == d ? r[0] : full(r[0]) == d ? r[1] : Value();
                if (!one.nil() && known_below(alg::mulhi(r[0], r[1]), d)) {
                    made_ = true;
                    r = one;
                }
            } else if (r.is(Op::ISZERO, 1) || r.is(Op::BOOL, 1)) {
                if (const Value t = truth(r[0]); t != r[0]) r = r.is(Op::ISZERO) ? alg::iszero(t) : alg::to_bool(t);
            }
        } catch (const SizeLimit&) {
            // (past the algebra's caps, or this pass's: as it is)
        }
        memo.emplace(e.raw(), r);
        return r;
    }
    // a condition -hi is hi; d & -d, the power of two in d, is d
    Value truth(Value c) {
        if (c.is(Op::MUL, 2) && c[0].is_int() && EvmInt(c[0]) == -1 && c[1].is(Op::MULHI)) return c[1];
        if (c.is(Op::AND, 2) && !c[0].is_int() && full(c[0]) == alg::neg(full(c[1]))) return c[0].is(Op::ADD) || c[0].is(Op::MUL) ? c[1] : c[0];
        return c;
    }

    // ---- the lines ----

    Value block(Value t) {
        if (!t.is_trace()) return t;
        check_stack();
        std::vector<Value> out;
        out.reserve(t.size());
        bool changed = false;
        for (Value l : t.args()) {
            poll();
            const usize n = out.size();
            line(l, out);
            changed |= out.size() != n + 1 || out.back() != l;
        }
        return changed ? mk_trace(std::span<const Value>(out.data(), out.size())) : t;
    }

    void line(Value l, std::vector<Value>& out) {
        if (terms_ > kMaxHeldTerms) {
            polys_.clear();
            terms_ = 0;
        }
        if (!l.is_expr()) {
            out.push_back(l);
            return;
        }
        if (l.is(Op::IF, 3)) {
            std::unordered_map<u64, Value> memo;
            Value cond = truth(expr(l[0], memo));
            if (cond != l[0]) {
                while (cond.is(Op::BOOL, 1)) cond = truth(cond[0]);
                // (so written, the path may say it: `if not d & -d: revert` past a check of d)
                if (const Tri k = known(cond); k == Tri::True || k == Tri::False) {
                    const Value arm = l[k == Tri::True ? 1 : 2];
                    for (Value x : arm.args()) line(x, out);
                    made_ = true;
                    return;
                }
            }
            const State before = at_;
            assume(cond);
            const Value a = block(l[1]);
            State end_a = at_;
            enter(before);
            assume(alg::iszero(cond));
            const Value b = block(l[2]);
            State end_b = at_;
            if (a == b && a.size() && has_quotient(a)) {
                // (both ways the same lines)
                enter(before);
                for (Value x : a.args()) line(x, out);
                made_ = true;
                return;
            }
            Value r = cond == l[0] && a == l[1] && b == l[2] ? l : mk(Op::IF, cond, a, b);
            if (r != l) cx().pcs.inherit(r, l);
            const bool ea = ends(a), eb = ends(b);
            std::vector<std::pair<Value, Value>> past;
            std::vector<Value> after;
            if (!ea && !eb) r = both_ways(r, before, end_a, end_b, past, after);
            enter(before);
            if (!r.nil() && (!has_quotient(r) || !joined(r, out))) out.push_back(r);
            for (Value x : after) out.push_back(x);
            if (ea && !eb) {
                enter(std::move(end_b));
            } else if (eb && !ea) {
                enter(std::move(end_a));
            } else {
                changed_by(l);
                for (const auto& [name, v] : past) holds(name, v);
            }
            return;
        }
        bool blocks = false;
        for (u32 k = 0; k < l.size(); ++k) blocks |= arg_kind(l.op(), k) == Arg::Trace;
        if (blocks || l.is(Op::LABEL)) {
            // (a loop: what no iteration changes)
            changed_by(l);
            if (l.is(Op::LABEL)) enter(State{});
            const State before = at_;
            SmallVec<Value, 4> args;
            bool changed = false;
            for (u32 k = 0; k < l.size(); ++k) {
                const Value x = arg_kind(l.op(), k) == Arg::Trace ? block(l[k]) : l[k];
                changed |= x != l[k];
                args.push_back(x);
                enter(before);
            }
            const Value r = changed ? mk_like(l, args.span()) : l;
            if (changed) cx().pcs.inherit(r, l);
            out.push_back(r);
            return;
        }
        std::unordered_map<u64, Value> memo;
        const Value r = map_line_exprs(l, [&](Value e, Pos) { return expr(e, memo); });
        if (r != l) cx().pcs.inherit(r, l);
        out.push_back(r);
        changed_by(r);
        if (r.is(Op::REQUIRE)) assume(r[0]);
        if (r.is(Op::SETVAR, 2) && r[0].is_name() && (r[1].is_expr() || r[1].is_name() || r[1].is_int()) && !affects(r, r[1]) &&
            !moves(r[1])) {
            holds(r[0], r[1]);
        }
    }
    // (asked of the ifs around one another: remembered)
    bool has_quotient(Value v) {
        if (!(v.is_expr() || v.is_list())) return false;
        if (const auto it = quotients_.find(v.raw()); it != quotients_.end()) return it->second;
        check_stack();
        const bool r = v.is(Op::MULDIV) || std::any_of(v.begin(), v.end(), [&](Value a) { return has_quotient(a); });
        quotients_.emplace(v.raw(), r);
        return r;
    }
    static bool moves(Value e) {
        const EffectSummary& s = summary(e);
        return (s.reads & (S_GAS | S_MSIZE)) != 0 || s.control != 0;
    }

    // ---- 4: a word two ways of an if give ----

    // The variables both arms of the if l set (a, b: what holds at their ends):
    // those whose two values are a number apart, or one, with their value past
    // it; one that is a high word is set to it after the if, its lines in the
    // arms gone (NIL: nothing left of l). Nothing the values, the comparison
    // read changes in l, but the variable.
    Value both_ways(Value l, const State& before, const State& a, const State& b, std::vector<std::pair<Value, Value>>& past,
                    std::vector<Value>& after) {
        const Value names = summary(l).var_writes;
        if (names.nil()) return l;
        // (what each holds at the end of each arm)
        std::unordered_map<u64, std::array<Value, 2>> ends_with;
        for (Value name : names.args()) ends_with[name.raw()];
        for (u32 k = 0; k < 2; ++k)
            for (const auto& [name, v] : (k ? b : a).values)
                if (const auto it = ends_with.find(name.raw()); it != ends_with.end()) it->second[k] = v;
        // (the comparison: the arm it is, 1 where it holds in the second)
        Value c = l[0];
        while (c.is(Op::BOOL, 1)) c = c[0];
        const bool turned = c.is(Op::GE, 2) || c.is(Op::LE, 2);
        if (turned) c = alg::iszero(c);
        const bool compares = (c.is(Op::LT, 2) || c.is(Op::GT, 2)) && !affects(l, c);
        for (Value name : names.args()) {
            const auto [x, y] = ends_with[name.raw()];
            if (x.nil() || y.nil()) continue;
            if (x == y) {
                past.emplace_back(name, x);
                continue;
            }
            if (!compares) continue;
            // (the values as they stand, or with their variables')
            Value one = turned ? y : x, other = turned ? x : y, k = alg::sub(one, other);
            if (MemoSet<Value> s1, s2; !k.is_int() && has_op(x, Op::MULMOD, s1) && has_op(y, Op::MULMOD, s2)) {
                enter(a);
                const Value fx = full(x);
                enter(b);
                const Value fy = full(y);
                one = turned ? fy : fx;
                other = turned ? fx : fy;
                k = alg::sub(one, other);
            }
            if (!k.is_int() || affects(l, other)) continue;
            // (other where c is 0, k more where it is 1)
            Value v = alg::add(other, alg::mul(k, c));
            enter(before);
            const bool was = std::exchange(made_, false);
            const Value h = high_words(v);
            const bool high = std::exchange(made_, was) && !affects(l, h);
            if (high) v = h;
            // (a high word alone: x >> 64 for a factor 2^192)
            if (high && !v.is(Op::ADD) && set_once(l[1], name) && set_once(l[2], name)) {
                after.push_back(mk(Op::SETVAR, name, v));
                cx().pcs.inherit(after.back(), l);
                l = mk_like(l, std::array{l[0], without(l[1], name), without(l[2], name)});
                made_ = true;
            }
            past.emplace_back(name, v);
        }
        return l[1].size() || l[2].size() ? l : Value();
    }
    // one line of t, a SETVAR, sets the variable, and nothing in t reads it
    static bool set_once(Value t, Value name) {
        u32 sets = 0;
        for (Value l : t.args()) {
            const EffectSummary& s = summary(l);
            const auto in = [&](Value list) { return !list.nil() && std::find(list.begin(), list.end(), name) != list.end(); };
            if (((s.reads_any | s.writes_any) & S_VARS) || in(s.var_reads)) return false;
            if (!in(s.var_writes)) continue;
            if (!l.is(Op::SETVAR, 2) || ++sets > 1) return false;
        }
        return sets == 1;
    }
    static Value without(Value t, Value name) {
        std::vector<Value> out;
        for (Value l : t.args())
            if (!l.is(Op::SETVAR, 2) || l[0] != name) out.push_back(l);
        return mk_trace(std::span<const Value>(out.data(), out.size()));
    }

    // ---- both ways to the quotient ----
    //
    // `if hi: [d <= hi fails]; q = muldiv(x, y, d); ... else: q = lo / d; ...`:
    // where hi is 0 the whole product is lo, and lo / d is muldiv(x, y, d)
    // (both 0 for d = 0). The same for any other test c that is false or says
    // that the product is one word: hi is 0, `lo / x == y` (for x = 0 the
    // machine's quotient is 0, y then 0: the product too), an operand 0 -
    // `if d * (x == 0 or lo / x == y): q = lo / d else: ...`. Or h is, the high
    // word less the remainder's borrow: the arm's `(lo - rem) / d` is the
    // quotient there (low_quotient). Past the checks of the two arms, the same
    // lines so read are the lines after them.

    // the lines at the start of an arm that fail or do nothing
    static u32 checks(Value t) {
        u32 n = 0;
        while (n < t.size() && (t[n].is(Op::REQUIRE) ||
                                (t[n].is(Op::IF, 3) && ((t[n][2].size() == 0 && ends(t[n][1])) ||
                                                        (t[n][1].size() == 0 && ends(t[n][2]))))))
            ++n;
        return n;
    }
    static Value slice(Value t, u32 from, u32 to) { return mk_trace(t.args().subspan(from, to - from)); }
    // the lines of an arm, an if one way of which only fails opened: `if t:
    // revert else: A` is `if t: revert`, then A
    static void flat(Value t, std::vector<Value>& out) {
        check_stack();
        for (Value l : t.args()) {
            if (l.is(Op::IF, 3) && l[1].size() && l[2].size() && ends(l[1]) != ends(l[2])) {
                const bool then = ends(l[1]);
                const Value c = then ? mk(Op::IF, l[0], l[1], mk_trace({})) : mk(Op::IF, alg::iszero(l[0]), l[2], mk_trace({}));
                cx().pcs.inherit(c, l);
                out.push_back(c);
                flat(l[then ? 2 : 1], out);
                continue;
            }
            out.push_back(l);
        }
    }
    static Value flat(Value t) {
        std::vector<Value> out;
        flat(t, out);
        return mk_trace(std::span<const Value>(out.data(), out.size()));
    }

    // c, where it isn't 0, says that x * y is one word (hi is 0)
    bool one_word(Value c, Value x, Value y) {
        if (!c.is_expr()) return false;
        check_stack();
        switch (c.op()) {
            case Op::BOOL: return one_word(c[0], x, y);
            case Op::AND:
            case Op::MUL: return std::any_of(c.begin(), c.end(), [&](Value a) { return one_word(a, x, y); });
            case Op::OR: return std::all_of(c.begin(), c.end(), [&](Value a) { return one_word(a, x, y); });
            case Op::ISZERO: {
                const Value z = full(c[0]);
                return z == full(alg::mulhi(x, y)) || z == full(x) || z == full(y);
            }
            case Op::EQ:
                // (x == 0, a term of x across the comparison: `a == -5` for a + 5)
                for (const Value z : {full(alg::sub(c[0], c[1])), full(alg::sub(c[1], c[0]))})
                    if (z == full(x) || z == full(y)) return true;
                for (u32 k = 0; k < 2; ++k) {
                    const Value q = opened(c[k]), b = full(c[1 - k]);
                    if (!q.is(Op::DIV, 2)) continue;
                    const Value a = full(q[1]);
                    if (((a == full(x) && b == full(y)) || (a == full(y) && b == full(x))) &&
                        poly(q[0]) == Poly(poly(x)) * Poly(poly(y)))
                        return true;
                }
                return false;
            default: return false;
        }
    }
    // c, where it isn't 0, says that d isn't either - or what is known does
    bool says(Value c, Value d) {
        if (c == d) return true;
        if (c.is(Op::BOOL, 1)) return says(c[0], d);
        return (c.is(Op::AND) || c.is(Op::MUL)) && std::any_of(c.begin(), c.end(), [&](Value a) { return says(a, d); });
    }
    bool not_zero(Value c, Value d) {
        if (d.is_int()) return !EvmInt(d).is_zero();
        if (says(c, d)) return true;
        alg::Facts facts;
        for (Value k : at_.known) facts = facts.with_cond(full(k));
        return alg::eval_bool(full(alg::iszero(d)), &facts) == Tri::False;
    }

    bool joined(Value r, std::vector<Value>& out) {
        for (const bool then : {true, false}) {
            const Value c = then ? r[0] : alg::iszero(r[0]), low = flat(r[then ? 1 : 2]), high = flat(r[then ? 2 : 1]);
            const u32 nh = checks(high), nl = checks(low);
            if (nh == high.size() || nl == low.size()) continue;
            // the low arm with its quotients of lo written as the high arm's
            const Value tail = slice(high, nh, high.size());
            std::vector<Value> qs, his;
            collect(tail, qs);
            std::copy_if(qs.begin(), qs.end(), std::back_inserter(his), [&](Value q) { return one_word(c, q[0], q[1]); });
            if (his.empty() && std::none_of(qs.begin(), qs.end(), [&](Value q) { return no_high(c, Quotient{q[0], q[1], q[2]}); })) continue;
            std::unordered_map<u64, Value> memo;
            if (whole(slice(low, nl, low.size()), his, memo) != tail) continue;
            // the checks: `if d <= hi: revert`, `if c: ... else: ...`
            const Value ch = slice(high, 0, nh), cl = slice(low, 0, nl);
            if (nh || nl) out.push_back(failing(c, qs, ch, cl, r));
            for (Value l : tail.args()) out.push_back(l);
            met_in(tail);  // (the quotient's variable: its name in a wide line)
            made_ = true;
            return true;
        }
        return false;
    }
    // what fails before the quotient, on the way where c says that the product
    // is a word (cl), on the other (ch)
    Value failing(Value c, const std::vector<Value>& qs, Value ch, Value cl, Value r) {
        Value made;
        if (ch.size() == 1 && ch[0].is(Op::IF, 3) && ch[0][2].size() == 0) {
            const Value t = ch[0][0], fail = ch[0][1];
            for (Value q : qs) {
                const Value hi = alg::mulhi(q[0], q[1]);
                const Value d = t.is(Op::LE, 2) && full(t[1]) == full(hi) ? t[0] : t.is(Op::GE, 2) && full(t[0]) == full(hi) ? t[1] : Value();
                if (d.nil()) continue;
                // (where c holds hi is 0, or h: d <= hi says that d is 0)
                if (cl.size() == 0)
                    made = mk(Op::IF, not_zero(c, d) ? t : alg::band(alg::iszero(c), t), fail, mk_trace({}));
                else if (cl.size() == 1 && cl[0].is(Op::IF, 3) && cl[0][2].size() == 0 && cl[0][1] == fail && cl[0][0] == alg::iszero(d))
                    made = mk(Op::IF, t, fail, mk_trace({}));
                break;
            }
        }
        if (made.nil()) {
            const bool turned = c.is(Op::ISZERO, 1) || cl.size() == 0;
            const Value other = c.is(Op::ISZERO, 1) ? c[0] : alg::iszero(c);
            made = turned ? mk(Op::IF, other, ch, cl) : mk(Op::IF, c, cl, ch);
        }
        cx().pcs.inherit(made, r);
        return made;
    }
    // the whole products divided in t
    static void collect(Value t, std::vector<Value>& out) {
        MemoSet<Value> seen;
        const auto rec = [&](auto&& self, Value v) -> void {
            if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return;
            check_stack();
            if (v.is(Op::MULDIV, 3)) out.push_back(v);
            for (Value a : v.args()) self(self, a);
        };
        rec(rec, t);
    }
    // v with the quotients of the low words of qs' products by their divisors
    // written as qs
    Value whole(Value v, const std::vector<Value>& qs, std::unordered_map<u64, Value>& memo) {
        if (!(v.is_expr() || v.is_list())) return v;
        if (const auto it = memo.find(v.raw()); it != memo.end()) return it->second;
        check_stack();
        Value r = v;
        for (Value q : qs) {
            Value n;  // what v divides by q's divisor
            if (v.is(Op::DIV, 2) && full(v[1]) == full(q[2])) n = v[0];
            else if (v.is(Op::MASK_SHL, 4) && q[2].is_int() && v[0].is_small() && v[1].is_small() && v[2].is_small() &&
                     v[1].small_val() > 0 && v[2].small_val() == -v[1].small_val() && v[0].small_val() + v[1].small_val() == 256 &&
                     EvmInt(q[2]).word() == EvmInt::pow2(u64(v[1].small_val())))
                n = v[3];
            if (!n.nil() && poly(n) == Poly(poly(q[0])) * Poly(poly(q[1]))) r = q;
        }
        if (r == v) {
            SmallVec<Value, 8> args;
            bool changed = false;
            for (Value a : v.args()) {
                const Value b = whole(a, qs, memo);
                changed |= b != a;
                args.push_back(b);
            }
            if (changed) r = v.is_expr() && alg::is_pure(v.op()) ? alg::apply(v.op(), args.span()) : mk_like_checked(v, args.span());
        }
        memo.emplace(v.raw(), r);
        return r;
    }

    State at_;
    std::unordered_map<u64, u32> bits_;  // (a variable -> the bits of the values it is set to)
    std::unordered_map<u64, Kept<Value>> full_, lows_;
    std::unordered_map<u64, Kept<std::optional<Poly>>> polys_;
    std::vector<Held>* reads_ = nullptr;  // (what the expression being opened was opened through so far)
    usize terms_ = 0;                     // (of the polynomials remembered)
    std::unordered_map<u64, bool> quotients_;
    struct Inverse {
        Value o;
        Poly j;
        bool is;
    };
    std::vector<Inverse> inverses_;  // (rounds_invert's answers)
    bool made_ = false;
};

bool has_op(Value v, Op op, MemoSet<Value>& seen) {
    if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return false;
    if (v.is_expr() && v.op() == op) return true;
    check_stack();
    return std::any_of(v.begin(), v.end(), [&](Value a) { return has_op(a, op, seen); });
}

}  // namespace

Value whole_products(Value trace) {
    MemoSet<Value> seen;
    MemoSet<Value> again;
    if (!trace.is_trace() || (!has_op(trace, Op::MULMOD, seen) && !has_op(trace, Op::MULDIV, again))) return trace;
    return Products().run(trace);
}

}  // namespace pan::simplify
