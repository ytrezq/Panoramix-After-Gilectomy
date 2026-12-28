// The world whose calls answer what their caller decodes, the arguments the
// contract decodes (abi_world.hpp).
#include "abi_world.hpp"

#include "effects.hpp"
#include "evm_runner.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <set>
#include <utility>
#include <variant>

namespace validate
{
namespace
{
// the kinds of its pseudo-random values (the world's own are below 0x80,
// the calls' generator's from 0x80)
constexpr std::uint8_t k_answer = 0x90;
constexpr std::uint8_t k_answer_word = 0x91;
constexpr std::uint8_t k_argument = 0x92;
constexpr std::uint8_t k_length = 0x93;

// the shapes tried, the plainest first (the first of those that go as far
// is kept)
using S = AnswerShape;
constexpr S answers[] = {
    {S::words, 1, AbiWord::one},
    {S::words, 1, AbiWord::amount},
    {S::words, 1, AbiWord::zero},
    {S::words, 1, AbiWord::small},
    {S::words, 1, AbiWord::caller},
    {S::words, 1, AbiWord::account},
    {S::words, 1, AbiWord::time},
    {S::words, 1, AbiWord::selector},
    {S::words, 1, AbiWord::self},
    {S::words, 0, AbiWord::one},
    {S::strings, 1, AbiWord::one},
    {S::strings, 1, AbiWord::self},
    {S::array, 2, AbiWord::small},
    {S::array, 2, AbiWord::account},
    {S::array, 1, AbiWord::one},
    {S::array, 0, AbiWord::one},
    {S::words, 2, AbiWord::amount},
    {S::words, 3, AbiWord::amount},
    {S::words, 5, AbiWord::time},
    {S::words, 8, AbiWord::one},
    {S::words, 8, AbiWord::small},
    {S::words, 20, AbiWord::one},
    {S::words, 40, AbiWord::small},
    {S::strings, 2, AbiWord::one},
};

// The arguments tried at each word of the calldata a call loads. A tuple's
// members are ones until each is tried in turn: an offset of 1 among them
// is one of 256 bytes.
const std::vector<Argument>& arguments()
{
    using A = Argument;
    const auto words = [](unsigned n, AbiWord v) { return std::vector<A>(n, A{A::word, v}); };
    static const std::vector<A> all = {
        {A::word, AbiWord::one},
        {A::word, AbiWord::account},
        {A::word, AbiWord::zero},
        {A::word, AbiWord::small},
        {A::word, AbiWord::amount},
        {A::word, AbiWord::caller},
        {A::word, AbiWord::time},
        {A::word, AbiWord::selector},
        {A::word, AbiWord::self},
        {A::bytes, AbiWord::one, 40},
        {A::bytes, AbiWord::one, 65},
        {A::bytes, AbiWord::one, 0},
        {A::array, AbiWord::one, 2, words(8, AbiWord::account)},
        {A::array, AbiWord::one, 2, words(8, AbiWord::small)},
        {A::array, AbiWord::one, 1, words(8, AbiWord::one)},
        {A::array, AbiWord::one, 0, {}},
        {A::array, AbiWord::one, 1, {A{A::tuple, AbiWord::one, 0, words(8, AbiWord::one)}}},
        {A::tuple, AbiWord::one, 0, words(12, AbiWord::one)},
    };
    return all;
}

// (at most: the functions whose answers are learned; the bytes a string has;
// the calls tried for a function's arguments; the gas of each)
constexpr std::size_t max_learned = 192;
constexpr unsigned max_string = 96;
constexpr unsigned max_tried = 1500;
constexpr std::int64_t learning_gas = 5'000'000;
constexpr unsigned head_words = 12;

std::uint32_t selector_of(BytesView input) noexcept
{
    return input.size() < 4 ? 0 : static_cast<std::uint32_t>(load_word(input, 0) >> 224);
}

Bytes key_of(CallKind kind, const Word& target, const Word& value, BytesView input)
{
    Bytes key{static_cast<std::uint8_t>(kind)};
    append_word(key, target);
    append_word(key, value);
    key.insert(key.end(), input.begin(), input.end());
    return key;
}

/// How far a call went: the code it executed, then its events, then its gas.
struct Reach
{
    std::size_t places = 0;
    std::size_t events = 0;
    std::int64_t gas = 0;
    auto operator<=>(const Reach&) const = default;
};

/// A call tried: how far it went, by which places of the code.
struct Tried
{
    CallContext context;
    Reach reach;
    std::vector<std::uint64_t> covered;
};

std::size_t places(const std::vector<std::uint64_t>& covered)
{
    std::size_t n = 0;
    for (const auto w : covered)
        n += static_cast<std::size_t>(std::popcount(w));
    return n;
}

/// Where an argument is: its place among the first ones, then among the
/// members of the one before it.
using Path = std::vector<unsigned>;

Argument& at_path(std::vector<Argument>& arguments, const Path& path)
{
    std::vector<Argument>* list = &arguments;
    for (std::size_t i = 0; i + 1 < path.size(); ++i)
        list = &(*list)[path[i]].members;
    return (*list)[path.back()];
}

/// Where each argument's word is in the encoding of `arguments` from `at` on.
/// Returns the bytes encoded.
std::size_t find_places(const std::vector<Argument>& arguments, std::size_t at, Path& path,
    std::vector<std::pair<std::size_t, Path>>& out)
{
    std::size_t end = 32 * arguments.size();
    for (unsigned i = 0; i < arguments.size(); ++i)
    {
        path.push_back(i);
        out.emplace_back(at + 32 * i, path);
        const auto& a = arguments[i];
        if (a.kind == Argument::bytes)
            end += 32 + (a.count + 31u) / 32 * 32;
        else if (a.kind == Argument::array)
            end += 32 + find_places(a.members, at + end + 32, path, out);
        else if (a.kind == Argument::tuple)
            end += find_places(a.members, at + end, path, out);
        path.pop_back();
    }
    return end;
}
}  // namespace

const char* world_name(Worlds w) noexcept
{
    switch (w)
    {
    case Worlds::empty: return "empty";
    case Worlds::random: return "random";
    case Worlds::abi: return "abi";
    case Worlds::fresh: return "fresh";
    }
    return "?";
}

AbiWorld::AbiWorld(const WorldConfig& config, bool fresh) : seeded_{config}, fresh_{fresh} {}

Word AbiWorld::word(AbiWord value, const Word& r, unsigned i, std::uint32_t selector) const
{
    Bytes key;
    append_word(key, r);
    append_word(key, i);
    const Word h = seeded_.hash(k_answer_word, key);
    switch (value)
    {
    case AbiWord::one: return 1;
    case AbiWord::zero: return 0;
    case AbiWord::small: return 2 + h % 62;
    case AbiWord::amount: return Word{1'000'000'000'000'000'000ULL} + h % (Word{1} << 70);
    case AbiWord::caller: return seeded_.actors().empty() ? Word{0} : seeded_.actors().front();
    case AbiWord::account:
    {
        // (most accounts have code; the first of a few that has)
        for (unsigned k = 0; k < 16; ++k)
        {
            const Word a = to_address(h >> k);
            if (!seeded_.code(a).empty())
                return a;
        }
        return to_address(h);
    }
    case AbiWord::time: return seeded_.block().timestamp - h % 8;
    case AbiWord::selector: return Word{selector} << 224;
    case AbiWord::self: return seeded_.contract_address();
    }
    return 0;
}

void AbiWorld::append_bytes(Bytes& out, unsigned count, const Word& r, unsigned i) const
{
    append_word(out, count);
    for (unsigned k = 0; k < (count + 31) / 32; ++k)
    {
        const auto b = to_bytes(word(AbiWord::amount, r, 64 * i + k, 0) * ~Word{0x9e3779b9});
        for (unsigned j = 0; j < 32; ++j)
            out.push_back(32 * k + j < count ? static_cast<std::uint8_t>(b[j] | 1) : 0);
    }
}

CallResult AbiWorld::call(CallKind kind, const Word& target, const Word& value, BytesView input) const
{
    const auto selector = selector_of(input);
    const auto it = shapes_.find(selector);
    const AnswerShape shape = it != shapes_.end() ? it->second : AnswerShape{};
    if (shape.kind == AnswerShape::seeded)
        return seeded_.call(kind, target, value, input);
    const Word r = seeded_.hash(k_answer, key_of(kind, target, value, input));
    if (failing_ != 0 && r % failing_ == 0)
        return {false, (r >> 8) % 2 == 0 ? Bytes{} : Bytes{0x12, 0x34, 0x56, 0x78}};
    CallResult result{true, {}};
    Bytes& out = result.output;
    const unsigned n = shape.count;
    switch (shape.kind)
    {
    case AnswerShape::words:
        for (unsigned i = 0; i < n; ++i)
            append_word(out, word(shape.value, r, i, selector));
        break;
    case AnswerShape::array:
        append_word(out, 32);
        append_word(out, n);
        for (unsigned i = 0; i < n; ++i)
            append_word(out, word(shape.value, r, i, selector));
        break;
    case AnswerShape::strings:
    {
        // (their lengths the function's, not the call's)
        Bytes key;
        append_word(key, selector);
        const Word of = seeded_.hash(k_length, key);
        const bool a_word = shape.value != AbiWord::one;
        std::vector<unsigned> lengths;
        unsigned at = 32 * n;
        for (unsigned i = 0; i < n; ++i)
        {
            lengths.push_back(a_word ? 32 : 1 + static_cast<unsigned>((of >> (16 * i)) % max_string));
            append_word(out, at);
            at += 32 + (lengths[i] + 31) / 32 * 32;
        }
        for (unsigned i = 0; i < n; ++i)
        {
            if (a_word)
            {
                append_word(out, 32);
                append_word(out, word(shape.value, r, i, selector));
            }
            else
                append_bytes(out, lengths[i], r, i);
        }
        break;
    }
    case AnswerShape::seeded:
        break;
    }
    return result;
}

Bytes AbiWorld::encode(std::uint32_t selector, const Word& caller, const std::vector<Argument>& arguments) const
{
    Bytes out;
    for (int i = 3; i >= 0; --i)
        out.push_back(static_cast<std::uint8_t>(selector >> (8 * i)));
    Bytes key;
    append_word(key, selector);
    const Word r = seeded_.hash(k_argument, key);
    unsigned count = 0;
    // (the ABI's: the words, an offset where the argument is dynamic; then what they point to)
    const auto list = [&](const auto& self, const std::vector<Argument>& of) -> void {
        const std::size_t start = out.size();
        out.resize(start + 32 * of.size());
        for (std::size_t i = 0; i < of.size(); ++i)
        {
            const Argument& a = of[i];
            const unsigned n = count++;
            Word head = out.size() - start;
            if (a.kind == Argument::word)
                head = a.value == AbiWord::caller ? caller : word(a.value, r, n, selector);
            const auto b = to_bytes(head);
            std::ranges::copy(b, out.begin() + static_cast<std::ptrdiff_t>(start + 32 * i));
            if (a.kind == Argument::bytes)
                append_bytes(out, a.count, r, n);
            if (a.kind == Argument::array)
                append_word(out, a.count);
            if (a.kind == Argument::array || a.kind == Argument::tuple)
                self(self, a.members);
        }
    };
    list(list, arguments);
    return out;
}

/// Tries the calls, and keeps what the shapes that went the furthest are.
class AbiWorld::Learner
{
public:
    Learner(AbiWorld& world, BytesView code, std::vector<PlannedCall>& calls)
      : world_{world}, own_(code.begin(), code.end()),
        runner_{own_, RunOptions{.gas = learning_gas, .note_places = true}}, calls_{calls}
    {
        for (const auto& c : calls)
            if (std::ranges::find(callers_, c.context.caller) == callers_.end())
                callers_.push_back(c.context.caller);
    }

    void run()
    {
        for (std::size_t i = 0; i < calls_.size();)
        {
            // (a function's calls follow one another; the fallback's have no arguments to learn)
            std::size_t end = i + 1;
            while (end < calls_.size() && calls_[i].selector && calls_[end].selector == calls_[i].selector)
                ++end;
            function(std::span{calls_}.subspan(i, end - i));
            i = end;
        }
    }

private:
    /// Runs a call alone; how far it went, nullopt out of a limit's reach.
    std::optional<Reach> reach(const CallContext& c)
    {
        State state{world_, world_.seeded_.contract_address(), own_};
        effects_ = runner_.run(state, c);
        if (effects_.end.inconclusive())
            return std::nullopt;
        const auto& cost = runner_.cost();
        return Reach{places(cost.covered), effects_.events.size(), cost.gas};
    }

    /// The answers of the functions the call calls, one after the other.
    void answers_of(const CallContext& c)
    {
        for (;;)
        {
            reach(c);
            std::optional<std::uint32_t> next;
            for (const auto& e : effects_.events)
                if (const auto* x = std::get_if<ExternalCall>(&e);
                    x != nullptr && !x->precompile && !next && !world_.shapes_.contains(selector_of(x->input))
                    && !world_.seeded_.code(x->target).empty())
                    next = selector_of(x->input);
            if (!next || world_.shapes_.size() >= max_learned)
                return;
            std::optional<Reach> best;
            AnswerShape kept = answers[0];
            for (const auto& s : answers)
            {
                world_.shapes_[*next] = s;
                const auto r = reach(c);
                if (r && (!best || *r > *best))
                {
                    best = r;
                    kept = s;
                }
            }
            world_.shapes_[*next] = kept;
        }
    }

    /// Runs a call of the function and notes it; whether it goes further
    /// than `best`, which it becomes then.
    bool further(const CallContext& c, std::optional<Reach>& best)
    {
        ++count_;
        const auto r = reach(c);
        if (!r)
            return false;
        // (one of each reach: the others execute the same code)
        if (std::ranges::none_of(tried_, [&](const Tried& t) { return t.reach == *r; }))
            tried_.push_back({c, *r, runner_.cost().covered});
        if (best && *r <= *best)
            return false;
        best = r;
        loaded_ = runner_.cost().loaded;
        return true;
    }

    void function(std::span<PlannedCall> calls)
    {
        for (const auto& c : calls)
            answers_of(c.context);
        if (!calls.front().selector)
            return;
        const auto selector = *calls.front().selector;
        tried_.clear();
        count_ = 0;
        std::optional<Reach> best;
        for (const auto& c : calls)
            further(c.context, best);

        // its arguments: ones, then each word it loads in turn
        CallContext call = calls.front().context;
        std::vector<Argument> kept(head_words);
        best.reset();
        const auto encoded = [&](const std::vector<Argument>& a) {
            CallContext c = call;
            c.calldata = world_.encode(selector, call.caller, a);
            return c;
        };
        call.value = 0;
        further(encoded(kept), best);
        for (bool moved = true; moved && count_ < max_tried;)
        {
            moved = false;
            std::set<Path> done;
            for (;;)
            {
                answers_of(encoded(kept));
                further(encoded(kept), best);
                // the first word it loads that wasn't tried
                std::vector<std::pair<std::size_t, Path>> where;
                Path path;
                find_places(kept, 4, path, where);
                std::optional<Path> next;
                for (const auto at : loaded_)
                {
                    const auto it = std::ranges::find(where, at, &std::pair<std::size_t, Path>::first);
                    if (it == where.end() || done.contains(it->second))
                        continue;
                    next = it->second;
                    break;
                }
                if (!next || count_ >= max_tried)
                    break;
                done.insert(*next);
                std::vector<Argument> trial = kept;
                for (const auto& a : arguments())
                {
                    // (no tuple in a tuple's tuple)
                    if (a.kind == Argument::array || a.kind == Argument::tuple)
                        if (next->size() > 2)
                            continue;
                    at_path(trial, *next) = a;
                    if (further(encoded(trial), best))
                    {
                        kept = trial;
                        moved = true;
                    }
                }
            }
            // who calls, with what value
            for (const auto& caller : callers_)
                for (const Word& value : {Word{0}, Word{1'000'000'000'000'000'000ULL}})
                {
                    CallContext c = call;
                    c.caller = c.origin = caller;
                    c.value = value;
                    c.calldata = world_.encode(selector, caller, kept);
                    if (further(c, best))
                    {
                        call = c;
                        moved = true;
                    }
                }
        }
        choose(calls);
    }

    /// The calls but the first (no arguments): those tried that execute the
    /// most code between them, the furthest first.
    void choose(std::span<PlannedCall> calls)
    {
        std::vector<std::uint64_t> all(own_.size() / 64 + 1, 0);
        for (auto& c : calls.subspan(1))
        {
            const Tried* best = nullptr;
            std::size_t most = 0;
            for (const auto& t : tried_)
            {
                std::size_t n = 0;
                for (std::size_t i = 0; i < all.size(); ++i)
                    n += static_cast<std::size_t>(std::popcount(t.covered[i] & ~all[i]));
                if (n > most || (n == most && n != 0 && best != nullptr && t.reach > best->reach))
                {
                    best = &t;
                    most = n;
                }
            }
            if (best == nullptr)
                return;
            c.context = best->context;
            for (std::size_t i = 0; i < all.size(); ++i)
                all[i] |= best->covered[i];
        }
    }

    AbiWorld& world_;
    Bytes own_;
    EvmRunner runner_;
    std::vector<PlannedCall>& calls_;
    std::vector<Word> callers_;
    Effects effects_;                  // the last run's
    std::vector<std::size_t> loaded_;  // the words of the calldata the best call loads
    std::vector<Tried> tried_;
    unsigned count_ = 0;
};

void AbiWorld::learn(BytesView code, std::vector<PlannedCall>& calls)
{
    failing_ = 0;
    Learner{*this, code, calls}.run();
    // (one call in twenty fails, as SeededWorld's: fewer where the contract
    // calls many functions, or none of its longest paths would be run)
    failing_ = std::max<unsigned>(20, 4 * static_cast<unsigned>(shapes_.size()));
}
}  // namespace validate
