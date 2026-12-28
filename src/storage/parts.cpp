// The words of packed slots held in variables, split (parts.hpp).
#include "storage/parts.hpp"

#include <algorithm>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/masks.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "simplify/effects.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

constexpr usize kMost = 8;  // the variables one word is split in, at most

// the bits [off, off + size) of a slot, a value that reads them; slot NIL:
// another value
struct Read {
    Value slot;
    i64 off = 0, size = 0;
};
Read read_of(Value v) {
    if (!v.is(Op::STORAGE, 3) || !v[0].is_small() || !v[1].is_small()) return {};
    const i64 size = v[0].small_val(), off = v[1].small_val();
    if (size <= 0 || off < 0 || off + size > 256) return {};
    return Read{v[2], off, size};
}

// the bits [off, end) a constant mask has, from its first to its last
Range span_of(const Word256& m) {
    i64 off = 256, end = 0;
    for (i64 i = 0; i < 256; ++i)
        if (m.limb[usize(i / 64)] >> (i % 64) & 1) {
            off = std::min(off, i);
            end = i + 1;
        }
    return Range{off, end};
}

class Split {
public:
    Split(Value trace, const Regroup& rg, u32& next) : rg_(rg) {
        collect(trace);
        for (Var& v : vars_) decide(v, next);
    }
    bool any() const noexcept {
        return std::any_of(vars_.begin(), vars_.end(), [](const Var& v) { return !v.parts.empty(); });
    }
    Value rewrite(Value v) {
        check_stack();
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || v.is(Op::ASM)) return v;
        if (const Value* m = memo_.find(v)) return *m;
        poll();
        Value r = use(v);
        if (r.nil()) {
            const bool tests = v.is(Op::ISZERO, 1) || v.is(Op::BOOL, 1) || v.is(Op::IF, 3) || v.is(Op::WHILE, 4);
            SmallVec<Value, 16> ops;
            bool changed = false;
            for (Value c : v.args()) {
                if (const Var* x = v.is_trace() && c.is(Op::SETVAR, 2) ? split(c[0]) : nullptr) {
                    // (a line for each of its fields)
                    for (const Part& p : x->parts) {
                        const i64 size = p.of.end - p.of.off, off = p.of.off;
                        const Read of = read_of(c[1]);
                        const Value l = mk(Op::SETVAR, p.name, of.slot.nil() ? alg::mask(size, off, -off, c[1])
                                                                             : mk(Op::STORAGE, small(size), small(of.off + off), rewrite(of.slot)));
                        cx().pcs.inherit(l, c);
                        ops.push_back(l);
                    }
                    changed = true;
                    continue;
                }
                // (a field zero or not where it is in its word: it, zero or not)
                const Var* x = tests && ops.empty() && c.is(Op::MASK_SHL, 4) ? split(c[3]) : nullptr;
                const Part* whole = x ? part(*x, *taken(c)) : nullptr;
                const Value n = whole && taken(c)->second == whole->of ? whole->name : rewrite(c);
                changed |= n != c;
                ops.push_back(n);
            }
            r = !changed                 ? v
                : v.is_trace()           ? mk_trace(ops.span())
                : v.is_list()            ? mk_list(ops.span())
                : v.is(Op::MASK_SHL, 4)  ? alg::mask(ops[0], ops[1], ops[2], ops[3])
                : v.is(Op::SIGNEXTEND, 2) ? alg::signextend(ops[0], ops[1])
                                         : mk_like(v, ops.span());
        }
        if (r != v && v.is_expr() && info(v.op()).sort == Sort::Line) cx().pcs.inherit(r, v);
        memo_.put(v, r);
        return r;
    }

private:
    struct Part {
        Range of;  // the bits of the variable it is
        Value name;
    };
    struct Var {
        Value name;
        std::vector<Value> values;
        std::vector<Range> uses;
        bool other = false;       // a use of all of it, a value that isn't ours
        std::vector<Part> parts;  // (decided: empty, it stays)
    };
    Var& var(Value name) {
        bool ins = false;
        u32& k = index_.slot(name, &ins);
        if (ins) {
            vars_.push_back(Var{name, {}, {}, false, {}});
            k = u32(vars_.size());
        }
        return vars_[k - 1];
    }
    const Var* split(Value name) const {
        const u32* k = name.is_name(NameKind::TMP) ? index_.find(name) : nullptr;
        return k && !vars_[*k - 1].parts.empty() ? &vars_[*k - 1] : nullptr;
    }
    // the bits of a variable an operation takes: a mask of it, its bits
    // and-ed with a constant, its high ones as a signed number
    static std::optional<std::pair<Value, Range>> taken(Value v) {
        if (v.is(Op::MASK_SHL, 4) && v[3].is_name(NameKind::TMP) && v[0].is_small() && v[1].is_small() && v[2].is_small()) {
            const i64 size = v[0].small_val(), off = v[1].small_val();
            if (size > 0 && off >= 0 && off + size <= 256) return std::pair{v[3], Range{off, off + size}};
        } else if (const auto [x, m] = and_constant(v); x.is_name(NameKind::TMP)) {
            const Range r = span_of(m);
            if (r.off < r.end) return std::pair{x, r};
        } else if (v.is(Op::SAR, 2) && v[0].is_small() && v[1].is_name(NameKind::TMP)) {
            const i64 k = v[0].small_val();
            if (k > 0 && k < 256 && k % 8 == 0) return std::pair{v[1], Range{k, 256}};
        }
        return std::nullopt;
    }
    void collect(Value v) {
        check_stack();
        if (v.is_name(NameKind::TMP)) {
            var(v).other = true;
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || v.is(Op::ASM) || !seen_.add(v)) return;
        poll();
        if (const auto t = taken(v)) {
            var(t->first).uses.push_back(t->second);
            return;
        }
        for (Value c : v.args()) {
            if (v.is_trace() && c.is(Op::SETVAR, 2) && c[0].is_name(NameKind::TMP)) {
                Var& x = var(c[0]);
                if (std::find(x.values.begin(), x.values.end(), c[1]) == x.values.end()) x.values.push_back(c[1]);
                collect(c[1]);
                continue;
            }
            // (one of a loop's, a call's result: set where no line is)
            collect(c);
        }
    }
    void decide(Var& v, u32& next) {
        if (v.other || v.uses.empty()) return;
        // (each value the word of a slot of the same variables - or the same
        // bits of it, `stor[0] >> 208` -, or a number)
        std::span<const Range> of;
        Read bits;
        for (Value x : v.values) {
            if (x.is_int()) continue;
            // (set from itself, `_5 = stor[address(_5)]`: its first line would change what the next reads)
            if (const Value reads = simplify::summary(x).var_reads; !reads.nil() && std::ranges::count(reads.args(), v.name)) return;
            const Read r = read_of(x);
            const std::span<const Range> rs = r.slot.nil() ? std::span<const Range>() : rg_.variables(Access{small(r.size), small(r.off), r.slot});
            if (rs.empty() || (!of.empty() && (r.off != bits.off || r.size != bits.size ||
                                               !std::equal(rs.begin(), rs.end(), of.begin(), of.end()))))
                return;
            of = rs;
            bits = r;
        }
        std::vector<Range> parts;
        for (const Range& u : v.uses) {
            // (a variable all of whose bits it has)
            const auto r = std::find_if(of.begin(), of.end(), [&](const Range& f) {
                return f.off >= bits.off && f.end <= bits.off + bits.size && f.off - bits.off <= u.off && u.end <= f.end - bits.off;
            });
            if (r == of.end()) return;
            const Range part{r->off - bits.off, r->end - bits.off};
            if (std::find(parts.begin(), parts.end(), part) == parts.end()) parts.push_back(part);
        }
        // (one variable of the slot already)
        if (parts.size() > kMost || (parts.size() == 1 && parts[0] == Range{0, bits.size})) return;
        std::sort(parts.begin(), parts.end(), [](const Range& a, const Range& b) { return a.off < b.off; });
        for (const Range& r : parts)
            v.parts.push_back(Part{r, v.parts.empty() ? v.name : Value::name(NameKind::TMP, next++)});
    }
    // the variable that has the bits a use takes of a word
    static const Part* part(const Var& x, const std::pair<Value, Range>& use) {
        const Range u = use.second;
        return &*std::find_if(x.parts.begin(), x.parts.end(), [&](const Part& q) { return q.of.off <= u.off && u.end <= q.of.end; });
    }
    // an operation on such a variable, on the one that holds its bits; NIL: none
    Value use(Value v) const {
        const auto t = taken(v);
        const Var* x = t ? split(t->first) : nullptr;
        if (!x) return Value();
        const Range u = t->second;
        const Part& p = *part(*x, *t);
        const i64 at = p.of.off, size = p.of.end - at;
        if (v.is(Op::MASK_SHL)) {
            // (all of it: the variable, below 2^size, times 2^to)
            const i64 to = v[2].small_val() + at;
            if (u == p.of && to >= 0 && to + size <= 256) return to ? alg::mul(EvmInt::pow2(u64(to)).value(), p.name) : p.name;
            return alg::mask(u.end - u.off, u.off - at, to, p.name);
        }
        if (v.is(Op::AND)) {
            const Word256 m = pan::shr(Word256::of(u64(at)), and_constant(v).second);
            return alg::mask(size, 0, at, alg::band(m.to_value(), p.name));
        }
        // (the bits [k, 256), its sign the word's: from k on of the part)
        return alg::signextend(small((256 - u.off) / 8 - 1), alg::mask(256 - u.off, u.off - at, at - u.off, p.name));
    }

    const Regroup& rg_;
    std::vector<Var> vars_;
    Memo<Value, u32> index_;  // a variable -> its index in vars_ + 1
    MemoSet<Value> seen_;
    Memo<Value, Value> memo_;
};

}  // namespace

Value split_words(Value trace, const Regroup& rg, u32& next) {
    if (!trace.is_trace() || !trace.has_flags(F_VAR) || !trace.has_flags(F_STORAGE)) return trace;
    Split s(trace, rg, next);
    return s.any() ? s.rewrite(trace) : trace;
}

}  // namespace pan::storage::detail
