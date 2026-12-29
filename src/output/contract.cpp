// The contract's text (python decompiler.py's printing, function.py's
// Function.print / InternalFunction.print, priority, prettify.pprint_repr):
// the header, the problems, the consts, def storage, def SafeMath, the
// getters, the regular functions by priority, the recursive internal
// functions.
#include <algorithm>
#include <atomic>
#include <format>
#include <optional>
#include <unordered_set>

#include "analysis/safemath.hpp"
#include "core/budget.hpp"
#include "core/dump.hpp"
#include "core/errors.hpp"
#include "core/jobs.hpp"
#include "core/platform.hpp"
#include "driver/pipeline.hpp"
#include "output/print.hpp"
#include "sigdb.hpp"
#include "storage/storage.hpp"

namespace pan::output::detail {

namespace {

// does the trace hold a line of op, at any depth (python: "selfdestruct" in str(trace))
bool has_line(Value trace, Op op)
{
    std::vector<Value> todo{trace};
    std::unordered_set<u64> seen;
    while (!todo.empty()) {
        const Value t = todo.back();
        todo.pop_back();
        if (!t.is_list() || !seen.insert(t.raw()).second)
            continue;
        for (const Value l : t.args()) {
            if (l.is(op))
                return true;
            if (l.is_expr())
                for (const Value a : l.args())
                    if (a.is_list())
                        todo.push_back(a);
        }
    }
    return false;
}

// do the traces read a whole product (r12: mulhi, muldiv)
bool has_whole_product(std::span<const FunctionInfo> functions)
{
    std::unordered_set<u64> seen;
    std::vector<Value> todo;
    for (const FunctionInfo& f : functions)
        if (!f.problem && !f.trace.nil())
            todo.push_back(f.trace);
    while (!todo.empty()) {
        const Value v = todo.back();
        todo.pop_back();
        if ((!v.is_expr() && !v.is_list()) || !seen.insert(v.raw()).second)
            continue;
        if (v.is(Op::MULHI) || v.is(Op::MULDIV))
            return true;
        for (const Value a : v.args())
            todo.push_back(a);
    }
    return false;
}

// the record of a recursive internal function (its params, frame)
const vm::InternalEntry* record_of(const driver::ContractResult& r, const FunctionInfo& f)
{
    for (const vm::InternalEntry& e : r.internal_entries)
        if (e.entry == f.entry_pc)
            return &e;
    return nullptr;
}

// the return lines of a trace, any depth (python's find_returns)
void returns_of(Value trace, std::vector<Value>& out)
{
    std::vector<Value> todo{trace};
    while (!todo.empty()) {
        const Value t = todo.back();
        todo.pop_back();
        if (!t.is_list())
            continue;
        for (auto it = t.args().rbegin(); it != t.args().rend(); ++it) {
            const Value l = *it;
            if (l.is(Op::RETURN))
                out.push_back(l);
        }
        for (const Value l : t.args())
            if (l.is_expr())
                for (const Value a : l.args())
                    if (a.is_list())
                        todo.push_back(a);
    }
}

}  // namespace

// the function's name in its header (python's color_name)
void function_header_name(Out& o, const FunctionInfo& fn, const FnEnv& env)
{
    switch (fn.kind) {
        case FunctionInfo::Kind::Fallback:
            o.put("_fallback(?)");
            return;
        case FunctionInfo::Kind::Internal:
            o.put(std::format("internal_0x{:x}", fn.entry_pc));
            return;
        case FunctionInfo::Kind::Selector:
            break;
    }
    if (env.known()) {
        const auto e = env.db()->function(fn.selector);
        o.put(db_text(e->name()));
    } else {
        o.put(std::format("unknown{:08x}", fn.selector));
    }
    // name(type name, ...): python's get_func_name / make_names, the names green
    o.put('(');
    bool first = true;
    for (const FnEnv::Param& p : env.params()) {
        if (!first)
            o.put(", ");
        first = false;
        o.put(p.type);
        o.put(' ');
        o.col(Col::green, p.name);
    }
    o.put(')');
}

// One function's text (python Function._print / InternalFunction.print),
// its lines joined with "\n" (no newline at the end).
Out function_text(const driver::ContractResult* r, const FunctionInfo& fn, const PrintOptions& s,
                  const ContractNames* names)
{
    std::optional<ContractNames> own;
    if (!names && r) {
        own.emplace(contract_names(r->storage.get(), r->safemath.get(), s.db));
        names = &*own;
    }
    Out o(s.color);
    FnEnv env(&fn, s.db, fn.trace, names);
    if (fn.trace.is_trace())
        env.set_view(text_view(fn.trace, &fn, env.safemath()));  // (the ifs that print the same either way: their lines)
    Printer p(o, env);
    if (fn.kind == FunctionInfo::Kind::Internal) {
        const vm::InternalEntry* rec = r ? record_of(*r, fn) : nullptr;
        const u32 nargs = rec ? rec->nargs : u32(fn.params.size());
        o.col(Col::header, "def ");
        o.put(std::format("internal_0x{:x}(", fn.entry_pc));
        for (u32 k = 0; k < nargs; ++k) {
            if (k)
                o.put(", ");
            o.put(std::format("_param{}", k + 1));
        }
        o.put("):");
        // (one that calls itself, or one called from too many places to print
        // at each: vm.hpp InternalEntry)
        if (!rec || rec->frame) {
            o.put(" ");
            o.col(Col::gray,
                  std::format("# recursive, a call takes {} of the 1024 words of the stack", rec ? rec->frame : 0));
        }
        o.put('\n');
    } else if (fn.is_const) {
        // const name = what it returns (a return's data)
        std::vector<Value> rets;
        returns_of(fn.trace, rets);
        o.col(Col::header, "const ");
        Out name = o.sub();
        function_header_name(name, fn, env);
        if (name.s.size() >= 2 && name.s.ends_with("()"))
            name.s.resize(name.s.size() - 2);
        o.append(name);
        o.put(" = ");
        o.code(Col::bold);
        if (!rets.empty()) {
            MemoryOpts m;
            m.abi_text = true;
            p.memory_joined(rets[0][0], m);
        }
        o.end();
        return o;
    } else {
        std::string comment;
        const bool payable = !fn.entry.nonpayable;
        if (!payable) {
            // sent ether, it reverts with no data - or, the check of old
            // compilers, it runs an invalid opcode
            comment = "# not payable";
            if (fn.entry.value_fails.is(Op::INVALID))
                comment += " (invalid)";
        }
        if (fn.kind == FunctionInfo::Kind::Fallback) {
            if (payable)
                comment = "# default function";
            else
                comment += ", default function";
        }
        o.col(Col::header, "def ");
        function_header_name(o, fn, env);
        if (payable)
            o.col(Col::header, " payable");
        o.put(": ");
        o.col(Col::gray, comment);
        o.put('\n');
    }
    const usize body = o.s.size();
    if (fn.trace.is_trace())
        p.lines(fn.trace, 2);
    if (o.s.size() == body)
        o.put("  stop\n");
    o.s.pop_back();  // (python's "\n".join)
    return o;
}

namespace {

// python storage.pretty_type: what a variable is - uint8, address, mapping
// of mapping of uint256, struct of 2 slots, uint8[3]... - a mapping hashed
// slot first, keccak(slot . key), `mapping (slot first) of`: each mapping
// says its own order (python's `def storage (vyper):` named a language)
void storage_type_text(std::string& out, const StorageLayout& l, u32 type, usize depth)
{
    if (type >= l.types.size() || depth > l.types.size()) {
        out += '?';  // (no type of the layout, a cycle: no layout lot 9 makes)
        return;
    }
    const StorageType& t = l.types[type];
    switch (t.kind) {
        case StorageType::Kind::Value:
            out += t.width == 160 ? std::string("address") : std::format("uint{}", t.width);
            return;
        case StorageType::Kind::Struct:
            if (!t.slots)
                out += "struct";
            else
                out += std::format("struct of {} slot{}", *t.slots, *t.slots != 1 ? "s" : "");
            return;
        case StorageType::Kind::Mapping:
            out += t.slot_first ? "mapping (slot first) of " : "mapping of ";
            storage_type_text(out, l, t.elem, depth + 1);
            return;
        case StorageType::Kind::Array:
            out += "array of ";
            storage_type_text(out, l, t.elem, depth + 1);
            return;
        case StorageType::Kind::Fixed:
            if (t.length && t.elem < l.types.size() && l.types[t.elem].kind == StorageType::Kind::Value) {
                storage_type_text(out, l, t.elem, depth + 1);
                out += std::format("[{}]", *t.length);
                return;
            }
            if (t.length)
                out += std::format("fixed array of {} ", *t.length);
            else
                out += "fixed array of ";
            storage_type_text(out, l, t.elem, depth + 1);
            return;
        case StorageType::Kind::Bytes:
            out += "bytes";
            return;
    }
}

// The members of a variable's structs that are more than words - mappings,
// arrays, bytes (StorageType::members) -, a line each under the variable's:
// `    stor5[key].field_256 is mapping of uint256`, the member written as the
// code's accesses are, key the key of a mapping and i the index of an array
void storage_member_lines(Out& t, const StorageLayout& l, u32 type, const std::string& path, usize depth)
{
    if (type >= l.types.size() || depth > l.types.size())
        return;
    poll();
    const StorageType& ty = l.types[type];
    for (const StorageMember& m : ty.members) {
        const std::string at = std::format("{}.field_{}", path, 256 * m.slot);
        t.put("    ");
        t.col(Col::green, at);
        t.put(" is ");
        std::string text;
        storage_type_text(text, l, m.type, 0);
        t.put(text);
        t.put('\n');
        storage_member_lines(t, l, m.type, at, depth + 1);
    }
    switch (ty.kind) {
        case StorageType::Kind::Mapping:
            storage_member_lines(t, l, ty.elem, path + "[key]", depth + 1);
            return;
        case StorageType::Kind::Array:
        case StorageType::Kind::Fixed:
            storage_member_lines(t, l, ty.elem, path + "[i]", depth + 1);
            return;
        default:
            return;
    }
}

}  // namespace

// python decompiler.py's `def storage:` and storage.pretty_def: a line per
// variable, `  name is type at storage slot[ offset off]` (a slot hashed
// from another: what is hashed, a comment) - and one per member of its
// structs that is more than words
void storage_block(Out& t, const ContractNames& names)
{
    const StorageLayout* l = names.storage;
    if (!l || l->vars.empty())
        return;
    t.code(Col::green);
    t.put("def ");
    t.end();
    t.put("storage:\n");
    Value computed;  // what the last line that says it is computed from
    for (usize i = 0; i < l->vars.size(); ++i) {
        poll();
        const StorageVar& v = l->vars[i];
        const std::string name = i < names.storage_names.size() ? names.storage_names[i] : std::format("stor{}", i);
        t.put("  ");
        t.code(Col::green);
        t.put(name);
        t.end();
        t.put(" is ");
        std::string type;
        storage_type_text(type, *l, v.type, 0);
        t.put(type);
        t.put(' ');
        t.code(Col::gray);
        // the slot: hex past 2^32; one hashed from another, what is hashed
        auto slot_text = [](const Word256& w) {
            const auto small = w.as_u64();
            return small && *small < (u64(1) << 32) ? std::to_string(*small) : hex_bytes(w.to_int());
        };
        t.put("at storage ");
        t.put(slot_text(v.slot));
        if (v.off)
            t.put(std::format(" offset {}", v.off));
        if (v.root_of) {
            std::string seed = std::format("Bytes({}, 0x", v.root_of->seed.size());
            for (const u8 b : v.root_of->seed)
                seed += std::format("{:02x}", b);
            seed += ")";
            const std::string slot = slot_text(v.root_of->slot);
            t.put(std::format("  # sha3({}, {})", v.root_of->slot_first ? slot : seed, v.root_of->slot_first ? seed : slot));
        } else if (!v.computed.nil()) {
            // (computed of constants alone: the first of those a number apart)
            const Value from = v.computed.is(Op::ADD, 2) && v.computed[0].is_int() ? v.computed[1] : v.computed;
            if (from != computed) {
                computed = from;
                t.put("  # ");
                const FnEnv env(nullptr, nullptr, Value(), &names);
                Printer(t, env).exp(v.computed);
            }
        }
        t.end();
        t.put('\n');
        // (the members of its structs getters name, then those of more than
        // words)
        if (i < names.members.size())
            for (const ContractNames::Member& m : names.members[i]) {
                std::string path = name;
                for (u32 k = 0; k < m.keys; ++k)
                    path += "[key]";
                t.put("    ");
                t.col(Col::green, path + "." + m.name);
                t.put(m.size == 160 ? std::format(" is address at field_{}\n", m.bit)
                                    : std::format(" is uint{} at field_{}\n", m.size, m.bit));
            }
        storage_member_lines(t, *l, v.type, name, 0);
    }
    t.put('\n');
}

// python decompiler.py's `def SafeMath:` and safemath.pretty_defs
void safemath_block(Out& t, const ContractNames& names, const sigdb::Database* db)
{
    const SafeMathTable* sm = names.safemath;
    if (!sm || sm->fns.empty())
        return;
    t.code(Col::green);
    t.put("def ");
    t.end();
    t.put("SafeMath:\n");
    // (the names of no function: a and b, unless the storage has them)
    const FnEnv env(nullptr, db, Value(), &names);
    Printer p(t, env);
    p.safemath_defs(*sm);
    t.put('\n');
}

// python's pprint_repr of a trace (--repr): the lines as python's str() of
// its IR's tuples (python_repr), an if's and a while's branches indented
void repr_lines(std::string& out, Value trace, u32 indent)
{
    check_stack();
    if (!trace.is_list())
        return;
    for (const Value l : trace.args()) {
        poll();
        if (l.is(Op::IF, 3)) {
            out += std::string(indent, ' ') + " [if, ";
            python_repr(out, l[0]);
            out += ", [\n";
            repr_lines(out, l[1], indent + 2);
            out += std::string(indent, ' ') + " ],[\n";
            repr_lines(out, l[2], indent + 2);
            out += std::string(indent, ' ') + " ] \n";
        } else if (l.is(Op::WHILE, 4)) {
            out += std::string(indent, ' ') + " [while, ";
            python_repr(out, l[0]);
            out += ", [\n";
            repr_lines(out, l[1], indent + 2);
            out += std::string(indent, ' ') + " ], \n";
        } else {
            out += std::string(indent, ' ') + " ";
            python_repr(out, l);
            out += ", \n";
        }
    }
}

namespace {

const FunctionInfo& problem_function(const driver::ContractResult& r, const driver::Problem& p)
{
    return p.internal ? r.final_internals()[p.index] : r.final_functions()[p.index];
}

// the same function at another stage (--repr's orig_trace)
const FunctionInfo* at_stage(const driver::ContractResult& r, driver::Stage s, const FunctionInfo& f, bool internal)
{
    const unsigned i = driver::stage_index(s);
    if (!r.kept[i])
        return nullptr;
    for (const FunctionInfo& g : internal ? r.internals[i] : r.functions[i])
        if (g.kind == f.kind && g.selector == f.selector && g.entry_pc == f.entry_pc)
            return &g;
    return nullptr;
}

}  // namespace

// Every function's text (the regular ones, the internal ones), on
// min(threads, n) threads (the asm's print_many): the printer makes no Value,
// the contract's context is only read
struct Texts {
    std::vector<std::optional<Out>> fns, ints;
};

namespace {

Out failed_text(const FunctionInfo& f, const PrintOptions& s, const char* why)
{
    // (python lets the error through; here the function says it)
    Out o(s.color);
    o.col(Col::header, "def ");
    o.put(db_text(driver::function_name(s.db, f)));
    o.put(": ");
    o.col(Col::gray, std::string("# the text couldn't be made: ") + why);
    return o;
}

Texts all_texts(const driver::ContractResult& r, const PrintOptions& s, const ContractNames& names)
{
    const auto& fns = r.final_functions();
    const auto& ints = r.final_internals();
    Texts t;
    t.fns.resize(fns.size());
    t.ints.resize(ints.size());
    const usize n = fns.size() + ints.size();
    const usize threads = s.threads ? s.threads : 1;
    std::atomic<bool> late{false};
    parallel_for(n, threads, [&](usize k) {
        const bool internal = k >= fns.size();
        const FunctionInfo& f = internal ? ints[k - fns.size()] : fns[k];
        if (f.problem || late.load(std::memory_order_relaxed))
            return;
        if (s.deadline_ns && platform::monotonic_ns() > s.deadline_ns) {
            late.store(true);
            return;
        }
        Budget budget{Budget::Limits{}};
        budget.attach_thread();
        std::optional<Out> text;
        try {
            text.emplace(function_text(&r, f, s, &names));
        } catch (const Error& e) {
            text.emplace(failed_text(f, s, e.what()));
        }
        budget.detach_thread();
        (internal ? t.ints[k - fns.size()] : t.fns[k]) = std::move(text);
    });
    if (late.load())
        throw Timeout("the post-processing and the text took more than 3 minutes");
    return t;
}

}  // namespace

std::string contract_text(const driver::ContractResult& r, const PrintOptions& s)
{
    const ContractNames names = contract_names(r.storage.get(), r.safemath.get(), s.db);
    Texts texts = all_texts(r, s, names);
    Out t(s.color);
    t.col(Col::gray, "# Palkeoramix decompiler. ");
    t.put('\n');
    if (!r.problems.empty()) {
        t.code(Col::gray);
        t.put("#\n#  I failed with these: \n");
        for (const driver::Problem& pb : r.problems) {
            t.end();
            t.code(Col::gray);
            t.put("#  - ");
            t.end();
            t.code(Col::fail);
            t.put(db_text(driver::function_name(s.db, problem_function(r, pb))));
            t.end();
            t.code(Col::gray);
            t.put('\n');
        }
        t.put("#  All the rest is below.\n#");
        t.end();
        t.put('\n');
    }
    // (what no language of the source has a name for)
    if (has_whole_product(r.final_functions()) || has_whole_product(r.final_internals())) {
        t.col(Col::gray, "# mulhi(a, b): the high 256 bits of the product a * b taken whole; muldiv(a, b, c): that product divided by c, its low 256 bits");
        t.put('\n');
    }
    t.put('\n');

    const auto& fns = r.final_functions();
    std::vector<bool> shown(fns.size(), false);
    // the consts: the lower-case names first, the all-caps ones last
    {
        std::vector<usize> consts_lower, consts_upper;
        for (usize i = 0; i < fns.size(); ++i) {
            const FunctionInfo& f = fns[i];
            if (f.problem || !f.is_const || !texts.fns[i])
                continue;
            const std::string name = driver::function_name(s.db, f);
            const bool upper = std::none_of(name.begin(), name.end(), [](char c) { return c >= 'a' && c <= 'z'; });
            (upper ? consts_upper : consts_lower).push_back(i);
        }
        bool any = false;
        for (const auto* list : {&consts_lower, &consts_upper})
            for (const usize i : *list) {
                t.append(*texts.fns[i]);
                t.put('\n');
                shown[i] = true;
                any = true;
            }
        if (any)
            t.put('\n');
    }
    // the storage's variables (lot 9), the SafeMath's functions (lot 8)
    storage_block(t, names);
    safemath_block(t, names, s.db);
    bool any_shown = std::any_of(shown.begin(), shown.end(), [](bool b) { return b; });
    // the getters
    for (usize i = 0; i < fns.size(); ++i) {
        const FunctionInfo& f = fns[i];
        if (f.problem || shown[i] || !f.getter || !texts.fns[i])
            continue;
        t.append(*texts.fns[i]);
        t.put('\n');
        if (s.repr) {
            t.put('\n');
            std::string rp;
            repr_lines(rp, f.trace, 0);
            t.put(rp);
        }
        t.put('\n');
        shown[i] = true;
        any_shown = true;
    }
    // the regular functions, by priority: the self-destructing ones first,
    // then by the length of their (colored) text
    struct Printed {
        i64 priority;
        usize index;
    };
    std::vector<Printed> printed;
    for (usize i = 0; i < fns.size(); ++i) {
        const FunctionInfo& f = fns[i];
        if (f.problem || shown[i] || !texts.fns[i])
            continue;
        const i64 priority = has_line(f.trace, Op::SELFDESTRUCT) ? -1 : i64(texts.fns[i]->python_chars());
        printed.push_back(Printed{priority, i});
    }
    std::stable_sort(printed.begin(), printed.end(),
                     [](const Printed& a, const Printed& b) { return a.priority < b.priority; });
    if (any_shown && !printed.empty()) {
        t.code(Col::gray);
        t.put("#\n#  Regular functions\n#");
        t.end();
        t.put("\n\n");
    }
    for (const Printed& p : printed) {
        const FunctionInfo& f = fns[p.index];
        t.append(*texts.fns[p.index]);
        t.put('\n');
        if (s.returns) {
            std::vector<Value> rets;
            returns_of(f.trace, rets);
            for (const Value rl : rets)
                t.put(dump(rl) + "\n");
        }
        if (s.repr)
            if (const FunctionInfo* g = at_stage(r, driver::Stage::Simplified, f, false)) {
                std::string rp;
                repr_lines(rp, g->trace, 0);
                t.put(rp);
            }
        t.put('\n');
    }
    // the recursive internal functions, by entry
    const auto& ints = r.final_internals();
    if (std::any_of(ints.begin(), ints.end(), [](const FunctionInfo& f) { return !f.problem; })) {
        t.code(Col::gray);
        t.put("#\n#  Internal functions\n#");
        t.end();
        t.put("\n\n");
        for (usize k = 0; k < ints.size(); ++k) {
            const FunctionInfo& f = ints[k];
            if (f.problem || !texts.ints[k])
                continue;
            t.append(*texts.ints[k]);
            t.put('\n');
            if (s.repr)
                if (const FunctionInfo* g = at_stage(r, driver::Stage::Simplified, f, true)) {
                    std::string rp;
                    repr_lines(rp, g->trace, 0);
                    t.put(rp);
                }
            t.put('\n');
        }
    }
    return std::move(t.s);
}

}  // namespace pan::output::detail
