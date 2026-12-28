// The factored display of a sum (factor.hpp).
//
// Every step is a ring identity over the integers, so over the integers
// mod 2^256 (the map Z -> Z/2^256 keeps + and *): a sum's terms are taken
// as integer coefficients (their words' signed values) times factors, and
// what is taken out divides them exactly - common factors (distributivity),
// a constant dividing every coefficient (k = g * (k / g) exactly), groups
// whose cofactors are equal or one a multiple of the other (f1 * c1 * C +
// f2 * c2 * C = (c1 * f1 + c2 * f2) * C), and a square completed (roots).
// Nothing is evaluated, divided or compared.
#include "algebra/factor.hpp"

#include <algorithm>
#include <unordered_map>

#include "core/order.hpp"

namespace pan::alg {

namespace {

constexpr usize kMaxTerms = 256;   // a longer sum is printed as it is
constexpr usize kMaxFactors = 32;  // so is one with a term of more factors
constexpr int kMaxDepth = 32;      // (sums within sums: bounded by the factors anyway)
constexpr u64 kShiftBits = 32;     // past 2^32, a power of two prints as a shift (output's mul_parts)

using Fs = SmallVec<Value, 4>;

// k * f1 * ... * fm, the fs in the structural order (a MUL's); pos: the
// place printed of the term it comes from (the constant: after the terms)
struct Mono {
    EvmInt k;
    Fs fs;
    u32 pos = 0;
};
using Poly = std::vector<Mono>;

// what multiplies a group's cofactors (mult: monomials over the factors
// taken out, and constants) - the cofactors cof primitive (their content 1,
// no factor common to all, the first of them in the sorted order positive),
// sorted
struct Part {
    Poly mult;
    Poly cof;
    u32 pos = 0;             // the first place printed of the group's terms
    bool mult_first = true;  // the first of them starts with a factor taken out
};

EvmInt abs_of(const EvmInt& x) { return x.sign() < 0 ? -x : x; }

EvmInt gcd_of(const EvmInt& a, const EvmInt& b)
{
    const mpz_class x = a.to_mpz(), y = b.to_mpz();
    mpz_class r;
    mpz_gcd(r.get_mpz_t(), x.get_mpz_t(), y.get_mpz_t());
    return EvmInt(r);
}

// the trailing zero bits of x (not 0)
u64 tz_of(const EvmInt& x)
{
    const mpz_class z = abs_of(x).to_mpz();
    return mpz_scan1(z.get_mpz_t(), 0);
}

bool contains(const Fs& fs, Value f) noexcept
{
    return std::find(fs.begin(), fs.end(), f) != fs.end();
}

// fs without one f (whether it had one)
bool take(Fs& fs, Value f)
{
    for (usize i = 0; i < fs.size(); ++i)
        if (fs[i] == f) {
            for (usize j = i; j + 1 < fs.size(); ++j)
                fs[j] = fs[j + 1];
            fs.pop_back();
            return true;
        }
    return false;
}

// a and b merged in the structural order
Fs merged(const Fs& a, const Fs& b)
{
    Fs r(a.span());
    for (const Value f : b) {
        usize i = r.size();
        r.push_back(f);
        for (; i > 0 && compare(r[i - 1], f) > 0; --i)
            r[i] = r[i - 1];
        r[i] = f;
    }
    return r;
}

bool less_fs(const Fs& a, const Fs& b)
{
    const usize n = std::min(a.size(), b.size());
    for (usize i = 0; i < n; ++i)
        if (const int c = compare(a[i], b[i]))
            return c < 0;
    return a.size() < b.size();
}

bool same_fs(const Fs& a, const Fs& b) noexcept
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

bool same_poly(const Poly& a, const Poly& b)
{
    if (a.size() != b.size())
        return false;
    for (usize i = 0; i < a.size(); ++i)
        if (!(a[i].k == b[i].k) || !same_fs(a[i].fs, b[i].fs))
            return false;
    return true;
}

// the factors every monomial of p has (as many times as each has them), in p[0]'s order
Fs common(const Poly& p)
{
    Fs c(p[0].fs.span());
    for (usize i = 1; i < p.size() && !c.empty(); ++i) {
        Fs other(p[i].fs.span()), keep;
        for (const Value f : c)
            if (take(other, f))
                keep.push_back(f);
        c = keep;
    }
    return c;
}

// the gcd of the coefficients (positive; 0 for none)
EvmInt content(const Poly& p)
{
    EvmInt g;
    for (const Mono& m : p)
        g = gcd_of(g, m.k);
    return g;
}

// p divided by g times the factors fs (each a factor of every monomial, g
// dividing every coefficient)
void divide(Poly& p, const Fs& fs, const EvmInt& g)
{
    for (Mono& m : p) {
        for (const Value f : fs)
            (void)take(m.fs, f);
        if (!(g == 1))
            m.k = floordiv(m.k, g);
    }
}

usize first_printed(const Poly& p)
{
    usize at = 0;
    for (usize i = 1; i < p.size(); ++i)
        if (p[i].pos < p[at].pos)
            at = i;
    return at;
}

// the constant worth taking out of every monomial of p (its content g): a
// power of two past 2^32 (a shift: of g's trailing zeros), or g from 10^4
// up where it is a coefficient itself (10**18 * a + 10**18 * b) - not the
// constants of memory's arithmetic (32 * a + 32 * b + 224)
std::optional<EvmInt> worth(const Poly& p, const EvmInt& g)
{
    if (g.sign() <= 0 || g == 1)
        return std::nullopt;
    if (const u64 n = tz_of(g); n > kShiftBits)
        return EvmInt::pow2(n);
    static const EvmInt big(i64(10000));
    if (g >= big)
        for (const Mono& m : p)
            if (abs_of(m.k) == g)
                return g;
    return std::nullopt;
}

// the factor the most monomials of p have, two at least (the first such
// in the order of p and of each monomial's factors): NIL for none
Value most_common(const Poly& p)
{
    std::unordered_map<u64, u32> count;
    std::vector<Value> order;
    for (const Mono& m : p)
        for (usize j = 0; j < m.fs.size(); ++j) {
            const Value f = m.fs[j];
            if (std::find(m.fs.begin(), m.fs.begin() + isize(j), f) != m.fs.begin() + isize(j))
                continue;  // (once per monomial)
            const auto [it, fresh] = count.try_emplace(f.raw(), 0u);
            if (fresh)
                order.push_back(f);
            ++it->second;
        }
    Value best;
    u32 most = 1;
    for (const Value f : order)
        if (const u32 n = count[f.raw()]; n > most) {
            best = f;
            most = n;
        }
    return best;
}

// c (two monomials or more) as k * fs * cof, cof primitive and sorted
struct Prim {
    EvmInt k;
    Fs fs;
    Poly cof;
};
Prim primitive(Poly c)
{
    Prim r;
    r.fs = common(c);
    r.k = content(c);
    divide(c, r.fs, r.k);
    std::sort(c.begin(), c.end(), [](const Mono& a, const Mono& b) { return less_fs(a.fs, b.fs); });
    if (c[0].k.sign() < 0) {
        r.k = -r.k;
        for (Mono& m : c)
            m.k = -m.k;
    }
    r.cof = std::move(c);
    return r;
}

// lambda such that rest holds lambda * cof (at: where its monomials are)
std::optional<EvmInt> multiple_in(const Poly& rest, const Poly& cof, std::vector<usize>& at)
{
    at.clear();
    EvmInt lambda;
    for (usize i = 0; i < cof.size(); ++i) {
        usize j = 0;
        while (j < rest.size() && !same_fs(rest[j].fs, cof[i].fs))
            ++j;
        if (j == rest.size())
            return std::nullopt;
        if (i == 0) {
            if (!pymod(rest[j].k, cof[0].k).is_zero())
                return std::nullopt;
            lambda = floordiv(rest[j].k, cof[0].k);
        } else if (!(rest[j].k == lambda * cof[i].k)) {
            return std::nullopt;
        }
        at.push_back(j);
    }
    return lambda;
}

// the square root of x, an integer's square (nullopt: it isn't one)
std::optional<EvmInt> root_of(const EvmInt& x)
{
    if (x.sign() < 0)
        return std::nullopt;
    const mpz_class z = x.to_mpz();
    if (!mpz_perfect_square_p(z.get_mpz_t()))
        return std::nullopt;
    mpz_class r;
    mpz_sqrt(r.get_mpz_t(), z.get_mpz_t());
    return EvmInt(r);
}

// (round 12) p as the product of two sums that have a factor x in common, once
// each: a product the normal form spread over differences - (t - L) * (t - L
// - 1) is t * t - 2 * t * L - t + L * L + L there, whose terms no factor
// joins again. With x * x once in p, P what multiplies x alone and Q the
// rest, sums of the other factors and a number,
//
//     p = x^2 + P x + Q = (x + r) (x + s)   where r + s = P and r s = Q
//
// and such r, s are the halves of P + e and P - e with e^2 = P^2 - 4 Q: over
// the integers, exactly when that is the square of a sum e and the halves are
// whole. (e's coefficient of a factor whose square is in e^2 is that one's
// root, the others follow from their products with it; e^2 is then checked
// term by term, so nothing is guessed.) x: the first printed whose square p
// has.
std::optional<std::pair<Poly, Poly>> roots(const Poly& p)
{
    constexpr usize kMaxOthers = 12;
    if (p.size() < 3 || p.size() > (kMaxOthers + 1) * (kMaxOthers + 2) / 2 + kMaxOthers + 2)
        return std::nullopt;
    const Mono* sq = nullptr;
    for (const Mono& m : p) {
        if (m.fs.size() > 2)
            return std::nullopt;
        if (m.fs.size() == 2 && m.fs[0] == m.fs[1] && m.k == 1 && (!sq || m.pos < sq->pos))
            sq = &m;
    }
    if (!sq)
        return std::nullopt;
    const Value x = sq->fs[0];
    // the other factors, each with the place it is first printed at; last, 1
    std::vector<Value> ys;
    std::vector<u32> pos;
    const auto index = [&](Value y, u32 at) {
        const usize i = usize(std::find(ys.begin(), ys.end(), y) - ys.begin());
        if (i == ys.size()) {
            ys.push_back(y);
            pos.push_back(at);
        }
        pos[i] = std::min(pos[i], at);
        return i;
    };
    for (const Mono& m : p)
        for (const Value f : m.fs)
            if (f != x)
                (void)index(f, m.pos);
    const usize n = ys.size();
    if (n > kMaxOthers)
        return std::nullopt;
    // P's coefficients, and e^2's (i <= j: of the i-th times the j-th)
    std::vector<EvmInt> c(n + 1), d((n + 1) * (n + 1));
    for (const Mono& m : p) {
        if (&m == sq)
            continue;
        const usize xs = usize(std::count(m.fs.begin(), m.fs.end(), x));
        if (xs == 2)
            return std::nullopt;
        usize i = n, j = n;
        for (const Value f : m.fs)
            if (f != x)
                (i == n ? i : j) = index(f, m.pos);
        if (xs == 1)
            c[i] += m.k;
        else
            d[std::min(i, j) * (n + 1) + std::max(i, j)] -= EvmInt(4) * m.k;
    }
    for (usize i = 0; i <= n; ++i)
        for (usize j = i; j <= n; ++j)
            d[i * (n + 1) + j] += (i == j ? EvmInt(1) : EvmInt(2)) * c[i] * c[j];
    const auto of = [&](usize i, usize j) -> const EvmInt& { return d[std::min(i, j) * (n + 1) + std::max(i, j)]; };
    std::vector<EvmInt> e(n + 1);
    usize lead = 0;
    while (lead <= n && of(lead, lead).is_zero())
        ++lead;
    if (lead <= n) {
        const auto r = root_of(of(lead, lead));
        if (!r)
            return std::nullopt;
        const EvmInt two = EvmInt(2) * *r;
        for (usize j = 0; j <= n; ++j) {
            if (j != lead && !pymod(of(lead, j), two).is_zero())
                return std::nullopt;
            e[j] = j == lead ? *r : floordiv(of(lead, j), two);
        }
    }
    for (usize i = 0; i <= n; ++i)
        for (usize j = i; j <= n; ++j)
            if (!((i == j ? EvmInt(1) : EvmInt(2)) * e[i] * e[j] == of(i, j)))
                return std::nullopt;
    Poly a, b;
    for (const bool first : {true, false}) {
        Poly& q = first ? a : b;
        q.push_back(Mono{EvmInt(1), Fs{x}, 0});
        for (usize i = 0; i <= n; ++i) {
            const EvmInt t = first ? c[i] + e[i] : c[i] - e[i];
            if (t.test_bit(0))
                return std::nullopt;
            if (!t.is_zero())
                q.push_back(Mono{floordiv(t, EvmInt(2)), i == n ? Fs{} : Fs{ys[i]}, i == n ? ~u32(0) : pos[i] + 1});
        }
        if (q.size() < 2)
            return std::nullopt;
    }
    // (the shorter first, else the one of the lesser number)
    const auto number = [](const Poly& q) { return q.back().fs.empty() ? abs_of(q.back().k) : EvmInt(); };
    if (b.size() < a.size() || (b.size() == a.size() && number(b) < number(a)))
        std::swap(a, b);
    return std::pair(std::move(a), std::move(b));
}

class Planner {
public:
    Factored out;
    bool changed = false;

    u32 build(Poly p, int depth)
    {
        const u32 s = u32(out.sums.size());
        out.sums.emplace_back();
        if (p.size() <= 1 || depth > kMaxDepth) {
            plain(s, p);
            return s;
        }
        // what every monomial has: its factors, a constant worth taking out
        const Fs fc = common(p);
        const auto kc = worth(p, content(p));
        if (!fc.empty() || kc) {
            changed = true;
            Factored::Item it;
            it.k = kc ? *kc : EvmInt(1);
            it.fs = fc;
            // (the sum after the factors where the first term printed has another first)
            const Mono& first = p[first_printed(p)];
            it.subs_first = !fc.empty() && !contains(fc, first.fs[0]);
            divide(p, fc, it.k);
            attach(it, build(std::move(p), depth + 1));
            out.sums[s].items.push_back(std::move(it));
            return s;
        }
        // a product of two sums with a factor in common
        if (auto q = roots(p)) {
            changed = true;
            Factored::Item it;
            attach(it, build(std::move(q->first), depth + 1));
            attach(it, build(std::move(q->second), depth + 1));
            out.sums[s].items.push_back(std::move(it));
            return s;
        }
        // groups: the monomials with the factor most have, then of the others...
        std::vector<Part> parts;
        Poly rest = std::move(p);
        while (rest.size() >= 2) {
            const Value f = most_common(rest);
            if (f.nil())
                break;
            Poly g, r;
            for (Mono& m : rest)
                (contains(m.fs, f) ? g : r).push_back(std::move(m));
            rest = std::move(r);
            Part pt;
            const Mono& first = g[first_printed(g)];
            pt.pos = first.pos;
            const Value lead = first.fs[0];
            for (Mono& m : g)
                (void)take(m.fs, f);
            Prim pr = primitive(std::move(g));
            Mono mm;
            mm.k = std::move(pr.k);
            mm.fs = merged(Fs{f}, pr.fs);
            mm.pos = pt.pos;
            pt.mult_first = contains(mm.fs, lead);
            pt.mult.push_back(std::move(mm));
            pt.cof = std::move(pr.cof);
            parts.push_back(std::move(pt));
        }
        // the groups whose cofactors are the same: one, their multipliers added
        for (usize i = 0; i < parts.size(); ++i)
            for (usize j = parts.size(); j-- > i + 1;)
                if (same_poly(parts[i].cof, parts[j].cof)) {
                    Part& a = parts[i];
                    Part& b = parts[j];
                    if (b.pos < a.pos) {
                        a.pos = b.pos;
                        a.mult_first = b.mult_first;
                    }
                    for (Mono& m : b.mult)
                        a.mult.push_back(std::move(m));
                    parts.erase(parts.begin() + isize(j));
                }
        // the monomials left that are a multiple of a group's cofactors: in it
        std::vector<usize> at;
        for (Part& pt : parts) {
            if (rest.size() < pt.cof.size())
                continue;
            const auto lambda = multiple_in(rest, pt.cof, at);
            if (!lambda)
                continue;
            Mono c;
            c.k = *lambda;
            c.pos = rest[at[0]].pos;
            for (const usize j : at)
                c.pos = std::min(c.pos, rest[j].pos);
            if (c.pos < pt.pos)
                pt.pos = c.pos;  // (the multiplier's sum printed first: mult_first kept)
            pt.mult.push_back(std::move(c));
            std::sort(at.begin(), at.end());
            for (usize i = at.size(); i-- > 0;)
                rest.erase(rest.begin() + isize(at[i]));
        }
        // the monomials sharing a constant worth taking out: a power of two
        // past 2^32 (of the fewest trailing zeros among them), the same big
        // coefficient
        constants(parts, rest);
        if (parts.empty()) {
            plain(s, rest);
            return s;
        }
        changed = true;
        // (the first item printed: the least place - a constant is printed last)
        u32 lead = ~u32(0);
        for (const Part& pt : parts)
            lead = std::min(lead, pt.pos);
        for (const Mono& m : rest)
            if (!m.fs.empty())
                lead = std::min(lead, m.pos);
        std::vector<Factored::Item> items;
        std::vector<u32> pos;
        for (Part& pt : parts) {
            Factored::Item it;
            if (pt.mult.size() == 1) {
                Mono& m = pt.mult[0];
                restore_order(pt.cof);
                // the sign shown: the first item's coefficient positive (its
                // sum's terms as the sum had them: `(-a + b) * f`), another's
                // sum's first term (` - (a - b) * f`)
                const Mono* head = nullptr;
                for (const Mono& c : pt.cof)
                    if (!c.fs.empty()) {
                        head = &c;
                        break;
                    }
                if (pt.pos == lead ? m.k.sign() < 0 : head && head->k.sign() < 0) {
                    m.k = -m.k;
                    for (Mono& c : pt.cof)
                        c.k = -c.k;
                }
                it.k = m.k;
                it.fs = m.fs;
                it.subs_first = !pt.mult_first;
                attach(it, build(std::move(pt.cof), depth + 1));
            } else {
                restore_order(pt.mult);
                restore_order(pt.cof);
                const u32 a = build(std::move(pt.mult), depth + 1);
                const u32 b = build(std::move(pt.cof), depth + 1);
                attach(it, pt.mult_first ? a : b);
                attach(it, pt.mult_first ? b : a);
            }
            items.push_back(std::move(it));
            pos.push_back(pt.pos);
        }
        for (Mono& m : rest) {
            items.push_back(item_of(m));
            pos.push_back(m.pos);
        }
        place(s, std::move(items), pos);
        return s;
    }

    // Of a product of sums those shown with their first term taken away, two
    // by two, the other way round, the product the same - (-a + b) * (-c + d)
    // is (a - b) * (c - d) -; an odd one with the product's own sign, but
    // where that would be taken away first in its sum.
    void turn_signs()
    {
        const auto down = [&](u32 s) {
            const Factored::Item& first = out.sums[s].items[0];
            return first.k.sign() < 0 && !(first.fs.empty() && first.subs.empty());
        };
        for (usize s = out.sums.size(); s-- > 0;)
            for (usize i = 0; i < out.sums[s].items.size(); ++i) {
                Factored::Item& it = out.sums[s].items[i];
                if (it.subs.size() < 2)
                    continue;
                SmallVec<u32, 2> turned;
                for (const u32 x : it.subs)
                    if (down(x))
                        turned.push_back(x);
                if (turned.size() % 2) {
                    if (i > 0 || it.k.sign() < 0)
                        it.k = -it.k;
                    else
                        turned.pop_back();
                }
                for (const u32 x : turned)
                    for (Factored::Item& t : out.sums[x].items)
                        t.k = -t.k;
            }
    }

private:
    static Factored::Item item_of(Mono& m)
    {
        Factored::Item it;
        it.k = std::move(m.k);
        it.fs = m.fs;
        return it;
    }

    // the monomials as they are, in the order printed
    void plain(u32 s, Poly& p)
    {
        std::vector<Factored::Item> items;
        std::vector<u32> pos;
        for (Mono& m : p) {
            items.push_back(item_of(m));
            pos.push_back(m.pos);
        }
        place(s, std::move(items), pos);
    }

    // the items in the order printed: by the place of their first term, a
    // constant last
    void place(u32 s, std::vector<Factored::Item> items, const std::vector<u32>& pos)
    {
        std::vector<usize> order(items.size());
        for (usize i = 0; i < order.size(); ++i)
            order[i] = i;
        auto constant = [&](usize i) { return items[i].fs.empty() && items[i].subs.empty(); };
        std::stable_sort(order.begin(), order.end(), [&](usize a, usize b) {
            if (constant(a) != constant(b))
                return constant(b);
            return pos[a] < pos[b];
        });
        auto& dst = out.sums[s].items;
        dst.clear();
        for (const usize i : order)
            dst.push_back(std::move(items[i]));
    }

    static void restore_order(Poly& p)
    {
        std::stable_sort(p.begin(), p.end(), [](const Mono& a, const Mono& b) { return a.pos < b.pos; });
    }

    // the sum sub as a factor of it: its one item's parts where it has one
    void attach(Factored::Item& it, u32 sub)
    {
        auto& items = out.sums[sub].items;
        if (items.size() != 1) {
            it.subs.push_back(sub);
            return;
        }
        const Factored::Item& one = items[0];
        it.k = it.k * one.k;
        for (const Value f : one.fs)
            it.fs.push_back(f);
        for (const u32 t : one.subs)
            it.subs.push_back(t);
    }

    // the monomials of rest sharing a constant worth taking out (worth):
    // groups of their own
    void constants(std::vector<Part>& parts, Poly& rest)
    {
        if (rest.size() < 2)
            return;
        // (all of them: only beside groups - else the whole sum's content, taken first)
        auto group = [&](auto&& in, auto&& take_out) {
            Poly g, r;
            for (Mono& m : rest)
                (in(m) ? g : r).push_back(std::move(m));
            if (g.size() < 2) {
                for (Mono& m : g)
                    r.push_back(std::move(m));
                restore_order(r);
                rest = std::move(r);
                return false;
            }
            rest = std::move(r);
            Part pt;
            pt.pos = g[first_printed(g)].pos;
            Mono mm;
            mm.k = take_out(g);  // (positive: the sign shown is chosen with the items')
            mm.pos = pt.pos;
            divide(g, Fs{}, mm.k);
            pt.mult.push_back(std::move(mm));
            pt.cof = std::move(g);
            parts.push_back(std::move(pt));
            return true;
        };
        (void)group([](const Mono& m) { return !m.k.is_zero() && tz_of(m.k) > kShiftBits; },
                    [](const Poly& g) {
                        u64 n = ~u64(0);
                        for (const Mono& m : g)
                            n = std::min(n, tz_of(m.k));
                        return EvmInt::pow2(n);
                    });
        static const EvmInt big(i64(10000));
        for (bool again = true; again && rest.size() >= 2;) {
            again = false;
            for (usize i = 0; i < rest.size() && !again; ++i) {
                const EvmInt k = abs_of(rest[i].k);
                if (k < big || rest[i].fs.empty())
                    continue;
                usize same = 0;
                for (const Mono& m : rest)
                    same += abs_of(m.k) == k;
                if (same >= 2)
                    again = group([&](const Mono& m) { return abs_of(m.k) == k; }, [&](const Poly&) { return k; });
            }
        }
    }
};

// (output's display of a coefficient: the word's signed value)
EvmInt signed_of(Value v) { return EvmInt(v).to_signed(); }

// e's terms: an ADD's (the constant placed after them), else e as one;
// nullopt past the limits
std::optional<Poly> poly_of(Value e)
{
    const Value one[] = {e};
    const std::span<const Value> ts = e.is(Op::ADD) ? e.args() : std::span<const Value>(one);
    if (ts.empty() || ts.size() > kMaxTerms)
        return std::nullopt;
    const bool has_const = ts.size() > 1 && ts[0].is_int();
    const u32 terms = u32(ts.size()) - (has_const ? 1 : 0);
    Poly p;
    for (u32 i = 0; i < ts.size(); ++i) {
        const Value t = ts[i];
        Mono m;
        m.k = EvmInt(1);
        m.pos = has_const ? (i == 0 ? terms : i - 1) : i;
        if (t.is_int()) {
            if (i != 0)
                return std::nullopt;
            m.k = signed_of(t);
        } else if (t.is(Op::MUL) && t.size() >= 2) {
            u32 j = 0;
            if (t[0].is_int()) {
                m.k = signed_of(t[0]);
                j = 1;
            }
            if (t.size() - j > kMaxFactors)
                return std::nullopt;
            for (; j < t.size(); ++j) {
                if (t[j].is_int())
                    return std::nullopt;
                m.fs.push_back(t[j]);
            }
        } else {
            m.fs.push_back(t);
        }
        if (m.k.is_zero())
            return std::nullopt;
        p.push_back(std::move(m));
    }
    return p;
}

}  // namespace

std::optional<Factored> factor_sum(Value e)
{
    if (!e.is(Op::ADD) || e.size() < 2)
        return std::nullopt;
    auto p = poly_of(e);
    if (!p)
        return std::nullopt;
    // (only the sums some terms of which share a factor or a constant)
    Planner pl;
    (void)pl.build(std::move(*p), 0);
    if (!pl.changed)
        return std::nullopt;
    pl.turn_signs();
    return std::move(pl.out);
}

}  // namespace pan::alg
