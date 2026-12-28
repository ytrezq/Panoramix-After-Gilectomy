// cleanup_mems' backward walk (mems.cpp's header, 2): the memory live - read
// later on some path - carried from the end of the trace to its start, a
// SETMEM no read may see dropped. At a CONTINUE / GOTO, whatever the loop
// reads anywhere is live; an INTERNAL, a LEAVE, an UNDEFINED read all of it.
#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/memo.hpp"
#include "loops/loops.hpp"
#include "mem/memory.hpp"
#include "mem/why.hpp"
#include "simplify/effects.hpp"
#include "simplify/floor.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

namespace pan::simplify {

// e with each read `from` (a MEM node, hash-consed) replaced by `to`
Value replace_read(Value e, Value from, Value to) {
    if (e == from) return to;
    if (!e.has_flags(F_MEM) || !(e.is_expr() || e.is_list())) return e;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value n = replace_read(a, from, to);
        changed |= n != a;
        args.push_back(n);
    }
    if (!changed) return e;
    return e.is_list() ? mk_list(args.span(), ListKind(e.node()->op)) : alg::apply(e.op(), args.span());
}

namespace {

// The floors before each line of a trace (floor.hpp), for the backward walk:
// a forward walk first, carrying them as the forward pass does, each line's
// kept by its place: its list, its index and the place of the list (a
// context, the places the walk went through: a list hash-consed into
// several places has the floors of each, which the backward walk, at each
// place in turn, asks for with the same context). Two places of one key
// (a collision of contexts) keep the floors both have.
class FloorsAt {
public:
    void walk(Value t, const alg::Facts& f) { (void)list(t, f, 0); }
    // the floors before line i of the list t at context ctx (nullptr: none known)
    const alg::Facts* at(Value t, u32 i, u64 ctx) const { return memo_.find(Key3{t.raw(), i, ctx}); }
    // (r6 49) the same with the floor of a word known to be a name plus a
    // constant there made of that name (bumped_) - another lower bound of
    // the word, one that places what the name's buffer holds apart from
    // what is past the word (nullptr: none)
    const alg::Facts* alt_at(Value t, u32 i, u64 ctx) const {
        const alg::Facts* a = alt_.find(Key3{t.raw(), i, ctx});
        return a && !a->empty() ? a : nullptr;
    }
    // (r12) the conditions of the path to the write at line i, those nothing
    // since changed (nullptr: none known)
    const alg::Facts* conds_at(Value t, u32 i, u64 ctx) const {
        const alg::Facts* c = path_.find(Key3{t.raw(), i, ctx});
        return c && !c->empty() ? c : nullptr;
    }
    // the context of the lists of line i of t (at ctx), branch b (1: then,
    // or a loop's body; 2: else)
    static u64 sub(Value t, u32 i, u64 ctx, u64 b) {
        u64 h = ctx ^ 0x9e3779b97f4a7c15ull;
        for (u64 x : {u64(t.raw()), u64(i), b}) {
            h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h *= 0xff51afd7ed558ccdull;
        }
        return h | 1;  // (never 0, the root's)
    }

private:
    alg::Facts list(Value t, alg::Facts f, u64 ctx) {
        if (!t.is_list()) return f;
        check_stack();
        for (u32 i = 0; i < t.size(); ++i) {
            poll();
            note(t, i, ctx, f);
            if (t[i].is(Op::SETMEM, 2)) note_conds(t, i, ctx);
            f = line(t, i, ctx, f);
        }
        return f;
    }
    alg::Facts line(Value t, u32 i, u64 ctx, const alg::Facts& f) {
        const Value l = t[i];
        if (!l.is_expr()) return f;
        switch (l.op()) {
            case Op::IF:
            case Op::MERGED_IF: {
                const std::vector<WordName> n0 = names_;
                const std::vector<Bumped> b0 = bumped_;
                const alg::Facts c0 = conds_;
                conds_ = with_cond(c0, l[0], true);
                const alg::Facts ft = list(l[1], f, sub(t, i, ctx, 1));
                const alg::Facts ct = conds_;
                std::vector<WordName> nt = std::move(names_);
                std::vector<Bumped> bt = std::move(bumped_);
                names_ = n0;
                bumped_ = b0;
                conds_ = with_cond(c0, l[0], false);
                const alg::Facts fe = list(l[2], f, sub(t, i, ctx, 2));
                const bool t_ends = ends(l[1]), e_ends = ends(l[2]);
                if (t_ends && !e_ends) return fe;
                if (e_ends && !t_ends) {
                    names_ = std::move(nt);
                    bumped_ = std::move(bt);
                    conds_ = ct;
                    return ft;
                }
                if (t_ends && e_ends) return f;  // (nothing after it runs)
                conds_ = both_hold(kept_conditions(c0, l), ct, conds_);
                // (what both branches keep)
                std::erase_if(names_, [&](const WordName& w) {
                    for (const WordName& x : nt)
                        if (x.addr == w.addr && x.name == w.name) return false;
                    return true;
                });
                std::erase_if(bumped_, [&](const Bumped& w) {
                    for (const Bumped& x : bt)
                        if (x.addr == w.addr && x.name == w.name && x.k == w.k) return false;
                    return true;
                });
                return floor_join(alg::Facts{}, f, ft, fe);
            }
            case Op::WHILE: {
                names_.clear();
                bumped_.clear();
                const alg::Facts head = floor_loop(f, l);
                // (at every head: the conditions no iteration changes)
                const alg::Facts ch = kept_conditions(conds_, l);
                conds_ = with_cond(ch, l[0], true);
                (void)list(l[1], head, sub(t, i, ctx, 1));
                names_.clear();
                bumped_.clear();
                conds_ = loops::summary(l).breaks ? ch : with_cond(ch, l[0], false);
                return floor_exit(head, l);
            }
            case Op::LABEL:
                names_.clear();
                bumped_.clear();
                conds_ = alg::Facts{};
                return alg::Facts{};
            case Op::LOOP_PATH:
                names_.clear();
                bumped_.clear();
                conds_ = alg::Facts{};
                (void)list(l[0], alg::Facts{}, sub(t, i, ctx, 1));
                names_.clear();
                bumped_.clear();
                conds_ = alg::Facts{};
                return alg::Facts{};
            default: break;
        }
        const alg::Facts r = floor_transfer(f, l);
        note_names(l, f);
        conds_ = kept_conditions(conds_, l);
        if (has_access_bounds(l)) {
            SmallVec<Value, 2> ran;
            access_bounds(l, facts_with(r, conds_), ran);
            for (Value c : ran) conds_ = with_cond(conds_, c, true);
        }
        return r;
    }
    void note_conds(Value t, u32 i, u64 ctx) {
        bool ins = false;
        alg::Facts& slot = path_.slot(Key3{t.raw(), i, ctx}, &ins);
        if (ins)
            slot = conds_;
        else if (!(slot == conds_))
            slot = alg::Facts{};
    }
    alg::Facts conds_;  // (r12) the conditions of the path, where the walk is
    // the names a line changes forgotten (f: the floors before it, with
    // which its writes are placed), the one it sets to a word's read noted;
    // a write of that word whose value reads it - the free pointer moved,
    // `mem[64] = mem[64] + 96` past `_58 = mem[64]` - noted as the word's
    // value, the name plus a constant (bumped_)
    void note_names(Value l, const alg::Facts& f) {
        const EffectSummary& s = summary(l);
        // (the word's write: its value with the name for the word's read)
        Bumped made{};
        bool make = false;
        if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][0].is_small() && l[0][0].small_val() >= 0 &&
            l[0][1] == Value::small(32) && l[1].is(Op::SIZED, 2) && l[1][0] == Value::small(32)) {
            const u64 a = u64(l[0][0].small_val());
            for (const WordName& w : names_)
                if (w.addr == a) {
                    const Value v = replace_read(l[1][1], mk(Op::MEM, l[0]), w.name);
                    const auto k = alg::const_diff(v, w.name);
                    if (v != l[1][1] && k && k->is_small() && k->small_val() >= 0 && k->small_val() < (i64(1) << 32)) {
                        made = Bumped{a, w.name, *k};
                        make = true;
                    }
                }
        }
        auto forget = [&](auto& v, auto addr_of, auto name_of) {
            if (v.empty()) return;
            if (s.writes & S_VARS) {
                if ((s.writes_any & S_VARS) || s.var_writes.nil()) {
                    v.clear();
                    return;
                }
                std::erase_if(v, [&](const auto& w) {
                    for (Value x : s.var_writes.args())
                        if (x == name_of(w)) return true;
                    return false;
                });
            }
            if (s.writes & S_MEM) {
                if ((s.writes_any & S_MEM) || s.mem_writes.nil()) {
                    v.clear();
                    return;
                }
                std::erase_if(v, [&](const auto& w) {
                    const Value wr = mem::make_range(Value::small(i64(addr_of(w))), Value::small(32));
                    for (Value x : s.mem_writes.args())
                        if (!x.is(Op::RANGE, 2) || mem::overlaps(x, wr, &f) != Tri::False) return true;
                    return false;
                });
            }
        };
        forget(names_, [](const WordName& w) { return w.addr; }, [](const WordName& w) { return w.name; });
        forget(bumped_, [](const Bumped& b) { return b.addr; }, [](const Bumped& b) { return b.name; });
        if (make && bumped_.size() < 8) bumped_.push_back(made);
        if (l.is(Op::SETVAR, 2) && l[0].is_name() && l[1].is(Op::MEM, 1) && l[1][0].is(Op::RANGE, 2) &&
            l[1][0][0].is_small() && l[1][0][0].small_val() >= 0 && l[1][0][1] == Value::small(32)) {
            const u64 a = u64(l[1][0][0].small_val());
            std::erase_if(names_, [&](const WordName& w) { return w.addr == a; });
            if (names_.size() < 8) names_.push_back(WordName{a, l[0]});
        }
    }
    // a word at a constant place known to be a name plus a constant k
    struct Bumped {
        u64 addr;
        Value name;
        Value k;
    };
    std::vector<Bumped> bumped_;
    struct WordName {
        u64 addr;
        Value name;
    };
    std::vector<WordName> names_;
    void note(Value t, u32 i, u64 ctx, const alg::Facts& f) {
        {
            // (the alternative floors: an empty one where none, or where two
            // places of the key have different ones)
            alg::Facts alt;
            if (!bumped_.empty() && f.any_floor()) {
                alt = f;
                for (const Bumped& b : bumped_) alt = alt.with_floor(b.addr, alg::add(b.name, b.k));
            }
            bool ins = false;
            alg::Facts& slot = alt_.slot(Key3{t.raw(), i, ctx}, &ins);
            if (ins)
                slot = alt;
            else if (!(slot == alt))
                slot = alg::Facts{};
        }
        bool ins = false;
        alg::Facts& slot = memo_.slot(Key3{t.raw(), i, ctx}, &ins);
        if (ins || slot == f) {
            slot = f;
            return;
        }
        // (the floors both places have, the same)
        alg::Facts common;
        f.each_newest_first([&](const alg::Fact& x) {
            if (x.kind == alg::FactKind::Floor && slot.floor_of(x.a) == x.b) common = common.with_floor(x.a, x.b);
            return true;
        });
        slot = common;
    }
    Memo<Key3, alg::Facts> memo_;
    Memo<Key3, alg::Facts> alt_;
    Memo<Key3, alg::Facts> path_;
};

constexpr usize kMaxLive = 64;

struct Live {
    bool all = false;
    std::vector<Value> ranges;  // RANGEs that may be read later
    bool msize = false;         // msize may be read later (the trace reads it)
    // (why.hpp) what made it all: the cause, the line, the range
    const char* why = "";
    Value why_line, why_range;

    void everything(const char* cause, Value line, Value range) {
        if (!all) {
            why = cause;
            why_line = line;
            why_range = range;
        }
        all = true;
        ranges.clear();
    }
    void add(Value r) {
        if (all) return;
        for (Value x : ranges)
            if (x == r) return;
        ranges.push_back(r);
        if (ranges.size() > kMaxLive) everything("too many ranges", Value(), r);
    }
    void unite(const Live& o) {
        msize = msize || o.msize;
        if (o.all) {
            everything(o.why, o.why_line, o.why_range);
            return;
        }
        for (Value r : o.ranges) add(r);
    }
    // (the floors given to these hold before the line asked about, or
    // throughout a compound one: floors_through. A live range is read after
    // the line: when the line may change what it reads, it also may write
    // the bytes that range's address or length reads - live too, the summary
    // of the read having them - so the decisions below stay with ranges the
    // line leaves as they were, where the floors before it hold)
    static bool may_overlap(Value w, Value r, const alg::Facts* floors) {
        if (overlaps(w, r) == Tri::False) return false;
        if (!floors || !floors->any_floor()) return true;
        return mem::overlaps(w, r, floors) != Tri::False;
    }
    // a write of w may be read later
    bool read(Value w, const alg::Facts* floors = nullptr) const {
        if (all) return true;
        for (Value r : ranges)
            if (may_overlap(w, r, floors)) return true;
        return false;
    }
    // (r12) the same with the conditions of the path to the write (conds), which
    // hold where it is and of the live ranges' words too - a range is what it
    // is before the lines after the write -, and with what the two accesses say
    // of their places: each ran, its bytes are below 2^64 (a path that never
    // gets to the read sees nothing of the write). Asked of the pairs the
    // floors leave open: an encoder's buffer, past the array that a call
    // returned and that the return line reads where it was - `mem[_5 + 256 len
    // 32 * n]`, _5 the offset the call gave, `_5 + 32 * n + 256 <=
    // return_data.size + 224` checked, the buffer at `ceil32(return_data.size) +
    // 224` or past it. asks: how many such questions are left.
    bool read_on_path(Value w, const alg::Facts* floors, const alg::Facts& conds, u32& asks) const {
        if (all || !w.is(Op::RANGE, 2)) return true;
        for (Value r : ranges)
            if (overlaps(w, r) == Tri::True) return true;
        std::optional<alg::Facts> tests;
        for (Value r : ranges) {
            if (!may_overlap(w, r, floors)) continue;
            if (!r.is(Op::RANGE, 2) || asks == 0) return true;
            --asks;
            if (!tests) tests = facts_with(floors ? *floors : alg::Facts{}, conds);
            const Value of[4] = {w[0], w[1], r[0], r[1]};
            const alg::Facts both = accessed(tests->relevant_to(of), {w, r});
            if (mem::overlaps(w, r, &both) != Tri::False) return true;
        }
        return false;
    }
    // before a line that changes what a live range reads (its address,
    // its length: memory...), that range isn't the same bytes: anything may
    // be read; before an assignment of variables (a SETVAR, setvars), the
    // range with their values in their place (what it is before it)
    void before(Value line, const alg::Facts* floors = nullptr) {
        if (all || ranges.empty()) return;
        const EffectSummary& s = summary(line);
        if (!s.writes) return;
        SmallVec<Value, 8> names, values;
        // (an assignment whose value reads memory also moves msize: a range
        // reading msize isn't the same bytes before it - but every write is
        // then kept anyway, msize being read after it: the msize rule)
        if ((s.writes & ~(S_MSIZE | S_GAS)) == S_VARS && assignments(line, names, values)) {
            assign(names, values);
            return;
        }
        before(s, floors, "a line changes what a range reads", line);
    }
    void before(const EffectSummary& s, const alg::Facts* floors, const char* cause, Value line = Value()) {
        if (all || !s.writes) return;
        for (Value r : ranges)
            if (changes(s, summary(r), floors)) {
                everything(cause, line, r);
                return;
            }
    }
    void assign(std::span<const Value> names, std::span<const Value> values) {
        if (all || names.empty()) return;
        for (Value& r : ranges) r = substitute(r, names, values);
    }
    // the ranges must not read what s changes (a loop's head: ranges valid
    // at every iteration), else anything may be read
    void invariant(const EffectSummary& s, const alg::Facts* floors = nullptr) {
        before(s, floors, "a loop changes what a range reads");
    }
    // what a write of w leaves to be read from before it
    void overwrite(Value w, const alg::Facts* floors = nullptr) {
        if (all) return;
        const alg::Facts* f = floors && floors->any_floor() ? floors : nullptr;
        std::vector<Value> next;
        for (Value r : ranges) {
            if (!may_overlap(w, r, f)) {
                next.push_back(r);
                continue;
            }
            for (Value s : mem::survivors(r, w, f)) next.push_back(s);
        }
        ranges.swap(next);
    }
};

class Backward {
public:
    // where msize is read: msize is at least `msize_lo` bytes everywhere in
    // the trace (what the entry lines wrote) - a write within it doesn't
    // move msize; floors: those before each line (FloorsAt)
    Backward(u64 msize_lo, const FloorsAt& floors) : msize_lo_(msize_lo), floors_(floors) {}

    Value walk(Value trace, Live& live, u64 ctx = 0) {
        if (!trace.is_list()) return trace;
        check_stack();
        const u32 n = trace.size();
        const usize mark = loops_.size();
        for (u32 i = 0; i < n; ++i) {
            Value l = trace[i];
            if (l.is(Op::LABEL, 2)) {
                // at the loop's head (any iteration): what follows the trace
                // reads, and what the lines after the label read - when none
                // of those ranges reads what the loop changes
                EffectSummary region;
                for (u32 j = i + 1; j < n; ++j) region = combine(region, summary(trace[j]), true);
                Live head = live;
                add_reads(region, head);
                head.invariant(region);
                loops_.push_back({l[0], std::move(head), Live{}});
            }
        }
        SmallVec<Value, 32> out;
        for (u32 i = 0; i < n; ++i) out.push_back(Value());
        bool changed = false;
        for (u32 i = n; i-- > 0;) {
            poll();
            Value l = trace[i];
            Value r = line(l, live, floors_.at(trace, i, ctx), trace, i, ctx);
            if (r != l) changed = true;
            out[i] = r;
        }
        loops_.resize(mark);
        if (!changed) return trace;
        SmallVec<Value, 32> lines;
        for (u32 i = 0; i < n; ++i)
            if (!out[i].nil()) lines.push_back(out[i]);
        return mk_trace(lines.span());
    }

private:
    struct Loop {
        Value id;
        Live head;
        Live after;  // (a WHILE's: what follows it reads - where a BREAK goes)
    };

    // (r8) A loop whose body is one write of memory and its CONTINUE - a
    // copy in words: `mem[q + idx] = mem[p + idx]` - reads its own writes
    // where source and destination overlap (the last word read past the
    // source's end: bytes the first iteration wrote), which keeps the write
    // by the line-by-line rule even when nothing else ever reads it. But
    // what its write reads only makes what it writes: when no read after
    // the loop (live: what follows it reads, none of them made of what the
    // loop sets) may see any iteration's write (its range with the loop's
    // variables as they are: any value), and the loop's condition, its
    // variables' steps and the write's own place read no memory, the write
    // is read by nothing - the body without it (the loop then only moves
    // its variables: loops_to_setmems drops it where its induction proves it
    // ends). NIL: not such a loop, or its write may be read. (fl: the floors
    // before the loop.)
    static Value unread_copy(Value l, const Live& live, const alg::Facts* fl) {
        if (run_flags().msize || live.all || live.msize) return Value();
        const Value body = l[1];
        if (!body.is_list() || body.size() != 2 || !body[0].is(Op::SETMEM, 2) || !body[1].is(Op::CONTINUE, 2) ||
            body[1][0] != l[2])
            return Value();
        const Value w = body[0][0];
        if (!w.is(Op::RANGE, 2)) return Value();
        const u8 mem = F_MEM | F_MSIZE;
        if (w.has_flags(mem) || l[0].has_flags(mem) || l[3].has_flags(mem) || body[1][1].has_flags(mem)) return Value();
        const loops::LoopSummary& ls = loops::summary(l);
        for (Value r : live.ranges) {
            if (r.has_flags(F_MEM | F_MSIZE)) return Value();
            const EffectSummary& rs = summary(r);
            if (!(rs.reads & S_VARS) || ls.written.nil()) continue;
            if ((rs.reads_any & S_VARS) || rs.var_reads.nil()) return Value();
            for (Value n : ls.written.args())
                for (Value x : rs.var_reads.args())
                    if (x == n) return Value();
        }
        const alg::Facts fh = fl ? floor_loop_inside(*fl, l, true) : alg::Facts{};
        if (live.read(w, &fh)) return Value();
        const Value rest[1] = {body[1]};
        return mk_trace(std::span<const Value>(rest));
    }
    static void add_reads(const EffectSummary& s, Live& live) {
        if ((s.reads | s.reads_any) & S_MSIZE) live.msize = true;
        if (!(s.reads & S_MEM)) return;
        if (s.reads_any & S_MEM) {
            live.everything("a line reads anywhere", Value(), Value());
            return;
        }
        if (!s.mem_reads.nil())
            for (Value r : s.mem_reads.args()) live.add(r);
    }
    const Live* loop_head(Value id) const {
        for (usize k = loops_.size(); k-- > 0;)
            if (loops_[k].id == id) return &loops_[k].head;
        return nullptr;
    }
    const Live* loop_after(Value id) const {
        for (usize k = loops_.size(); k-- > 0;)
            if (loops_[k].id == id) return &loops_[k].after;
        return nullptr;
    }

    // (fl: the floors before the line, nullptr when none are known; the
    // line is line i of the list t, at context ctx - FloorsAt's)
    Value line(Value l, Live& live, const alg::Facts* fl, Value t, u32 i, u64 ctx) {
        if (!l.is_expr()) return l;
        switch (l.op()) {
            case Op::SETMEM: {
                Value w = l[0];
                if (!w.is(Op::RANGE, 2)) {
                    add_reads(summary(l), live);
                    return l;
                }
                // no read sees it (where msize is read: nor msize, or it
                // doesn't move it)
                if (!live.read(w, fl) && (!run_flags().msize || !live.msize || within_lo(w))) return Value();
                // (r6 49: decided again with the word's floor made of the
                // name it is that plus a constant: ensdom122's resolver
                // calls' data at `_58 + 96` on, past `mem[64] = mem[64] +
                // 96`, apart from the log's buffer word past the pointer)
                if (const alg::Facts* alt = floors_.alt_at(t, i, ctx))
                    if (!live.read(w, alt) && (!run_flags().msize || !live.msize || within_lo(w))) return Value();
                // (r12: and with the conditions of the path to it)
                if (const alg::Facts* conds = floors_.conds_at(t, i, ctx))
                    if (!live.read_on_path(w, fl, *conds, asks_) && (!run_flags().msize || !live.msize || within_lo(w))) return Value();
                if (mem::why_on()) report(w, live, fl);
                live.before(l, fl);
                live.overwrite(w, fl);
                // what it reads: its range's and its value's
                add_reads(summary(l), live);
                return l;
            }
            case Op::IF:
            case Op::MERGED_IF: {
                Live lt = live, le = live;
                Value then = walk(l[1], lt, FloorsAt::sub(t, i, ctx, 1));
                Value e = walk(l[2], le, FloorsAt::sub(t, i, ctx, 2));
                live = lt;
                live.unite(le);
                add_reads(summary(l[0]), live);
                Value r = mk_like(l, std::span<const Value>({l[0], then, e}));
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::WHILE: {
                // (r8) a copy nothing reads: gone (unread_copy)
                if (const Value b = unread_copy(l, live, fl); !b.nil()) {
                    const Value l2 = mk(Op::WHILE, l[0], b, l[2], l[3]);
                    cx().pcs.inherit(l2, l);
                    l = l2;
                }
                // at its head (any iteration): what follows it reads and what
                // it reads anywhere, when none of those ranges reads what the
                // loop changes (decided with the floors no iteration changes)
                const EffectSummary& ls = summary(l);
                Live head = live;
                add_reads(ls, head);
                const alg::Facts fh = fl ? floor_loop_inside(*fl, l, true) : alg::Facts{};
                head.invariant(ls, &fh);
                loops_.push_back({l[2], head, live});
                Live in_body = live;
                Value body = walk(l[1], in_body, FloorsAt::sub(t, i, ctx, 1));
                loops_.pop_back();
                live = head;
                live.unite(in_body);
                // before its setvars (the first iteration's values)
                {
                    SmallVec<Value, 8> names, values;
                    setvars_of(l[3], names, values);
                    live.assign(names, values);
                }
                add_reads(summary(l[3]), live);
                Value r = body == l[1] ? l : mk(Op::WHILE, l[0], body, l[2], l[3]);
                cx().pcs.inherit(r, l);
                return r;
            }
            case Op::CONTINUE:
            case Op::GOTO: {
                const Live* head = loop_head(l[0]);
                if (head) {
                    live = *head;
                } else {
                    live = Live{};
                    live.everything("a jump out of the known loops", l, Value());
                    live.msize = true;
                }
                live.before(l);
                add_reads(summary(l), live);
                return l;
            }
            case Op::BREAK: {
                // the loop is left for what follows its WHILE (review 2026-11-02,
                // 10-simplify1 F1: C_ENDS emptied the live set, dropping a write
                // before the BREAK that is read after the loop)
                if (const Live* after = loop_after(l[0])) {
                    live = *after;
                } else {
                    live = Live{};
                    live.everything("a jump out of the known loops", l, Value());
                    live.msize = true;
                }
                return l;
            }
            case Op::LABEL: {
                if (const Live* head = loop_head(l[0])) live.unite(*head);
                live.before(l);
                add_reads(summary(l), live);
                return l;
            }
            case Op::LOOP_PATH: {
                add_reads(summary(l), live);
                return l;
            }
            default: break;
        }
        const EffectSummary& s = summary(l);
        if (s.control & C_UNDEFINED) {
            live = Live{};
            live.everything("what runs next isn't known", l, Value());
            live.msize = true;
            return l;
        }
        if (s.control & C_ENDS) live = Live{};
        // (a LEAVE: the caller goes on, and may read msize)
        if (s.control & C_LEAVES) live.msize = true;
        {
            const alg::Facts through = fl ? floors_through(*fl, l) : alg::Facts{};
            live.before(l, &through);
        }
        add_reads(s, live);
        if (live.all && live.why_line.nil()) live.why_line = l;
        return l;
    }

    // (why.hpp) a write of w kept: the range that reads it, or what made
    // everything live
    static void report(Value w, const Live& live, const alg::Facts* fl) {
        if (live.all) {
            mem::why_write(live.why, w, live.why_line, live.why_range);
            return;
        }
        for (Value r : live.ranges)
            if (Live::may_overlap(w, r, fl)) {
                mem::why_write("read", w, Value(), r);
                return;
            }
        mem::why_write("msize", w, Value(), Value());
    }

    // w (a RANGE) ends within the memory that's there anyway
    bool within_lo(Value w) const {
        if (!w[0].is_small() || !w[1].is_small()) return false;
        const i64 p = w[0].small_val(), n = w[1].small_val();
        if (p < 0 || n < 0 || p > (i64(1) << 40) || n > (i64(1) << 40)) return false;
        return u64(p + n) <= msize_lo_;
    }

    std::vector<Loop> loops_;
    u64 msize_lo_ = 0;
    const FloorsAt& floors_;
    u32 asks_ = kMaxAsks;
    // (the questions asked with the conditions of a path, in one walk: a trace
    // of thousands of writes, dozens of ranges live at each)
    static constexpr u32 kMaxAsks = 4096;
};

}  // namespace

Value drop_dead_writes(Value trace, const alg::Facts& entry_floors, u64 msize_lo) {
    FloorsAt floors;
    floors.walk(trace, entry_floors);
    Backward bw(msize_lo, floors);
    Live live;
    return bw.walk(trace, live);
}

}  // namespace pan::simplify
