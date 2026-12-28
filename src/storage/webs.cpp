// One name for each variable of a function's loops (webs.hpp).
#include "storage/webs.hpp"

#include <algorithm>

#include "algebra/construct.hpp"
#include "core/context.hpp"
#include "simplify/effects.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

namespace {

bool loops_variable(Value v) { return v.is_name(NameKind::LOOP); }

Value rebuilt(Value v, std::span<const Value> args) {
    if (v.is_trace()) return mk_trace(args);
    if (v.is_list()) return mk_list(args);
    const Value r = v.is(Op::ADD) ? alg::add(args) : mk_like(v, args);
    if (info(v.op()).sort == Sort::Line) cx().pcs.inherit(r, v);
    return r;
}

}  // namespace

u32 Webs::variable(Value name) {
    bool ins = false;
    u32& k = index_.slot(name, &ins);
    if (ins) {
        names_.push_back(name);
        kept_.push_back(false);
        k = u32(names_.size());
    }
    return k - 1;
}

u32 Webs::root(u32 set) {
    while (parent_[set] != set) set = parent_[set] = parent_[parent_[set]];
    return set;
}

void Webs::meet(Env& a, const Env& b) {
    if (a.size() < b.size()) a.resize(b.size());
    for (usize i = 0; i < b.size(); ++i)
        for (u32 s : b[i])
            if (std::find(a[i].begin(), a[i].end(), s) == a[i].end()) a[i].push_back(s);
}

// the variables of a list of SETVARs, in order
void Webs::numbered(Value sets, std::vector<u32>& out) {
    if (!sets.is_list()) return;
    for (Value s : sets.args())
        if (s.is(Op::SETVAR, 2) && loops_variable(s[0])) out.push_back(variable(s[0]));
}

// ... of the SETVARs of the lines, in the order walk() meets them
void Webs::sets_in(Value t, std::vector<u32>& out) {
    check_stack();
    if (!t.is_trace()) return;
    for (Value l : t.args()) {
        poll();
        if (l.is(Op::SETVAR, 2)) {
            if (loops_variable(l[0])) out.push_back(variable(l[0]));
        } else if (l.is(Op::WHILE, 4)) {
            numbered(l[3], out);
            sets_in(l[1], out);
        } else if (l.is(Op::CONTINUE, 2)) {
            numbered(l[1], out);
        } else if (l.is(Op::IF) || l.is(Op::MERGED_IF)) {
            for (usize i = 1; i < l.size(); ++i) sets_in(l[i], out);
        }
    }
}

Webs::Webs(Value trace) : trace_(trace) {
    if (!trace.is_trace() || !trace.has_flags(F_VAR)) return;
    // which SETVARs' values meet at a read, then their names
    Env env;
    walk(trace, env);
    if (lost_) return;
    std::vector<u32> webs(names_.size(), 0);
    for (u32 i = 0; i < parent_.size(); ++i) webs[of_[i]] += root(i) == i ? 1 : 0;
    bool any = false;
    for (usize i = 0; i < names_.size(); ++i) {
        kept_[i] = kept_[i] || webs[i] < 2;
        any = any || !kept_[i];
    }
    if (!any) return;
    // (loops' variables still, past the trace's: held.hpp has no facts of one)
    u32 name = 0;
    for (Value n : names_) name = std::max(name, u32(n.name_id()) + 1);
    web_name_.resize(parent_.size());
    for (u32 i = 0; i < parent_.size(); ++i) {
        if (root(i) != i || kept_[of_[i]]) continue;
        web_name_[i] = Value::name(NameKind::LOOP, name++);
        fresh_.emplace_back(web_name_[i], of_[i]);
        fresh_at_.put(web_name_[i], u32(fresh_.size()));
    }
    naming_ = true;
    next_ = 0;
    Env again;
    trace_ = walk(trace, again);
}

Value Webs::restored(Value v) {
    check_stack();
    if (v.is_name()) {
        const u32* k = fresh_at_.find(v);
        return k ? names_[fresh_[*k - 1].second] : v;
    }
    if (!(v.is_expr() || v.is_list()) || !v.has_flags(F_VAR) || fresh_.empty()) return v;
    if (const Value* m = back_.find(v)) return *m;
    poll();
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : v.args()) {
        const Value n = restored(a);
        changed |= n != a;
        // (an index that became a slot, `s = s + keccak(2)`, carried: the same
        // variable, set to itself)
        if (v.is_trace() && n != a && n.is(Op::SETVAR, 2) && n[0] == n[1]) continue;
        args.push_back(n);
    }
    const Value r = changed ? rebuilt(v, args.span()) : v;
    back_.put(v, r);
    return r;
}

std::vector<Value> Webs::others(Value name) const {
    std::vector<Value> res;
    if (const u32* k = fresh_at_.find(name))
        for (const auto& [n, variable] : fresh_)
            if (variable == fresh_[*k - 1].second && n != name) res.push_back(n);
    return res;
}

// what a line reads: the SETVARs that may have set each loops' variable in it
// are one web's; then, by their names
Value Webs::read(Value e, const Env& env) {
    if (!(e.is_name() || e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
    Memo<Value, Value> memo;
    return renamed(e, env, memo);
}

Value Webs::renamed(Value e, const Env& env, Memo<Value, Value>& memo) {
    check_stack();
    if (e.is_name()) {
        if (!loops_variable(e)) return e;
        const u32 v = variable(e);
        const std::vector<u32>* const sets = v < env.size() && !env[v].empty() ? &env[v] : nullptr;
        if (naming_) return kept_[v] || !sets ? e : web_name_[root(sets->front())];
        if (!sets) {
            kept_[v] = true;  // (read, set by no line seen)
            return e;
        }
        for (u32 s : *sets) parent_[root(s)] = root(sets->front());
        return e;
    }
    if (!(e.is_expr() || e.is_list()) || !e.has_flags(F_VAR)) return e;
    if (const Value* m = memo.find(e)) return *m;
    SmallVec<Value, 8> args;
    bool changed = false;
    for (Value a : e.args()) {
        const Value n = renamed(a, env, memo);
        changed |= n != a;
        args.push_back(n);
    }
    const Value r = changed ? rebuilt(e, args.span()) : e;
    memo.put(e, r);
    return r;
}

// SETVARs made at once: every value, then the variables (leaves: a
// CONTINUE's, whose own reach its loop's head only, counted there)
Value Webs::set_all(Value sets, Env& env, bool leaves) {
    if (!sets.is_list()) return sets;
    SmallVec<Value, 8> out;
    std::vector<std::pair<u32, u32>> made;  // (a variable, the SETVAR's number)
    bool changed = false;
    for (Value s : sets.args()) {
        if (!s.is(Op::SETVAR, 2)) {
            lost_ = true;
            return sets;
        }
        const Value v = read(s[1], env);
        Value name = s[0];
        if (loops_variable(name)) {
            const u32 var = variable(name), n = next_++;
            if (naming_) {
                if (!kept_[var]) name = web_name_[root(n)];
            } else if (n == parent_.size()) {  // (else its loop's head counted it)
                parent_.push_back(n);
                of_.push_back(var);
            }
            made.emplace_back(var, n);
        }
        const Value r = name == s[0] && v == s[1] ? s : mk(Op::SETVAR, name, v);
        if (r != s) cx().pcs.inherit(r, s);
        changed |= r != s;
        out.push_back(r);
    }
    if (env.size() < names_.size()) env.resize(names_.size());
    if (!leaves)
        for (const auto& [var, n] : made) env[var].assign(1, n);
    return changed ? mk_list(out.span()) : sets;
}

Value Webs::walk(Value t, Env& env) {
    if (!t.is_trace() || lost_) return t;
    check_stack();
    SmallVec<Value, 32> out;
    bool changed = false;
    for (Value l : t.args()) {
        poll();
        const Value n = line(l, env);
        if (lost_) return t;
        changed |= n != l;
        out.push_back(n);
    }
    return changed ? mk_trace(out.span()) : t;
}

Value Webs::line(Value l, Env& env) {
    // (an ASM line - --verbose's instruction and stack - stays as it is)
    if (!l.is_expr() || l.is(Op::ASM)) return l;
    auto made = [&](std::span<const Value> ops) {
        return std::equal(ops.begin(), ops.end(), l.args().begin(), l.args().end()) ? l : rebuilt(l, ops);
    };
    if (l.is(Op::SETVAR, 2)) {
        const Value one = mk_list({l});
        const Value r = set_all(one, env, false);
        return r == one ? l : r[0];
    }
    if ((l.is(Op::IF) || l.is(Op::MERGED_IF)) && l.size() >= 2) {
        SmallVec<Value, 4> ops(l.args());
        ops[0] = read(l[0], env);
        Env a = env, b = env;
        ops[1] = walk(l[1], a);
        if (l.size() > 2) ops[2] = walk(l[2], b);
        const bool ae = simplify::ends(l[1]), be = l.size() > 2 && simplify::ends(l[2]);
        if (ae) {
            env = std::move(b);
        } else {
            if (!be) meet(a, b);
            env = std::move(a);
        }
        return made(ops.span());
    }
    if (l.is(Op::WHILE, 4)) {
        SmallVec<Value, 4> ops(l.args());
        ops[3] = set_all(l[3], env, false);
        // (at its head, and past it: what an iteration has set too)
        std::vector<u32> sets;
        sets_in(l[1], sets);
        if (env.size() < names_.size()) env.resize(names_.size());
        for (usize i = 0; i < sets.size(); ++i) env[sets[i]].push_back(next_ + u32(i));
        if (!naming_)
            for (usize i = parent_.size(); i < next_ + sets.size(); ++i) {
                parent_.push_back(u32(i));
                of_.push_back(sets[i - next_]);
            }
        ops[0] = read(l[0], env);
        Env in = env;
        ops[1] = walk(l[1], in);
        return made(ops.span());
    }
    if (l.is(Op::CONTINUE, 2)) {
        SmallVec<Value, 2> ops(l.args());
        ops[1] = set_all(l[1], env, true);
        return made(ops.span());
    }
    // (a raw trace's jumps; lines of a kind this walk doesn't know; a loop's
    // variable a call sets)
    if (const Value names = l.is(Op::INTERNAL) && l.size() > 2 ? l[2] : Value(); names.is_list())
        for (Value n : names.args()) lost_ = lost_ || loops_variable(n);
    for (Value a : l.args()) {
        lost_ = lost_ || a.is_trace();
        if (a.is_list())
            for (Value x : a.args()) lost_ = lost_ || x.is(Op::SETVAR);
    }
    if (lost_ || l.is(Op::LABEL)) {
        lost_ = true;
        return l;
    }
    SmallVec<Value, 8> ops;
    for (Value a : l.args()) ops.push_back(read(a, env));
    return made(ops.span());
}

}  // namespace pan::storage::detail
