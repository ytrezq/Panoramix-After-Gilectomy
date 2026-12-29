// The types of what is at a slot (python storage.py: typeof, array_type,
// elem_width, is_bytes_slot) and the variables of a slot that holds values
// (layout, merge_ranges, uncovered).
#include <algorithm>

#include "core/context.hpp"
#include "core/errors.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

// ---- the type table -----------------------------------------------------------------------

u32 Types::intern(const StorageType& t) {
    for (u32 i = 0; i < t_.size(); ++i)
        if (t_[i] == t) return i;
    t_.push_back(t);
    return u32(t_.size() - 1);
}

u32 Types::value(u16 width) {
    StorageType t;
    t.kind = StorageType::Kind::Value;
    t.width = width;
    return intern(t);
}

u32 Types::structure(std::optional<u64> slots, std::vector<StorageMember> members) {
    StorageType t;
    t.kind = StorageType::Kind::Struct;
    t.slots = slots;
    t.members = std::move(members);
    return intern(t);
}

u32 Types::bytes() {
    StorageType t;
    t.kind = StorageType::Kind::Bytes;
    return intern(t);
}

u32 Types::mapping(u32 elem, bool slot_first) {
    StorageType t;
    t.kind = StorageType::Kind::Mapping;
    t.elem = elem;
    t.slot_first = slot_first;
    return intern(t);
}

u32 Types::array(StorageType::Kind kind, u32 elem, u64 stride) {
    StorageType t;
    t.kind = kind;
    t.elem = elem;
    t.stride = stride;
    return intern(t);
}

u16 Types::elem_width(u32 i) const noexcept {
    const StorageType& t = t_[i];
    if (t.kind == StorageType::Kind::Value && t.width < 256 && 256 % t.width == 0 && t.width >= 8) return t.width;
    return 256;
}

// ---- typeof ----------------------------------------------------------------------------------

namespace {

// python's kinds of first steps, in the order of their names (the ties of
// python's max(kinds, key=(count, name)))
enum K : u8 { KData = 0, KFixed = 1, KMap = 2, KMember = 3 };

K kind_of(const Step& s) {
    switch (s.kind) {
        case Step::Kind::Off: return s.e.is_int() ? KMember : KFixed;
        case Step::Kind::Blen:
        case Step::Kind::Data: return KData;
        case Step::Kind::Map: return KMap;
    }
    return KData;
}

// (offset from the start of the elements, the steps after it)
std::pair<Value, std::span<const Step>> element_offset(std::span<const Step> st) {
    if (!st.empty() && st[0].kind == Step::Kind::Off) return {st[0].e, st.subspan(1)};
    return {small(0), st};
}

struct SizeOff {
    Value size, off;
    bool operator==(const SizeOff&) const = default;
};

// a member's slot at most (its bits: .field_N, N = 256 * slot)
constexpr i64 MEMBER_MAX = i64(1) << 16;

// a mapping, an array, a bytes: what a place holds that is more than words
bool more_than_words(const StorageType& t) noexcept {
    return t.kind == StorageType::Kind::Mapping || t.kind == StorageType::Kind::Array || t.kind == StorageType::Kind::Bytes;
}

// the place's own word read as the length of a bytes: its bit 0 (a long
// one's), and the length above it
bool length_of_bytes(std::span<const RootAccess> accs) {
    auto at = [&](i64 size, i64 off) {
        return std::any_of(accs.begin(), accs.end(), [&](const RootAccess& a) {
            return a.steps.empty() && is_small(a.size, size) && is_small(a.off, off);
        });
    };
    return at(1, 0) && (at(255, 1) || at(7, 1) || at(248, 8));
}

u32 type_as(Types& T, K kind, bool bytes, std::span<const RootAccess> accs);

// t with the members its accesses show (StorageType::members): the accesses
// t, chosen by the most of the code (type_of: `kind`), says nothing of -
// what is hashed with a member's slot (Off m, then a mapping's key or an
// array's data: the member m), what is hashed with the place's own slot in
// another way than t is, or lies from it on at an offset the code computes
// (the member 0: a mapping, an array, a fixed array) -, each member's type
// the one of its accesses. A place's type is one kind, chosen by a vote; what
// a struct holds past its first word is as many kinds as it has members: they
// were raw, stor[sha3(k, sha3(id, 5) + 3)], where the struct won the vote and
// where the mapping it starts with did.
u32 with_members(Types& T, u32 t, K kind, std::span<const RootAccess> accs) {
    std::vector<std::pair<u64, std::vector<RootAccess>>> at;
    auto group = [&](u64 m) -> std::vector<RootAccess>& {
        for (auto& g : at)
            if (g.first == m) return g.second;
        return at.emplace_back(m, std::vector<RootAccess>{}).second;
    };
    // (what is at the place itself, beside t's: a mapping's keys, an array's
    // data, a fixed array's elements - one of them, the most of the code's)
    u64 lines[4] = {};
    for (const RootAccess& a : accs)
        if (!a.steps.empty()) lines[kind_of(a.steps[0])] += a.weight + 1;
    lines[kind] = 0;
    K other = KMap;
    for (const K k : {KData, KFixed})
        if (lines[k] > lines[other]) other = k;
    const bool any = lines[other] != 0;
    for (const RootAccess& a : accs) {
        if (a.steps.empty()) {
            // (the place's own word: the length of an array, a bytes, there)
            if (any && other == KData) group(0).push_back(a);
            continue;
        }
        const Step& s = a.steps[0];
        const K k = kind_of(s);
        if (k == KMember) {
            // (a fixed array's: its element at that index, not a member)
            if (kind == KFixed || !s.e.is_small() || s.e.small_val() <= 0 || s.e.small_val() >= MEMBER_MAX) continue;
            if (any && other == KFixed && kind != KMember && a.steps.size() == 1) {
                group(0).push_back(a);
                continue;
            }
            RootAccess r = a;
            r.steps.erase(r.steps.begin());
            group(u64(s.e.small_val())).push_back(std::move(r));
        } else if (k != kind && k == other) {
            group(0).push_back(a);
        }
    }
    std::vector<StorageMember> members;
    for (const auto& [m, g] : at) {
        const bool deep = std::any_of(g.begin(), g.end(), [](const RootAccess& a) { return !a.steps.empty(); });
        if (!deep) continue;
        u32 mt = 0;
        try {
            mt = type_of(T, g);
        } catch (const Unsupported&) {  // (its accesses stay raw)
            continue;
        }
        if (more_than_words(T[mt]) || (m == 0 && other == KFixed && T[mt].kind == StorageType::Kind::Fixed))
            members.push_back(StorageMember{m, mt});
    }
    if (members.empty()) return t;
    std::sort(members.begin(), members.end(), [](const StorageMember& a, const StorageMember& b) { return a.slot < b.slot; });
    StorageType x = T[t];
    x.members = std::move(members);
    return T.intern(x);
}

// the element of an array of `stride` slots each, as a struct of them: t's
// members, and t itself the first where it is more than words
u32 element_struct(Types& T, u32 t, u64 stride) {
    std::vector<StorageMember> members = T[t].members;
    if (more_than_words(T[t])) {
        StorageType first = T[t];
        first.members.clear();
        std::erase_if(members, [](const StorageMember& m) { return m.slot == 0; });
        members.insert(members.begin(), StorageMember{0, T.intern(first)});
    }
    return T.structure(stride, std::move(members));
}

u32 array_type(Types& T, std::span<const RootAccess> elems, u64& stride_out) {
    check_stack();
    // packed values: all the elements' accesses at bits of their slot. An
    // element accessed at an offset computed at runtime is at its index i's
    // (i % per) * width in the slot i / per, or all of them are read as so many
    // values packed: nothing else is that, their width is the elements'
    std::optional<i64> width;
    bool one_width = true, runtime = false;
    for (const RootAccess& a : elems) {
        const auto [e, rest] = element_offset(a.steps);
        const auto size = small_of(a.size);
        if (!rest.empty() || !size || *size < 8 || *size >= 256 || packed(e, a.off, a.size).nil()) continue;
        const bool sure = !a.off.is_int() || a.packed;
        if (sure && !runtime) {
            runtime = one_width = true;
            width = size;
        } else if (sure == runtime) {
            one_width = one_width && (!width || *width == *size);
            width = size;
        }
    }
    if (width && one_width) {
        // (the whole words of the elements' slots - a copy of the array, a
        // store no split made an element's -, several of them side by side
        // cleared at once, are no element's: a word's, or raw; so many bits at
        // an offset computed otherwise are one of them, raw)
        bool all = true, words = false;
        for (const RootAccess& a : elems) {
            const auto [e, rest] = element_offset(a.steps);
            const auto size = small_of(a.size), off = small_of(a.off);
            if (rest.empty() && size == width && !packed(e, a.off, a.size).nil()) continue;
            const bool several = size && off && *size > 0 && *off >= 0 && *size % *width == 0 && *off % *width == 0 && *size + *off <= 256;
            if (rest.empty() && (several || (size == width && !a.off.is_int()))) {
                words = true;
                continue;
            }
            all = false;
            break;
        }
        if (all && (!words || runtime)) {
            stride_out = 1;
            return T.value(u16(*width));
        }
    }
    // the stride: the gcd of the elements' strides
    mpz_class g = 0;
    for (const RootAccess& a : elems) {
        const Lin l = linear(element_offset(a.steps).first);
        if (!l.stride.is_zero()) {
            const mpz_class s = l.stride.to_mpz();
            mpz_gcd(g.get_mpz_t(), g.get_mpz_t(), s.get_mpz_t());
        }
    }
    if (g == 0) g = 1;
    if (g > mpz_class(1u << 30) * mpz_class(1u << 30)) throw Unsupported("storage: an array's stride past 2^60");
    const u64 stride = g.get_ui();
    const EvmInt st_int = EvmInt::from_u64(stride);
    std::vector<RootAccess> inner;
    inner.reserve(elems.size());
    for (const RootAccess& a : elems) {
        const auto [e, rest] = element_offset(a.steps);
        const Lin l = linear(e);
        const EvmInt member = pymod(l.c, st_int);
        RootAccess r;
        if (!member.is_zero()) r.steps.push_back(Step{Step::Kind::Off, member.value(), false});
        r.steps.insert(r.steps.end(), rest.begin(), rest.end());
        r.size = a.size;
        r.off = a.off;
        r.written = a.written;
        r.weight = a.weight;
        r.packed = a.packed;
        r.computed = a.computed;
        r.truth = a.truth;
        inner.push_back(std::move(r));
    }
    u32 t = type_of(T, inner);
    if (stride > 1 || T[t].kind == StorageType::Kind::Struct) t = element_struct(T, t, stride);
    stride_out = stride;
    return t;
}

}  // namespace

u32 type_of(Types& T, std::span<const RootAccess> accs) {
    check_stack();
    // the kind of most of the code: each kind weighed by the lines that read
    // or write its words, a (line, word) pair once - what its forms print
    // (python counts the accesses: as many as a word's stores were split
    // in, merged by the variables or not)
    u64 cnt[4] = {};
    bool has[4] = {}, kinds = false;
    for (const RootAccess& a : accs) {
        if (a.steps.empty()) continue;
        const K k = kind_of(a.steps[0]);
        // (a member's access with steps past the member - its mapping, its
        // array - prints raw under a struct: no weight of the struct's)
        if (k != KMember || a.steps.size() == 1) cnt[k] += a.weight;
        has[k] = kinds = true;
    }
    std::vector<SizeOff> direct;
    u64 own = 0;  // the lines of the place's own word
    for (const RootAccess& a : accs)
        if (a.steps.empty()) {
            own += a.weight;
            const SizeOff so{a.size, a.off};
            if (std::find(direct.begin(), direct.end(), so) == direct.end()) direct.push_back(so);
        }
    if (!kinds) {
        // (r12) A word read or written whole, of which the code reads bits at no
        // byte's place - numbers it packs itself, `stor7[k] >> 116 & X50` -, is
        // that word: no member of a struct lies there
        bool whole = false, bits = true;
        for (const RootAccess& a : accs) {
            const auto size = small_of(a.size), off = small_of(a.off);
            if (size == 256 && off == 0)
                whole = true;
            else
                bits = bits && a.written == Written::No && size && off && (*size % 8 != 0 || *off % 8 != 0);
        }
        if (whole && bits) return T.value(256);
        // (r12: the top bit of a word that is read or written whole too - a number's
        // sign, a flag kept above it, `n & 2^255` - is no field of a struct)
        if (std::any_of(direct.begin(), direct.end(), [](const SizeOff& d) { return is_small(d.size, 256) && is_small(d.off, 0); }))
            std::erase_if(direct, [](const SizeOff& d) { return is_small(d.size, 1) && is_small(d.off, 255); });
        bool zero_offs = true, int_sizes = true;
        i64 most = -1;
        for (const SizeOff& d : direct) {
            if (!is_small(d.off, 0)) zero_offs = false;
            if (!d.size.is_small()) int_sizes = false;
            else most = std::max(most, d.size.small_val());
        }
        if (direct.empty()) throw Unsupported("storage: a type of no access");
        if (zero_offs && int_sizes) {
            if (most < 1 || most > 256) throw Unsupported("storage: a value of no width");
            return T.value(u16(most));
        }
        std::optional<i64> width;
        bool one = true;
        for (const SizeOff& d : direct)
            if (!d.off.is_int()) {
                const auto s = small_of(d.size);
                if (!s || (width && *width != *s)) one = false;
                else width = *s;
            }
        if (width && one && *width > 0 && *width <= 256 && T.elem_width(T.value(u16(*width))) < 256)
            return T.array(StorageType::Kind::Fixed, T.value(u16(*width)), 1);
        return T.structure(1);
    }
    // a word that is a bytes' length (its bit 0 and the length above it, or
    // a length read so) is the bytes': the lines reading it weigh for the
    // bytes, which prints them with its data (its length, the copies of its
    // data as Array(len=..., data=...)) - under a struct it is member 0, of
    // no type, the copies of its data loops of raw words (c00681)
    bool blen = false;
    for (const RootAccess& a : accs)
        if (!a.steps.empty() && a.steps[0].kind == Step::Kind::Blen) blen = true;
    const bool bytes = blen || length_of_bytes(accs);
    if (bytes) cnt[KData] += own;
    // the most of them (ties: python's greatest name)
    K kind = KData;
    for (int k = 0; k < 4; ++k)
        if (has[k] && (!has[kind] || cnt[k] >= cnt[kind])) kind = K(k);
    // (the offsets from the place, an array's elements and a struct's
    // members: one fixed array when both are read - counted together against
    // a mapping's elements, where the place is also a mapping's slot: a set's
    // values, its index of positions hashed with the place)
    if (has[KFixed] && has[KMember] && !has[KData] && (!has[KMap] || cnt[KFixed] + cnt[KMember] > cnt[KMap]))
        kind = KFixed;
    return with_members(T, type_as(T, kind, bytes, accs), kind, accs);
}

namespace {

// the type of a place accessed so, of the kind chosen (type_of)
u32 type_as(Types& T, K kind, bool bytes, std::span<const RootAccess> accs) {
    switch (kind) {
        case KMap: {
            // its order: its elements' hashes' (the most of them; one hashed
            // in the other order is no element of it - raw)
            i64 slot_first = 0;
            for (const RootAccess& a : accs)
                if (!a.steps.empty() && a.steps[0].kind == Step::Kind::Map) slot_first += a.steps[0].slot_first ? 1 : -1;
            std::vector<RootAccess> inner;
            for (const RootAccess& a : accs)
                if (!a.steps.empty() && a.steps[0].kind == Step::Kind::Map && a.steps[0].slot_first == (slot_first > 0)) {
                    RootAccess r;
                    r.steps.assign(a.steps.begin() + 1, a.steps.end());
                    r.size = a.size;
                    r.off = a.off;
                    r.written = a.written;
                    r.weight = a.weight;
                    r.packed = a.packed;
                    r.computed = a.computed;
                    r.truth = a.truth;
                    inner.push_back(std::move(r));
                }
            return T.mapping(type_of(T, inner), slot_first > 0);
        }
        case KMember: {
            std::optional<EvmInt> lo, hi;
            for (const RootAccess& a : accs)
                if (!a.steps.empty() && a.steps[0].kind == Step::Kind::Off && a.steps[0].e.is_int()) {
                    const EvmInt m(a.steps[0].e);
                    if (!lo || m < *lo) lo = m;
                    if (!hi || *hi < m) hi = m;
                }
            if (lo->sign() >= 0) {
                const EvmInt n = *hi + EvmInt(1);
                if (const auto u = n.to_u64()) return T.structure(*u);
            }
            return T.structure(std::nullopt);
        }
        case KData: {
            if (bytes) return T.bytes();
            std::vector<RootAccess> elems;
            for (const RootAccess& a : accs)
                if (!a.steps.empty() && a.steps[0].kind == Step::Kind::Data) {
                    RootAccess r;
                    r.steps.assign(a.steps.begin() + 1, a.steps.end());
                    r.size = a.size;
                    r.off = a.off;
                    r.written = a.written;
                    r.weight = a.weight;
                    r.packed = a.packed;
                    r.computed = a.computed;
                    r.truth = a.truth;
                    elems.push_back(std::move(r));
                }
            u64 stride = 1;
            const u32 et = array_type(T, elems, stride);
            const u32 at = T.array(StorageType::Kind::Array, et, stride);
            // (its slot's word written at bits past the bit 0: fields packed
            // in it, not its length only - which no code writes there)
            for (const RootAccess& d : accs)
                if (d.steps.empty() && d.written != Written::No && d.off.is_small() && d.off.small_val() > 0 &&
                    d.off.small_val() < 256) {
                    StorageType t = T[at];
                    t.fields = true;
                    return T.intern(t);
                }
            return at;
        }
        case KFixed:
            break;
    }
    std::vector<RootAccess> elems;
    for (const RootAccess& a : accs)
        if (!a.steps.empty() && a.steps[0].kind == Step::Kind::Off) elems.push_back(a);
    u64 stride = 1;
    const u32 et = array_type(T, elems, stride);
    return T.array(StorageType::Kind::Fixed, et, stride);
}

}  // namespace

// ---- the variables of a slot of values ----------------------------------------------------------

std::vector<Range> merge_ranges(std::span<const std::pair<i64, i64>> fields) {
    std::vector<std::pair<i64, i64>> iv;  // (off, end)
    iv.reserve(fields.size());
    for (const auto& [size, off] : fields) iv.emplace_back(off, off + size);
    std::sort(iv.begin(), iv.end());
    std::vector<Range> res;
    for (const auto& [off, end] : iv) {
        if (!res.empty() && off < res.back().end)
            res.back().end = std::max(res.back().end, end);
        else
            res.push_back(Range{off, end});
    }
    return res;
}

namespace {

// the (size, off) of the bits of the parts no range has
std::vector<std::pair<i64, i64>> uncovered(std::span<const std::pair<i64, i64>> parts, std::span<const Range> ranges) {
    std::vector<Range> sorted(ranges.begin(), ranges.end());
    std::sort(sorted.begin(), sorted.end(), [](const Range& a, const Range& b) {
        return a.off != b.off ? a.off < b.off : a.end < b.end;
    });
    std::vector<std::pair<i64, i64>> res;
    for (const auto& [size, off] : parts) {
        i64 pos = off;
        const i64 end = off + size;
        for (const Range& r : sorted) {
            if (r.end <= pos || r.off >= end) continue;
            if (r.off > pos) res.emplace_back(r.off - pos, pos);
            pos = std::max(pos, r.end);
        }
        if (pos < end) res.emplace_back(end - pos, pos);
    }
    return res;
}

// The fields the code takes of a slot, apart from what writes of several at
// once say: the parts of the word it reads, or writes with a value, on their
// own (a constant may be a delete, or two flags set together: no evidence) -
// but those that others tile, two or more side by side covering all of it: a
// read, a write of several fields - or, where more lines read it than any of
// them, or it is read and the code writes a number it computes there, one number
// and what is computed of it, `n / 32` and `n % 32`: it, not them (UniV3Pool's
// feeProtocol, `feeProtocol0 + (feeProtocol1 << 4)`, returned whole, its halves
// read apart). Beside two of them, bits a line sets to a number on their own are
// one more, that nothing reads (the last 24 of Uniswap v4's Slot0, cleared where
// the fees are set). Those that overlap still are one.
std::vector<Range> fields_taken(std::span<const RootAccess> accs) {
    struct Part {
        Range r;
        u64 lines = 0;
        bool read = false, computed = false;
    };
    std::vector<Part> parts;
    std::vector<Range> unread;  // (what numbers alone are written in)
    for (const RootAccess& a : accs) {
        const Range r{a.off.small_val(), a.off.small_val() + a.size.small_val()};
        if (r.end - r.off >= 256 || r.end > 256) continue;
        if (a.written == Written::Const && !a.read) {
            unread.push_back(r);
            continue;
        }
        auto it = std::find_if(parts.begin(), parts.end(), [&](const Part& p) { return p.r == r; });
        if (it == parts.end()) it = parts.insert(parts.end(), Part{r});
        it->lines += a.weight;
        it->read = it->read || a.read;
        it->computed = it->computed || a.computed;
    }
    // (the smaller first: what tiles a part is no composite itself, or its
    // own tiles do)
    std::sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) {
        const i64 m = a.r.end - a.r.off, n = b.r.end - b.r.off;
        return m != n ? m < n : a.r.off < b.r.off;
    });
    std::vector<Part> own;
    for (const Part& p : parts) {
        // (from its first bit on, the longest of the parts inside it that
        // starts there, again)
        i64 at = p.r.off;
        u64 most = 0;
        usize tiles = 0;
        std::vector<Range> others;
        while (at < p.r.end) {
            const Part* next = nullptr;
            for (const Part& q : own)
                if (q.r.off == at && q.r.end <= p.r.end && (!next || q.r.end > next->r.end)) next = &q;
            if (next) {
                ++tiles;
                at = next->r.end;
                most = std::max(most, next->lines);
                continue;
            }
            const auto set = std::find_if(unread.begin(), unread.end(), [&](const Range& q) {
                return q.off == at && q.end > at && q.end <= p.r.end &&
                       std::none_of(own.begin(), own.end(), [&](const Part& o) { return o.r.off < q.end && q.off < o.r.end; });
            });
            if (set == unread.end()) break;
            others.push_back(*set);
            at = set->end;
        }
        if (at == p.r.end && p.r.off != p.r.end && (others.empty() || tiles >= 2)) {
            if (!p.read || (p.lines <= most && !p.computed)) {
                for (const Range& r : others) own.push_back(Part{r});
                continue;
            }
            std::erase_if(own, [&](const Part& q) { return p.r.off <= q.r.off && q.r.end <= p.r.end; });
        }
        own.push_back(p);
    }
    std::vector<std::pair<i64, i64>> fields;
    for (const Part& p : own) fields.emplace_back(p.r.end - p.r.off, p.r.off);
    return merge_ranges(fields);
}

// The variables only numbers are written in (none of `values`, those of
// computed ones), side by side and each time together (RootAccess::together):
// one number that a split cut by its bytes - 1 in the low one of a uint64, 0
// in the seven above it; 10^15 in two fields of 64 bits at once, zeroes below
// and above its bits - is no evidence of fields. Those the reads take there
// are the variables, where none crosses their ends; what is left between, as
// the numbers cut it. (One read by nothing: as they cut it.)
void number_fields(std::vector<Range>& vars, std::span<const Range> values, std::span<const RootAccess> accs) {
    auto apart = [](const Range& a, const Range& b) { return a.end <= b.off || b.end <= a.off; };
    // the bits written with v's, each time a number is
    auto together = [&](const Range& v) {
        Range t{0, 256};
        for (const RootAccess& a : accs) {
            const Range w{a.off.small_val(), a.off.small_val() + a.size.small_val()};
            if (a.written != Written::Const || apart(w, v)) continue;
            const Range all = a.together.off != a.together.end ? a.together : w;
            t = Range{std::max(t.off, all.off), std::min(t.end, all.end)};
        }
        return t;
    };
    auto number = [&](const Range& v) { return std::all_of(values.begin(), values.end(), [&](const Range& f) { return apart(f, v); }); };
    std::vector<Range> fields, res;
    bool taken = false;
    for (usize i = 0; i < vars.size();) {
        Range all = vars[i], least = together(vars[i]);
        usize j = i + 1;
        for (; number(vars[i]) && j < vars.size() && vars[j].off == all.end && number(vars[j]); ++j) {
            const Range next = together(vars[j]), both{std::max(least.off, next.off), std::min(least.end, next.end)};
            if (both.off > all.off || both.end < vars[j].end) break;
            all.end = vars[j].end;
            least = both;
        }
        if (j - i > 1 && !taken) {
            fields = fields_taken(accs);
            taken = true;
        }
        std::vector<Range> in;
        bool cross = false;
        for (const Range& f : fields)
            if (j - i > 1 && !apart(f, all)) {
                cross = cross || f.off < all.off || all.end < f.end;
                in.push_back(f);
            }
        if (in.empty() || cross) {
            res.insert(res.end(), vars.begin() + isize(i), vars.begin() + isize(j));
        } else {
            std::vector<std::pair<i64, i64>> parts;
            for (usize k = i; k < j; ++k) parts.emplace_back(vars[k].end - vars[k].off, vars[k].off);
            for (const auto& [size, off] : uncovered(parts, in)) res.push_back(Range{off, off + size});
            res.insert(res.end(), in.begin(), in.end());
        }
        i = j;
    }
    std::sort(res.begin(), res.end(), [](const Range& a, const Range& b) { return a.off < b.off; });
    vars = std::move(res);
}

// The variables of a slot with those the reads show more in (fields_layout):
// a variable that covers two fields or more the code takes on their own,
// written over them at once, is those fields - and the bits left between
// them, when constants alone set them (what a value put there, no field
// shows: the variable stays) -, where each value written over several of
// them may be cut in them and, for the whole word, it is read nowhere (a number
// whose low byte and the rest are used apart, `x % 256` and `x / 256`, is one);
// and the fields read of bits no variable has. (A bytes' length - its bit 0,
// the length above it - is one word's.)
void fields_read(std::vector<Range>& vars, std::span<const RootAccess> accs) {
    if (length_of_bytes(accs)) return;
    const std::vector<Range> fields = fields_taken(accs);
    const bool whole = std::any_of(accs.begin(), accs.end(), [](const RootAccess& a) { return a.read && is_small(a.size, 256); });
    std::vector<Range> res;
    for (const Range& v : vars) {
        std::vector<Range> in;
        bool straddle = false;
        for (const Range& f : fields) {
            if (f.end <= v.off || v.end <= f.off) continue;
            if (f.off < v.off || v.end < f.end) straddle = true;
            in.push_back(f);
        }
        bool cut = in.size() >= 2 && !straddle;
        // (each write over the variable: within a field, or over whole ones)
        for (const RootAccess& a : accs) {
            if (!cut) break;
            if (a.written != Written::Yes) continue;
            const i64 off = a.off.small_val(), end = off + a.size.small_val();
            if (end <= v.off || v.end <= off) continue;
            i64 covered = 0;
            bool within = false;
            for (const Range& f : in) {
                if (f.off <= off && end <= f.end) within = true;
                if (off <= f.off && f.end <= end) covered += f.end - f.off;
            }
            if (!within && (covered != end - off || !a.cut || (whole && v.off == 0 && v.end == 256))) cut = false;
        }
        if (!cut) {
            res.push_back(v);
            continue;
        }
        i64 at = v.off;
        for (const Range& f : in) {
            if (f.off > at) res.push_back(Range{at, f.off});
            res.push_back(f);
            at = f.end;
        }
        if (at < v.end) res.push_back(Range{at, v.end});
    }
    for (const Range& f : fields) {
        const bool apart = std::none_of(res.begin(), res.end(), [&](const Range& r) { return r.off < f.end && f.off < r.end; });
        if (apart) res.push_back(f);
    }
    std::sort(res.begin(), res.end(), [](const Range& a, const Range& b) { return a.off < b.off; });
    vars = std::move(res);
}

// Whether a slot whose word is read whole is one number the code packs itself,
// `data >> 112 & 0x3fffffff`, though it takes these fields of it: where one of
// them starts or ends inside a byte - the values of a struct are whole bytes;
// a flag alone, one bit, may be a byte's - or, where nothing writes the slot,
// as many lines read the word as any of them.
bool one_number(std::span<const RootAccess> accs, std::span<const Range> fields) {
    u64 whole = 0, most = 0;
    bool written = false;
    for (const RootAccess& a : accs) {
        written = written || a.written != Written::No;
        if (a.read && is_small(a.size, 256)) whole += a.weight;
    }
    if (whole == 0) return false;
    for (const Range& f : fields) {
        if (f.off % 8 != 0 || (f.end % 8 != 0 && f.end != f.off + 1)) return true;
        u64 lines = 0;
        for (const RootAccess& a : accs)
            if (a.read && f.off <= a.off.small_val() && a.off.small_val() + a.size.small_val() <= f.end) lines += a.weight;
        most = std::max(most, lines);
    }
    return !written && whole >= most;
}

}  // namespace

bool one_word(std::span<const RootAccess> accs) {
    bool read = false;
    std::vector<std::pair<i64, i64>> values;
    for (const RootAccess& a : accs) {
        const auto size = small_of(a.size), off = small_of(a.off);
        if (!size || !off) return false;
        if (a.read && (*size != 256 || *off != 0)) return false;
        read = read || a.read;
        if (a.written != Written::No && !a.whole_word) return false;
        if (a.written == Written::Yes) values.emplace_back(*size, *off);
    }
    return read && merge_ranges(values).size() == 1;
}

std::vector<Range> fields_layout(std::span<const RootAccess> accs) {
    std::vector<std::pair<i64, i64>> written, numbers, all;
    for (const RootAccess& a : accs) {
        const auto size = small_of(a.size), off = small_of(a.off);
        if (!size || !off) throw Unsupported("storage: a field of no known bits");
        if (*size <= 0 || *size > 256 || *off < 0 || *off >= 256) throw Unsupported("storage: bits out of the word");
        all.emplace_back(*size, *off);
        if (a.written == Written::Yes) written.emplace_back(*size, *off);
        if (a.written == Written::Const) numbers.emplace_back(*size, *off);
    }
    const std::vector<Range> fields = merge_ranges(written);
    const std::vector<std::pair<i64, i64>> unc = uncovered(numbers, fields);
    const std::vector<Range> nums = merge_ranges(unc);
    std::vector<std::pair<i64, i64>> parts;
    for (const Range& r : fields) parts.emplace_back(r.end - r.off, r.off);
    for (const Range& r : nums) parts.emplace_back(r.end - r.off, r.off);
    if (parts.empty()) {
        // (never written: the fields read, or the one variable they make)
        std::vector<Range> taken = fields_taken(accs);
        return taken.size() >= 2 && !one_number(accs, taken) ? taken : merge_ranges(all);
    }
    if (one_word(accs)) return {Range{0, 256}};
    std::vector<Range> res = merge_ranges(parts);
    number_fields(res, fields, accs);
    // a value written narrower than its variable, the number bits beside it
    // (the zero bytes a split cut off: a uint184 in a uint192) - one variable
    // where a read reads them as one: the variables it covers exactly, one
    // of them written with values, the others numbers only
    for (const RootAccess& a : accs) {
        if (a.written != Written::No) continue;
        const i64 off = a.off.small_val(), end = off + a.size.small_val();
        if (end - off >= 256) continue;
        usize first = res.size(), last = 0, values = 0;
        bool exact = true;
        for (usize i = 0; i < res.size(); ++i) {
            if (res[i].end <= off || res[i].off >= end) continue;
            if (res[i].off < off || res[i].end > end) exact = false;
            first = std::min(first, i);
            last = i;
            for (const Range& f : fields)
                if (f.off <= res[i].off && res[i].end <= f.end) ++values;
        }
        if (!exact || first >= res.size() || last == first || values != 1 || res[first].off != off || res[last].end != end)
            continue;
        bool tiled = true;
        for (usize i = first; i < last; ++i) tiled = tiled && res[i].end == res[i + 1].off;
        if (!tiled) continue;
        res[first].end = end;
        res.erase(res.begin() + std::ptrdiff_t(first) + 1, res.begin() + std::ptrdiff_t(last) + 1);
    }
    fields_read(res, accs);
    if (res.size() > 1 && one_number(accs, res)) return {Range{0, 256}};
    return res;
}

}  // namespace pan::storage::detail
