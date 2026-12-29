// What the variables of a slot hold where an access reads it (held.hpp).
#include "storage/held.hpp"

#include <algorithm>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "core/context.hpp"
#include "core/errors.hpp"
#include "simplify/effects.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

// the _N past every one of v's
void names_past(Value v, Memo<Value, u8>& seen, u32& next) {
    check_stack();
    if (v.is_name(NameKind::TMP)) {
        next = std::max(next, v.name_id() + 1);
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
    poll();
    for (Value c : v.children()) names_past(c, seen, next);
}

// every variable the lines in v set, any depth (a loop's: past the places a
// summary lists)
void written_names(Value v, Memo<Value, u8>& seen, MemoSet<Value>& names) {
    check_stack();
    if (v.is_list()) {
        if (!seen.add(v)) return;
        poll();
        for (Value l : v.args()) written_names(l, seen, names);
        return;
    }
    if (!v.is_expr() || info(v.op()).sort != Sort::Line) return;
    if (v.is(Op::SETVAR, 2)) {
        names.add(v[0]);
        return;
    }
    if (v.is(Op::PRECOMPILED) && v.size() > 1 && v[1].is_name()) names.add(v[1]);
    if (const Value results = v.is(Op::INTERNAL) && v.size() > 2 ? v[2] : Value(); results.is_list())
        for (Value n : results.args())
            if (n.is_name()) names.add(n);
    for (Value c : v.args())
        if (c.is_list()) written_names(c, seen, names);
}

// The variables a function sets to one value its whole call long: every
// SETVAR of it - the lines', the setvars of loops, labels, gotos - the same
// expression of what doesn't change during a call (the constants, the
// params and the calldata, the caller, the call's value, the block's; pure
// operations and hashes of those; such variables). Wherever it is read, the
// variable is that value.
class Constant {
public:
    explicit Constant(Value trace) {
        Memo<Value, u8> seen;
        collect(trace, seen);
    }
    // the variables, in the order the trace sets them
    std::span<const Value> variables() const noexcept { return names_; }
    // the value var is its whole call long; NIL: none
    Value value_of(Value var) {
        if (const Value* m = values_.find(var)) return m->is_none() ? Value() : *m;
        if (std::find(busy_.begin(), busy_.end(), var) != busy_.end()) return Value();
        Value r;
        if (const Value* s = sets_.find(var); s && !s->is_none()) {
            busy_.push_back(var);
            if (fixed(*s)) r = *s;
            busy_.pop_back();
        }
        values_.put(var, r.nil() ? None : r);
        return r;
    }

private:
    // (a variable a call's results or a precompile's set has no value of
    // ours: None, as one set to two values)
    void note(Value name, Value v) {
        if (!name.is_name()) return;
        bool ins = false;
        Value& s = sets_.slot(name, &ins);
        if (ins) {
            s = v;
            names_.push_back(name);
        } else if (s != v) {
            s = None;
        }
    }
    void collect(Value v, Memo<Value, u8>& seen) {
        check_stack();
        if (v.is_list()) {
            if (!seen.add(v)) return;
            poll();
            for (Value l : v.args()) collect(l, seen);
            return;
        }
        if (!v.is_expr() || info(v.op()).sort != Sort::Line) return;
        if (v.is(Op::SETVAR, 2)) {
            note(v[0], v[1]);
            return;
        }
        if (v.is(Op::PRECOMPILED) && v.size() > 1) note(v[1], None);
        if (const Value names = v.is(Op::INTERNAL) && v.size() > 2 ? v[2] : Value(); names.is_list())
            for (Value n : names.args()) note(n, None);
        for (Value c : v.args())
            if (c.is_list()) collect(c, seen);
    }
    // e is made of what doesn't change during a call
    bool fixed(Value e) {
        check_stack();
        if (e.is_int() || e.is_bool() || e.is_bytes() || e.is_name(NameKind::PARAM)) return true;
        if (e.is_name(NameKind::TMP)) return !value_of(e).nil();
        if (e.is_leaf()) {
            switch (e.op()) {
                case Op::ADDRESS:
                case Op::ORIGIN:
                case Op::CALLER:
                case Op::CALLVALUE:
                case Op::CALLDATASIZE:
                case Op::CODESIZE:
                case Op::GASPRICE:
                case Op::COINBASE:
                case Op::TIMESTAMP:
                case Op::NUMBER:
                case Op::DIFFICULTY:
                case Op::GASLIMIT:
                case Op::CHAINID:
                case Op::BASEFEE:
                case Op::BLOBBASEFEE:
                    return true;
                default:
                    return false;
            }
        }
        if (!e.is_expr()) return false;
        switch (e.op()) {
            case Op::SHA3:
            case Op::DATA:
            case Op::SIZED:
            case Op::CALLDATALOAD:
            case Op::CALLDATA_BYTES:
                break;
            default:
                if (!alg::is_pure(e.op())) return false;
        }
        for (Value a : e.args())
            if (!fixed(a)) return false;
        return true;
    }

    std::vector<Value> names_;
    Memo<Value, Value> sets_, values_;  // (None: more than one value; no constant one)
    std::vector<Value> busy_;           // (the variables being looked at: one of them has no value)
};

}  // namespace

u32 next_name(std::span<const Value> traces) {
    Memo<Value, u8> seen;
    u32 next = 0;
    for (Value t : traces) names_past(t, seen, next);
    return next;
}

LineWrites::LineWrites(Value line) : summary_(simplify::summary(line)) {
    if (!(summary_.writes_any & simplify::S_VARS)) return;
    many_ = true;
    Memo<Value, u8> seen;
    written_names(line, seen, names_);
    summary_.writes &= ~simplify::S_VARS;
    summary_.writes_any &= ~simplify::S_VARS;
}

bool LineWrites::changes(Value variable, Value reads) const {
    const simplify::EffectSummary& r = simplify::summary(reads);
    if (many_) {
        if (!variable.nil() && names_.contains(variable)) return true;
        if (r.reads_any & simplify::S_VARS) return true;
        if (!r.var_reads.nil())
            for (Value n : r.var_reads.args())
                if (names_.contains(n)) return true;
    }
    if (!variable.nil() && (summary_.writes & simplify::S_VARS) && !summary_.var_writes.nil())
        for (Value n : summary_.var_writes.args())
            if (n == variable) return true;
    return simplify::changes(summary_, r);
}

Held::Held(std::span<const Value> traces) : first_(next_name(traces)) {}

// ---- the tags --------------------------------------------------------------------------

const Held::Tag* Held::tag_of(Value name) const noexcept {
    if (!name.is_name(NameKind::TMP) || name.name_id() < first_) return nullptr;
    const u32 i = name.name_id() - first_;
    return i < tags_.size() && !tags_[i].value.nil() ? &tags_[i] : nullptr;
}

void Held::past(u32 next) {
    // (a name of the traces': the tag of nothing)
    while (first_ + u32(tags_.size()) < next) tags_.emplace_back();
}

Value Held::value(Value name) const noexcept {
    const Tag* t = tag_of(name);
    return t ? t->value : Value();
}

Value Held::variable(Value name) const noexcept {
    const Tag* t = tag_of(name);
    return t ? t->variable : Value();
}

bool Held::hashed(Value name) const noexcept {
    const Tag* t = tag_of(name);
    return t && t->hashed;
}

Value Held::make_tag(const Fact& f) {
    bool ins = false;
    u32& k = index_.slot(key2(f.variable, f.value), &ins);
    if (ins) {
        tags_.push_back(Tag{f.variable, f.value, f.hashed, f.reads});
        k = u32(tags_.size());
    }
    return Value::name(NameKind::TMP, first_ + k - 1);
}

Value Held::untagged(Value v) {
    check_stack();
    if (v.is_name()) {
        const Tag* t = tag_of(v);
        return t ? t->variable : v;
    }
    if (tags_.empty() || !(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR)) return v;
    if (const Value* m = untagged_.find(v)) return *m;
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : v.args()) {
        const Value n = untagged(a);
        changed |= n != a;
        args.push_back(n);
    }
    Value r = v;
    if (changed) {
        // (a sum's terms in their order: the names' ids changed)
        r = v.is(Op::ADD) ? alg::add(args.span()) : mk_like(v, args.span());
        if (v.is_expr() && info(v.op()).sort == Sort::Line) cx().pcs.inherit(r, v);
    }
    untagged_.put(v, r);
    return r;
}

Value Held::unmoved(Value e) const {
    check_stack();
    e = word(e);
    if (const Tag* t = tag_of(e)) return t->hashed ? e : unmoved(t->value);
    if (!e.is(Op::ADD)) return e;
    SmallVec<Value, 8> terms;
    bool changed = false;
    for (Value t : e.args()) {
        const Tag* g = tag_of(t);
        const Value n = g && !g->hashed ? unmoved(t) : t;
        changed |= n != t;
        terms.push_back(n);
    }
    return changed ? alg::add(terms.span()) : e;
}

namespace {

// the variables v reads (a SETVAR's own name is none)
void read_names(Value v, Memo<Value, u8>& seen, MemoSet<Value>& names) {
    check_stack();
    if (v.is_name()) {
        names.add(v);
        return;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
    poll();
    if (v.is(Op::SETVAR, 2)) {
        read_names(v[1], seen, names);
        return;
    }
    for (Value c : v.children()) read_names(c, seen, names);
}

// A trace without the lines that set those of `vars` nothing reads to a
// value whose reading does nothing: no failure in it, no gas read, no
// memory read where the trace reads msize (it may grow it).
class Unread {
public:
    Unread(const MemoSet<Value>& vars, const MemoSet<Value>& read, bool msize) : vars_(vars), read_(read), msize_(msize) {}
    Value trace(Value t) {
        if (!t.is_trace() || !t.has_flags(F_VAR)) return t;
        if (const Value* m = memo_.find(t)) return *m;
        check_stack();
        SmallVec<Value, 32> out;
        bool changed = false;
        for (Value l : t.args()) {
            poll();
            if (l.is(Op::SETVAR, 2) && vars_.contains(l[0]) && !read_.contains(l[0]) && silent(l[1])) {
                changed = true;
                continue;
            }
            Value n = l;
            bool nested = false;
            if (l.is_expr() && !l.is(Op::ASM))
                for (Value a : l.args()) nested = nested || a.is_trace();
            if (nested) {
                SmallVec<Value, 4> ops;
                for (Value a : l.args()) ops.push_back(trace(a));
                n = mk_like(l, ops.span());
                if (n != l) {
                    cx().pcs.inherit(n, l);
                    // (an if that only set them)
                    if ((n.is(Op::IF, 3) || n.is(Op::MERGED_IF, 3)) && n[1].size() == 0 && n[2].size() == 0 && silent(n[0])) {
                        changed = true;
                        continue;
                    }
                }
            }
            changed |= n != l;
            out.push_back(n);
        }
        const Value r = changed ? mk_trace(out.span()) : t;
        memo_.put(t, r);
        return r;
    }

private:
    bool silent(Value e) const {
        const simplify::EffectSummary& s = simplify::summary(e);
        return s.control == 0 && !(s.reads & simplify::S_GAS) && !(msize_ && (s.reads & (simplify::S_MEM | simplify::S_MSIZE)));
    }
    const MemoSet<Value>& vars_;
    const MemoSet<Value>& read_;
    bool msize_;
    Memo<Value, Value> memo_;
};

}  // namespace

Value without_unread(Value t, const MemoSet<Value>& vars) {
    if (vars.empty()) return t;
    // (a variable read only by such a line: again)
    for (;;) {
        poll();
        Memo<Value, u8> seen;
        MemoSet<Value> read;
        read_names(t, seen, read);
        Unread u(vars, read, t.has_flags(F_MSIZE));
        const Value n = u.trace(t);
        if (n == t) return t;
        t = n;
    }
}

Value Held::without_unread(Value t, u32 from, u32 to) const {
    MemoSet<Value> vars;
    for (u32 i = from; i < to && i < tags_.size(); ++i)
        if (!tags_[i].value.nil()) vars.add(tags_[i].variable);
    return detail::without_unread(t, vars);
}

// ---- the facts ------------------------------------------------------------------------

const Held::Fact* Held::fact(const Facts& env, Value var) const noexcept {
    for (const Fact& f : env)
        if (f.variable == var) return &f;
    return nullptr;
}

// the variable set to e - its slot already tagged, with the facts before the
// line -, where e is a place: a hash, a sum over one, such a variable; or a
// variable plus a constant, a pointer moved to a member
void Held::set(Value var, Value e, Facts& env) {
    if (raw_ && raw_->contains(var)) return;
    if (!var.is_name(NameKind::TMP)) return;
    auto hash = [&](Value t) { return t.is(Op::SHA3) || hashed(t); };
    bool hashes = hash(e), moved = false;
    if (e.is(Op::ADD)) {
        for (Value t : e.args()) hashes = hashes || hash(t);
        moved = !hashes && e.size() == 2 && e[0].is_small() && e[1].is_name() && !e[1].is_name(NameKind::PARAM);
    }
    if (!hashes && !moved) return;
    // what it reads: its own words - each variable by its name: a tag in it
    // is printed as its variable - and what its tags' values do
    SmallVec<Value, 8> reads;
    reads.push_back(untagged(e));
    Memo<Value, u8> seen;
    auto tags = [&](auto&& self, Value v) -> void {
        check_stack();
        if (const Tag* t = tag_of(v)) {
            for (Value x : t->reads.args())
                if (std::find(reads.begin(), reads.end(), x) == reads.end()) reads.push_back(x);
            return;
        }
        if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || !seen.add(v)) return;
        for (Value c : v.children()) self(self, c);
    };
    tags(tags, e);
    const Value all = mk_list(reads.span());
    // (its own old value in it: no value it holds)
    const simplify::EffectSummary& r = simplify::summary(all);
    if ((r.reads_any & simplify::S_VARS) || (r.reads & simplify::S_GAS)) return;
    if (!r.var_reads.nil())
        for (Value n : r.var_reads.args())
            if (n == var) return;
    std::erase_if(env, [&](const Fact& f) { return f.variable == var; });
    env.push_back(Fact{var, e, all, hashes, false});
}

// the facts a line (or the lines in it) may make wrong
void Held::kill(Facts& env, Value line) {
    if (env.empty()) return;
    const LineWrites w(line);
    if (w.any()) std::erase_if(env, [&](const Fact& f) { return !f.pinned && w.changes(f.variable, f.reads); });
}

// the variables that are one place the whole call long
void Held::pin(Value trace, Facts& env) {
    Constant c(trace);
    std::vector<Value> busy;
    auto add = [&](auto&& self, Value var) -> void {
        check_stack();
        if (fact(env, var) || std::find(busy.begin(), busy.end(), var) != busy.end()) return;
        const Value v = var.is_name(NameKind::TMP) ? c.value_of(var) : Value();
        if (v.nil()) return;
        busy.push_back(var);
        // (those its slot is made of first: tagged in it)
        Memo<Value, u8> seen;
        auto inner = [&](auto&& rec, Value x) -> void {
            check_stack();
            if (x.is_name()) {
                self(self, x);
                return;
            }
            if (!(x.is_expr() || x.is_list()) || !x.has_flags(F_VAR) || !seen.add(x)) return;
            for (Value a : x.children()) rec(rec, a);
        };
        inner(inner, v);
        busy.pop_back();
        const usize n = env.size();
        set(var, slot(v, env), env);
        if (env.size() > n) env.back().pinned = true;
    };
    for (Value var : c.variables()) add(add, var);
}

// ---- the walk --------------------------------------------------------------------------

Value Held::tagged(Value t, const MemoSet<Value>* raw, bool marks) {
    marks_ = marks;
    const Value r = start(t, raw);
    marks_ = false;
    return r;
}

Value Held::marked(Value t, const MemoSet<Value>& slots, const MemoSet<Value>& numbers, const MemoSet<Value>* raw) {
    slots_ = &slots;
    numbers_ = &numbers;
    const Value r = start(t, raw);
    slots_ = numbers_ = nullptr;
    return r;
}

Value Held::start(Value t, const MemoSet<Value>* raw) {
    if (!t.is_trace() || !t.has_flags(F_STORAGE | F_WRITES) || !t.has_flags(F_VAR)) return t;
    // (each function's own tags: a name is its function's)
    index_ = Memo<Key2, u32>();
    untagged_ = Memo<Value, Value>();
    Facts env;
    raw_ = raw;
    pin(t, env);
    const Value r = walk(t, env);
    raw_ = nullptr;
    return r;
}

// the value a line sets one of marked()'s variables to, marked: a hash, a
// sum, a number; another variable's stays that one's name
Value Held::mark(Value set, const Facts& env) {
    if (!slots_ || !set.is(Op::SETVAR, 2)) return set;
    const Value x = set[1];
    if (!(x.is_int() ? numbers_ : slots_)->contains(set[0]) || !(x.is_int() || x.is(Op::SHA3) || x.is(Op::ADD))) return set;
    const Value r = mk(Op::SETVAR, set[0], mk(Op::LOC, slot(x, env)));
    cx().pcs.inherit(r, set);
    return r;
}

// ... those set at once: the setvars of a loop, of a continue
Value Held::mark_all(Value sets, const Facts& env) {
    if (!slots_ || !sets.is_list()) return sets;
    SmallVec<Value, 8> out;
    bool changed = false;
    for (Value s : sets.args()) {
        const Value n = mark(s, env);
        changed |= n != s;
        out.push_back(n);
    }
    return changed ? mk_list(out.span()) : sets;
}

Value Held::walk(Value trace, Facts& env) {
    if (!trace.is_trace()) return trace;
    check_stack();
    SmallVec<Value, 32> out;
    bool changed = false;
    for (Value l : trace.args()) {
        poll();
        const Value n = line(l, env);
        changed |= n != l;
        out.push_back(n);
    }
    return changed ? mk_trace(out.span()) : trace;
}

Value Held::line(Value l, Facts& env) {
    // (an ASM line - --verbose's instruction and stack - stays as it is)
    if (!l.is_expr() || l.is(Op::ASM)) return l;
    auto made = [&](std::span<const Value> ops) {
        const Value r = mk_like(l, ops);
        if (r != l) cx().pcs.inherit(r, l);
        return r;
    };
    auto pinned = [&] { std::erase_if(env, [](const Fact& f) { return !f.pinned; }); };
    Memo<Value, Value> memo;
    switch (l.op()) {
        case Op::IF:
        case Op::MERGED_IF: {
            if (l.size() < 2) break;
            SmallVec<Value, 4> ops(l.args());
            ops[0] = exp(l[0], env, memo);
            Facts a = env, b = env;
            ops[1] = walk(l[1], a);
            if (l.size() > 2) ops[2] = walk(l[2], b);
            const bool ae = simplify::ends(l[1]), be = l.size() > 2 && simplify::ends(l[2]);
            if (ae) {
                env = std::move(b);  // (both end: nothing follows)
            } else if (be) {
                env = std::move(a);
            } else {
                // (what both paths leave)
                std::erase_if(a, [&](const Fact& f) {
                    const Fact* g = fact(b, f.variable);
                    return !g || g->value != f.value;
                });
                env = std::move(a);
            }
            return made(ops.span());
        }
        case Op::WHILE: {
            if (l.size() != 4) break;
            SmallVec<Value, 4> ops(l.args());
            // (its setvars once, before it; then its condition and its body,
            // where what no iteration changes holds: its summary is the
            // whole loop's, its variables' sets among it)
            ops[3] = mark_all(exp(l[3], env, memo), env);
            kill(env, l);
            Facts in = env;
            Memo<Value, Value> inner;
            ops[0] = exp(l[0], in, inner);
            ops[1] = walk(l[1], in);
            return made(ops.span());
        }
        case Op::CONTINUE: {
            // (its setvars at once: every value, then the variables)
            SmallVec<Value, 4> ops;
            for (Value a : l.args()) ops.push_back(mark_all(exp(a, env, memo), env));
            return made(ops.span());
        }
        default:
            break;
    }
    bool nested = l.is(Op::LABEL);
    for (Value a : l.args()) nested = nested || a.is_trace();
    if (nested) {
        // (a raw trace's label: the lines after it run again; a line of
        // lines this walk doesn't know)
        pinned();
        SmallVec<Value, 8> ops;
        for (Value a : l.args()) {
            Facts in = env;
            ops.push_back(a.is_trace() ? walk(a, in) : mark_all(exp(a, env, memo), env));
        }
        return made(ops.span());
    }
    SmallVec<Value, 8> ops;
    for (Value a : l.args()) ops.push_back(mark_all(exp(a, env, memo), env));
    if (l.is(Op::STORE, 4))
        ops[2] = slot(ops[2], env);
    else if (l.is(Op::STORE_RANGE) && l.size() > 1) {
        ops[0] = slot(ops[0], env);
        // (up to another slot: that one too)
        if (ops[1].is(Op::SLOTS_TO, 2)) ops[1] = mk(Op::SLOTS_TO, slot(ops[1][0], env), slot(ops[1][1], env));
    }
    Value r = made(ops.span());
    if (l.is(Op::SETVAR, 2)) {
        const Value v = slot(ops[1], env);
        r = mark(r, env);
        kill(env, l);
        if (!fact(env, l[0])) set(l[0], v, env);  // (a pinned one stays)
    } else {
        kill(env, l);
    }
    return r;
}

// e with the slots of the accesses in it tagged, those marked too
Value Held::exp(Value e, const Facts& env, Memo<Value, Value>& memo) {
    if (env.empty() || !(e.is_expr() || e.is_list()) || !e.has_flags(u8(marks_ ? F_STORAGE | F_VAR : F_STORAGE))) return e;
    if (const Value* m = memo.find(e)) return *m;
    check_stack();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value n = exp(a, env, memo);
        changed |= n != a;
        args.push_back(n);
    }
    const usize at = e.is(Op::STORAGE, 3) ? 2 : e.is(Op::STORAGE_RANGE, 2) || (marks_ && e.is(Op::LOC, 1)) ? 0 : args.size();
    if (at < args.size()) {
        const Value s = slot(args[at], env);
        changed |= s != args[at];
        args[at] = s;
    }
    const Value r = changed ? mk_like(e, args.span()) : e;
    memo.put(e, r);
    return r;
}

// a slot with the variables that are places in it tagged: itself, the terms
// of a sum, the slot of a hash (its last word or its first: which is the
// slot is decided later, decide_orders; the other is a key, printed as its
// variable). A pointer moved to a member (a variable plus a constant) only
// alone, or plus a constant
Value Held::slot(Value e, const Facts& env) {
    check_stack();
    if (env.empty()) return e;
    if (e.is(Op::SIZED, 2) && is_small(e[0], 32) && !is_bytes_expr(e[1])) {
        const Value x = slot(e[1], env);
        return x == e[1] ? e : mk(Op::SIZED, e[0], x);
    }
    if (e.is_name()) {
        const Fact* f = fact(env, e);
        return f ? make_tag(*f) : e;
    }
    if (e.is(Op::LENGTH, 1) || e.is(Op::LOC, 1)) {
        const Value x = slot(e[0], env);
        return x == e[0] ? e : mk(e.op(), x);
    }
    if (e.is(Op::ADD)) {
        const bool moved = e.size() == 2 && e[0].is_int();
        SmallVec<Value, 8> terms;
        bool changed = false;
        for (Value t : e.args()) {
            Value x = t;
            if (t.is_name()) {
                if (const Fact* f = fact(env, t); f && (f->hashed || moved)) x = make_tag(*f);
            } else if (t.is(Op::SHA3)) {
                x = slot(t, env);
            }
            changed |= x != t;
            terms.push_back(x);
        }
        return changed ? alg::add(terms.span()) : e;
    }
    if (e.is(Op::SHA3) && e.size() > 0) {
        const bool data = e.size() == 1 && e[0].is(Op::DATA);
        const Value d = data ? e[0] : e;
        if (d.size() == 0) return e;
        SmallVec<Value, 8> parts(d.args());
        bool changed = false;
        for (const usize at : {parts.size() - 1, usize(0)}) {
            const Value x = part(parts[at], env);
            changed |= x != parts[at];
            parts[at] = x;
        }
        if (!changed) return e;
        return data ? mk(Op::SHA3, mk(Op::DATA, parts.span())) : mk(Op::SHA3, parts.span());
    }
    return e;
}

// a word of a hash's data as a slot
Value Held::part(Value p, const Facts& env) {
    if (!is_word(p)) return p;
    const Value w = p[1];
    if (w.is_name()) {
        const Fact* f = fact(env, w);
        return f && f->hashed ? mk(Op::SIZED, p[0], make_tag(*f)) : p;
    }
    if (!w.is(Op::ADD) && !w.is(Op::SHA3)) return p;
    const Value x = slot(w, env);
    return x == w ? p : mk(Op::SIZED, p[0], x);
}

}  // namespace pan::storage::detail
