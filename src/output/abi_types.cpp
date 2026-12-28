// A display rewrite of an ast (lot 10, after inline_gas_reads): an event's
// data read by its ABI types - see output.hpp, typed_log_data.
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/evmint.hpp"
#include "mem/memory.hpp"
#include "output/output.hpp"
#include "sigdb.hpp"

namespace pan::output {

namespace {

// (a width of the data's encoding, and their sums, below this: no u64 wraps)
constexpr u64 kMaxWidth = u64(1) << 32;

// an input of one static word: an elementary type (not an array, a tuple, a
// type the database knows by its name only)
bool one_word(const sigdb::Type& t) noexcept
{
    switch (t.kind()) {
        case sigdb::TypeKind::uintN:
        case sigdb::TypeKind::intN:
        case sigdb::TypeKind::bytesN:
        case sigdb::TypeKind::address:
        case sigdb::TypeKind::boolean:
        case sigdb::TypeKind::function:
        case sigdb::TypeKind::fixed:
        case sigdb::TypeKind::ufixed:
            return true;
        default:
            return false;
    }
}

Value sized(u64 n, Value v) { return mk(Op::SIZED, Value::small(i64(n)), v); }

class TypedLogs {
public:
    explicit TypedLogs(const sigdb::Database& db) : db_(db) {}

    // the lines of v, its traces' (an IF's branches, a WHILE's body...)
    Value run(Value v)
    {
        check_stack();
        const bool lines = v.is_list() || v.is(Op::IF) || v.is(Op::MERGED_IF) || v.is(Op::WHILE);
        if (!lines)
            return is_log(v) ? log(v) : v;
        if (const auto it = memo_.find(v.raw()); it != memo_.end())
            return it->second;
        const std::span<const Value> in = v.args();
        std::vector<Value> args(in.begin(), in.end());
        bool changed = false;
        for (Value& a : args)
            if (a.is_list() || a.is_expr()) {
                const Value b = run(a);
                changed = changed || b != a;
                a = b;
            }
        Value r = v;
        if (changed) {
            r = mk_like(v, args);
            if (v.is_expr())
                cx().pcs.inherit(r, v);
        }
        memo_.emplace(v.raw(), r);
        return r;
    }

private:
    static bool is_log(Value v) noexcept
    {
        switch (v.op()) {
            case Op::LOG1:
            case Op::LOG2:
            case Op::LOG3:
            case Op::LOG4:
                return v.is_expr();
            default:
                return false;
        }
    }

    // LOGn(data, topic0, topics...): the data as its words when the event of
    // topic0 has as many indexed inputs as topics follow topic0, the others
    // static words, and the data's reading has arrays (abi_static_words)
    Value log(Value l)
    {
        if (l.size() < 2 || !l[1].is_int())
            return l;
        u8 topic[32];
        Word256::from_value(l[1]).to_be(topic);
        const std::optional<sigdb::Entry> e = db_.event(std::span<const u8, 32>(topic, 32));
        if (!e)
            return l;
        usize indexed = 0, words = 0, i = 0;
        for (const sigdb::Field f : e->params()) {
            if (e->indexed(i))
                ++indexed;
            else if (one_word(f.type()))
                ++words;
            else
                return l;
            ++i;
        }
        if (indexed + 2 != l.size())
            return l;
        const std::optional<Value> d = abi_static_words(l[0], words);
        if (!d)
            return l;
        const std::span<const Value> in = l.args();
        std::vector<Value> args(in.begin(), in.end());
        args[0] = *d;
        const Value r = mk_like(l, args);
        cx().pcs.inherit(r, l);
        return r;
    }

    const sigdb::Database& db_;
    std::unordered_map<u64, Value> memo_;
};

}  // namespace

namespace {

// the bytes of a data, its arrays' lengths, contents and padding among them
std::optional<u64> encoded_width(Value data)
{
    check_stack();
    u64 all = 0;
    for (const Value e : data.args()) {
        std::optional<u64> w;
        if (e.is(Op::ARR) && e.size() >= 1) {
            u64 content = 0;
            for (const Value c : e.args().subspan(1)) {
                const std::optional<u64> k = mem::width_u64(c);
                if (!k || *k >= kMaxWidth || content + *k >= kMaxWidth)
                    return std::nullopt;
                content += *k;
            }
            w = 64 + (content + 31) / 32 * 32;
        } else {
            w = e.is(Op::DATA) ? encoded_width(e) : mem::width_u64(e);
        }
        if (!w || *w >= kMaxWidth || all + *w >= kMaxWidth)
            return std::nullopt;
        all += *w;
    }
    return all;
}

}  // namespace

std::optional<Value> abi_static_words(Value data, usize n)
{
    if (!data.is(Op::DATA) || n == 0 || n >= kMaxWidth / 32)
        return std::nullopt;
    // (a data in this one, with arrays whose offsets count from its own
    // start - passes.cpp one_tuple -: its words)
    std::vector<Value> els;
    bool inner = false;
    for (const Value e : data.args()) {
        const bool arrays = e.is(Op::DATA) && std::any_of(e.begin(), e.end(), [](Value x) { return x.is(Op::ARR) || x.is(Op::DATA); });
        if (!arrays) {
            els.push_back(e);
            continue;
        }
        const std::optional<u64> w = encoded_width(e);
        const std::optional<Value> words = w && *w % 32 == 0 ? abi_static_words(e, *w / 32) : std::nullopt;
        if (!words)
            return std::nullopt;
        els.insert(els.end(), words->begin(), words->end());
        inner = true;
    }
    // the head's width (an ARR's offset a word of it), the tails'
    u64 head = 0, tails = 0;
    bool arr = false;
    for (const Value e : els) {
        if (e.is(Op::ARR)) {
            if (e.size() < 1)
                return std::nullopt;
            arr = true;
            u64 content = 0;
            for (const Value c : e.args().subspan(1)) {
                const std::optional<u64> w = mem::width_u64(c);
                if (!w || *w >= kMaxWidth || content + *w >= kMaxWidth)
                    return std::nullopt;
                content += *w;
            }
            head += 32;
            tails += 32 + (content + 31) / 32 * 32;
        } else {
            const std::optional<u64> w = mem::width_u64(e);
            if (!w || *w >= kMaxWidth)
                return std::nullopt;
            head += *w;
        }
        if (head >= kMaxWidth || tails >= kMaxWidth)
            return std::nullopt;
    }
    if ((!arr && !inner) || head + tails != 32 * u64(n))
        return std::nullopt;
    // the bytes as the machine makes them (exec/machine.cpp, data): the
    // elements in order, an ARR's offset in its place - the head's width and
    // the tails' before its own -, then each ARR's tail: its length word, its
    // content, zeroes to a whole word
    std::vector<Value> flat, rest;
    // (the slots from an element of an array on: a word each, by its place -
    // no sum makes the next's of the first's)
    auto put = [](std::vector<Value>& to, Value e) {
        const bool places = e.is(Op::STORAGE_RANGE, 2) && (e[0].is(Op::SI, 2) || e[0].is(Op::SW, 2)) && e[1].is_small();
        if (!places) {
            to.push_back(e);
            return;
        }
        for (i64 k = 0; k < e[1].small_val(); ++k) {
            poll();
            const Value at = mk(e[0].op(), e[0][0], alg::add(e[0][1], Value::small(k)));
            to.push_back(sized(32, mk(Op::ST, Value::small(256), at, Value::small(256))));
        }
    };
    u64 tail_at = 0;
    for (const Value e : els) {
        if (!e.is(Op::ARR)) {
            put(flat, e);
            continue;
        }
        flat.push_back(sized(32, Value::small(i64(head + tail_at))));
        rest.push_back(sized(32, e[0]));
        u64 content = 0;
        for (const Value c : e.args().subspan(1)) {
            put(rest, c);
            content += *mem::width_u64(c);
        }
        const u64 pad = (32 - content % 32) % 32;
        if (pad)
            rest.push_back(sized(pad, Value::small(0)));
        tail_at += 32 + content + pad;
    }
    flat.insert(flat.end(), rest.begin(), rest.end());
    // the n words: an element that is one as it is, else its bytes read as a word
    std::vector<u64> starts;
    u64 at = 0;
    for (const Value e : flat) {
        starts.push_back(at);
        at += *mem::width_u64(e);
    }
    const Value all = mk(Op::DATA, std::span<const Value>(flat));
    std::vector<Value> words;
    usize j = 0;
    for (u64 k = 0; k < n; ++k) {
        poll();
        while (j < flat.size() && starts[j] < 32 * k)
            ++j;
        if (j < flat.size() && starts[j] == 32 * k && mem::width_u64(flat[j]) == std::optional<u64>(32)) {
            words.push_back(flat[j]);
            continue;
        }
        const std::optional<Value> b = mem::slice(all, Value::small(i64(32 * k)), Value::small(i64(32 * k + 32)));
        const std::optional<Value> w = b ? mem::as_word(*b) : std::nullopt;
        if (!w)
            return std::nullopt;
        words.push_back(sized(32, *w));
    }
    return mk(Op::DATA, std::span<const Value>(words));
}

Value typed_log_data(Value trace, const sigdb::Database* db)
{
    if (!db || !trace.is_list())
        return trace;
    return TypedLogs(*db).run(trace);
}

}  // namespace pan::output
