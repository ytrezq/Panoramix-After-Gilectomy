// Conditions: cleanup_conds (ifs and whiles whose condition is decided),
// min_ifs, short_circuits (python simplify.cleanup_conds / truth / min_ifs,
// postprocess.short_circuits / logical; asm conds.s, postprocess.s).
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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
#include "mem/memory.hpp"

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
    if (auto eq = fields_eq(cond)) return alg::iszero(*eq);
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
// condition is decided (`uint16(stor0) = 257`: stor0's bits 8..15 are 1); a
// word of the transient storage written the same (EQ(TLOAD(key), value)).
// Such a word stays what was written until a line may write it again: a
// store to a slot that may be the same, a call or a creation (the code it
// runs may come back and write this contract's storage) - not a STATICCALL,
// under which nothing writes storage nor transient storage, whatever the code
// called calls. Each fact holds past the lines that don't change what it reads.
//
// And the copies (copies_): a variable set to a read of the state, for as
// long as neither changes. A slot or a key made of the one is the slot made
// of the other (`_9 = tokens[i]`, then `streams[_9]` for `streams[tokens[i]]`):
// a condition is decided on the read the variables stand for too.
// Where an if's branches meet: what holds where each that goes on ends - one
// that ends left out; both going on, the facts of either the other's facts
// decide too (the branch's condition in one, a write that makes it true in
// the other). And a line's expressions with what the facts decide in them:
// a comparison decided its value, an expression known to be 0 the 0 (`if x
// >= 3: revert ...` before it: x > 2 is 0).
//
// (r12) A field of a word is 0 or not wherever a mask moves it (a mask keeps
// every bit it takes: masks.hpp): `if x >> 64: revert ...` before it decides
// `Mask(192, 64, x)`, and `(not Mask(192, 64, x)) * x` - a length made 0 past
// 2^64 - is x there, 0 within the if. Such a product in the length of a range
// of memory (a copy's, a revert's) is decided too, at every line that has it
// or at none: what a line writes and what another reads are matched by the
// length they share.
class Conds {
public:
    Conds(alg::Facts floors, Value whole) : fl_(floors), floors_(floors) {
        MemoSet<Value> seen;
        tests_of(whole, false, seen);
    }

    Value run(Value t) {
        const Value r = trace(t);
        if (decided_.empty()) return r;
        // (one decided at a line and left at another: again, with every such
        // one as it is)
        MemoSet<Value> seen, left;
        left_in(r, seen, left);
        bool mixed = false;
        for (Value x : decided_)
            if (left.contains(x)) mixed |= blocked_.add(x);
        if (!mixed) return r;
        known_ = learned_ = copies_ = sizes_ = SmallVec<Value, 16>{};
        facts_ = size_facts_ = alg::Facts();
        fl_ = floors_;
        (void)back_to(0);
        return trace(t);
    }

private:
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
                const Value sets = bounded_sets(line[3]);
                forget(ls, in);
                changed_now(summary(line));  // (what any of its paths sets, its start values)
                if (const Value c = kept_read(line[0]) ? line[0] : bounded_expr(line[0], Pos::Word);
                    c != line[0] || sets != line[3]) {
                    const Value l2 = mk(Op::WHILE, c, line[1], line[2], sets);
                    cx().pcs.inherit(l2, line);
                    line = l2;
                    changed = true;
                }
                Tri ev = kept_read(line[0]) ? Tri::None : decide(line[0]);
                // the body: where the condition holds (and what the loop doesn't change)
                const Saved saved = save();
                const usize mark = lasting_.size();
                assume(line[0]);
                Value path = trace(line[1]);
                (void)back_to(mark);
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
                fl_ = floor_exit(fl_, line);
                continue;
            }
            if (line.is(Op::IF, 3)) {
                Value cond = truth(factors_decided(line[0]));
                // (a condition whose memory read must stay: the if too)
                const bool keep = kept_read(line[0]);
                if (!keep) cond = truth(alg::apply_facts(cond, size_facts_));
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
                const usize mark = lasting_.size();
                assume(cond);
                Value tt = trace(line[1]);
                const Saved end_t = save();
                const std::vector<Lasting> in_t = back_to(mark);
                const alg::Facts fl_t = fl_;
                restore(saved);
                assume(alg::iszero(cond));
                Value ee = trace(line[2]);
                const Saved end_e = save();
                const std::vector<Lasting> in_e = back_to(mark);
                const alg::Facts fl_e = fl_;
                restore(saved);
                const bool t_ends = ends(tt), e_ends = ends(ee);
                last(in_t, in_e, t_ends, e_ends);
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
                // (r12) nor where one arm does where the other runs what that
                // one does (arms.cpp)
                if (const Value both = keep ? Value() : agreeing_arms(cond, tt, ee, res.empty() ? Value() : res.back()); !both.nil()) {
                    for (Value l : both.args()) res.push_back(l);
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
                // (r12: one call, or one log, for the arms' two: shared.cpp)
                u32 used = 0;
                if (!t_ends && !e_ends && !run_flags().msize)
                    if (const Value s = split_shared(r, t, i + 1, fl_t, fl_e, used); !s.nil()) {
                        cx().pcs.inherit(s, line);
                        r = s;
                        changed = true;
                        for (u32 k = 0; k < used; ++k) {
                            const Value l = t[++i];
                            forget(summary(l), floors_through(fl_, l));
                            fl_ = floor_transfer(fl_, l);
                        }
                    }
                res.push_back(r);
                continue;
            }
            // (r12: the last partial word of a copy, its length bounded by the
            // path: `if n < 32`)
            if (line.is(Op::SETMEM, 2) && line[1].has_flags(F_MEM) && !facts_.empty() && !run_flags().msize)
                if (const Value z = loops::partial_word(line, &facts_); !z.nil()) {
                    cx().pcs.inherit(z, line);
                    line = z;
                    changed = true;
                }
            if (const Value d = bounded_exprs(decide_exprs(line)); d != line) {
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

    // where msize is read, a condition's read of memory may move it: the
    // condition stays evaluated where it was
    static bool kept_read(Value cond) { return run_flags().msize && cond.has_flags(F_MEM); }
    Tri decide(Value cond) {
        Tri t = eval(cond);
        if (t != Tri::True && t != Tri::False) t = checked_sum(cond);
        return t == Tri::True || t == Tri::False ? t : asked_before(cond);
    }
    // (r12) A sum the path checked, `s = a + b; if s < a: revert`, is at least
    // either of the two: not 0 where one of them isn't - `if loss + unrealised <=
    // 0` past `if not unrealised: ..`. What cond asks of it, whether it is 0; None:
    // cond asks nothing of the kind, or nothing says so.
    Tri checked_sum(Value cond) const {
        bool zero = false;
        const auto strip = [&](Value c) {
            for (; c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1); c = c[0]) zero ^= c.is(Op::ISZERO);
            return c;
        };
        const Value none = Value::small(0);
        Value s = strip(cond);
        if (s.is(Op::GT, 2) && s[1] == none) {
            s = s[0];
        } else if (s.is(Op::LT, 2) && s[0] == none) {
            s = s[1];
        } else if ((s.is(Op::LE, 2) || s.is(Op::EQ, 2)) && s[1] == none) {
            zero = !zero;
            s = s[0];
        }
        if (!s.is(Op::ADD, 2)) return Tri::None;
        for (u32 k = 0; k < 2; ++k)
            if (eval(alg::cmp(Op::LT, s, s[k])) == Tri::False) {
                const bool some = eval(alg::iszero(s[0])) == Tri::False || eval(alg::iszero(s[1])) == Tri::False;
                return !some ? Tri::None : zero ? Tri::False : Tri::True;
            }
        return Tri::None;
    }

    // ---- the tests of the path, asked again ----

    // (r12) Every test the path passed that reads nothing but the calldata, the
    // context and variables, however many came after it (known_ keeps so many,
    // for what the facts make of them): the same test again is decided -
    // `_546 = mem[...]`, `if not _546: revert` before each of the divisions by
    // it. It holds until a line sets one of its variables: `since`, when it was
    // passed, against when each was set last on any path walked (set_) - later
    // on another path than this one, it is no more asked.
    struct Lasting {
        Key2 test;   // (what is 0 or not, whether it is 0)
        Value reads; // the variables it reads: a LIST, or NIL
        u64 since;
        u32 before;  // (1 + the place of the same test passed before it)
    };
    std::vector<Lasting> lasting_;
    Memo<Key2, u32> at_;    // 1 + the place of a test's last one in lasting_
    Memo<Value, u64> set_;  // a variable: when a line set it last
    u64 now_ = 1, all_set_ = 0;

    // c as what is 0 or not (true: it is 0)
    static Key2 test_of(Value c, bool zero) {
        for (; c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1); c = c[0]) zero ^= c.is(Op::ISZERO);
        return Key2{c.raw(), u64(zero)};
    }
    void push(Lasting l) {
        bool made = false;
        u32& at = at_.slot(l.test, &made);
        l.before = made ? 0 : at;
        lasting_.push_back(l);
        at = u32(lasting_.size());
    }
    // the test c passed (zero: c is 0): c, and each of the words an `and` of
    // is not 0, an `or` of is
    void pass(Value c, bool zero) {
        for (; c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1); c = c[0]) zero ^= c.is(Op::ISZERO);
        if (c.is_int() || c.is_bool()) return;
        check_stack();
        if (c.is(zero ? Op::OR : Op::AND))
            for (Value a : c.args()) pass(a, zero);
        const EffectSummary& s = summary(c);
        if (s.writes || s.control || s.reads_any || (s.reads & ~(S_CALLDATA | S_CTX | S_VARS))) return;
        push(Lasting{test_of(c, zero), s.var_reads, now_++, 0});
    }
    bool holds(const Lasting& l) const {
        if (l.reads.nil()) return true;
        if (all_set_ > l.since) return false;
        for (Value n : l.reads.args())
            if (const u64* t = set_.find(n); t && *t > l.since) return false;
        return true;
    }
    Tri asked_before(Value cond) const {
        for (const bool zero : {false, true})
            if (const u32* k = at_.find(test_of(cond, zero)); k && *k && holds(lasting_[*k - 1])) return zero ? Tri::False : Tri::True;
        return Tri::None;
    }
    void changed_now(const EffectSummary& s) {
        if (!(s.writes & S_VARS)) return;
        const u64 t = now_++;
        if ((s.writes_any & S_VARS) || s.var_writes.nil())
            all_set_ = t;
        else
            for (Value n : s.var_writes.args()) set_[n] = t;
    }
    // the tests passed since there were `mark` of them, no longer passed
    std::vector<Lasting> back_to(usize mark) {
        std::vector<Lasting> r(lasting_.begin() + isize(std::min(mark, lasting_.size())), lasting_.end());
        while (lasting_.size() > mark) {
            *at_.find(lasting_.back().test) = lasting_.back().before;
            lasting_.pop_back();
        }
        return r;
    }
    // past an if: the tests of the branch that goes on, those both passed
    void last(const std::vector<Lasting>& t, const std::vector<Lasting>& e, bool t_ends, bool e_ends) {
        if (t_ends && e_ends) return;
        if (t_ends || e_ends) {
            for (const Lasting& l : t_ends ? e : t)
                if (holds(l)) push(l);
            return;
        }
        MemoSet<Key2> there;
        for (const Lasting& l : e)
            if (holds(l)) (void)there.add(l.test);
        for (const Lasting& l : t)
            if (holds(l) && there.contains(l.test)) push(l);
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
        SmallVec<Value, 16> known, learned, copies, sizes;
        alg::Facts facts, floors, size_facts;
    };
    Saved save() const { return Saved{known_, learned_, copies_, sizes_, facts_, fl_, size_facts_}; }
    void restore(const Saved& s) {
        known_ = s.known;
        learned_ = s.learned;
        copies_ = s.copies;
        sizes_ = s.sizes;
        facts_ = s.facts;
        fl_ = s.floors;
        size_facts_ = s.size_facts;
    }
    void assume(Value cond) {
        if (cond.is_int()) return;
        note_sizes(cond);
        pass(cond, false);
        // (on the reads its variables stand for too)
        if (const Value c = through_copies(cond, copies_); c != cond && !c.is_int()) assume_one(c);
        assume_one(cond);
    }
    void assume_one(Value cond) {
        known_.push_back(cond);
        if (known_.size() <= kMaxKnown) {
            facts_ = facts_.with_cond(cond);
            return;
        }
        drop_from(known_, kPinned);
        rebuild();
    }
    void learn(Value cond) {
        // (what a write left where the variables stand for reads: the copies
        // that hold past the line)
        if (const Value c = through_copies(cond, copies_); c != cond) learn_one(c);
        learn_one(cond);
    }
    void learn_one(Value cond) {
        if (cond.is_int() || std::find(learned_.begin(), learned_.end(), cond) != learned_.end()) return;
        learned_.push_back(cond);
        if (learned_.size() <= kMaxLearned) {
            facts_ = facts_.with_cond(cond);
            return;
        }
        // (the oldest whose place no test of the trace reads, then the oldest)
        SmallVec<Value, 16> kept;
        usize gone = 0;
        for (Value f : learned_)
            if (gone < kDrop && !tested(f))
                ++gone;
            else
                kept.push_back(f);
        learned_ = kept;
        if (!gone) drop_from(learned_, 0);
        rebuild();
    }
    // a learned write of a place - a field of a slot, a word of the transient
    // storage - whose slot, or key, a test of the trace reads
    bool tested(Value f) {
        if (!f.is(Op::EQ, 2)) return false;
        const Value r = f[0];
        const Value at = storage_field(r) ? r[2] : r.is(Op::TLOAD, 1) ? r : Value();
        return !at.nil() && tests_.contains(at);
    }
    // the slots and the keys the tests under v read: the conditions, and the
    // values variables are set to that are true or false
    void tests_of(Value v, bool test, MemoSet<Value>& seen) {
        if (!(v.is_expr() || v.is_list()) || (!test && !seen.add(v))) return;
        check_stack();
        if (test) {
            if (!v.has_flags(F_STORAGE | F_STATE) || !tests_seen_.add(v)) return;
            if (storage_field(v)) tests_.add(v[2]);
            else if (v.is(Op::TLOAD, 1)) tests_.add(v);
            for (Value a : v.args()) tests_of(a, true, seen);
            return;
        }
        if (v.is_list()) {
            for (Value l : v.args()) tests_of(l, false, seen);
            return;
        }
        if (v.is(Op::IF, 3) || v.is(Op::WHILE, 4)) {
            tests_of(v[0], true, seen);
            for (u32 i = 1; i < v.size(); ++i) tests_of(v[i], false, seen);
        } else if (v.is(Op::SETVAR, 2) && v[1].is_expr() && (alg::is_bool(v[1]) || v[1].is(Op::LAND) || v[1].is(Op::LOR))) {
            tests_of(v[1], true, seen);
        }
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
        forget_sizes(s);
        changed_now(s);
        if (!s.writes) return;
        if (!copies_.empty()) {
            SmallVec<Value, 16> kept;
            for (Value c : copies_)
                if (!changes(s, summary(c), &floors)) kept.push_back(c);
            copies_ = kept;
        }
        if (known_.empty() && learned_.empty()) return;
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
            // (a read of the state: its copy, the oldest going)
            if ((storage_field(e) || e.is(Op::TLOAD, 1)) && !affects(line, e)) {
                if (copies_.size() >= kMaxCopies) drop_from(copies_, 0);
                copies_.push_back(mk(Op::EQ, v, e));
            }
            return;
        }
        if (line.is(Op::TSTORE, 2)) {
            if (affects(line, line[1]) || affects(line, line[0])) return;
            learn(mk(Op::EQ, mk(Op::TLOAD, line[0]), line[1]));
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
        if (!e.has_flags(F_STORAGE | F_STATE)) return e;
        SmallVec<Value, 4> stores;
        for (Value f : learned)
            if (f.is(Op::EQ, 2) && (storage_field(f[0]) || f[0].is(Op::TLOAD, 1))) stores.push_back(f);
        if (stores.empty()) return e;
        Memo<Value, Value> memo;
        return through_rec(e, stores, memo);
    }
    static Value through_rec(Value e, const SmallVec<Value, 4>& stores, Memo<Value, Value>& memo) {
        if (!e.is_expr() || !e.has_flags(F_STORAGE | F_STATE)) return e;
        if (e.is(Op::TLOAD, 1)) {
            for (Value f : stores)
                if (f[0] == e) return f[1];
            return e;
        }
        if (storage_field(e)) {
            const i64 size = e[0].small_val(), off = e[1].small_val();
            for (Value f : stores) {
                const Value w = f[0];
                if (!storage_field(w)) continue;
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
    Tri eval_with(Value e, const SmallVec<Value, 16>& learned, const SmallVec<Value, 16>& copies,
                  const alg::Facts& facts) const {
        const Tri t = eval_one(e, learned, facts);
        if (t != Tri::None) return t;
        const Value c = through_copies(e, copies);
        return c == e ? t : eval_one(c, learned, facts);
    }
    // e with the variables its slots and keys are made of read as what they
    // are copies of
    static Value through_copies(Value e, const SmallVec<Value, 16>& copies) {
        if (copies.empty() || !e.is_expr() || !e.has_flags(F_STORAGE | F_STATE) || !e.has_flags(F_VAR)) return e;
        Memo<Value, Value> out, in;
        return copies_rec(e, copies, false, out, in);
    }
    static Value copies_rec(Value e, const SmallVec<Value, 16>& copies, bool place, Memo<Value, Value>& out,
                            Memo<Value, Value>& in) {
        if (place && e.is_name()) {
            // (a copy of a read whose own slot is made of another copy)
            for (usize i = copies.size(); i-- > 0;)
                if (copies[i][0] == e) return copies[i][1];
            return e;
        }
        if (!e.is_expr() || !e.has_flags(F_VAR) || e.is(Op::MEM, 1)) return e;
        Memo<Value, Value>& memo = place ? in : out;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (u32 i = 0; i < e.size(); ++i) {
            const Value a = e[i];
            const Value b = copies_rec(a, copies, place || (e.is(Op::STORAGE, 3) && i == 2) || e.is(Op::TLOAD, 1), out, in);
            changed |= b != a;
            args.push_back(b);
        }
        const Value r = !changed ? e : alg::is_pure(e.op()) ? alg::apply(e.op(), args.span()) : mk_like_checked(e, args.span());
        memo.put(e, r);
        return r;
    }
    Tri eval_one(Value e, const SmallVec<Value, 16>& learned, const alg::Facts& facts) const {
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
        // (a field's test, the field where a condition may have it)
        bool neg = false;
        Value c = x;
        for (; c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1); c = c[0]) neg ^= c.is(Op::ISZERO);
        SmallVec<Value, 2> forms;
        field_forms(c, forms);
        for (Value o : forms)
            if (const Tri u = alg::eval_bool(neg ? alg::iszero(o) : o, f); u != Tri::None) return u;
        return Tri::None;
    }
    // the field c is of a word, at bit 0 and where the word has it - those of
    // the two that c isn't: 0 exactly when c is
    static void field_forms(Value c, SmallVec<Value, 2>& out) {
        if (!c.is(Op::MASK_SHL, 4) || !c[0].is_small() || !c[1].is_small() || !c[2].is_small()) return;
        const i64 size = c[0].small_val(), off = c[1].small_val(), shl = c[2].small_val();
        if (size <= 0 || off < 0 || size + off > 256) return;
        if (shl != -off) out.push_back(alg::mask(size, off, -off, c[3]));
        if (shl != 0 && off != 0) out.push_back(alg::mask(size, off, 0, c[3]));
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
    Tri eval(Value e) const { return eval_with(e, learned_, copies_, facts_); }

    // ---- where an if's branches meet ----

    void take(const Saved& s) {
        known_ = s.known;
        learned_ = s.learned;
        copies_ = s.copies;
        facts_ = s.facts;
        sizes_ = s.sizes;
        size_facts_ = s.size_facts;
    }
    static bool has(const SmallVec<Value, 16>& l, Value f) { return std::find(l.begin(), l.end(), f) != l.end(); }
    // what holds where both branches end: a fact of one that the other has,
    // or that its facts decide
    void join(const Saved& t, const Saved& e) {
        auto holds_at = [&](const Saved& s, Value f) {
            return has(s.known, f) || has(s.learned, f) || eval_with(f, s.learned, s.copies, s.facts) == Tri::True;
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
        copies_.clear();
        for (Value c : t.copies)
            if (has(e.copies, c)) copies_.push_back(c);
        rebuild();
        if (t.size_facts.identity() == e.size_facts.identity()) {
            sizes_ = t.sizes;
            size_facts_ = t.size_facts;
        } else {
            sizes_.clear();
            for (Value f : t.sizes)
                for (Value g : e.sizes)
                    // (the least both say)
                    if (g[0] == f[0]) sizes_.push_back(f == g ? f : mk(Op::GE, f[0], int_cmp(f[1], g[1]) < 0 ? f[1] : g[1]));
            facts_of_sizes();
        }
    }

    // ---- the sizes of what calls returned ----

    // (r12) What the tests of the path say of return_data.size - at least so
    // many bytes, or exactly so many -, one condition for each call, apart
    // from the others and never dropped for their number: a line any number
    // of tests past the check of a size is to have `min(32,
    // return_data.size)` as 32 as the lines right after it have, the places
    // of memory they name being the same ones.
    void note_sizes(Value cond) {
        for (const alg::CondBound& b : alg::cond_bounds(cond)) {
            if (!b.x.is_leaf() || b.x.op() != Op::RETURNDATASIZE) continue;
            const alg::Range r = b.range();
            if (r.lo.sign() <= 0) continue;
            const Value f = mk(r.lo == r.hi ? Op::EQ : Op::GE, b.x, r.lo.value());
            bool there = false;
            for (Value& g : sizes_)
                if (g[0] == b.x) {
                    there = true;
                    if (g.is(Op::GE) && (f.is(Op::EQ) || int_cmp(g[1], f[1]) < 0)) g = f;
                }
            if (!there) sizes_.push_back(f);
            facts_of_sizes();
        }
    }
    void forget_sizes(const EffectSummary& s) {
        if (sizes_.empty() || !(s.writes & S_CALLRES)) return;
        SmallVec<Value, 16> kept;
        if (!(s.writes_any & S_CALLRES) && !s.call_writes.nil())
            for (Value f : sizes_) {
                bool made = false;
                for (Value id : s.call_writes.args()) made = made || (id.is_small() && id.small_val() == i64(f[0].leaf_n()));
                if (!made) kept.push_back(f);
            }
        if (kept.size() == sizes_.size()) return;
        sizes_ = kept;
        facts_of_sizes();
    }
    void facts_of_sizes() {
        size_facts_ = alg::Facts{};
        for (Value f : sizes_) size_facts_ = size_facts_.with_cond(f);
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
        SmallVec<Value, 16> atoms;
        facts_atoms(atoms);
        Memo<Value, u8> about;
        Memo<Value, Value> memo;
        u32 budget = kMaxDecided;
        // (a write whose length stays as it is: its bytes' too)
        if (line.is(Op::SETMEM, 2) && line[0].is(Op::RANGE, 2)) {
            SmallVec<Value, 2> ts;
            truth_terms(line[0][1], ts);
            if (std::any_of(ts.begin(), ts.end(), [&](Value t) { return blocked_.contains(t); })) return line;
        }
        return map_line_exprs(line, [&](Value e, Pos pos) {
            const Value d = decided_in(e, atoms, about, memo, budget);
            return d == e ? e : simplify_at(d, pos);
        });
    }
    // what the facts are about: only the parts that read one of those can
    // be decided otherwise than the simplification of expressions does
    void facts_atoms(SmallVec<Value, 16>& atoms) const {
        auto atoms_of = [&](Value f) {
            Value c = f;
            while (c.is(Op::BOOL, 1) || c.is(Op::ISZERO, 1)) c = c[0];
            atoms.push_back(c);
            SmallVec<Value, 2> forms;
            field_forms(c, forms);
            for (Value o : forms) atoms.push_back(o);
            if (c.is_expr() && (alg::is_bool(c) || c.is(Op::EQ, 2)))
                for (Value a : c.args())
                    if (!a.is_int()) atoms.push_back(a);
        };
        for (Value f : known_) atoms_of(f);
        for (Value f : learned_) atoms_of(f);
    }
    // (r12) A condition's numbers with the products by a truth value the facts
    // decide made what they are, `(not Mask(192, 64, x)) * x >= 128` where x
    // is below 2^64: x >= 128. Its truth values that are no factor stay - what
    // an operation's check is made of, matched whole (`... and a`).
    Value factors_decided(Value cond) {
        if (facts_.empty() || kept_read(cond)) return cond;
        SmallVec<Value, 2> found;
        MemoSet<Value> seen;
        products_in(cond, seen, found);
        if (found.empty()) return cond;
        SmallVec<Value, 16> atoms;
        facts_atoms(atoms);
        Memo<Value, u8> about;
        Memo<Value, Value> memo;
        u32 budget = kMaxDecided;
        for (Value p : found) memo.put(p, decided_in(p, atoms, about, memo, budget));
        return factors_in(cond, memo);
    }
    // the products by a truth value in v (not in a place of memory)
    static void products_in(Value v, MemoSet<Value>& seen, SmallVec<Value, 2>& out) {
        if (!v.is_expr() || v.is(Op::MEM) || v.is(Op::RANGE) || !seen.add(v)) return;
        check_stack();
        SmallVec<Value, 2> t;
        if (v.is(Op::MUL)) truth_terms(v, t);
        if (!t.empty()) {
            out.push_back(v);
            return;
        }
        for (Value a : v.args()) products_in(a, seen, out);
    }
    static Value factors_in(Value v, Memo<Value, Value>& memo) {
        if (const Value* r = memo.find(v)) return *r;
        if (!v.is_expr() || v.is(Op::MEM) || v.is(Op::RANGE)) return v;
        check_stack();
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : v.args()) {
            const Value b = factors_in(a, memo);
            changed |= b != a;
            args.push_back(b);
        }
        const Value r = !changed ? v : alg::is_pure(v.op()) ? alg::apply(v.op(), args.span()) : mk_like_checked(v, args.span());
        memo.put(v, r);
        return r;
    }

    // the length n of a range of memory with what the facts decide in its
    // products by a truth value (a length made 0 where that doesn't hold)
    Value length(Value n, const SmallVec<Value, 16>& atoms, Memo<Value, u8>& about, Memo<Value, Value>& memo,
                 u32& budget) {
        SmallVec<Value, 2> ts, left;
        truth_terms(n, ts);
        if (ts.empty() || std::any_of(ts.begin(), ts.end(), [&](Value t) { return blocked_.contains(t); })) return n;
        const Value r = decided_in(n, atoms, about, memo, budget);
        if (r == n) return n;
        truth_terms(r, left);
        for (Value t : ts)
            if (std::find(left.begin(), left.end(), t) == left.end()) decided_.push_back(t);
        return r;
    }
    static void truth_terms(Value n, SmallVec<Value, 2>& out) {
        if (n.is(Op::ADD)) {
            for (Value a : n.args())
                if (a.is(Op::MUL)) truth_terms(a, out);
        } else if (n.is(Op::MUL) &&
                   std::any_of(n.begin(), n.end(), [](Value a) { return !a.is_int() && alg::is_bool(a); })) {
            out.push_back(n);
        }
    }
    // those in the lengths of the ranges in v
    static void left_in(Value v, MemoSet<Value>& seen, MemoSet<Value>& out) {
        if (!(v.is_expr() || v.is_list()) || !seen.add(v)) return;
        check_stack();
        if (v.is(Op::RANGE, 2)) {
            SmallVec<Value, 2> ts;
            truth_terms(v[1], ts);
            for (Value t : ts) (void)out.add(t);
        }
        for (Value a : v.args()) left_in(a, seen, out);
    }
    // (r12) A line with the minimums and maximums the sizes returned decide the
    // operand they are - `min(192, return_data.size)` is 192 past the
    // decoder's `require return_data.size >= 192` -, and such a size the path
    // fixes that number, everywhere in it: in the places of memory too, which
    // the memory pass's state has so past the same test (mems.cpp
    // constrained: the pieces written before it) - so in every line: a loop's
    // start values, its condition (with what holds at its head), what a
    // CONTINUE sets; a word left in the old form is read at a place no piece
    // is at. (An IF's test: trace, above.)
    Value bounded_exprs(Value line) const {
        if (sizes_.empty() || !line.is_expr() || line.is(Op::IF) || line.is(Op::MERGED_IF) || line.is(Op::WHILE) ||
            line.is(Op::LOOP_PATH))
            return line;
        return map_line_exprs(line, [&](Value e, Pos pos) { return bounded_expr(e, pos); });
    }
    Value bounded_expr(Value e, Pos pos) const {
        if (sizes_.empty()) return e;
        const Value d = alg::apply_facts(e, size_facts_);
        return d == e ? e : simplify_at(d, pos);
    }
    // setvars (a loop's start values), each as bounded_exprs
    Value bounded_sets(Value sets) const {
        if (sizes_.empty() || !sets.is_list()) return sets;
        SmallVec<Value, 8> out;
        bool changed = false;
        for (Value x : sets.args()) {
            Value y = x;
            if (x.is(Op::SETVAR, 2))
                if (const Value e = bounded_expr(x[1], Pos::Word); e != x[1]) y = mk(Op::SETVAR, x[0], e);
            changed |= y != x;
            out.push_back(y);
        }
        return changed ? mk_like(sets, out.span()) : sets;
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
        if (!e.is_expr() || !reads_atom(e, atoms, about)) return e;
        if (e.is(Op::RANGE, 2)) {
            const Value n = length(e[1], atoms, about, memo, budget);
            return n == e[1] ? e : mk(Op::RANGE, e[0], n);
        }
        if (e.is(Op::MEM) && !(e.size() == 1 && e[0].is(Op::RANGE, 2))) return e;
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
    SmallVec<Value, 16> copies_;  // EQ(variable, the read of the state it was set to)
    static constexpr usize kMaxCopies = 16;
    SmallVec<Value, 16> sizes_;  // (note_sizes)
    alg::Facts facts_;
    alg::Facts size_facts_;      // sizes_'
    alg::Facts fl_;      // the floors here (floors only)
    alg::Facts floors_;  // those before the trace
    // the products by a truth value in the lengths of ranges that the facts
    // decide at a line, those left as they are (run)
    std::vector<Value> decided_;
    MemoSet<Value> blocked_;
    MemoSet<Value> tests_, tests_seen_;  // what the trace's tests read (tests_of)
};

Value conds_trace(Value trace) {
    const FloorScope scope(trace);
    // (the floors from the lines before the trace, the dispatcher's, or from
    // what every call of an internal function has)
    Conds c(entry_floors(), trace);
    return c.run(trace);
}

// ---- min_ifs ----------------------------------------------------------------------------

Value replace_terms(Value e, std::span<const Value> from, std::span<const Value> to, Memo<Value, Value>& memo);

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
                // (r12) v is x where c isn't 0, y where it is: x on both paths
                // where x is y once c is 0 - `if not n: v = 0 else: v =
                // ~(-1 >> 8 * n) & w`, `if not b: v = 0 else: v = a / b`
                if (r.is(Op::IF, 3) && x.is_expr() && cond.is_expr() && !(x.has_flags(F_VOLATILE) || cond.has_flags(F_VOLATILE))) {
                    const Value from[] = {cond}, to[] = {small(0)};
                    Memo<Value, Value> memo;
                    if (const Value z = replace_terms(x, from, to, memo); z != x && simplify_word(z) == y)
                        r = mk(Op::SETVAR, t[0][0], x);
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

// ---- (r11) an if on a count's alignment whose arms agree --------------------------------------
//
// `if not n % 32: A else: B` - an encoder's end of bytes: `A: end = q + n`,
// `B: mem[q + n len 32 - n % 32] = 0 (the last word cleared past the
// bytes: lines.cpp cleared_bytes); end = q + floor32(n) + 32`. B with what
// its arm knows written in (n % 32 isn't 0: floor32(n) is ceil32(n) - 32, n
// % 32 is n - ceil32(n) + 32) is `mem[q + n len ceil32(n) - n] = 0; end = q +
// ceil32(n)`; read where n % 32 is 0 (ceil32(n) and floor32(n) are n, n % 32
// is 0, a write of no bytes none) that is A: B so written holds on both
// paths - the if is it, the end one value, the zeroes after the bytes known
// whatever n (the memory pass then reads the buffer whole: the call, the
// return or the log of the bytes encoded, where a merge variable for the
// end and the arm's masked word left it raw). Any alignment 2^b (n %
// 2^b: MASK_SHL(b, 0, 0, n)); the arms lines that set variables and write
// memory alone - or end the run, each its own way (r12) -, their own variables
// (set once, read in the arm alone, of a
// value no line after them changes) written where they're read to compare
// them. Not where msize is read (the condition's reads go).
struct AlignForms {
    Value n, floor, ceil, mod;  // n; n rounded down, up; n % 2^b
    i64 unit = 0;               // 2^b
};

// (the forms of n made as the simplifier makes them: n a mask of a word's
// low bits itself, `uint8(x)`, its floor is a mask of x - the forms the
// arms hold)
AlignForms align_forms_of(Value n, i64 b) {
    AlignForms a;
    a.n = n;
    a.unit = i64(1) << b;
    a.mod = simplify_word(mk(Op::MASK_SHL, small(b), small(0), small(0), n));
    a.floor = simplify_word(mk(Op::MASK_SHL, small(256 - b), small(b), small(0), n));
    a.ceil = simplify_word(mk(Op::MASK_SHL, small(256 - b), small(b), small(0), alg::add(small(a.unit - 1), n)));
    return a;
}

// m: the condition's n % 2^b (MASK_SHL(b, 0, 0, x)); the n its arms may
// round - x, or a mask of x's low bits the arms hold whose n % 2^b is m
// (the condition's mask the simplifier made of it): the first in the list.
// (r12) Or what the arms round down, of the same remainder: `(t - 3) % 32` is the
// normal form of (t + 29) % 32, a text of t bytes after one of 29.
void align_candidates(Value m, Value t, SmallVec<Value, 4>& out, MemoSet<Value>& seen) {
    if (out.size() >= 4 || !(t.is_expr() || t.is_list()) || seen.contains(t)) return;
    seen.add(t);
    const auto add = [&](Value n) {
        if (std::find(out.begin(), out.end(), n) == out.end()) out.push_back(n);
    };
    if (t.is(Op::MASK_SHL, 4) && is_int(t[1], 0) && is_int(t[2], 0) && t[3] == m[3] && t[0].is_small() &&
        t[0].small_val() > m[0].small_val() && t != m)
        add(t);
    // (r12: or n some whole 2^b past x, the arms rounding n: `floor32(n + 79)`
    // where the test is `(n + 15) % 32`, the multiple gone from the sum under it)
    if (t.is(Op::MASK_SHL, 4) && t[1] == m[0] && is_int(t[2], 0) && is_int(t[0], 256 - m[0].small_val()) && t[3] != m[3] &&
        alg::mask(m[0].small_val(), 0, 0, t[3]) == m)
        add(t[3]);
    for (Value a : t.args()) align_candidates(m, a, out, seen);
}

Value replace_terms(Value e, std::span<const Value> from, std::span<const Value> to, Memo<Value, Value>& memo) {
    for (usize i = 0; i < from.size(); ++i)
        if (e == from[i]) return to[i];
    if (!(e.is_expr() || e.is_list())) return e;
    if (const Value* r = memo.find(e)) return *r;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value x = replace_terms(a, from, to, memo);
        changed |= x != a;
        args.push_back(x);
    }
    const Value r = changed ? mk_like_checked(e, args.span()) : e;
    memo.put(e, r);
    return r;
}

// c, the bool tests of it off: `n % 2^b` - NIL when it isn't one -, zero: the
// test holds where that is 0
Value alignment(Value c, bool& zero) {
    zero = false;
    while (c.is(Op::ISZERO, 1) || c.is(Op::BOOL, 1)) {
        zero ^= c.is(Op::ISZERO, 1);
        c = c[0];
    }
    // (r12: n % 2^b of a word of the storage - an array's length - is that field
    // of it)
    const bool low = (c.is(Op::STORAGE, 3) || (c.is(Op::MASK_SHL, 4) && is_int(c[2], 0))) && c[0].is_small() && is_int(c[1], 0);
    return low && c[0].small_val() >= 1 && c[0].small_val() <= 16 ? c : Value();
}

// n rounded up, an opaque name while two arms are compared: the sums' forms of
// it, 2 * ceil32(n) one mask of its own, kept as sums of the name (no variable
// of the trace's has an id this high)
constexpr u64 kOpaque = 0xffffffff;

class AlignIfs {
public:
    explicit AlignIfs(Value whole) : whole_(whole) {}

    Value trace(Value t) {
        if (!t.is_list()) return t;
        poll();
        SmallVec<Value, 32> out;
        bool changed = false;
        for (u32 i = 0; i < t.size(); ++i) {
            const Value l = t[i];
            Value r = line(l);
            changed |= r != l;
            if (r.is_list() && !l.is_list()) {
                // (the if made its lines)
                for (Value x : r.args()) out.push_back(x);
                continue;
            }
            // (r11) a terminal tail read in each arm (sink_tail): the rest
            // of the list is in the if now
            if (const Value s = sink_tail(r, t, i + 1); !s.nil()) {
                out.push_back(s);
                cx().pcs.inherit(s, l);
                changed = true;
                break;
            }
            out.push_back(r);
        }
        return changed ? mk_trace(out.span()) : t;
    }

private:
    Value line(Value l) {
        if (!l.is_expr()) return l;
        // (the lists in it first)
        SmallVec<Value, 8> args;
        bool changed = false;
        for (Value a : l.args()) {
            const Value x = a.is_list() ? trace(a) : a;
            changed |= x != a;
            args.push_back(x);
        }
        if (changed) l = mk_like_checked(l, args.span());
        if (!l.is(Op::IF, 3)) return l;
        bool zero = false;
        const Value c = alignment(l[0], zero);
        if (c.nil() || !l[1].is_list() || !l[2].is_list()) return l;
        // (r12: n % 2^b of a word of the storage - an array's length - is that
        // field of it)
        const bool field = c.is(Op::STORAGE, 3);
        const i64 bits = c[0].small_val();
        // (aligned: the arm where n % 2^b is 0; other: the arm where it isn't)
        const Value aligned = zero ? l[1] : l[2], other = zero ? l[2] : l[1];
        if (!flat(aligned) || !flat(other)) return l;
        // (r12: an older encoder's error, the revert written in each arm)
        if ((aligned.size() && ending(aligned[aligned.size() - 1])) != (other.size() && ending(other[other.size() - 1]))) return l;
        SmallVec<Value, 4> ns;
        ns.push_back(field ? mk(Op::STORAGE, small(256), small(0), c[2]) : c[3]);
        if (!field) {
            MemoSet<Value> seen;
            align_candidates(c, other, ns, seen);
        }
        for (Value n : ns) {
            const AlignForms a = align_forms_of(n, bits);
            if (a.mod != c) continue;
            if (const Value r = unified(l, a, aligned, other); !r.nil()) return r;
        }
        return l;
    }

    // the else arm of the if l (other) written with what it knows (n % 2^b
    // isn't 0: a's forms), where it is the then arm (aligned) once read
    // where n % 2^b is 0: its lines; NIL otherwise
    Value unified(Value l, const AlignForms& as, Value aligned, Value other) {
        const AlignForms* a = &as;
        // (their own variables written where they're read first: as the
        // arms are, their reads counted in the whole trace; n rounded up an
        // opaque name k meanwhile - the sums' forms of it, 2 * ceil32(n)
        // one mask of its own, kept as sums of k to compare)
        const Value k = Value::name(NameKind::TMP, kOpaque);
        const Value both_k = rewrite(own_written(other), {a->ceil, a->floor, a->mod},
                                     {k, alg::add(small(-a->unit), k), alg::add(small(a->unit), a->n, alg::neg(k))});
        if (both_k.nil()) return Value();
        const Value as_aligned = rewrite(both_k, {k}, {a->n});
        const Value want = rewrite(own_written(aligned), {a->ceil, a->floor, a->mod}, {a->n, a->n, small(0)});
        if (as_aligned.nil() || want.nil()) return Value();
        // (r12: a variable set to n % 2^b, 0 there, and to 2^b in the other
        // arm - what the ends of the bytes are past floor32(n), a common
        // term taken out of both - is ceil32(n) - floor32(n) on both paths)
        SmallVec<Value, 4> over;  // (its SETVARs)
        if (as_aligned != want) {
            if (!as_aligned.is_list() || !want.is_list() || as_aligned.size() != want.size()) return Value();
            for (u32 i = 0; i < want.size(); ++i) {
                const Value x = as_aligned[i], y = want[i];
                if (x == y) continue;
                if (!x.is(Op::SETVAR, 2) || !y.is(Op::SETVAR, 2) || x[0] != y[0] || x[1] != small(a->unit) || y[1] != small(0) ||
                    std::find(both_k.args().begin(), both_k.args().end(), x) == both_k.args().end())
                    return Value();
                over.push_back(x);
            }
        }
        // (not where the arms' variables are a place the free pointer is
        // set to: the end of bytes made a memory object of its own, the
        // base of what is allocated after it - its name stays, a merge
        // variable's, not its sum written in every position past it)
        for (Value x : other.args())
            if (x.is(Op::SETVAR, 2) && feeds_free_pointer(x[0])) return Value();
        Value both = rewrite(both_k, {k}, {a->ceil});
        if (both.nil()) return Value();
        if (!over.empty()) {
            SmallVec<Value, 8> lines(both.args());
            for (Value& l : lines)
                if (std::find(over.begin(), over.end(), l) != over.end()) l = mk(Op::SETVAR, l[0], alg::sub(a->ceil, a->floor));
            both = mk_trace(lines.span());
        }
        for (Value x : both.args()) cx().pcs.inherit(x, l);
        return both;
    }

    // (r11) An if whose arms both go on, followed by the end of its list - a
    // few lines, the last a revert or a return of raw memory read whole,
    // its length ending at a variable both arms set: the data an error or a
    // result is built in on two paths - at the free pointer each arm moves,
    // `revert with memory from mem[64] len _372 - mem[64]` - read once past
    // the join, raw. Those lines in each arm: the memory pass reads each
    // copy with its arm's state (the folder takes off the endings the arms
    // still share). Not into an arm that ends (the lines never run past
    // it), nor where an arm holds a join of its own or the arms' ends are
    // ifs again (the copies at most kMaxCopies), nor lines of a loop's.
    static constexpr u32 kMaxTail = 4, kMaxCopies = 4, kMaxFailures = 8, kMaxFailLines = 12;
    Value sink_tail(Value x, Value list, u32 from) {
        if (!x.is(Op::IF, 3) || !x[1].is_list() || !x[2].is_list()) return Value();
        const u32 n = list.size() - from;
        if (n == 0 || n > kMaxTail) return Value();
        const u32 lc = summary(list[list.size() - 1]).control;
        if (!(lc & C_ENDS) || (lc & (C_JUMPS | C_LEAVES | C_CALLS_OUT))) return Value();
        if (ends(x[1]) || ends(x[2])) return Value();
        // (r12: every path of the tail fails: its loops and ifs may be copied
        // with it - the message copied in words into the revert's data, then
        // the revert, of so many bytes or padded)
        const bool fails = !(lc & (C_HALTS | C_UNDEFINED));
        SmallVec<Value, 8> tail;
        u32 size = 0;
        for (u32 k = from; k < list.size(); ++k) {
            const Value y = list[k];
            if (y.is(Op::LABEL) || y.is(Op::LOOP_PATH) || y.is(Op::CONTINUE) || y.is(Op::GOTO)) return Value();
            if (y.is(Op::WHILE) || y.is(Op::IF) || y.is(Op::MERGED_IF)) {
                if (!fails || (summary(y).control & (C_HALTS | C_UNDEFINED | C_LEAVES | C_CALLS_OUT))) return Value();
                size += lines_in(y);
                if (size > kMaxFailLines) return Value();
            }
            tail.push_back(y);
        }
        // (the data of the last line raw memory whole, its length ending at
        // a merge variable - the end each arm sets, the data each arm
        // built: what one arm's state alone reads; data the join reads in
        // part already, or a hash of memory, isn't made more than one copy)
        // (r12) - or data some bytes of which are raw memory where a merge
        // variable points: the buffer each arm made at a place of its own,
        // `_13 = 256` on one path and `_13 = 192` on the other, its last bytes
        // read past the join, its words not: each arm's copy reads them
        SmallVec<Value, 4> ends_with;
        last_data(tail.back(), ends_with);
        if (ends_with.empty()) return Value();
        // (r12: or an error's message, a number each path left in a variable)
        if (fails && size == 0 && tail.back().is(Op::REVERT, 1))
            if (const Value s = sink_numbers(x, tail.span()); !s.nil()) return s;
        // (not one an arm sets to a word of memory as it reads it: what that
        // arm's state doesn't know either, its copy as raw as the one past
        // the join. r12: nor, for what a function returns, to a place past
        // such a word - `_1187 = mem[64]`, `_1187 + ceil32(return_data.size)`:
        // the arm lost its pointer, a write there may be of the pointer's word)
        auto merged = [&](Value e) {
            SmallVec<Value, 4> vs;
            names_of(e, vs);
            for (Value v : vs)
                if (sets_var(x[1], v) && sets_var(x[2], v) && !sets_raw(x[1], x[1], v, !fails) && !sets_raw(x[2], x[2], v, !fails))
                    return true;
            return false;
        };
        // (r12: and the buffer is one an arm made - it writes where it sets the
        // variable to point, or points it at a constant place: else each copy
        // reads there what the one past the join reads)
        auto made = [&](Value e) {
            SmallVec<Value, 4> vs;
            names_of(e, vs);
            for (Value v : vs)
                if (makes(x[1], x[1], v) || makes(x[2], x[2], v)) return true;
            return false;
        };
        const auto raw = [](Value e) { return e.is(Op::MEM, 1) && e[0].is(Op::RANGE, 2); };
        // (r12: or at one place, as many bytes as a merge variable says, both arms
        // having written there: each its message and how long it is - `_18 = 28` past
        // `mem[_61 + 260] = 'FINANCE_EXECUTE_PAYMENT_TIME'`, 27 past `'.._NUM'`)
        const auto placed_at = [&](Value e) {
            if (!raw(e)) return false;
            const Value at = e[0][0];
            // (or its place is the word of a pointer that an arm moves, each error
            // built where its arm left it: once the walk relates the end to the
            // pointer the data is `mem[mem[64] len 100]`, no variable in it)
            return (merged(at) && made(at)) || (merged(e[0][1]) && writes_near(x[1], at) && writes_near(x[2], at)) ||
                   (fails && moved_place(at, x));
        };
        bool placed = false, sized = false;
        for (Value d : ends_with) {
            placed = placed || placed_at(d);
            sized = sized || (raw(d) && merged(d[0][1]));
            if (d.is(Op::DATA))
                for (Value part : d.args()) placed = placed || placed_at(part);
        }
        if (!placed && !(sized && size == 0)) return Value();
        // (no join within the arms: the tail copied once, never on into
        // the joins of nested ifs - a copy per path there. r12: but a
        // revert's, of a buffer each path made at a place it knows - the
        // one end of a function's checks, each with its own message,
        // `_10 = 192` / `_10 = 256`... then `mem[_10 + 68] = mem[_41 + 32]`
        // and `revert with mem[_10 len 100]`: a check each, its message read)
        const bool failure = placed && fails;
        if (size > 0 && !failure) return Value();
        if (!failure && (joins(x[1]) || joins(x[2]))) return Value();
        if (copies(x[1]) + copies(x[2]) > (failure ? kMaxFailures : kMaxCopies)) return Value();
        // (at the end of each arm's path that goes on: a join within its last
        // if's arm is then followed by the tail in turn)
        return mk_like(x, std::span<const Value>({x[0], append_lines(x[1], tail.span()), append_lines(x[2], tail.span())}));
    }
    // the data the reverts or the returns that end l (a line, its branches)
    // give back
    static void last_data(Value l, SmallVec<Value, 4>& out) {
        if ((l.is(Op::REVERT) || l.is(Op::RETURN)) && l.size() >= 1) {
            out.push_back(l[0]);
        } else if (l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) {
            for (u32 i = 1; i < 3; ++i)
                if (l[i].is_list() && l[i].size() > 0) last_data(l[i][l[i].size() - 1], out);
        }
    }
    // the lines of l, those in it with it
    static u32 lines_in(Value l) {
        u32 n = l.is_list() ? 0 : 1;
        if (l.is_list() || l.is(Op::WHILE) || l.is(Op::IF) || l.is(Op::MERGED_IF))
            for (Value a : l.args())
                if (a.is_trace() || (l.is_list() && a.is_expr())) n += lines_in(a);
        return n;
    }
    // (r12) The same tail, a revert's, whose data reads variables each arm
    // leaves at a number of its own - the text of an error, `_7 = '77'` in the
    // one, `_7 = '82'` in the other, encoded and reverted with past the join
    // (the code of the two checks' ends shared) -: in each arm, with its
    // numbers - `revert with '77'` -, whatever joins it holds before (the
    // tail runs once after them). An arm that ends with an if whose branches
    // each leave a number of their own - three checks of one struct, two of
    // them in the first's branch (aave's validateFlashloanSimple) - gets the
    // tail as it is: its if is followed by it then, and the next pass puts it
    // in each of its branches.
    static Value sink_numbers(Value x, std::span<const Value> tail) {
        SmallVec<Value, 4> vs, from, in_then, in_else;
        names_of(tail.back()[0], vs);
        for (Value v : vs) {
            bool set = false;
            for (Value y : tail) set = set || sets_name(y, v);
            if (set) continue;
            const u32 na = number_ends(x[1], v), nb = na ? number_ends(x[2], v) : 0;
            if (nb == 0 || na + nb > (tail.size() == 1 ? kMaxFailures : kMaxCopies)) continue;
            const Value a = end_number(x[1], v), b = end_number(x[2], v);
            if (a == b && !a.nil()) continue;
            from.push_back(v);
            in_then.push_back(a.nil() ? v : a);
            in_else.push_back(b.nil() ? v : b);
        }
        if (from.empty()) return Value();
        const auto with_tail = [&](Value arm, std::span<const Value> to) {
            SmallVec<Value, 32> lines(arm.args());
            for (Value y : tail)
                if (const Value z = simplify_line(substitute(y, from.span(), to)); !z.nil()) {
                    if (z != y) cx().pcs.inherit(z, y);
                    lines.push_back(z);
                }
            return mk_trace(lines.span());
        };
        return mk_like(x, std::span<const Value>({x[0], with_tail(x[1], in_then.span()), with_tail(x[2], in_else.span())}));
    }
    // the line, or the list, l may set the variable v
    static bool sets_name(Value l, Value v) {
        const EffectSummary& s = summary(l);
        if (!(s.writes & S_VARS)) return false;
        if ((s.writes_any & S_VARS) || s.var_writes.nil()) return true;
        for (Value n : s.var_writes.args())
            if (n == v) return true;
        return false;
    }
    // how many copies of the lines after the arm t would each read the variable
    // v as one number: one where every path of t that goes on leaves it at the
    // same line (end_number), those of both branches of its last line, an if
    // both go on from; none where some path leaves it anything else
    static u32 number_ends(Value t, Value v) {
        if (!t.is_list() || t.size() == 0) return 0;
        if (!end_number(t, v).nil()) return 1;
        const Value l = t[t.size() - 1];
        if (!l.is(Op::IF, 3) || !l[1].is_list() || !l[2].is_list() || (ends(l[1]) && ends(l[2]))) return 0;
        check_stack();
        if (ends(l[1]) || ends(l[2])) return number_ends(ends(l[1]) ? l[2] : l[1], v);
        const u32 a = number_ends(l[1], v), b = a ? number_ends(l[2], v) : 0;
        return b ? a + b : 0;
    }
    // the number the variable v is where the path of the arm t that goes on
    // ends; NIL when it isn't one, or for more than one path
    static Value end_number(Value t, Value v) {
        for (u32 i = t.size(); i-- > 0;) {
            const Value l = t[i];
            if (!sets_name(l, v)) continue;
            if (l.is(Op::SETVAR, 2)) return l[1].is_int() ? l[1] : Value();
            if (!(l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) || ends(l[1]) == ends(l[2])) return Value();
            const Value on = ends(l[1]) ? l[2] : l[1];
            if (sets_name(on, v)) return on.is_list() ? end_number(on, v) : Value();
        }
        return Value();
    }
    // the variables e reads
    static void names_of(Value e, SmallVec<Value, 4>& out) {
        if (e.is_name()) {
            if (e.name_kind() == NameKind::TMP && std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
            return;
        }
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return;
        for (Value a : e.args()) names_of(a, out);
    }
    // p reads a word of memory at a constant place that an arm of the if x writes
    static bool moved_place(Value p, Value x) {
        if (!p.is_expr() || !p.has_flags(F_MEM)) return false;
        check_stack();
        if (p.is(Op::MEM, 1) && p[0].is(Op::RANGE, 2) && p[0][0].is_small() && p[0][1] == Value::small(32)) {
            for (u32 i = 1; i < 3; ++i)
                if (const EffectSummary& s = summary(x[i]); (s.writes & S_MEM) && !s.mem_writes.nil())
                    for (Value w : s.mem_writes.args())
                        if (w == p[0]) return true;
            return false;
        }
        for (Value a : p.args())
            if (moved_place(a, x)) return true;
        return false;
    }
    // the arm t sets the variable v: in its lines, or in the arms of its ifs
    static bool sets_var(Value t, Value v) {
        for (Value l : t.args()) {
            if (l.is(Op::SETVAR, 2) && l[0] == v) return true;
            if (l.is(Op::IF, 3))
                for (u32 i = 1; i < 3; ++i)
                    if (l[i].is_list() && sets_var(l[i], v)) return true;
        }
        return false;
    }
    // - to a read of memory, or (past) to a sum with a variable the arm sets to
    // one
    static bool sets_raw(Value arm, Value t, Value v, bool past) {
        for (Value l : t.args()) {
            if (l.is(Op::SETVAR, 2) && l[0] == v) {
                const Value x = l[1];
                if (x.is(Op::MEM, 1)) return true;
                if (past && x.is(Op::ADD))
                    for (Value a : x.args())
                        if (a.is_name(NameKind::TMP) && a != v && sets_raw(arm, arm, a, false)) return true;
            }
            if (l.is(Op::IF, 3))
                for (u32 i = 1; i < 3; ++i)
                    if (l[i].is_list() && sets_raw(arm, l[i], v, past)) return true;
        }
        return false;
    }
    // the arm sets v (in t, a part of it) to a number, or to a place it writes
    // some bytes of, or some bytes past
    static bool makes(Value arm, Value t, Value v) {
        for (Value l : t.args()) {
            if (l.is(Op::SETVAR, 2) && l[0] == v && (l[1].is_int() || writes_near(arm, l[1]))) return true;
            if (l.is(Op::IF, 3))
                for (u32 i = 1; i < 3; ++i)
                    if (l[i].is_list() && makes(arm, l[i], v)) return true;
        }
        return false;
    }
    static bool writes_near(Value t, Value place) {
        constexpr i64 kNear = 4096;
        for (Value l : t.args()) {
            if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2)) {
                const auto d = alg::const_diff(l[0][0], place);
                if (d && d->is_small() && d->small_val() > -kNear && d->small_val() < kNear) return true;
            }
            if (l.is(Op::IF, 3) || l.is(Op::WHILE, 4))
                for (Value a : l.args())
                    if (a.is_trace() && writes_near(a, place)) return true;
        }
        return false;
    }
    // an if within t whose branches both go on (a join), at any depth
    static bool joins(Value t) {
        if (!t.is_list()) return false;
        for (Value l : t.args()) {
            if (!l.is_expr()) continue;
            if ((l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) && !ends(l[1]) && !ends(l[2])) return true;
            for (Value a : l.args())
                if (a.is_list() && joins(a)) return true;
        }
        return false;
    }
    // the ends of an arm's paths the tail would be copied to: its last line
    // an if, those of its branches (none of one that ends)
    static u32 copies(Value arm) {
        if (ends(arm)) return 0;
        if (!arm.is_list() || arm.size() == 0) return 1;
        const Value l = arm[arm.size() - 1];
        if (l.is(Op::IF, 3) && l[1].is_list() && l[2].is_list()) return copies(l[1]) + copies(l[2]);
        return 1;
    }
    static bool ends(Value arm) { return (summary(arm).control & C_ENDS) != 0; }

    // lines that set variables and write memory alone - the last one, maybe
    // (r12), ending the run with bytes
    static bool flat(Value t) {
        for (u32 i = 0; i < t.size(); ++i)
            if (!t[i].is(Op::SETVAR, 2) && !t[i].is(Op::SETMEM, 2) && !(i + 1 == t.size() && ending(t[i]))) return false;
        return true;
    }
    static bool ending(Value x) { return x.is(Op::REVERT, 1) || x.is(Op::RETURN, 1); }

    // the lines of t with the terms replaced, each simplified (a write of
    // no bytes dropped); NIL where a line is no more such a line
    static Value rewrite(Value t, std::initializer_list<Value> from, std::initializer_list<Value> to) {
        Memo<Value, Value> memo;
        const std::span<const Value> f(from.begin(), from.size()), o(to.begin(), to.size());
        SmallVec<Value, 16> out;
        for (Value x : t.args()) {
            const Value y = simplify_line(replace_terms(x, f, o, memo));
            if (y.nil()) continue;
            if (!y.is(Op::SETVAR, 2) && !y.is(Op::SETMEM, 2) && !(ending(x) && ending(y))) return Value();
            out.push_back(y);
        }
        return mk_trace(out.span());
    }

    // the lines of t with its own variables written where they're read (a
    // variable set once in the whole trace, there, read in the lines after
    // it alone, of a value that reads no memory nor msize nor a variable
    // set after it): the lines both arms' meanings are compared by
    Value own_written(Value t) {
        std::vector<Value> lines(t.args().begin(), t.args().end());
        for (usize i = 0; i < lines.size(); ++i) {
            const Value l = lines[i];
            if (!l.is(Op::SETVAR, 2) || l[1].has_flags(F_MEM | F_MSIZE)) continue;
            const Value v = l[0];
            if (sets(whole_, v) != 1) continue;
            u32 here = 0;
            bool ok = true;
            for (usize j = i + 1; j < lines.size() && ok; ++j) {
                here += reads(lines[j], v);
                if (lines[j].is(Op::SETVAR, 2) && reads(l[1], lines[j][0])) ok = false;
            }
            if (!ok || here != reads(whole_, v)) continue;
            const Value f[1] = {v}, o[1] = {l[1]};
            for (usize j = i + 1; j < lines.size(); ++j) {
                const Value y = simplify_line(substitute(lines[j], f, o));
                if (y.nil()) return t;
                lines[j] = y;
            }
            lines.erase(lines.begin() + i);
            --i;
        }
        return mk_trace(std::span<const Value>(lines));
    }

    // v is read by a value the free pointer's word is set to
    bool feeds_free_pointer(Value v) {
        if (!fp_seen_) {
            fp_seen_ = true;
            fp_values(whole_);
        }
        for (Value x : fp_)
            if (reads(x, v)) return true;
        return false;
    }
    void fp_values(Value e) {
        if (!(e.is_expr() || e.is_list())) return;
        if (!seen_.insert(e.raw()).second) return;
        check_stack();
        if (e.is(Op::SETMEM, 2) && e[0].is(Op::RANGE, 2) && is_int(e[0][0], 64) && is_int(e[0][1], 32)) {
            fp_.push_back(e[1]);
            return;
        }
        for (Value a : e.args()) fp_values(a);
    }

    // the reads of the variable v in e (each occurrence once)
    u32 reads(Value e, Value v) {
        if (e == v) return 1;
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return 0;
        const Key2 k{e.raw(), v.raw()};
        if (const u32* r = counts_.find(k)) return *r;
        u32 n = 0;
        // (a SETVAR's name is set, not read)
        for (u32 i = e.is(Op::SETVAR, 2) ? 1 : 0; i < e.size(); ++i) n += reads(e[i], v);
        counts_.put(k, n);
        return n;
    }
    // the SETVARs of v in e
    u32 sets(Value e, Value v) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return 0;
        if (e.is(Op::SETVAR, 2)) return e[0] == v ? 1 : 0;
        const Key2 k{e.raw(), ~v.raw()};
        if (const u32* r = counts_.find(k)) return *r;
        u32 n = 0;
        for (Value a : e.args()) n += sets(a, v);
        counts_.put(k, n);
        return n;
    }

    Value whole_;
    Memo<Key2, u32> counts_;
    bool fp_seen_ = false;
    std::vector<Value> fp_;              // (the values the free pointer's word is set to)
    std::unordered_set<u64> seen_;
};

// ---- (r11) a merge variable that is the end of ranges from one base ----
//
// `if ...: _21 = _23 + a else: _21 = _23 + b`, then `call ... args mem[_23
// len _21 - _23]`: the end of the bytes an encoder wrote at _23, set on two
// paths (a merge variable: no one value to fold), read only as that end - a
// range from _23 to it. The variable as the length instead - `_21 = a`,
// `_21 = b`, `mem[_23 len _21]`: the same values, no difference of two
// pointers left. Where every read of the variable is such a range's length
// (`v - B`, or with more added to it - none of B's terms -, B the start of
// one of them, one B for all), B a stable value (no read of the state, its
// variables set once; or nothing of it changed between the uses of the
// variable: one_base) that every value the variable is set to has as a part
// (its terms, their coefficients: `B + d`).
// (r12) - or B a merge variable as well, set right before v on every path that
// sets v, and on no other: `_26 = 512`, `_28 = 580` on one, 480 and 548 on the
// other. Wherever v is read, both are what one path set them to, and v - B is
// the difference of the two values: `_28 = 68` on both, `mem[_26 len _28]`.
class RebaseEnds {
public:
    Value run(Value trace) {
        trace_ = trace;
        collect(trace);
        for (auto& [raw, c] : cands_) {
            if (c.uses.empty() || c.values.size() < 2) continue;
            const Value v = c.var;
            const bool alone = (!c.base.has_flags(F_VOLATILE) && stable(c.base)) || one_base(v, c.base);
            if (!alone && !paired(c)) continue;
            const alg::Linear lb = alg::linear(c.base);
            bool ok = true;
            for (Value val : alone ? std::span<const Value>(c.values) : std::span<const Value>()) {
                const alg::Linear lr = alg::linear(alg::sub(val, c.base));
                for (const alg::LinTerm& t : lb.terms)
                    if (!is_int(lr.coeff_of(t.term), 0)) ok = false;
            }
            if (!ok) continue;
            // (every read of v one of those lengths)
            u64 in_ranges = 0;
            for (const Use& u : c.uses) in_ranges += count(trace, u.range, Value());
            if (in_ranges != count(trace, v, v)) continue;
            todo_.emplace(raw, &c);
        }
        if (todo_.empty()) return trace;
        Memo<Value, Value> memo;
        return rewrite(trace, memo);
    }

private:
    // a range whose length is v - B + more
    struct Use {
        Value range, more;
    };
    struct Cand {
        Value var, base;
        std::vector<Value> values, ranges;  // what it is set to; the ranges whose length reads it
        std::vector<Use> uses;
        std::unordered_map<u64, Value> less;  // (paired: v's SETVARs, what v - B is there)
    };
    // nothing of base's terms left in more (a constant base: more 0), nor v
    static bool free_of(Value more, Value base, Value v) {
        if (more == small(0)) return true;
        const alg::Linear lb = alg::linear(base), lm = alg::linear(more);
        for (const alg::LinTerm& t : lb.terms)
            if (!is_int(lm.coeff_of(t.term), 0)) return false;
        return !lb.terms.empty() && !reads(more, v);
    }
    // (r12) c's base is a merge variable set right before v in each list that
    // sets v - SETVARs between the two at most, of names neither value reads -
    // and in no other: c.less, of each SETVAR of v
    bool paired(Cand& c) {
        const Value b = c.base, v = c.var;
        if (!b.is_name(NameKind::TMP) || b == v || setvars(trace_, b) != setvars(trace_, v)) return false;
        std::vector<Value> todo{trace_};
        std::unordered_set<u64> seen;
        while (!todo.empty()) {
            const Value e = todo.back();
            todo.pop_back();
            if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR) || !seen.insert(e.raw()).second) continue;
            poll();
            for (Value a : e.args()) todo.push_back(a);
            if (!e.is_list()) continue;
            u32 at = 0, sets_b = 0, sets_v = 0;  // (at: b's SETVAR, + 1)
            for (u32 i = 0; i < e.size(); ++i) {
                const Value l = e[i];
                if (!l.is(Op::SETVAR, 2)) {
                    at = 0;
                } else if (l[0] == b) {
                    at = i + 1;
                    ++sets_b;
                } else if (l[0] == v) {
                    if (!at || ++sets_v > 1) return false;
                    const Value from = e[at - 1][1], to = l[1];
                    for (u32 k = at; k < i; ++k)
                        if (count(from, e[k][0], Value()) || count(to, e[k][0], Value())) return false;
                    const Value d = count(to, b, Value()) ? alg::sub(to, b) : alg::sub(to, from);
                    if (count(d, b, Value())) return false;
                    const auto [it, fresh] = c.less.try_emplace(l.raw(), d);
                    if (!fresh && it->second != d) return false;
                }
            }
            if (sets_b != sets_v) return false;
        }
        return !c.less.empty();
    }

    void collect(Value trace) {
        std::vector<Value> todo{trace};
        std::unordered_set<u64> seen;
        while (!todo.empty()) {
            const Value e = todo.back();
            todo.pop_back();
            if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR) || !seen.insert(e.raw()).second) continue;
            poll();
            if (e.is(Op::SETVAR, 2) && e[0].is_name(NameKind::TMP)) {
                Cand& c = cands_[e[0].raw()];
                c.var = e[0];
                c.values.push_back(e[1]);
            }
            if (e.is(Op::RANGE, 2) && e[1].has_flags(F_VAR)) {
                const alg::Linear ll = alg::linear(e[1]);
                for (const alg::LinTerm& t : ll.terms) {
                    if (!t.term.is_name(NameKind::TMP) || !is_int(t.coeff, 1)) continue;
                    Cand& c = cands_[t.term.raw()];
                    c.var = t.term;
                    c.ranges.push_back(e);
                }
            }
            for (Value a : e.args()) todo.push_back(a);
        }
        // (r12: `v - B` and more, B the lowest start of such a range: `v - B +
        // ceil32(n) + 64` bytes from B, a range from B + 4)
        for (auto& [raw, c] : cands_) {
            for (Value r : c.ranges) {
                const auto d = c.base.nil() ? std::nullopt : alg::const_diff(c.base, r[0]);
                if (c.base.nil() ? own_length(r, r[0], c.var) : d && d->is_small() && d->small_val() > 0 && own_length(r, r[0], c.var))
                    c.base = r[0];
            }
            if (c.base.nil()) continue;
            for (Value r : c.ranges)
                if (own_length(r, c.base, c.var)) c.uses.push_back(Use{r, alg::sub(alg::add(r[1], c.base), c.var)});
        }
    }
    // the length of r is v - base and more
    static bool own_length(Value r, Value base, Value v) { return free_of(alg::sub(alg::add(r[1], base), v), base, v); }

    // B's variables set once each in the trace, in no loop (the same value
    // wherever it's read)
    bool stable(Value b) {
        if (b.is_name()) return b.is_name(NameKind::TMP) && setvars(trace_, b) == 1 && !loop_sets(trace_, b);
        if (!(b.is_expr() || b.is_list())) return true;
        for (Value a : b.args())
            if (!stable(a)) return false;
        return true;
    }
    static bool in(Value names, Value x) {
        if (!names.is_list()) return true;  // (not known: any)
        for (Value n : names.args())
            if (n == x) return true;
        return false;
    }
    static bool sets(Value x, Value name) {
        const EffectSummary& s = summary(x);
        return (s.writes & S_VARS) && ((s.writes_any & S_VARS) || in(s.var_writes, name));
    }
    static bool reads(Value x, Value name) {
        const EffectSummary& s = summary(x);
        return (s.reads & S_VARS) && ((s.reads_any & S_VARS) || in(s.var_reads, name));
    }
    static bool names(Value x, Value name) { return sets(x, name) || reads(x, name); }
    // a loop of list, at any depth, sets name
    static bool loop_sets(Value list, Value name) {
        if (!list.is_list()) return false;
        check_stack();
        for (Value l : list.args()) {
            if (!l.is_expr() || !sets(l, name)) continue;
            if (l.is(Op::WHILE) || l.is(Op::LOOP_PATH)) return true;
            if ((l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) && (loop_sets(l[1], name) || loop_sets(l[2], name))) return true;
        }
        return false;
    }
    // (r12) v and the base b its uses are from: no line from the first that
    // sets or reads v to the last one sets a variable of b, and v is set on
    // every path among them before it is read there - what v is set to and what
    // is read of it have one b, whatever sets b before those lines and after
    // them. The lines are those of the innermost list that has them all: of one
    // iteration of each loop around it. (The free pointer of a loop's
    // iteration, a variable now: `_243 = _18 + 32 * bool(_239) + 68`, the call's
    // `mem[_18 len _243 - _18]`, then `_18 = _18 + ceil32(return_data.size)`.)
    bool one_base(Value v, Value b) {
        Value list = trace_;
        u32 from = 0, to = 0;
        for (;;) {
            check_stack();
            u32 n = 0;
            for (u32 i = 0; i < list.size(); ++i)
                if (names(list[i], v)) {
                    if (n++ == 0) from = i;
                    to = i;
                }
            if (n == 0) return false;
            if (n > 1) break;
            const Value l = list[from];
            Value inner;
            if ((l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) && !names(l[0], v) && names(l[1], v) != names(l[2], v))
                inner = names(l[1], v) ? l[1] : l[2];
            else if (l.is(Op::WHILE, 4) && !names(l[0], v) && !names(l[3], v))
                inner = l[1];
            if (!inner.is_list()) break;
            list = inner;
        }
        // (nor changes what else b reads - the size of the last call's data -,
        // even past v's last read in it: a line that calls with `mem[B len v -
        // B]` leaves another size)
        for (u32 i = from; i <= to; ++i)
            if (changes(summary(list[i]), summary(b)) && !(i == to && only_reads(list[i], v))) return false;
        return set_first(list.args().subspan(from, to - from + 1), v, false).has_value();
    }
    // l reads what it reads of v before it changes anything: a line that is no
    // if, no loop
    static bool only_reads(Value l, Value v) {
        return l.is_expr() && !l.is(Op::SETVAR) && !l.is(Op::IF) && !l.is(Op::MERGED_IF) && !l.is(Op::WHILE) &&
               !l.is(Op::LOOP_PATH) && !l.is(Op::LABEL) && !sets(l, v);
    }
    // v is set past the lines, on every path that goes on (have: it was before
    // them); nullopt: a line reads it where no line set it
    static std::optional<bool> set_first(std::span<const Value> lines, Value v, bool have) {
        check_stack();
        for (Value l : lines) {
            if (have) return true;
            if (!names(l, v)) continue;
            if (l.is(Op::SETVAR, 2)) {
                if (reads(l[1], v)) return std::nullopt;
                have = l[0] == v;
            } else if ((l.is(Op::IF, 3) || l.is(Op::MERGED_IF, 3)) && l[1].is_list() && l[2].is_list()) {
                if (reads(l[0], v)) return std::nullopt;
                const auto t = set_first(l[1].args(), v, false), e = set_first(l[2].args(), v, false);
                if (!t || !e) return std::nullopt;
                have = (*t || ends(l[1])) && (*e || ends(l[2]));
            } else if (l.is(Op::WHILE, 4) && l[1].is_list()) {
                // (none of its iterations run, it may be)
                if (names(l[0], v) || names(l[3], v) || !set_first(l[1].args(), v, false)) return std::nullopt;
            } else {
                return std::nullopt;
            }
        }
        return have;
    }
    // the SETVARs of v in e (each occurrence)
    u64 setvars(Value e, Value v) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return 0;
        if (e.is(Op::SETVAR, 2)) return e[0] == v ? 1 : 0;
        const Key2 k{e.raw(), ~v.raw()};
        if (const u64* r = counts_.find(k)) return *r;
        u64 n = 0;
        for (Value a : e.args()) n += setvars(a, v);
        counts_.put(k, n);
        return n;
    }

    // the occurrences of target in e (each once; var: target is a variable,
    // its name a SETVAR sets not counted)
    u64 count(Value e, Value target, Value var) {
        if (e == target) return 1;
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return 0;
        const Key2 k{e.raw(), target.raw()};
        if (const u64* r = counts_.find(k)) return *r;
        u64 n = 0;
        for (u32 i = !var.nil() && e.is(Op::SETVAR, 2) ? 1 : 0; i < e.size(); ++i) n += count(e[i], target, var);
        counts_.put(k, n);
        return n;
    }

    Value rewrite(Value e, Memo<Value, Value>& memo) {
        if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
        if (const Value* r = memo.find(e)) return *r;
        check_stack();
        Value r;
        if (e.is(Op::SETVAR, 2) && todo_.contains(e[0].raw())) {
            const Cand& c = *todo_.at(e[0].raw());
            const auto it = c.less.find(e.raw());
            r = mk(Op::SETVAR, e[0], it != c.less.end() ? it->second : alg::sub(e[1], c.base));
        } else if (const Value n = e.is(Op::RANGE, 2) && e[1].has_flags(F_VAR) ? ranged(e) : Value(); !n.nil()) {
            r = mem::make_range(e[0], n);
        } else {
            SmallVec<Value, 8> args;
            bool changed = false;
            for (Value a : e.args()) {
                const Value x = rewrite(a, memo);
                changed |= x != a;
                args.push_back(x);
            }
            r = changed ? mk_like_checked(e, args.span()) : e;
        }
        memo.put(e, r);
        return r;
    }
    // the length of range with the variables rebased in it, each what it was
    // less its base now (NIL: none of them there - each read of one is a term
    // of such a length)
    Value ranged(Value range) const {
        Value n = range[1];
        for (const alg::LinTerm& t : alg::linear(range[1]).terms)
            if (const auto it = todo_.find(t.term.raw()); it != todo_.end()) n = alg::add(n, it->second->base);
        return n == range[1] ? Value() : n;
    }

    Value trace_;
    std::unordered_map<u64, Cand> cands_;
    std::unordered_map<u64, const Cand*> todo_;
    Memo<Key2, u64> counts_;
};

}  // namespace

// (AlignIfs::unified, for a value: e with what its arm knows of the count n -
// n rounded down is n rounded up less 2^b, n % 2^b is 2^b more than n less that
// - is what both arms set, where it is t once n % 2^b is 0)
Value aligned_value(Value cond, Value t, Value e) {
    bool zero = false;
    const Value c = alignment(cond, zero);
    if (c.nil() || t.nil() || e.nil()) return Value();
    if (!zero) std::swap(t, e);
    SmallVec<Value, 4> ns;
    ns.push_back(c[3]);
    {
        // (the count as the aligned arm has it, the other's rounded: `n` and
        // `floor32(n)`, a mask of its own where n is one)
        MemoSet<Value> seen;
        align_candidates(c, t, ns, seen);
        align_candidates(c, e, ns, seen);
    }
    const auto with = [](Value v, std::initializer_list<Value> from, std::initializer_list<Value> to) {
        Memo<Value, Value> memo;
        return simplify_word(replace_terms(v, std::span<const Value>(from.begin(), from.size()),
                                           std::span<const Value>(to.begin(), to.size()), memo));
    };
    const Value k = Value::name(NameKind::TMP, kOpaque);
    for (Value n : ns) {
        const AlignForms a = align_forms_of(n, c[0].small_val());
        if (a.mod != c) continue;
        const Value both = with(e, {a.ceil, a.floor, a.mod}, {k, alg::add(small(-a.unit), k), alg::add(small(a.unit), n, alg::neg(k))});
        if (with(both, {k}, {n}) == with(t, {a.ceil, a.floor, a.mod}, {n, n, small(0)})) return with(both, {k}, {a.ceil});
    }
    return Value();
}

Value align_ifs(Value trace) {
    if (!trace.is_list() || run_flags().msize) return trace;
    trace = RebaseEnds{}.run(trace);
    return AlignIfs(trace).trace(trace);
}

Value cleanup_conds(Value trace) { return conds_trace(align_ifs(trace)); }
Value min_ifs(Value trace) { return min_trace(trace); }
Value short_circuits(Value trace) { return sc_trace(trace); }

}  // namespace pan::simplify
