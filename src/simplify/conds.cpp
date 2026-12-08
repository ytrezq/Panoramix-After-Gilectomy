// Conditions: cleanup_conds (ifs and whiles whose condition is decided),
// min_ifs, short_circuits (python simplify.cleanup_conds / truth / min_ifs,
// postprocess.short_circuits / logical; asm conds.s, postprocess.s).
#include <algorithm>

#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "core/context.hpp"
#include "core/intops.hpp"
#include "exec/machine.hpp"
#include "loops/loops.hpp"

namespace pan::simplify {

namespace {

Value small(i64 x) { return Value::small(x); }
bool is_int(Value v, i64 x) { return v.is_small() && v.small_val() == x; }

std::optional<Value> negated(Value x) {
    if (x.is(Op::MUL, 2) && is_int(x[0], -1)) return x[1];
    return std::nullopt;
}

// c + x == 0 as a comparison
Value equals(Value x, Value c) {
    if (auto y = negated(x)) return alg::cmp(Op::EQ, *y, alg::word_int(c));
    return alg::cmp(Op::EQ, x, alg::word_int(int_neg(c)));
}

// a - b (one negated term, no constant): a == b is when it's 0
std::optional<Value> difference_eq(Value e) {
    if (!e.is(Op::ADD) || e.size() < 2) return std::nullopt;
    i64 neg = -1;
    for (u32 i = 0; i < e.size(); ++i) {
        if (e[i].is_int()) return std::nullopt;
        if (negated(e[i])) {
            if (neg >= 0) return std::nullopt;
            neg = i;
        }
    }
    if (neg < 0) return std::nullopt;
    SmallVec<Value, 8> others;
    for (u32 i = 0; i < e.size(); ++i)
        if (i64(i) != neg) others.push_back(e[i]);
    return alg::cmp(Op::EQ, alg::add(others.span()), *negated(e[u32(neg)]));
}

// The bytes of a hash's part that is a constant - a byte string, a number
// in n bytes (its low n bytes) - as the trace machine reads them
// (storage/check.cpp const_bytes); false for any other
bool const_part(Value e, std::vector<u8>& out) {
    if (e.is_bytes()) {
        const auto b = e.bytes();
        out.insert(out.end(), b.begin(), b.end());
        return true;
    }
    if (!e.is(Op::SIZED, 2) || !e[0].is_small() || e[0].small_val() < 0 || e[0].small_val() > 32) return false;
    const usize n = usize(e[0].small_val());
    const Value x = e[1];
    if (x.is_int()) {
        if (alg::word_int(x) != x) return false;
        u8 w[32];
        alg::word_of(x).to_be(w);
        out.insert(out.end(), w + (32 - n), w + 32);
        return true;
    }
    if (x.is_bytes()) {
        const auto b = x.bytes();
        if (b.size() >= n) {
            out.insert(out.end(), b.end() - isize(n), b.end());
        } else {
            out.insert(out.end(), n - b.size(), u8(0));
            out.insert(out.end(), b.begin(), b.end());
        }
        return true;
    }
    return false;
}

// e with each hash of constant bytes its keccak, the word the EVM computes
// (`sha3('ondo.issuer.storage')`: a string the code hashes); any: whether
// there was one. A condition of such hashes and numbers is decided by
// their values - the checked `h - 1` of the hash of a string, whose test
// `h - 1 > h` is h == 0, never fails.
Value hashes_valued(Value e, Memo<Value, Value>& memo, bool& any) {
    if (!e.is_expr()) return e;
    if (const Value* r = memo.find(e)) return *r;
    check_stack();
    Value r = e;
    if (e.is(Op::SHA3)) {
        std::vector<u8> buf;
        bool constant = true;
        auto add = [&](auto&& self, std::span<const Value> xs) -> void {
            for (Value x : xs) {
                if (!constant) return;
                if (x.is(Op::DATA)) {
                    // (its elements one after the other: no ARR, which the
                    // machine encodes as the ABI does)
                    self(self, x.args());
                    continue;
                }
                if (x.is(Op::ARR) || !const_part(x, buf)) constant = false;
            }
        };
        add(add, e.args());
        if (constant) {
            r = exec::keccak256(buf).to_value();
            any = true;
        }
    } else if (!e.is(Op::STORAGE) && !e.is(Op::MEM)) {
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            const Value b = hashes_valued(a, memo, any);
            changed |= b != a;
            args.push_back(b);
        }
        if (changed) r = alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like(e, args.span());
    }
    memo.put(e, r);
    return r;
}

// python truth: a simpler condition that holds when cond isn't 0
Value truth(Value cond) {
    for (int k = 0; k < 16; ++k) {
        if (auto y = same_truth_factor(cond)) {
            cond = *y;
            continue;
        }
        break;
    }
    if (cond.is(Op::ADD, 2) && cond[0].is_int()) return alg::iszero(equals(cond[1], cond[0]));
    if (auto eq = difference_eq(cond)) return alg::iszero(*eq);
    if (cond.is(Op::XOR, 2)) return alg::iszero(alg::cmp(Op::EQ, cond[0], cond[1]));
    return alg::truth(cond);
}

// a LIST of simultaneous SETVARs as lines one after the other, when that's
// the same: no value reads a variable one before it set; nullopt otherwise
std::optional<SmallVec<Value, 8>> sequential(Value setvars) {
    SmallVec<Value, 8> out;
    if (!setvars.is_list()) return out;
    for (u32 i = 0; i < setvars.size(); ++i) {
        Value s = setvars[i];
        if (!s.is(Op::SETVAR, 2)) return std::nullopt;
        for (u32 j = 0; j < i; ++j) {
            const EffectSummary& vs = summary(s[1]);
            if (!(vs.reads & S_VARS)) continue;
            if (vs.reads_any & S_VARS) return std::nullopt;
            if (!vs.var_reads.nil())
                for (Value x : vs.var_reads.args())
                    if (x == setvars[j][0]) return std::nullopt;
        }
        out.push_back(s);
    }
    return out;
}

// a STORAGE(size, off, slot) node whose bits the facts may know: its size
// and offset small (a field of a slot, bits [off, off + size))
bool storage_field(Value v) {
    return v.is(Op::STORAGE, 3) && v[0].is_small() && v[1].is_small() && v[1].small_val() >= 0 &&
           v[0].small_val() > 0 && v[0].small_val() + v[1].small_val() <= 256;
}

// The conditions known to hold where a line is (the enclosing ifs' and
// whiles', the checks passed - python's cleanup_conds decided its ifs by
// constants alone): lot 3's facts, each condition dropped where a line may
// change what it reads (effects.hpp), so that every fact holds at the point
// of the question. (What a line writes in memory is decided with the floors
// that hold there - simplify/floor.hpp, carried along as the memory pass
// carries them.)
//
// Besides the conditions, what the lines make known (learned): a variable
// set to a value whose truth the facts decide is that true or false (`v =
// e`, e known to be 0: v is 0); a field of a slot written with a value that
// the write doesn't change (nor its slot) holds that value - EQ(STORAGE(size,
// off, slot), value), the reads of bits within it read through it when a
// condition is decided (`uint16(stor0) = 257`: stor0's bits 8..15 are 1).
// Where an if's branches meet: what holds where each that goes on ends - one
// that ends left out; both going on, the facts of either the other's facts
// decide too (the branch's condition in one, a write that makes it true in
// the other). And a line's expressions with what the facts decide in them:
// a comparison decided its value, an expression known to be 0 the 0 (`if x
// >= 3: revert ...` before it: x > 2 is 0).
class Conds {
public:
    explicit Conds(alg::Facts floors) : fl_(floors) {}

    Value trace(Value t) {
        if (!t.is_list()) return t;
        check_stack();
        SmallVec<Value, 32> res;
        bool changed = false;
        const u32 n = t.size();
        for (u32 i = 0; i < n; ++i) {
            poll();
            // what follows a line every path of which ends never runs: a
            // branch decided here (its lines in the if's place), or an if
            // whose branches both end once simplified, leaves the lines
            // after it - the VM's join of its paths - with nothing reaching
            // them (and the variables they read set on no path): dropped
            if (!res.empty() && ends(res.back())) {
                changed = true;
                break;
            }
            Value line = t[i];
            if (line.is(Op::LABEL, 2)) {
                // a loop's head: what the lines after it change, forgotten
                EffectSummary rest = summary(line);
                for (u32 j = i + 1; j < n; ++j) rest = combine(rest, summary(t[j]), true);
                fl_ = fl_.without_floors();
                forget(rest);
                res.push_back(line);
                continue;
            }
            if (line.is(Op::WHILE, 4)) {
                // (at its head, for every iteration, and after it: what the
                // paths that go on change - an iteration that reverts never
                // gets back -, with the floors none of them changes)
                const EffectSummary& ls = loops::summary(line).cont_effects;
                const alg::Facts in = floor_loop_inside(fl_, line);
                fl_ = floor_loop(fl_, line);
                forget(ls, in);
                Tri ev = kept_read(line[0]) ? Tri::None : decide(line[0]);
                // the body: where the condition holds (and what the loop doesn't change)
                const Saved saved = save();
                assume(line[0]);
                Value path = trace(line[1]);
                restore(saved);
                if (ev == Tri::True && !line[0].is(Op::BOOL, 1)) {
                    res.push_back(mk(Op::WHILE, mk(Op::BOOL, small(1)), path, line[2], line[3]));
                    changed = true;
                    continue;
                }
                if (ev == Tri::False) {
                    // the loop never runs: but what it sets its variables to first
                    if (auto sv = sequential(line[3])) {
                        for (Value x : *sv) res.push_back(x);
                        changed = true;
                        continue;
                    }
                }
                Value r = path == line[1] ? line : mk(Op::WHILE, line[0], path, line[2], line[3]);
                if (r != line) {
                    changed = true;
                    cx().pcs.inherit(r, line);
                }
                res.push_back(r);
                continue;
            }
            if (line.is(Op::IF, 3)) {
                Value cond = truth(line[0]);
                // (a condition whose memory read must stay: the if too)
                const bool keep = kept_read(line[0]);
                Tri ev = keep ? Tri::None : decide(cond);
                if (ev == Tri::True || ev == Tri::False) {
                    // the branch it takes, in its place (its lines walked here)
                    Value b = trace(ev == Tri::True ? line[1] : line[2]);
                    for (Value l : b.args()) res.push_back(l);
                    changed = true;
                    // (what follows: after it, as if its lines were here - they were walked)
                    continue;
                }
                const Saved saved = save();
                assume(cond);
                Value tt = trace(line[1]);
                const Saved end_t = save();
                const alg::Facts fl_t = fl_;
                restore(saved);
                assume(alg::iszero(cond));
                Value ee = trace(line[2]);
                const Saved end_e = save();
                const alg::Facts fl_e = fl_;
                restore(saved);
                const bool t_ends = ends(tt), e_ends = ends(ee);
                // what follows runs after the branches that go on: what holds
                // where they end (each walked forgot what its lines change)
                if (t_ends && !e_ends)
                    take(end_e);
                else if (e_ends && !t_ends)
                    take(end_t);
                else if (!t_ends && !e_ends)
                    join(end_t, end_e);
                // the floors after it: the branch's that goes on, or both's
                if (t_ends && !e_ends)
                    fl_ = fl_e;
                else if (e_ends && !t_ends)
                    fl_ = fl_t;
                else if (!t_ends && !e_ends)
                    fl_ = floor_join(fl_, fl_, fl_t, fl_e);
                if (tt.size() == 0 && ee.size() == 0 && !keep) {
                    // (once the branches of a merged if are simplified)
                    changed = true;
                    continue;
                }
                if (tt == ee && !keep) {
                    // whatever the condition
                    for (Value l : tt.args()) res.push_back(l);
                    changed = true;
                    continue;
                }
                Value r;
                if (tt.size() == 0)
                    r = mk(Op::IF, alg::iszero(cond), ee, tt);
                else
                    r = mk(Op::IF, cond, tt, ee);
                if (r != line) {
                    changed = true;
                    cx().pcs.inherit(r, line);
                }
                res.push_back(r);
                continue;
            }
            if (const Value d = decide_exprs(line); d != line) {
                cx().pcs.inherit(d, line);
                line = d;
                changed = true;
            }
            // (a value's truth as the facts before the line have it)
            const Tri set = line.is(Op::SETVAR, 2) && line[0].is_name() ? eval(line[1]) : Tri::None;
            forget(summary(line), floors_through(fl_, line));
            fl_ = floor_transfer(fl_, line);
            learn_from(line, set);
            res.push_back(line);
        }
        return changed ? mk_trace(res.span()) : t;
    }

private:
    // where msize is read, a condition's read of memory may move it: the
    // condition stays evaluated where it was
    static bool kept_read(Value cond) { return run_flags().msize && cond.has_flags(F_MEM); }
    Tri decide(Value cond) {
        Tri t = eval(cond);
        return t == Tri::True || t == Tri::False ? t : Tri::None;
    }
    // (at most this many: past them, the oldest of those after the first
    // kPinned go, kDrop at once - fewer facts are as sound; the first stay,
    // what a function checked on entry, and the newest, what the lines near
    // decide by; 4000 nested ifs stay linear)
    static constexpr usize kMaxKnown = 64;
    static constexpr usize kPinned = 48;
    // (and these learned from the lines, the oldest going: they don't take
    // the conditions' places)
    static constexpr usize kMaxLearned = 32;
    static constexpr usize kDrop = 8;
    struct Saved {
        SmallVec<Value, 16> known, learned;
        alg::Facts facts, floors;
    };
    Saved save() const { return Saved{known_, learned_, facts_, fl_}; }
    void restore(const Saved& s) {
        known_ = s.known;
        learned_ = s.learned;
        facts_ = s.facts;
        fl_ = s.floors;
    }
    void assume(Value cond) {
        if (cond.is_int()) return;
        known_.push_back(cond);
        if (known_.size() <= kMaxKnown) {
            facts_ = facts_.with_cond(cond);
            return;
        }
        drop_from(known_, kPinned);
        rebuild();
    }
    void learn(Value cond) {
        if (cond.is_int() || std::find(learned_.begin(), learned_.end(), cond) != learned_.end()) return;
        learned_.push_back(cond);
        if (learned_.size() <= kMaxLearned) {
            facts_ = facts_.with_cond(cond);
            return;
        }
        drop_from(learned_, 0);
        rebuild();
    }
    // the kDrop facts from index `at` dropped (the oldest past it)
    static void drop_from(SmallVec<Value, 16>& l, usize at) {
        if (at >= l.size()) return;
        const usize k = std::min(kDrop, l.size() - at);
        std::copy(l.begin() + at + k, l.end(), l.begin() + at);
        for (usize i = 0; i < k; ++i) l.pop_back();
    }
    void rebuild() {
        facts_ = alg::Facts();
        for (Value c : known_) facts_ = facts_.with_cond(c);
        for (Value c : learned_) facts_ = facts_.with_cond(c);
    }
    // (floors: those that hold where s's writes are - floors_through)
    void forget(const EffectSummary& s, const alg::Facts& floors = alg::Facts{}) {
        if (!s.writes || (known_.empty() && learned_.empty())) return;
        SmallVec<Value, 16> kept, kept_learned;
        for (Value c : known_)
            if (!changes(s, summary(c), &floors)) kept.push_back(c);
        for (Value c : learned_)
            if (!changes(s, summary(c), &floors)) kept_learned.push_back(c);
        if (kept.size() == known_.size() && kept_learned.size() == learned_.size()) return;
        known_ = kept;
        learned_ = kept_learned;
        rebuild();
    }

    // ---- what the lines make known ----

    // After a line: a variable set to a value whose truth was known (set:
    // that truth, the facts before the line deciding it) is that true or 0
    // (an int: that int); a field of a slot written with a value neither the
    // write changes nor its slot holds that value (its bits: a value wider
    // than the field is cut as the write cuts it).
    void learn_from(Value line, Tri set) {
        if (line.is(Op::SETVAR, 2) && line[0].is_name()) {
            const Value v = line[0], e = line[1];
            if (e.is_int() && !alg::word_of(e).is_zero()) {
                learn(v);
                learn(mk(Op::EQ, v, e));
            } else if (e.is_int()) {
                learn(alg::iszero(v));
            } else if (set == Tri::True)
                learn(v);
            else if (set == Tri::False)
                learn(alg::iszero(v));
            return;
        }
        if (line.is(Op::STORE, 4)) {
            const Value read = mk(Op::STORAGE, line[0], line[1], line[2]);
            if (!storage_field(read) || affects(line, line[3]) || affects(line, line[2])) return;
            const i64 size = line[0].small_val();
            const Value v = size >= 256 ? line[3] : alg::mask(size, 0, 0, line[3]);
            learn(mk(Op::EQ, read, v));
        }
    }

    // e with the reads of the fields the learned writes know (EQ(STORAGE(size,
    // off, slot), v)) made their bits of v: a read of bits within a field
    // written (the same slot), moved down to bit 0 as the read moves them
    Value through_stores(Value e, const SmallVec<Value, 16>& learned) const {
        SmallVec<Value, 4> stores;
        for (Value f : learned)
            if (f.is(Op::EQ, 2) && storage_field(f[0])) stores.push_back(f);
        if (stores.empty() || !e.has_flags(F_STORAGE)) return e;
        Memo<Value, Value> memo;
        return through_rec(e, stores, memo);
    }
    static Value through_rec(Value e, const SmallVec<Value, 4>& stores, Memo<Value, Value>& memo) {
        if (!e.is_expr() || !e.has_flags(F_STORAGE)) return e;
        if (storage_field(e)) {
            const i64 size = e[0].small_val(), off = e[1].small_val();
            for (Value f : stores) {
                const Value w = f[0];
                const i64 wsize = w[0].small_val(), woff = w[1].small_val();
                if (w[2] == e[2] && woff <= off && off + size <= woff + wsize)
                    return alg::mask(size, off - woff, -(off - woff), f[1]);
            }
            return e;
        }
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : e.args()) {
            Value b = through_rec(a, stores, memo);
            changed |= b != a;
            args.push_back(b);
        }
        const Value r = !changed ? e : alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like(e, args.span());
        memo.put(e, r);
        return r;
    }

    // whether e holds where the facts are (those of s), the reads of the
    // fields they know read through them
    Tri eval_with(Value e, const SmallVec<Value, 16>& learned, const alg::Facts& facts) const {
        const Value x = through_stores(e, learned);
        const alg::Facts* f = facts.empty() ? nullptr : &facts;
        const Tri t = alg::eval_bool(x, f);
        if (t != Tri::None) return t;
        if (x.is_expr() && x.has_flags(F_VOLATILE) == false) {
            // (the hashes of constant bytes by their values)
            Memo<Value, Value> memo;
            bool any = false;
            const Value y = hashes_valued(x, memo, any);
            if (any) {
                const Tri u = alg::eval_bool(y, f);
                if (u != Tri::None) return u;
            }
        }
        if (!f) return t;
        if (const Value d = difference_form(x); !d.nil()) return alg::eval_bool(d, f);
        return Tri::None;
    }
    // s > t (t < s) is (t - s) > t, for every two words (s > t: t - s wraps to
    // 2^256 - (s - t), past t; else it is t - s, at most t) - the form to ask
    // where t - s is the simpler: a checked subtraction's test a - b > a is b
    // > a, which `require b <= a` before it decides. NIL: not such a
    // comparison (under BOOL / ISZERO, as their truth).
    static Value difference_form(Value c) {
        bool neg = false;
        while (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1)) {
            neg ^= c.is(Op::ISZERO);
            c = c[0];
        }
        Value s, t;
        if (c.is(Op::GT, 2)) s = c[0], t = c[1];
        else if (c.is(Op::LT, 2)) s = c[1], t = c[0];
        else return Value();
        if (!s.is(Op::ADD)) return Value();
        const Value d = alg::sub(t, s);
        if (exp_size(d, 64) >= exp_size(s, 64)) return Value();
        const Value r = alg::cmp(Op::GT, d, t);
        return neg ? alg::iszero(r) : r;
    }
    Tri eval(Value e) const { return eval_with(e, learned_, facts_); }

    // ---- where an if's branches meet ----

    void take(const Saved& s) {
        known_ = s.known;
        learned_ = s.learned;
        facts_ = s.facts;
    }
    static bool has(const SmallVec<Value, 16>& l, Value f) { return std::find(l.begin(), l.end(), f) != l.end(); }
    // what holds where both branches end: a fact of one that the other has,
    // or that its facts decide
    void join(const Saved& t, const Saved& e) {
        auto holds_at = [&](const Saved& s, Value f) {
            return has(s.known, f) || has(s.learned, f) || eval_with(f, s.learned, s.facts) == Tri::True;
        };
        SmallVec<Value, 16> known, learned;
        for (Value f : t.known)
            if (known.size() < kMaxKnown && holds_at(e, f)) known.push_back(f);
        for (Value f : t.learned)
            if (learned.size() < kMaxLearned && holds_at(e, f)) learned.push_back(f);
        for (Value f : e.known)
            if (known.size() < kMaxKnown && !has(known, f) && !has(learned, f) && holds_at(t, f)) known.push_back(f);
        for (Value f : e.learned)
            if (learned.size() < kMaxLearned && !has(known, f) && !has(learned, f) && holds_at(t, f))
                learned.push_back(f);
        known_ = known;
        learned_ = learned;
        rebuild();
    }

    // ---- what the facts decide in a line's expressions ----

    // A plain line (not an if, a loop, their parts) with the truth values
    // in its expressions (a comparison, a not...) the facts decide made their
    // 0 or 1. The facts hold where the line is, its expressions read before
    // it writes. Not within a read of memory or a place of it (a range): an
    // address keeps its form, the memory pass matches reads and writes by it
    // (and where msize is read, a truth value that reads memory stays).
    Value decide_exprs(Value line) {
        if (facts_.empty() || !line.is_expr()) return line;
        switch (line.op()) {
            case Op::IF:
            case Op::WHILE:
            case Op::MERGED_IF:
            case Op::LOOP_PATH:
            case Op::LABEL:
            case Op::CONTINUE:
            case Op::GOTO:
                return line;
            default:
                break;
        }
        // what the facts are about: only the parts that read one of those can
        // be decided otherwise than the simplification of expressions does
        SmallVec<Value, 16> atoms;
        auto atoms_of = [&](Value f) {
            Value c = f;
            while (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1)) c = c[0];
            atoms.push_back(c);
            if (c.is_expr() && (alg::is_bool(c) || c.is(Op::EQ, 2)))
                for (Value a : c.args())
                    if (!a.is_int()) atoms.push_back(a);
        };
        for (Value f : known_) atoms_of(f);
        for (Value f : learned_) atoms_of(f);
        Memo<Value, u8> about;
        Memo<Value, Value> memo;
        u32 budget = kMaxDecided;
        return map_line_exprs(line, [&](Value e, Pos pos) {
            const Value d = decided_in(e, atoms, about, memo, budget);
            return d == e ? e : simplify_at(d, pos);
        });
    }
    // (the parts of a line asked about at most: past them, the rest as it is)
    static constexpr u32 kMaxDecided = 256;
    // whether e reads one of the atoms (a field of a slot a learned write
    // knows: its slot)
    bool reads_atom(Value e, const SmallVec<Value, 16>& atoms, Memo<Value, u8>& about) const {
        if (std::find(atoms.begin(), atoms.end(), e) != atoms.end()) return true;
        if (storage_field(e))
            for (Value f : learned_)
                if (f.is(Op::EQ, 2) && storage_field(f[0]) && f[0][2] == e[2]) return true;
        if (!e.is_expr()) return false;
        if (const u8* m = about.find(e)) return *m == 2;
        check_stack();
        bool r = false;
        for (Value a : e.args())
            if (reads_atom(a, atoms, about)) {
                r = true;
                break;
            }
        about.put(e, r ? 2 : 1);
        return r;
    }
    Value decided_in(Value e, const SmallVec<Value, 16>& atoms, Memo<Value, u8>& about, Memo<Value, Value>& memo,
                     u32& budget) {
        if (!e.is_expr() || e.is(Op::MEM) || e.is(Op::RANGE) || !reads_atom(e, atoms, about)) return e;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        Value r = e;
        if (budget && alg::is_bool(e) && !(run_flags().msize && e.has_flags(F_MEM))) {
            --budget;
            const Tri t = eval(e);
            if (t == Tri::False) r = small(0);
            else if (t == Tri::True) r = small(1);
        }
        if (r == e) {
            SmallVec<Value, 8> args;
            bool changed = false;
            for (Value a : e.args()) {
                Value b = decided_in(a, atoms, about, memo, budget);
                changed |= b != a;
                args.push_back(b);
            }
            if (changed) r = alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like_checked(e, args.span());
        }
        memo.put(e, r);
        return r;
    }

    SmallVec<Value, 16> known_;
    SmallVec<Value, 16> learned_;
    alg::Facts facts_;
    alg::Facts fl_;  // the floors here (floors only)
};

Value conds_trace(Value trace) {
    const FloorScope scope(trace);
    // (the floors from the lines before the trace: the dispatcher's)
    Conds c(run_flags().entry_lines.is_list() ? floor_walk(alg::Facts{}, run_flags().entry_lines) : alg::Facts{});
    return c.trace(trace);
}

// ---- min_ifs ----------------------------------------------------------------------------

Value min_trace(Value trace) {
    if (!trace.is_list()) return trace;
    check_stack();
    SmallVec<Value, 32> res;
    bool changed = false;
    for (Value line : trace.args()) {
        poll();
        Value r = line;
        if (line.is(Op::WHILE, 4)) {
            Value body = min_trace(line[1]);
            if (body != line[1]) r = mk(Op::WHILE, line[0], body, line[2], line[3]);
        } else if (line.is(Op::IF, 3)) {
            Value t = min_trace(line[1]), e = min_trace(line[2]);
            if (t != line[1] || e != line[2]) r = mk(Op::IF, line[0], t, e);
            if (t.size() == 1 && e.size() == 1 && t[0].is(Op::SETVAR, 2) && e[0].is(Op::SETVAR, 2) && t[0][0] == e[0][0]) {
                Value cond = line[0], x = t[0][1], y = e[0][1];
                for (int k = 0; k < 16 && cond.is(Op::ISZERO, 1); ++k) {
                    cond = cond[0];
                    std::swap(x, y);
                }
                const Op op = cond.op();
                if ((op == Op::LT || op == Op::LE || op == Op::GT || op == Op::GE) && cond.size() == 2) {
                    Value a = cond[0], b = cond[1];
                    if (op == Op::GT || op == Op::GE) std::swap(a, b);
                    // v is x where a < b (a <= b), y where it isn't
                    if (x == a && y == b) r = mk(Op::SETVAR, t[0][0], alg::min({a, b}));
                }
            }
        }
        if (r != line) {
            changed = true;
            cx().pcs.inherit(r, line);
        }
        res.push_back(r);
    }
    return changed ? mk_trace(res.span()) : trace;
}

// ---- short circuits -------------------------------------------------------------------------

// python logical: what `if cond: v = t else: v = f` sets v to, as LAND /
// LOR of cond; nullopt where it isn't one
std::optional<Value> logical(Value cond, Value t, Value f) {
    Value res;
    bool lor = false;
    if (t == cond || (is_int(t, 1) && alg::is_bool(cond))) {
        res = mk(Op::LOR, cond, f);
        lor = true;
    } else if (is_int(f, 0) || f == cond) {
        res = mk(Op::LAND, cond, t);
    } else if (is_int(t, 0)) {
        res = mk(Op::LAND, alg::iszero(cond), f);
    } else if (is_int(f, 1)) {
        res = mk(Op::LOR, alg::iszero(cond), t);
        lor = true;
    } else {
        return std::nullopt;
    }
    if (lor && is_int(res[1], 0)) return res[0];  // c or 0: c, 0 where it's false
    if (!lor && is_int(res[1], 1)) return alg::is_bool(res[0]) ? res[0] : alg::to_bool(res[0]);
    return res;
}

// e as the printer writes it for its width: a product by 2^k (k > 8) is `x
// << k` - not the 2^k of many digits a width counts
Value as_printed(Value e, Memo<Value, Value>& memo) {
    if (!e.is_expr()) return e;
    if (const Value* r = memo.find(e)) return *r;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value b = as_printed(a, memo);
        changed |= b != a;
        args.push_back(b);
    }
    Value r = changed ? mk_like(e, args.span()) : e;
    if (r.is(Op::MUL, 2) && r[0].is_int()) {
        const EvmInt k(r[0]);
        if (k.sign() > 0 && k.bit_length() > 9 && k == EvmInt::pow2(u32(k.bit_length() - 1)))
            r = mk(Op::SHL, Value::small(i64(k.bit_length() - 1)), r[1]);
    }
    memo.put(e, r);
    return r;
}

// (a select of a value - `c and t`, t no truth value: `if c: v = t else: v =
// 0` - whose line would print long: the if it is, its condition and
// its value each a line of their own - not the arithmetic the value repeats
// from the condition twice in one line: review c00985's saturating
// subtraction `_263 = _38 > SafeMath.sub(_40, d) and _38 - _40 + d`, d 120
// characters. Not one that reads memory: the reads the memory pass left
// raw would print in both lines. Its indent not counted: the folder, after
// this, prints the paths' shared lines once, far less deep than the ifs
// here nest; long past a margin of 60 characters: the width is about the
// characters, a select of 180 to 230 characters is no long line)
bool long_select(Value name, Value v) {
    if (!v.is(Op::LAND, 2) || alg::is_bool(v[1]) || v.has_flags(F_MEM)) return false;
    Memo<Value, Value> memo;
    const Value es[] = {name, as_printed(v, memo)};
    return prints_long(std::span<const Value>(es), 0, 8, 60);
}

Value sc_trace(Value trace) {
    if (!trace.is_list()) return trace;
    check_stack();
    SmallVec<Value, 32> res;
    bool changed = false;
    for (Value line : trace.args()) {
        poll();
        Value r = line;
        if (line.is(Op::IF, 3)) {
            Value t = sc_trace(line[1]), e = sc_trace(line[2]);
            if (t != line[1] || e != line[2]) r = mk(Op::IF, line[0], t, e);
            if (t.size() == 1 && e.size() == 1 && t[0].is(Op::SETVAR, 2) && e[0].is(Op::SETVAR, 2) && t[0][0] == e[0][0])
                if (auto v = logical(line[0], t[0][1], e[0][1]); v && !long_select(t[0][0], *v))
                    r = mk(Op::SETVAR, t[0][0], *v);
        } else if (line.is(Op::WHILE, 4)) {
            Value body = sc_trace(line[1]);
            if (body != line[1]) r = mk(Op::WHILE, line[0], body, line[2], line[3]);
        }
        if (r != line) {
            changed = true;
            cx().pcs.inherit(r, line);
        }
        res.push_back(r);
    }
    return changed ? mk_trace(res.span()) : trace;
}

}  // namespace

Value cleanup_conds(Value trace) { return conds_trace(trace); }
Value min_ifs(Value trace) { return min_trace(trace); }
Value short_circuits(Value trace) { return sc_trace(trace); }

}  // namespace pan::simplify
