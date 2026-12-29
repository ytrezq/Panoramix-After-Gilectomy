// Round 12: what the loops of a number of turns read of a fixed array - `i = 0;
// while True: .. stor[4 + i] ..; if i + 1 != 5: i = i + 1, continue; break`,
// the copy of a string's slots: five words from the slot 4 on. The index is
// checked as well as by a comparison before the access: `stor4 is uint256[5]`,
// not an array of a length nobody knows.
#include <algorithm>

#include "core/budget.hpp"
#include "core/evmint.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

// What a test that holds says of v where v + 1 is made of it: v + 1 < n by
// itself (alone), or where v < n already - v isn't n - 1.
struct Kept {
    EvmInt n;
    bool alone = false;
};

// c where x is v + c
std::optional<EvmInt> past(Value x, Value v) {
    const Lin l = linear(x);
    if (l.index == v && l.stride == EvmInt(1)) return l.c;
    return std::nullopt;
}

std::optional<Kept> kept(Value cond, bool holds, Value v) {
    for (; cond.is(Op::ISZERO, 1); holds = !holds) cond = cond[0];
    // (v + c isn't m, v + c < m)
    auto said = [&](Value x, const EvmInt& m, bool alone) -> std::optional<Kept> {
        const auto c = past(x, v);
        if (!c) return std::nullopt;
        return Kept{m - *c + EvmInt(1), alone};
    };
    if (cond.is(Op::EQ, 2)) {
        if (holds) return std::nullopt;
        if (cond[1].is_int()) return said(cond[0], EvmInt(cond[1]), false);
        if (cond[0].is_int()) return said(cond[1], EvmInt(cond[0]), false);
        return std::nullopt;
    }
    const bool less = cond.is(Op::LT, 2) || cond.is(Op::LE, 2);
    if (less || cond.is(Op::GT, 2) || cond.is(Op::GE, 2)) {
        const bool strict = cond.is(Op::LT, 2) || cond.is(Op::GT, 2);
        // (a comparison that fails is the other one, strict where it wasn't)
        const usize low = less == holds ? 0 : 1;
        if (!cond[1 - low].is_int()) return std::nullopt;
        return said(cond[low], EvmInt(cond[1 - low]) + EvmInt(strict == holds ? 0 : 1), true);
    }
    return holds ? said(cond, EvmInt(0), false) : std::nullopt;  // (a number that isn't 0)
}

// How the turns of a loop step a variable of it: v + 1 at each CONTINUE that
// sets it, and nothing else in its body does.
class Stepped {
public:
    Stepped(Value loop, Value v) : label_(loop[2]), v_(v) {
        tests_.emplace_back(loop[0], true);
        found_ = find(loop[1]);
    }
    explicit operator bool() const noexcept { return found_; }

    // the least n with v < n at every head of the loop: its first value is,
    // and every step keeps it
    std::optional<EvmInt> bound(const EvmInt& first) const {
        std::optional<EvmInt> best;
        for (const auto& says : said_)
            for (const Kept& k : says) {
                if (!(first < k.n) || (best && !(k.n < *best))) continue;
                const bool all = std::ranges::all_of(said_, [&](const std::vector<Kept>& at) {
                    return std::ranges::any_of(at, [&](const Kept& o) { return o.n == k.n || (o.alone && o.n < k.n); });
                });
                if (all) best = k.n;
            }
        return best;
    }

private:
    bool find(Value lines) {
        check_stack();
        for (Value l : lines.args()) {
            poll();
            if (l.is(Op::SETVAR, 2)) {
                if (l[0] == v_) return false;
            } else if (l.is(Op::IF, 3)) {
                for (usize k = 1; k <= 2; ++k) {
                    tests_.emplace_back(l[0], k == 1);
                    const bool ok = !l[k].is_list() || find(l[k]);
                    tests_.pop_back();
                    if (!ok) return false;
                }
            } else if (l.is(Op::CONTINUE, 2) && l[0] == label_) {
                const Value sets = l[1];
                for (Value s : sets.args()) {
                    if (!s.is(Op::SETVAR, 2) || s[0] != v_ || s[1] == v_) continue;
                    if (const auto c = past(s[1], v_); !c || *c != EvmInt(1)) return false;
                    std::vector<Kept> says;
                    for (const auto& [cond, holds] : tests_)
                        if (const auto k = kept(cond, holds, v_)) says.push_back(*k);
                    said_.push_back(std::move(says));
                }
            } else if (l.is_expr()) {  // (another loop, what a jump sets)
                for (Value a : l.args())
                    if (a.is_list() && !find(a)) return false;
            }
        }
        return true;
    }

    Value label_, v_;
    bool found_ = false;
    std::vector<std::pair<Value, bool>> tests_;  // of the path from the body's start
    std::vector<std::vector<Kept>> said_;        // at each step, what they say
};

}  // namespace

void Turns::lines(Value trace) {
    check_stack();
    for (Value l : trace.args()) {
        poll();
        if (l.is(Op::STORE, 4)) note(Access{l[0], l[1], l[2]}, false);
        if (!l.is(Op::WHILE, 4)) {
            if (l.is_expr() && !l.is(Op::ASM))
                for (Value a : l.args()) a.is_trace() ? lines(a) : exps(a);
            continue;
        }
        const Value starts = l[3];
        exps(starts);  // (what its variables start with: read before it)
        const usize outer = here_.size();
        std::vector<std::pair<Value, u64>> body;
        auto add = [](std::vector<std::pair<Value, u64>>& to, Value v, const EvmInt& n) {
            if (n.sign() > 0 && n < EvmInt::pow2(32)) to.emplace_back(v, u64(n.to_i64()));
        };
        for (Value s : starts.args()) {
            if (!s.is(Op::SETVAR, 2)) continue;
            const Stepped steps(l, s[0]);
            if (!steps) continue;
            std::optional<EvmInt> head;
            if (s[1].is_int() && EvmInt(s[1]).sign() >= 0) head = steps.bound(EvmInt(s[1]));
            if (head) add(here_, s[0], *head);
            // (in the body its test holds too)
            const auto test = kept(l[0], true, s[0]);
            if (test && (test->alone || (head && *head == test->n))) add(body, s[0], test->n - EvmInt(1));
        }
        exps(l[0]);
        here_.insert(here_.end(), body.begin(), body.end());
        lines(l[1]);
        here_.resize(outer);
    }
}

void Turns::exps(Value v) {
    Memo<Value, u8> seen;
    exp(v, seen);
}

void Turns::exp(Value v, Memo<Value, u8>& seen) {
    check_stack();
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_STORAGE) || v.is(Op::ASM) || !seen.add(v)) return;
    if (v.is(Op::STORAGE, 3)) note(Access{v[0], v[1], v[2]}, false);
    else if (v.is(Op::STORAGE_RANGE, 2)) note(Access{Value::small(256), Value::small(0), v[0]}, true);
    for (Value c : v.children()) exp(c, seen);
}

void Turns::note(const Access& a, bool range) {
    std::vector<std::pair<Value, u64>> now;  // each variable once, by its least bound
    if (!range)
        for (const auto& [v, n] : here_) {
            const auto it = std::ranges::find(now, v, &std::pair<Value, u64>::first);
            if (it == now.end()) now.emplace_back(v, n);
            else it->second = std::min(it->second, n);
        }
    bool first = false;
    u32& k = map_.slot(a.key(), &first);
    if (first) {
        seen_.push_back(std::move(now));
        k = u32(seen_.size());
        return;
    }
    std::erase_if(seen_[k - 1], [&](std::pair<Value, u64>& was) {
        const auto it = std::ranges::find(now, was.first, &std::pair<Value, u64>::first);
        if (it == now.end()) return true;
        was.second = std::max(was.second, it->second);
        return false;
    });
}

std::optional<u64> Turns::below(const Access& a, Value v) const {
    if (const u32* k = map_.find(a.key()))
        for (const auto& [x, n] : seen_[*k - 1])
            if (x == v) return n;
    return std::nullopt;
}

}  // namespace pan::storage::detail
