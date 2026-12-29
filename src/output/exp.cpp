// The expressions of the text (python prettify.prettify, pretty_bytes,
// pretty_memory, pretty_stor/pretty_loc's raw forms, signatures.
// get_param_name): python's printed forms of the IR's ops, by python's
// precedences - parentheses only where the context binds tighter (ctx: how
// tightly the printed expression must bind, 0 for nothing). The rewrites
// python made of a node before printing it again (a mask as a division, a
// number as n * 3600...) are printed directly: nothing here makes a Value.
#include <algorithm>
#include <format>
#include <utility>

#include "algebra/construct.hpp"
#include "algebra/factor.hpp"
#include "algebra/masks.hpp"
#include "analysis/safemath.hpp"
#include "core/budget.hpp"
#include "core/dump.hpp"
#include "core/node.hpp"
#include "mem/memory.hpp"
#include "output/print.hpp"

namespace pan::output::detail {

namespace {

// ---- python's values ------------------------------------------------------------------

bool is_small(Value v, i64 x) noexcept { return v.is_small() && v.small_val() == x; }

// python's is_bool: 0 or 1 for every value of the leaves
bool is_bool(Value e) noexcept
{
    if (e.is_int())
        return is_small(e, 0) || is_small(e, 1);
    if (e.is_bool())
        return true;
    switch (e.op()) {
        case Op::BOOL:
        case Op::ISZERO:
        case Op::LT:
        case Op::GT:
        case Op::LE:
        case Op::GE:
        case Op::EQ:
        case Op::SLT:
        case Op::SGT:
        case Op::SLE:
        case Op::SGE:
        case Op::CALL_SUCCESS:
            return true;
        case Op::AND:
        case Op::OR:
        case Op::XOR:
        case Op::LOR:
        case Op::FAND:
        case Op::FOR:
            if (!e.is_expr())
                return false;
            for (const Value a : e.args())
                if (!is_bool(a))
                    return false;
            return true;
        case Op::LAND:
            return e.is_expr() && e.size() && is_bool(e[e.size() - 1]);
        case Op::MASK_SHL:
            // a single bit, moved down to the lowest one
            return e.size() == 4 && is_small(e[0], 1) && e[1].is_small() && e[2].is_small() &&
                   e[1].small_val() + e[2].small_val() == 0;
        case Op::STORAGE:
            return e.size() == 3 && is_small(e[0], 1) && e[1].is_small() && e[1].small_val() >= 0;
        default:
            return false;
    }
}

// python's mask_to_type(size) (without force): the names of the usual widths
std::optional<std::string_view> mask_to_type(i64 size) noexcept
{
    switch (size) {
        case 1: return "bool";
        case 8: return "uint8";
        case 16: return "uint16";
        case 32: return "uint32";
        case 64: return "uint64";
        case 128: return "uint128";
        case 160: return "address";
        case 256: return "uint256";
        default: return std::nullopt;
    }
}

// a python atom (a str of the IR, an int): what the eq printing puts on the right
bool atom_or_int(Value v) noexcept { return v.is_int() || v.is_leaf(); }

// python's to_real_int: a number whose bit 255 is set as the negative of
// its word (pretty_adds' constant)
EvmInt to_real_int(const EvmInt& x)
{
    if (x.test_bit(255))
        return x.word() - two_256();
    return x;
}

// python's fits_bytes(val, size)
bool fits_bytes(const EvmInt& v, i64 size)
{
    return size >= 0 && size <= (i64(1) << 24) && v.sign() >= 0 && v.bit_length() <= u64(8) * u64(size);
}

// the significant bytes of a non-negative int, big-endian (none for 0):
// as many as the int is long, never more
std::vector<u8> int_sig_bytes(const EvmInt& v)
{
    const usize n = usize((v.bit_length() + 7) / 8);
    std::vector<u8> b(n, 0);
    if (v.fits_i64()) {
        u64 m = u64(v.to_i64());
        for (usize i = 0; i < n; ++i, m >>= 8)
            b[n - 1 - i] = u8(m & 0xff);
        return b;
    }
    usize count = 0;
    mpz_export(b.data(), &count, 1, 1, 1, 0, v.big()->get_mpz_t());
    return b;
}

// the bytes past which pretty_memory no longer looks for text in the
// elements of a data (the asm's PM_BYTES_MAX, 16 MiB: what fits_bytes
// allows one element) - the elements are then printed one by one
constexpr u64 kTextBytesMax = u64(1) << 24;
// the longest text printed as such after its length word in a data (its
// words are looked for from the length: a bound on what one element costs)
constexpr u64 kStringBytesMax = 4096;

// the width up to which a Bytes(n, v) writes its value in 2n hex digits
// (python's form: the bytes' layout); past these four words the value is
// its significant digits alone (the width says the rest, as a Bytes(n, 0)'s
// zeroes are never written out): python's 2n digits of a width of 16 MiB
// are 32 MiB of zeroes, written again at every use of the node
constexpr i64 kPaddedBytesMax = 128;

// python's data_bytes(e), the bytes of an element of a data if they're
// known (Bytes(n, int), an int word, the contract's bytes), as `zeros`
// zeroes then `rest` (an int's significant bytes, the contract's bytes):
// no zero is text, so its zeroes are counted, never written out - a
// Bytes(2^24, 0) is 16 MiB of them
struct ElemBytes {
    u64 zeros = 0;
    std::vector<u8> rest;
    u64 size() const noexcept { return zeros + rest.size(); }
};

std::optional<ElemBytes> elem_bytes(Value e)
{
    const auto of_int = [](const EvmInt& v, u64 n) {
        ElemBytes b;
        b.rest = int_sig_bytes(v);
        b.zeros = n - b.rest.size();
        return b;
    };
    const auto of_bytes = [](Value b) {
        const auto s = b.bytes();
        ElemBytes r;
        r.rest.assign(s.begin(), s.end());
        return r;
    };
    if (e.is(Op::SIZED, 2) && e[0].is_small()) {
        const i64 n = e[0].small_val();
        if (e[1].is_int()) {
            const EvmInt v(e[1]);
            if (fits_bytes(v, n))
                return of_int(v, u64(n));
            return std::nullopt;
        }
        if (e[1].is_bytes() && i64(e[1].size()) == n)
            return of_bytes(e[1]);
        return std::nullopt;
    }
    if (e.is_int()) {
        const EvmInt v(e);
        if (v.sign() >= 0 && v.bit_length() <= 256)
            return of_int(v, 32);
        return std::nullopt;
    }
    if (e.is_bytes())
        return of_bytes(e);
    return std::nullopt;
}

// the bytes of elements of a data, one after the other as python
// concatenates them (b += data_bytes(el)), in their parts
struct DataBytes {
    struct Part {
        u64 at;  // where its zeroes start; its rest is at + zeros
        u64 zeros;
        std::vector<u8> rest;
    };
    std::vector<Part> parts;
    u64 size = 0;

    void add(ElemBytes&& b)
    {
        const u64 n = b.size();
        parts.push_back(Part{size, b.zeros, std::move(b.rest)});
        size += n;
    }

    // not any(b[from:])
    bool zero_from(u64 from) const
    {
        for (const Part& p : parts) {
            const u64 r = p.at + p.zeros;
            if (r + p.rest.size() <= from)
                continue;
            for (u64 i = from > r ? from - r : 0; i < p.rest.size(); ++i)
                if (p.rest[i])
                    return false;
        }
        return true;
    }

    // python's pretty_text(b[:end], short): b[:end] is made only when none
    // of the parts' zeroes is in it (a zero is no text)
    std::optional<std::string> text(u64 end, bool short_ok = false) const
    {
        std::vector<u8> b;
        for (const Part& p : parts) {
            if (p.at >= end)
                break;
            if (p.zeros)
                return std::nullopt;
            const u64 k = std::min<u64>(p.rest.size(), end - p.at);
            b.insert(b.end(), p.rest.begin(), p.rest.begin() + i64(k));
        }
        return pretty_text(b, short_ok);
    }
};

// python's word(e) of pretty_memory: the int a word of the data is
std::optional<EvmInt> word_int(Value e)
{
    if (e.is_int())
        return EvmInt(e);
    if (e.is(Op::SIZED, 2) && is_small(e[0], 32) && e[1].is_int())
        return EvmInt(e[1]);
    return std::nullopt;
}

// SIZED(4, int): a selector's (python ("bytes", 4, :int:))
std::optional<EvmInt> selector_int(Value e)
{
    if (e.is(Op::SIZED, 2) && is_small(e[0], 4) && e[1].is_int())
        return EvmInt(e[1]);
    return std::nullopt;
}

bool sized4(Value e) noexcept { return e.is(Op::SIZED, 2) && is_small(e[0], 4); }

// a DATA with an ARR among its elements, at any depth
bool has_arr(Value d) noexcept
{
    for (const Value e : d.args())
        if (e.is(Op::ARR) || (e.is(Op::DATA) && has_arr(e)))
            return true;
    return false;
}

// a DATA's elements, flattened (fix_widths: a data of data is its elements) -
// but a data with an array in it (r12): the array's offset counts from where
// that data starts, which its `concat(...)` says
void flat_elements(Value d, std::vector<Value>& out)
{
    for (const Value e : d.args()) {
        if (e.is(Op::DATA) && !has_arr(e))
            flat_elements(e, out);
        else
            out.push_back(e);
    }
}

// a byte element's length operand (structurally; NIL when not said)
Value elem_len(Value e) noexcept
{
    switch (e.op()) {
        case Op::SIZED: return e.size() == 2 ? e[0] : Value();
        case Op::MEM: return e.size() == 1 && e[0].is(Op::RANGE, 2) ? e[0][1] : Value();
        case Op::CALLDATA_BYTES:
        case Op::CODE_BYTES: return e.size() == 2 ? e[1] : Value();
        case Op::RETURNDATA_BYTES: return e.size() == 3 ? e[2] : Value();
        case Op::EXTCODE_BYTES: return e.size() == 2 && e[1].is(Op::RANGE, 2) ? e[1][1] : Value();
        case Op::STORAGE_RANGE:
            return e.size() == 2 && e[1].is_small() && e[1].small_val() >= 0 && e[1].small_val() < (i64(1) << 40)
                       ? Value::small(32 * e[1].small_val())
                       : Value();
        case Op::WORDS: return e.size() == 3 ? elem_len(e[2]) : Value();
        case Op::WORDWISE: return e.size() == 3 ? elem_len(e[0]) : Value();
        default: return e.is_bytes() ? Value::small(i64(e.size())) : Value();
    }
}

// The bytes an element of a data is, when it says how many: its length
// operand (elem_len), a word without its SIZED as wide as exec runs it (a
// stage's slip: implicit_width), none for None - nullopt for an ARR (its
// offset in a head, its tail elsewhere), SBYTES, SALL, a length that isn't
// a known int
std::optional<u64> elem_width(Value e) noexcept
{
    if (e.is_none() || e.nil())
        return u64(0);
    if (e.is(Op::DATA)) {
        u64 sum = 0;
        for (const Value x : e.args()) {
            const auto w = elem_width(x);
            if (!w || *w > (u64(1) << 48) - sum)
                return std::nullopt;
            sum += *w;
        }
        return sum;
    }
    const Value n = elem_len(e);
    if (!n.nil())
        return n.is_small() && n.small_val() >= 0 ? std::optional<u64>(u64(n.small_val())) : std::nullopt;
    if (mem::is_bytes(e))
        return std::nullopt;
    if (const auto w = mem::implicit_width(e))
        return u64(*w);
    return std::nullopt;
}

// a piece of a word of a data: the bytes [from, to) of an element (of
// `width` bytes; text: the data's items print it as text)
struct WordPiece {
    Value el;
    u64 width, from, to;
    bool text;
};

// The zeroes an ABI array's data is padded with, last of its terms: the
// text's Array pads its data to a word itself - dropped when the data
// before them is len bytes (one element of that length, or a known length
// short of a word)
bool padding_at_end(std::span<const Value> terms, Value len) noexcept
{
    if (terms.size() < 2)
        return false;
    const Value el = terms.back();
    if (!el.is(Op::SIZED, 2) || !is_small(el[1], 0))
        return false;
    const Value n = el[0];
    if (terms.size() == 2 && elem_len(terms[0]) == len)
        return !n.is_small() || (n.small_val() >= 0 && n.small_val() < 32);
    if (n.is_small() && len.is_small()) {
        i64 before = 0;
        for (const Value t : terms.first(terms.size() - 1)) {
            const Value w = elem_len(t);
            if (!w.is_small())
                return false;
            before += w.small_val();
        }
        return before == len.small_val() && n.small_val() >= 0 && n.small_val() < 32 && (before + n.small_val()) % 32 == 0;
    }
    return false;
}

}  // namespace

void python_repr(std::string& out, Value v)
{
    check_stack();
    if (v.is_int()) {
        out += int_dec(EvmInt(v));
        return;
    }
    if (v.is_bool()) {
        out += v.is_true() ? "True" : "False";
        return;
    }
    if (v.is_none() || v.nil()) {
        out += "None";
        return;
    }
    if (v.is_name()) {
        switch (v.name_kind()) {
            case NameKind::TMP: out += std::format("('var', '_{}')", v.name_id()); return;
            case NameKind::LOOP: out += std::format("('var', {})", v.name_id()); return;
            case NameKind::PARAM: out += std::format("('param', {})", v.name_id()); return;
            default: out += dump(v); return;
        }
    }
    if (v.is_leaf()) {
        // (python's names of them; a numbered one, gas, is the name alone)
        out += '\'';
        out += v.op() == Op::CALL_SUCCESS ? std::string_view("ext_call.success") : std::string_view(op_name(v.op()));
        out += '\'';
        return;
    }
    if (v.is_list()) {
        out += '[';
        for (u32 i = 0; i < v.size(); ++i) {
            if (i)
                out += ", ";
            python_repr(out, v[i]);
        }
        out += ']';
        return;
    }
    if (v.is_expr()) {
        // python's spellings, its calls with no id (the IR's numbering)
        std::span<const Value> args = v.args();
        out += "('";
        switch (v.op()) {
            case Op::CALLDATALOAD: out += "cd"; break;
            case Op::SIZED: out += "bytes"; break;
            case Op::CALLDATA_BYTES: out += "call.data"; break;
            case Op::RETURNDATA_BYTES:
                out += "ext_call.return_data";
                if (args.size() == 3 && args[0].is_name())
                    break;  // (r12: a variable's bytes)
                args = args.subspan(std::min<usize>(1, args.size()));
                break;
            case Op::CALL:
            case Op::CALLCODE:
            case Op::DELEGATECALL:
            case Op::STATICCALL:
            case Op::CREATE:
            case Op::CREATE2:
                out += op_name(v.op());
                args = args.subspan(std::min<usize>(1, args.size()));
                break;
            default: out += op_name(v.op()); break;
        }
        out += '\'';
        for (const Value a : args) {
            out += ", ";
            // (a word of a data: python's element is the number)
            if (v.is(Op::DATA) && a.is(Op::SIZED, 2) && a[0].is_small() && a[0].small_val() == 32)
                python_repr(out, a[1]);
            else
                python_repr(out, a);
        }
        if (args.empty())
            out += ',';
        out += ')';
        return;
    }
    out += dump(v);  // (the contract's bytes)
}

EvmInt display_int(const EvmInt& x)
{
    // python's simplify_exp: an int whose to_real_int is past -(8**22) is it
    if (x.sign() > 0 && x.bit_length() == 256) {
        static const EvmInt limit = -EvmInt::pow2(66);
        EvmInt r = x - two_256();
        if (r > limit)
            return r;
    }
    return x;
}

std::optional<std::string> error_message_text(Value data)
{
    // python safemath.failure: data[0] the selector of Error(string), data[1]
    // 32, data[2] the length (> 0), then the words of the bytes - exactly
    // the ABI's encoding, zeroes past the string to the end of its last word
    // and nothing after: what the text `'message'` reverts with (the bytes
    // memory held past a copied string are part of the data, printed then)
    if (!data.is(Op::DATA))
        return std::nullopt;
    std::vector<Value> els;
    flat_elements(data, els);
    if (els.size() < 3)
        return std::nullopt;
    const auto sel = selector_int(els[0]);
    const auto w1 = word_int(els[1]);
    const auto w2 = word_int(els[2]);
    if (!sel || *sel != EvmInt(i64(0x08c379a0)) || !w1 || *w1 != EvmInt(i64(32)) || !w2)
        return std::nullopt;
    const EvmInt& len = *w2;
    if (len.sign() <= 0 || len.bit_length() > 40)
        return std::nullopt;
    const u64 length = len.to_u64().value_or(0);
    const u64 padded = (length + 31) / 32 * 32;
    DataBytes b;
    for (usize i = 3; i < els.size(); ++i) {
        if (b.size > padded)
            return std::nullopt;
        auto c = elem_bytes(els[i]);
        if (!c)
            return std::nullopt;
        b.add(std::move(*c));
    }
    if (b.size != padded || !b.zero_from(length))
        return std::nullopt;
    return b.text(length);
}

std::optional<u64> data_width(Value data) noexcept { return elem_width(data); }

// ---- the printer -----------------------------------------------------------------------

struct ExpImpl {
    Printer& p;
    Out& o;
    const FnEnv& env;

    explicit ExpImpl(Printer& pr) : p(pr), o(pr.o_), env(pr.env_) {}

    // python's wrap(text, prec): parentheses when the form binds less tightly than ctx
    struct Wrap {
        Out& o;
        bool on;
        Wrap(Out& out, int prec, int ctx) : o(out), on(prec < ctx || (ctx == P_SHIFTED && prec == P_ADD)) {
            if (on) o.put('(');
        }
        ~Wrap() {
            if (on) o.put(')');
        }
    };

    void op_form(std::string_view f) { o.col(Col::bold, f); }
    void pret(Value e) { exp(e, P_NONE, false); }
    // (an end of `p len n`: a conditional expression in parentheses)
    void part(Value e) { exp(e, P_COND + 1, false); }

    // ---- ints ----
    // an int as python's trace has it (display_int: the top of the words as
    // negatives), printed
    void print_int(const EvmInt& x, int ctx) { print_word(display_int(x), ctx); }

    // python's prettify of an int as it is: a whole number of days or of
    // hours as one, when it reads as a duration - fewer than 2**32 of them
    // (python's factored any multiple: a selector, a slot, a mask or 0.9e18
    // that 3600 divides printed as `0x3d5815...00 * 3600`)
    void print_word(const EvmInt& x, int ctx)
    {
        static const EvmInt day(i64(24 * 3600)), hour(i64(3600)), most = EvmInt::pow2(32);
        if (x > day && pymod(x, day).is_zero() && floordiv(x, day) < most) {
            // python: ("mul", x // 86400, 24, 3600)
            Wrap w(o, P_MUL, ctx);
            print_int(floordiv(x, day), P_MUL);
            op_form(" * ");
            print_int(EvmInt(i64(24)), P_MUL + 1);
            op_form(" * ");
            print_int(hour, P_MUL + 1);
            return;
        }
        if (x > hour && pymod(x, hour).is_zero() && floordiv(x, hour) < most) {
            // python: ("mul", x // 3600, 3600)
            Wrap w(o, P_MUL, ctx);
            print_int(floordiv(x, hour), P_MUL);
            op_form(" * ");
            print_int(hour, P_MUL + 1);
            return;
        }
        const std::string t = pretty_num(x);
        Wrap w(o, num_precedence(t), ctx);
        o.put(t);
    }

    // ---- names, leaves ----
    void name(Value n)
    {
        if (const Printer::Subst* sub = p.subst())
            for (const auto& [from, text] : *sub)
                if (from == n) {
                    o.col(Col::blue, text);
                    return;
                }
        if (p.raw_view() && n.is_name(NameKind::PARAM)) {
            // (python's view before the traits: the word of the calldata it is)
            const FunctionInfo* fn = env.fn();
            if (fn && n.name_id() < fn->params.size()) {
                o.put(std::format("cd[{}]", fn->params[n.name_id()].calldata_offset));
                return;
            }
        }
        o.col(env.name_color(n), env.name_text(n));
    }

    void leaf(Value l)
    {
        switch (l.op()) {
            case Op::ADDRESS: o.put("this.address"); return;
            case Op::ORIGIN: o.put("tx.origin"); return;
            case Op::CALLER: o.put("caller"); return;
            case Op::CALLVALUE: o.put("call.value"); return;
            case Op::CALLDATASIZE: o.put("calldata.size"); return;
            case Op::CODESIZE: o.put("code.size"); return;
            case Op::GASPRICE: o.put("tx.gasprice"); return;
            case Op::RETURNDATASIZE: o.put("return_data.size"); return;
            case Op::COINBASE: o.put("block.coinbase"); return;
            case Op::TIMESTAMP: o.put("block.timestamp"); return;
            case Op::NUMBER: o.put("block.number"); return;
            case Op::DIFFICULTY: o.put("block.difficulty"); return;
            case Op::GASLIMIT: o.put("block.gas_limit"); return;
            case Op::CHAINID: o.put("chainid"); return;
            case Op::SELFBALANCE: o.put("eth.balance(this.address)"); return;
            case Op::BASEFEE: o.put("block.basefee"); return;
            case Op::BLOBBASEFEE: o.put("block.blobbasefee"); return;
            case Op::MSIZE: o.put("msize"); return;
            case Op::GAS: o.put("gas_remaining"); return;
            case Op::CALL_SUCCESS: {
                const u32 id = l.leaf_n();
                switch (env.call_kind(id)) {
                    case Op::DELEGATECALL: o.put("delegate.return_code"); return;
                    case Op::CALLCODE: o.put("callcode.return_code"); return;
                    case Op::PRECOMPILED: {
                        const u32 a = env.precompile_address(id);
                        if (a == 4) {
                            o.put("memcopy.success");
                            return;
                        }
                        o.put(precompile_name(a));
                        o.put(".result");
                        return;
                    }
                    default: o.put("ext_call.success"); return;
                }
            }
            case Op::CREATE_ADDRESS:
                o.put(env.call_kind(l.leaf_n()) == Op::CREATE2 ? "create2.new_address" : "create.new_address");
                return;
            default:
                o.put(op_name(l.op()));
                return;
        }
    }

    static std::string_view precompile_name(u32 a) noexcept
    {
        switch (a) {
            case 1: return "ecrecover";
            case 2: return "sha256hash";
            case 3: return "ripemd160hash";
            case 4: return "identity";
            case 5: return "bigModExp";
            case 6: return "bn256Add";
            case 7: return "bn256ScalarMul";
            case 8: return "bn256Pairing";
            default: return "precompiled";
        }
    }

    // ---- the main dispatch: python prettify ----
    void exp(Value e, int ctx, bool rem_bool)
    {
        check_stack();
        if (rem_bool) {
            // python: simplify_bool, then a xor's truth (they differ), a bool again
            const SB s = simplify_bool(e);
            if (s.neg) {
                is_zero(s.v, ctx, true);
                return;
            }
            e = s.v;
            if (e.is(Op::XOR, 2) && abs_operand(e).nil()) {
                // (a select's truth: it isn't 0)
                if (auto sel = as_select(e[0], e[1])) {
                    select_zero(*sel, ctx, false);
                    return;
                }
                iszero_eq(e[0], e[1], ctx);
                return;
            }
            if (e.is(Op::BOOL)) {
                exp(e, ctx, true);
                return;
            }
            // what is nonzero exactly when e is, said shorter
            if (e.is(Op::MUL) && top_slice_test(e, ctx, false))
                return;
            if (top_slices_eq(e, ctx, false))
                return;
            if (difference(e, ctx, false))
                return;
            if (ctx == P_NONE && negated_truth(e, ctx))
                return;
            if (sides_compared(e, ctx, false))
                return;
        }
        if (e.is_int()) {
            print_int(EvmInt(e), ctx);
            return;
        }
        if (e.is_bool()) {
            o.put(e.is_true() ? "True" : "False");
            return;
        }
        if (e.is_none()) {
            o.put("None");
            return;
        }
        if (e.nil()) {
            o.put("NIL");
            return;
        }
        if (e.is_bytes()) {
            bytes_node(e, ctx);
            return;
        }
        if (e.is_name()) {
            name(e);
            return;
        }
        if (e.is_leaf()) {
            leaf(e);
            return;
        }
        if (e.is_list()) {
            o.put('[');
            bool first = true;
            for (const Value a : e.args()) {
                if (!first)
                    o.put(", ");
                first = false;
                pret(a);
            }
            o.put(']');
            return;
        }
        if (!e.is_expr()) {
            o.put("?");
            return;
        }
        expr(e, ctx, rem_bool);
    }

    // python's simplify_bool, as a view: v, or (neg) is_zero(v)
    struct SB {
        Value v;
        bool neg;
    };
    SB simplify_bool(Value e)
    {
        check_stack();
        if (e.is(Op::ISZERO, 1)) {
            const SB in = simplify_bool(e[0]);
            if (!in.neg && in.v.is(Op::ISZERO, 1))
                return {in.v[0], false};
            return {in.v, !in.neg};
        }
        if (e.is(Op::BOOL, 1))
            return {e[0], false};
        return {e, false};
    }

    // python: prettify(is_zero(y), rem_bool, parentheses=ctx)
    void is_zero(Value y, int ctx, bool rem_bool)
    {
        check_stack();
        if (y.is_int()) {
            o.put(EvmInt(y).word().is_zero() ? "True" : "False");
            return;
        }
        if (y.is_bool()) {
            o.put(y.is_true() ? "False" : "True");
            return;
        }
        switch (y.op()) {
            case Op::ISZERO:
                if (y.size() == 1) {
                    const Value z = y[0];
                    if (z.is(Op::EQ)) {
                        exp(z, ctx, rem_bool);
                        return;
                    }
                    if (z.is(Op::ISZERO, 1)) {
                        is_zero(z[0], ctx, rem_bool);
                        return;
                    }
                    // ("bool", z)
                    if (rem_bool)
                        exp(z, ctx, true);
                    else
                        bool_case(z, ctx);
                    return;
                }
                break;
            case Op::BOOL:
                if (y.size() == 1) {
                    is_zero(y[0], ctx, rem_bool);
                    return;
                }
                break;
            case Op::OR: {
                // all of them are 0: python's and_op of their is_zero
                std::vector<Value> parts;
                bool is_false = false;
                or_zero_parts(y, parts, is_false);
                if (is_false) {
                    o.put("False");
                    return;
                }
                if (parts.empty()) {
                    o.put("True");
                    return;
                }
                if (parts.size() == 1) {
                    is_zero(parts[0], ctx, rem_bool);
                    return;
                }
                Wrap w(o, P_AND, ctx);
                for (usize i = 0; i < parts.size(); ++i) {
                    if (i)
                        op_form(" and ");
                    is_zero(parts[i], P_AND + 1, rem_bool || i + 1 < parts.size());
                }
                return;
            }
            case Op::AND:
            case Op::MUL: {
                std::vector<Value> parts;
                if (y.is(Op::MUL) ? !truths(y, parts) : !is_bool(y))
                    break;
                // one of them is false: python's or_op of their is_zero
                for (const Value r : parts.empty() ? y.args() : std::span<const Value>()) {
                    if (r.is_int()) {
                        if (EvmInt(r).word().is_zero()) {
                            o.put("True");
                            return;
                        }
                        continue;
                    }
                    parts.push_back(r);
                }
                if (parts.empty()) {
                    o.put("False");
                    return;
                }
                if (parts.size() == 1) {
                    is_zero(parts[0], ctx, rem_bool);
                    return;
                }
                Wrap w(o, P_OR, ctx);
                for (usize i = 0; i < parts.size(); ++i) {
                    if (i)
                        op_form(" or ");
                    is_zero(parts[i], P_OR + 1, rem_bool);
                }
                return;
            }
            case Op::LE: if (y.size() == 2) { arith(Op::GT, y, ctx, rem_bool); return; } break;
            case Op::LT: if (y.size() == 2) { arith(Op::GE, y, ctx, rem_bool); return; } break;
            case Op::GE: if (y.size() == 2) { arith(Op::LT, y, ctx, rem_bool); return; } break;
            case Op::GT: if (y.size() == 2) { arith(Op::LE, y, ctx, rem_bool); return; } break;
            case Op::SLE: if (y.size() == 2) { arith(Op::SGT, y, ctx, rem_bool); return; } break;
            case Op::SLT: if (y.size() == 2) { arith(Op::SGE, y, ctx, rem_bool); return; } break;
            case Op::SGE: if (y.size() == 2) { arith(Op::SLT, y, ctx, rem_bool); return; } break;
            case Op::SGT: if (y.size() == 2) { arith(Op::SLE, y, ctx, rem_bool); return; } break;
            default:
                break;
        }
        iszero_case(y, ctx);
    }

    // python is_zero(or): its operands' is_zero, an or's flattened (and_op);
    // a nonzero int decides it (False), a zero one adds nothing
    void or_zero_parts(Value y, std::vector<Value>& parts, bool& is_false)
    {
        for (const Value r : y.args()) {
            if (r.is_int()) {
                if (!EvmInt(r).word().is_zero())
                    is_false = true;
                continue;
            }
            if (r.is(Op::OR)) {
                or_zero_parts(r, parts, is_false);
                continue;
            }
            parts.push_back(r);
        }
    }

    // python's ("iszero", val) case
    void iszero_case(Value val, int ctx)
    {
        // (python's unsigned() of an lt's, a gt's numbers: their words)
        auto operand = [&](Value x, bool ordering) {
            if (ordering && x.is_int())
                print_word(EvmInt(x).word(), P_CMP + 1);
            else
                exp(x, P_CMP + 1, false);
        };
        auto comparison = [&](Value l, std::string_view op, Value r, bool ordering) {
            Wrap w(o, P_CMP, ctx);
            operand(l, ordering);
            o.put(op);
            operand(r, ordering);
        };
        if (val.is(Op::GT, 2))
            return comparison(val[0], " <= ", val[1], true);
        if (val.is(Op::LT, 2))
            return comparison(val[0], " >= ", val[1], true);
        if (val.is(Op::EQ, 2)) {
            if (auto sel = as_select(val[0], val[1]))
                return select_zero(*sel, ctx, false);
            if (top_slice_eq(val[0], val[1], ctx, true))
                return;
            if (atom_or_int(val[0]))
                return comparison(val[1], " != ", val[0], false);
            return comparison(val[0], " != ", val[1], false);
        }
        // a select is 0, a word fits in its low bits, two slices are equal
        if (val.is(Op::XOR, 2))
            if (auto sel = as_select(val[0], val[1]))
                return select_zero(*sel, ctx, true);
        if (top_slice_test(val, ctx, true) || top_slices_eq(val, ctx, true) || difference(val, ctx, true))
            return;
        if (!(ctx == P_NONE && negates(val)) && sides_compared(val, ctx, true))
            return;
        // (of its operand, only the truth counts: not bool(x) is not x)
        Wrap w(o, P_NOT, ctx);
        o.put("not ");
        if (ctx == P_NONE && negated_truth(val, P_NOT))
            return;
        exp(val, P_NOT, true);
    }

    // python: ("iszero", ("eq", a, b)) printed
    void iszero_eq(Value a, Value b, int ctx)
    {
        if (top_slice_eq(a, b, ctx, true))
            return;
        Wrap w(o, P_CMP, ctx);
        if (atom_or_int(a)) {
            exp(b, P_CMP + 1, false);
            o.put(" != ");
            exp(a, P_CMP + 1, false);
        } else {
            exp(a, P_CMP + 1, false);
            o.put(" != ");
            exp(b, P_CMP + 1, false);
        }
    }

    // python's ("bool", val) case
    void bool_case(Value val, int ctx)
    {
        switch (val.op()) {
            case Op::LT:
            case Op::GT:
            case Op::ISZERO:
            case Op::LE:
            case Op::GE:
            case Op::BOOL:
                if (val.is_expr()) {
                    exp(val, ctx, false);
                    return;
                }
                break;
            default:
                break;
        }
        o.put("bool(");
        pret(val);
        o.put(')');
    }

    // ---- python's opcode_to_arithm --------------------------------------------------------
    static std::string_view arith_form(Op op) noexcept
    {
        switch (op) {
            case Op::SUB: return " - ";
            case Op::DIV: return " / ";
            case Op::MUL: return " * ";
            case Op::GT: return " > ";
            case Op::LT: return " < ";
            case Op::LE: return " <= ";
            case Op::GE: return " >= ";
            case Op::OR: return " | ";
            case Op::EQ: return " == ";
            case Op::MOD: return " % ";
            case Op::SHL: return " << ";
            case Op::SHR: return " >> ";
            case Op::EXP: return "**";
            case Op::AND: return " & ";
            case Op::SGE: return " >=′ ";
            case Op::SLE: return " <=′ ";
            case Op::SGT: return " >′ ";
            case Op::SLT: return " <′ ";
            case Op::SDIV: return " /′ ";
            case Op::SMOD: return " %′ ";
            case Op::XOR: return " ^ ";
            default: return {};
        }
    }
    static int arith_prec(Op op) noexcept
    {
        switch (op) {
            case Op::OR: return P_BOR;
            case Op::XOR: return P_BXOR;
            case Op::AND: return P_BAND;
            case Op::EQ:
            case Op::LT:
            case Op::GT:
            case Op::LE:
            case Op::GE:
            case Op::SLT:
            case Op::SGT:
            case Op::SLE:
            case Op::SGE: return P_CMP;
            case Op::SHL:
            case Op::SHR: return P_SHIFT;
            case Op::SUB: return P_ADD;
            case Op::MUL:
            case Op::DIV:
            case Op::MOD:
            case Op::SDIV:
            case Op::SMOD: return P_MUL;
            case Op::EXP: return P_POW;
            default: return P_ATOM;
        }
    }

    // python's fold_ands: the operands of an and, nested ands flattened
    void and_parts(Value e, std::vector<Value>& out)
    {
        for (const Value a : e.args()) {
            if (a.is(Op::AND))
                and_parts(a, out);
            else
                out.push_back(a);
        }
    }

    // e's operands printed with op's form (op may differ from e's: a flipped comparison)
    void arith(Op op, Value e, int ctx, bool rem_bool)
    {
        std::span<const Value> args = e.args();
        Value swapped[2];
        if ((op == Op::SHL || op == Op::SHR) && args.size() == 2) {
            swapped[0] = args[1];
            swapped[1] = args[0];
            args = std::span<const Value>(swapped, 2);
        }
        const std::string_view form = arith_form(op);
        int prec = arith_prec(op);
        if ((op == Op::AND || op == Op::OR) && ((rem_bool && op == Op::OR) || std::all_of(args.begin(), args.end(), is_bool))) {
            // python's and / or: of truth values, the bitwise ones; where its
            // value counts, the operand that decides (the last of an and, any
            // of an or) as the 0 or 1 it is
            std::vector<Value> parts;
            if (op == Op::AND)
                and_parts(e, parts);
            else
                parts.assign(args.begin(), args.end());
            prec = op == Op::AND ? P_AND : P_OR;
            Wrap w(o, prec, ctx);
            for (usize i = 0; i < parts.size(); ++i) {
                if (i)
                    op_form(op == Op::AND ? " and " : " or ");
                exp(parts[i], prec + 1, rem_bool || (op == Op::AND && i + 1 < parts.size()));
            }
            return;
        }
        // the operands after the first bind tighter: a / (b / c) isn't a / b / c
        const int rest_prec = prec == P_SHIFT ? P_SHIFT_BY : prec + 1;
        const int first_prec = prec == P_CMP ? P_CMP + 1 : prec == P_SHIFT ? int(P_SHIFTED) : prec;  // (comparisons don't chain)
        // python's unsigned(): the numbers of an unsigned comparison as the
        // words they are - `x < 0xff..ff`, never `x < -1`
        const bool ordering = op == Op::LT || op == Op::GT || op == Op::LE || op == Op::GE;
        Wrap w(o, prec, ctx);
        for (usize i = 0; i < args.size(); ++i) {
            if (i)
                op_form(form);
            if (ordering && args[i].is_int())
                print_word(EvmInt(args[i]).word(), i ? rest_prec : first_prec);
            else
                exp(args[i], i ? rest_prec : first_prec, false);
        }
    }

    // ---- sums: python's pretty_adds ----
    void adds(Value e, int ctx)
    {
        // (the products the normal form distributed over sums, with their
        // common factors taken out again: the same value - algebra/factor.hpp)
        if (const auto f = alg::factor_sum(e)) {
            factored(*f, 0, ctx);
            return;
        }
        std::span<const Value> terms = e.args();
        std::optional<EvmInt> real;
        if (!terms.empty() && terms[0].is_int()) {
            real = to_real_int(EvmInt(terms[0]));
            terms = terms.subspan(1);
        }
        adds_terms(terms, real, ctx);
    }

    // p + k as alg::add(p, k) is printed: p's terms, its constant moved by
    // k (an address k bytes past p) - the sum isn't made
    void plus(Value p, u64 k, int ctx) { plus(p, EvmInt::from_u64(k), ctx); }
    void plus(Value p, EvmInt c, int ctx)
    {
        if (c.is_zero()) {
            exp(p, ctx, false);
            return;
        }
        if (p.is_int()) {
            print_int((EvmInt(p) + c).word(), ctx);
            return;
        }
        std::span<const Value> terms(&p, 1);
        if (p.is(Op::ADD) && p.size() >= 2) {
            terms = p.args();
            if (terms[0].is_int()) {
                c = (EvmInt(terms[0]) + c).word();
                terms = terms.subspan(1);
            }
        }
        if (terms.size() == 1 && c.is_zero()) {  // (the sum is its one term)
            exp(terms[0], ctx, false);
            return;
        }
        adds_terms(terms, c.is_zero() ? std::nullopt : std::optional<EvmInt>(to_real_int(c)), ctx);
    }

    // the terms of a sum, then its constant (real: as python's to_real_int)
    void adds_terms(std::span<const Value> terms, const std::optional<EvmInt>& real, int ctx)
    {
        Wrap w(o, P_ADD, ctx);
        bool first = true;
        for (const Value x : terms) {
            if (first) {
                exp(x, P_ADD, false);
                first = false;
                continue;
            }
            if (x.is(Op::MUL) && x.size() >= 2 && x[0].is_int() && display_int(EvmInt(x[0])).sign() < 0) {
                o.put(" - ");
                mul_minus(x, P_ADD + 1);
                continue;
            }
            o.put(" + ");
            exp(x, P_ADD, false);
        }
        if (real) {
            static const EvmInt big = EvmInt::pow2(128);
            if (real->sign() > 0 || *real <= -big) {
                // a big one - a hash, say - is added, however large it is
                o.put(" + ");
                print_word(real->word(), P_ADD);
            } else if (real->sign() < 0) {
                o.put(" - ");
                print_word(-*real, P_ADD + 1);
            }
        }
    }

    // python: operand(minus_op(x), ctx) for x = MUL(-k, f...): k times them
    void mul_minus(Value x, int ctx)
    {
        const EvmInt k = -display_int(EvmInt(x[0]));
        std::span<const Value> fs = x.args().subspan(1);
        if (k == 1) {
            if (fs.size() == 1) {
                exp(fs[0], ctx, false);
                return;
            }
            mul_parts(std::nullopt, fs, ctx);
            return;
        }
        mul_parts(k, fs, ctx);
    }

    // python's ("mul", k, f...) printed (k absent: the factors alone)
    void mul_parts(std::optional<EvmInt> k, std::span<const Value> fs, int ctx)
    {
        // a power of 2 past 2**32 times one factor: a shift
        if (k && fs.size() == 1 && k->sign() > 0) {
            const u64 b = k->bit_length() - 1;
            if (b > 32 && *k == EvmInt::pow2(b)) {
                if (fs[0].is(Op::MEM, 1) && word_start(fs[0][0]) && 8 * fs[0][0][1].small_val() + i64(b) == 256) {
                    // (the first bytes of an object's word back in their
                    // place: mask_shl's case)
                    mask_v(Value::small(256 - i64(b)), Value::small(i64(b)), [&](int) { object_place(fs[0][0][0], 0, Value::small(32)); }, false, ctx);
                    return;
                }
                Wrap w(o, P_SHIFT, ctx);
                exp(fs[0], P_SHIFTED, false);
                op_form(" << ");
                print_int(EvmInt(i64(b)), P_SHIFT_BY);
                return;
            }
        }
        if (k && *k == -1 && fs.size() == 1) {
            Wrap w(o, P_UNARY, ctx);
            o.put('-');
            exp(fs[0], P_UNARY, false);
            return;
        }
        if (k && *k == 1) {
            if (fs.size() == 1) {
                exp(fs[0], ctx, false);
                return;
            }
            k.reset();
        }
        Wrap w(o, P_MUL, ctx);
        bool first = true;
        if (k) {
            print_int(*k, P_MUL);
            first = false;
        }
        for (const Value f : fs) {
            if (!first)
                op_form(" * ");
            exp(f, first ? P_MUL : P_MUL + 1, false);
            first = false;
        }
    }

    // (r12) The first n bytes of a word a call returned, at the top of a word
    // (256^(32 - n) times them) - a bytes4 decoded, a mapping's key -: the
    // word's top bits, as those of the calldata's print, `Mask(32, 224,
    // ext_call.return_data[0])`
    bool returned_top(Value e, int ctx)
    {
        if (e.size() != 2 || !e[0].is_int() || !e[1].is(Op::RETURNDATA_BYTES, 3) || e[1][0].is_name())
            return false;
        const Value at = e[1][1], len = e[1][2];
        if (!at.is_small() || at.small_val() < 0 || at.small_val() % 32 || !len.is_small())
            return false;
        const i64 n = len.small_val();
        if (n <= 0 || n >= 32 || EvmInt(e[0]) != EvmInt::pow2(u64(256 - 8 * n)))
            return false;
        mask_v(Value::small(8 * n), Value::small(256 - 8 * n), [&](int) { word_of_slice(e[1], at); }, false, ctx);
        return true;
    }

    // (round 12) a product of truth values and at most one other word x: 0
    // exactly where one of them is - its truth is `x and c and d`. What may
    // fail first in parts, then x: the text's `and` skips the others only.
    bool truths(Value e, std::vector<Value>& parts, bool all = false)
    {
        if (!e.is(Op::MUL) || e.size() < 2)
            return false;
        std::vector<Value> first, rest;
        u32 words = 0;
        for (const Value a : e.args()) {
            if (a.is_int())
                return false;
            std::unordered_set<u64> seen;
            words += !is_bool(a);
            if (has_safemath(a, seen))
                first.push_back(a);
            else if (is_bool(a))
                rest.push_back(a);
            else
                rest.insert(rest.begin(), a);
        }
        if (first.size() > 1 || words > (all ? 0u : 1u))
            return false;
        parts = std::move(first);
        parts.insert(parts.end(), rest.begin(), rest.end());
        return true;
    }
    // the truth of such a product (value: its value too, each a truth value)
    bool truth_product(Value e, int ctx, bool value)
    {
        std::vector<Value> parts;
        if (!truths(e, parts, value))
            return false;
        Wrap w(o, P_AND, ctx);
        for (usize i = 0; i < parts.size(); ++i) {
            if (i)
                op_form(" and ");
            exp(parts[i], P_AND + 1, !value || i + 1 < parts.size());
        }
        return true;
    }

    // (round 12) x * c, c a truth value: `x if c else 0`, the same for every x -
    // where a choice stands by itself (an assignment's value, an argument) or
    // a product takes parentheses too (`a / (x * c)`). Not a number x (`32 *
    // bool(n)`: a size), nor one that may fail: the product evaluates it
    // whatever c is, the choice doesn't. (x a product itself: its factors.)
    bool zero_choice(Value e, int ctx)
    {
        if (!e.is(Op::MUL) || !choice_fits(ctx))
            return false;
        Value c;
        SmallVec<Value, 8> x;  // (its factors but a number)
        std::unordered_set<u64> seen;
        for (u32 k = e[0].is_int() ? 1 : 0; k < e.size(); ++k) {
            const Value f = e[k];
            if (f.is_int())
                return false;
            if (is_bool(f)) {
                if (!c.nil())
                    return false;
                c = f;
            } else if (has_safemath(f, seen)) {
                return false;
            } else {
                x.push_back(f);
            }
        }
        if (c.nil() || x.empty())
            return false;
        Wrap w(o, P_COND, ctx);
        if (e[0].is_int())
            mul_parts(display_int(EvmInt(e[0])), x.span(), P_OR);
        else if (x.size() == 1)
            exp(x[0], P_OR, false);
        else
            mul_parts(std::nullopt, x.span(), P_OR);
        or_zero(c);
        return true;
    }
    static bool choice_fits(int ctx) noexcept { return ctx <= P_COND || ctx > P_MUL; }
    void or_zero(Value c)
    {
        op_form(" if ");
        exp(c, P_OR, true);
        op_form(" else ");
        o.put('0');
    }
    // the same of a sum factored, k * (a - b) * c
    bool zero_choice(const alg::Factored& f, const alg::Factored::Item& it, const EvmInt& k, int ctx)
    {
        if (it.subs.empty() || !choice_fits(ctx) || std::count_if(it.fs.begin(), it.fs.end(), is_bool) != 1)
            return false;
        std::unordered_set<u64> seen;
        const auto fails = [&](auto&& self, const alg::Factored::Item& t, Value but) -> bool {
            for (const Value x : t.fs)
                if (x != but && has_safemath(x, seen))
                    return true;
            for (const u32 u : t.subs)
                for (const auto& i : f.sums[u].items)
                    if (self(self, i, Value()))
                        return true;
            return false;
        };
        const Value c = *std::find_if(it.fs.begin(), it.fs.end(), is_bool);
        if (fails(fails, it, c))
            return false;
        alg::Factored::Item x = it;
        x.fs = {};
        for (const Value v : it.fs)
            if (v != c)
                x.fs.push_back(v);
        Wrap w(o, P_COND, ctx);
        if (k == 1 && x.fs.empty() && x.subs.size() == 1)
            factored(f, x.subs[0], P_OR);
        else
            factored_item(f, x, k, P_OR);
        or_zero(c);
        return true;
    }

    void mul(Value e, int ctx)
    {
        if (returned_top(e, ctx) || zero_choice(e, ctx))
            return;
        if (e.size() >= 1 && e[0].is_int())
            mul_parts(display_int(EvmInt(e[0])), e.args().subspan(1), ctx);
        else
            mul_parts(std::nullopt, e.args(), ctx);
    }

    // ---- a sum factored (alg::factor_sum): pretty_adds' and mul_parts' forms ----
    // its sum s: the items as adds prints the terms (a negative one after the
    // first as ` - ` its opposite, the constant last)
    void factored(const alg::Factored& f, u32 s, int ctx)
    {
        const auto& items = f.sums[s].items;
        if (items.size() == 1) {
            factored_item(f, items[0], items[0].k, ctx);
            return;
        }
        Wrap w(o, P_ADD, ctx);
        bool first = true;
        const alg::Factored::Item* constant = nullptr;
        for (const auto& it : items) {
            if (it.fs.empty() && it.subs.empty()) {
                constant = &it;
                continue;
            }
            if (first) {
                factored_item(f, it, it.k, P_ADD);
                first = false;
            } else if (it.k.sign() < 0) {
                o.put(" - ");
                factored_item(f, it, -it.k, P_ADD + 1);
            } else {
                o.put(" + ");
                factored_item(f, it, it.k, P_ADD);
            }
        }
        if (constant) {
            static const EvmInt big = EvmInt::pow2(128);
            const EvmInt& real = constant->k;
            if (real.sign() > 0 || real <= -big) {
                o.put(" + ");
                print_word(real.word(), P_ADD);
            } else if (real.sign() < 0) {
                o.put(" - ");
                print_word(-real, P_ADD + 1);
            }
        }
    }

    // k times an item's factors and sub-sums (each in parentheses), as
    // mul_parts prints k times factors
    void factored_item(const alg::Factored& f, const alg::Factored::Item& it, const EvmInt& k, int ctx)
    {
        const usize n = it.fs.size() + it.subs.size();
        // the i-th part printed: the sub-sums first where they lead
        auto part = [&](usize i, int c) {
            const usize nf = it.fs.size(), ns = it.subs.size();
            const bool sub = it.subs_first ? i < ns : i >= nf;
            if (sub)
                factored(f, it.subs[it.subs_first ? i : i - nf], std::max(c, int(P_MUL + 1)));
            else
                exp(it.fs[it.subs_first ? i - ns : i], c, false);
        };
        // a power of 2 past 2**32 times one part: a shift
        if (n == 1 && k.sign() > 0) {
            const u64 b = k.bit_length() - 1;
            if (b > 32 && k == EvmInt::pow2(b)) {
                Wrap w(o, P_SHIFT, ctx);
                part(0, P_SHIFTED);
                op_form(" << ");
                print_int(EvmInt(i64(b)), P_SHIFT_BY);
                return;
            }
        }
        if (k == -1 && n == 1) {
            Wrap w(o, P_UNARY, ctx);
            o.put('-');
            part(0, P_UNARY);
            return;
        }
        if (n > 1 && zero_choice(f, it, k, ctx))
            return;
        if (k == 1 && n == 1) {
            part(0, ctx);
            return;
        }
        Wrap w(o, P_MUL, ctx);
        bool first = true;
        if (!(k == 1)) {
            print_int(k, P_MUL);
            first = false;
        }
        for (usize i = 0; i < n; ++i) {
            if (!first)
                op_form(" * ");
            part(i, first ? P_MUL : P_MUL + 1);
            first = false;
        }
    }

    // ---- bytes ----
    // python's pretty_bytes(size, val)
    void pretty_bytes(Value size, Value val, int ctx)
    {
        if (is_small(size, 32)) {
            exp(val, ctx, false);
            return;
        }
        if (size.is_small() && val.is_int()) {
            // (python's trace has the top of the words as negatives: no bytes)
            const EvmInt v = display_int(EvmInt(val));
            const i64 n = size.small_val();
            if (fits_bytes(v, n)) {
                if (auto t = bytes_text(v, n)) {
                    o.put(*t);
                    return;
                }
                o.col(Col::gray, "Bytes(");
                o.put(std::to_string(n));
                o.col(Col::gray, ", ");
                bytes_hex(v, n);
                o.col(Col::gray, ")");
                return;
            }
        }
        if (size.is_small() && val.is_bytes() && i64(val.size()) == size.small_val()) {
            bytes_node(val, ctx);
            return;
        }
        o.col(Col::gray, "Bytes(");
        pret(size);
        o.col(Col::gray, ", ");
        // (a select of two numbers of n bytes: each in its n bytes' hex)
        const auto sel = size.is_small() ? as_select(val) : std::nullopt;
        if (sel)
            print_select(*sel, P_NONE, size.small_val());
        else
            pret(val);
        o.col(Col::gray, ")");
    }

    // the n bytes of a number v < 2^(8n) as a string literal, when they're
    // text (short: a separator) - which they aren't when a zero comes before
    // v's own
    std::optional<std::string> bytes_text(const EvmInt& v, i64 n)
    {
        const auto b = int_sig_bytes(v);
        if (i64(b.size()) == n)
            return pretty_text(b, true);
        return std::nullopt;
    }

    // the n bytes of a number v < 2^(8n) in hex: 0x and their 2n digits (0
    // for zeroes) - the text parser reads both forms as the number
    void bytes_hex(const EvmInt& v, i64 n)
    {
        if (v.is_zero()) {
            o.put('0');
            return;
        }
        std::string h = hex_bytes(v).substr(2);
        o.put("0x");
        if (n <= kPaddedBytesMax && h.size() < usize(2 * n))
            o.put(std::string(usize(2 * n) - h.size(), '0'));
        o.put(h);
    }

    // Bytes(n, v) of a number v < 2^(8n): their text, or the Bytes
    void sized_number(const EvmInt& v, i64 n)
    {
        if (auto t = bytes_text(v, n)) {
            o.put(*t);
            return;
        }
        o.col(Col::gray, "Bytes(");
        o.put(std::to_string(n));
        o.col(Col::gray, ", ");
        bytes_hex(v, n);
        o.col(Col::gray, ")");
    }

    // A word of data w (32 bytes) that is K | uint(s)(x >> 8k) - K's bits
    // below its top k bytes 0, s <= 256 - 8k bits of x from bit 8k on moved
    // down - followed by next, the k bytes uint(8k)(x): the k bytes of K's
    // top, then the word uint(8k + s)(x) (a word written over the end of
    // another: mstore(4, x) after mstore(0, sel << 224); x an address: s =
    // 128, the word address(x))
    // (r12) x in fewer bytes than a word - K's text of 15 bytes, the first 17
    // of an address, then its last 3: a key hashed as abi.encodePacked makes it,
    // `sha3('interestEnabled', Bytes(20, address(x)))`
    struct Overlap {
        i64 k;       // K's bytes
        EvmInt top;
        Value x;
        i64 bits;    // 8k + s: x's bits the word holds
        i64 bytes = 32;  // the bytes x is in
    };
    static std::optional<Overlap> overlapped(Value w, Value next)
    {
        if (w.is(Op::SIZED, 2)) {
            if (!is_small(w[0], 32))
                return std::nullopt;
            w = w[1];
        } else if (mem::implicit_width(w) != 32u) {
            return std::nullopt;
        }
        if (!w.is(Op::OR, 2) || !next.is(Op::SIZED, 2) || !next[0].is_small())
            return std::nullopt;
        const i64 k = next[0].small_val();
        if (k < 1 || k > 31)
            return std::nullopt;
        const Value lo = next[1];
        if (!lo.is(Op::MASK_SHL, 4) || !is_small(lo[0], 8 * k) || !is_small(lo[1], 0) || !is_small(lo[2], 0))
            return std::nullopt;
        const Value x = lo[3];
        for (u32 i = 0; i < 2; ++i) {
            const Value c = w[i], hi = w[1 - i];
            if (!c.is_int() || !hi.is(Op::MASK_SHL, 4) || !hi[0].is_small() || !is_small(hi[1], 8 * k) ||
                !is_small(hi[2], -8 * k) || hi[3] != x)
                continue;
            const i64 s = hi[0].small_val();
            if (s < 1 || s > 256 - 8 * k)
                continue;
            const EvmInt kk = EvmInt(c).word();
            if (kk.mod_2exp(u64(256 - 8 * k)).is_zero())
                return Overlap{k, kk >> u64(256 - 8 * k), x, 8 * k + s};
            const i64 n = (s + 7) / 8;  // (x's bytes in w)
            if (n + k < 32 && kk.mod_2exp(u64(8 * n)).is_zero())
                return Overlap{32 - n, kk >> u64(8 * n), x, 8 * k + s, n + k};
        }
        return std::nullopt;
    }

    // the value of n bytes of memory, a number as Bytes(n, v) shows it
    // without the width the range says (round 5: a selector written to
    // mem[p len 4] in its bytes, 0xa9059cbb, not as the number 2835717307)
    void bytes_of_width(Value val, i64 n)
    {
        if (n >= 1 && n < 32 && val.is_int()) {
            const EvmInt v = display_int(EvmInt(val));
            if (fits_bytes(v, n)) {
                if (auto t = bytes_text(v, n))
                    o.put(*t);
                else
                    bytes_hex(v, n);
                return;
            }
        }
        if (n >= 1 && n < 32)
            if (auto sel = as_select(val)) {
                print_select(*sel, P_NONE, n);
                return;
            }
        memory_joined(val, {});
    }

    // the contract's bytes (a BYTES node): python's long int of them as n bytes
    void bytes_node(Value b, int)
    {
        const auto s = b.bytes();
        if (auto t = pretty_text(s, true)) {
            o.put(*t);
            return;
        }
        o.col(Col::gray, "Bytes(");
        o.put(std::to_string(s.size()));
        o.col(Col::gray, ", ");
        bool zero = std::all_of(s.begin(), s.end(), [](u8 c) { return c == 0; });
        if (zero) {
            o.put('0');
        } else {
            static constexpr char hx[] = "0123456789abcdef";
            std::string h;
            h.reserve(2 + 2 * s.size());
            h += "0x";
            for (const u8 c : s) {
                h += hx[c >> 4];
                h += hx[c & 15];
            }
            o.put(h);
        }
        o.col(Col::gray, ")");
    }

    // n bytes of memory at q + k, 1 to 31, q + k a sum with a constant of 32 - n
    // or more: the low bytes of the word at q + k - (32 - n), a place not
    // below 0
    static bool past_high_bytes(Value q, i64 k, i64 n) noexcept
    {
        const Value c = q.is(Op::ADD) ? q[0] : q;
        return n > 0 && n < 32 && (c.is_small() ? c.small_val() : 0) + k >= 32 - n;
    }

    // Zero bytes, then the n bytes of memory at q that make a word with the
    // last of them: the word at q - (32 - n), its high bytes cleared. (r12: of
    // any n, `Bytes(28, 0), mem[_3 + 28 len 4]`; an address's 20 before.)
    struct LowBytes {
        Value q;
        i64 n;
        i64 zeros;  // (the zero bytes before the word: whole words)
    };
    static std::optional<LowBytes> low_bytes_after(Value zeros, Value next)
    {
        if (!zeros.is(Op::SIZED, 2) || !zeros[0].is_small() || !is_small(zeros[1], 0))
            return std::nullopt;
        if (!next.is(Op::MEM, 1) || !next[0].is(Op::RANGE, 2) || !next[0][1].is_small() ||
            !past_high_bytes(next[0][0], 0, next[0][1].small_val()))
            return std::nullopt;
        const i64 n = next[0][1].small_val(), before = zeros[0].small_val() - (32 - n);
        if (before < 0 || before % 32 != 0)
            return std::nullopt;
        return LowBytes{next[0][0], n, before};
    }

    // The elements of a data from `start` on are words up to the i-th, and to
    // the end where their bytes are known - a call's after its selector: as
    // many bytes as some words have
    static bool in_words(std::span<const Value> els, usize start, usize i)
    {
        u64 bytes = 0;
        const auto first = start < i ? elem_width(els[start]) : std::nullopt;
        const u64 head = first && *first == 4 ? 4 : 0;
        for (usize k = start; k < els.size(); ++k) {
            if (k == i && bytes % 32 != head)
                return false;
            const auto w = els[k].is(Op::ARR) ? std::optional<u64>(32) : elem_width(els[k]);
            if (!w)
                return k > i;
            bytes += *w;
        }
        return bytes % 32 == head;
    }

    // The low n bytes, 1 to 31, of the word at q + k - (32 - n)
    // (past_high_bytes): `address(mem[q - 12])`, `uint32(mem[q - 28])`. (No node
    // is made for that place, the printers run on threads that have no
    // context: `plus` prints a moved sum without one.)
    void low_bytes_at(Value q, i64 k, i64 n)
    {
        if (object_place(q, k, Value::small(n)))
            return;
        o.col(Col::gray, n == 20 ? std::string("address(") : std::format("uint{}(", 8 * n));
        if (!object_data(q, k - (32 - n), Value::small(32))) {
            o.col(Col::header, "mem[");
            plus(q, EvmInt(k - (32 - n)), P_NONE);
            o.col(Col::header, "]");
        }
        o.col(Col::gray, ")");
    }

    // (r12) v is a number read as some bytes of memory, fewer than 32, that end
    // a word: at a multiple of 32 from the other terms of their place - `mem[_7
    // + 60 len 4]`, of the word at _7 + 32 -, or from 0 where it is a constant.
    // That word's low bytes are the number, whatever wrote them: `uint32(mem[_7
    // + 32])`. (The bytes of a data stay the range they are.)
    bool ends_word(Value v) const noexcept
    {
        if (p.raw_view() || !v.is(Op::MEM, 1) || !v[0].is(Op::RANGE, 2) || !v[0][1].is_small() ||
            !past_high_bytes(v[0][0], 0, v[0][1].small_val()))
            return false;
        const Value c = v[0][0].is(Op::ADD) ? v[0][0][0] : v[0][0];
        return (c.small_val() + v[0][1].small_val()) % 32 == 0;
    }

    // ---- the objects in memory (objects.hpp) ----

    // len bytes of memory at `at` + k, a value, as a place of an object;
    // false when they are none's (printed as memory by the caller)
    bool object_place(Value at, i64 k, Value len)
    {
        if (p.raw_view())
            return false;
        const auto place = env.memory().place(at, k, len);
        // (mem128: no name of the storage's, of a param's)
        if (!place || (place->base.nil() && env.taken(std::format("mem{}", place->at))))
            return false;
        const bool cast = place->bits != place->width;
        if (cast)
            o.col(Col::gray, place->bits == 160 ? std::string("address(") : std::format("uint{}(", place->bits));
        if (place->base.nil())
            o.col(Col::header, std::format("mem{}", place->at));
        else
            exp(place->base, P_ATOM, false);
        switch (place->kind) {
            case MemoryPlace::Kind::length:
                o.col(Col::header, ".length");
                break;
            case MemoryPlace::Kind::element:
                o.col(Col::header, "[");
                index_sum(place->terms, place->n);
                o.col(Col::header, "]");
                break;
            case MemoryPlace::Kind::member:
                o.col(Col::header, ".field_");
                o.put(std::to_string(place->n));
                break;
        }
        if (cast)
            o.col(Col::gray, ")");
        return true;
    }

    // v reads the low `bits` bits of a place of an object, or of a word of
    // memory (ends_word), that wider: printed under the cast that says how many
    bool casts_itself(Value v, i64 bits) const
    {
        if (p.raw_view() || !v.is(Op::MEM, 1) || !v[0].is(Op::RANGE, 2) || !v[0][1].is_small() || 8 * v[0][1].small_val() != bits)
            return false;
        if (ends_word(v))
            return true;
        const auto place = env.memory().place(v[0][0], 0, v[0][1]);
        return place && place->bits != place->width;
    }

    // the first bytes, fewer than 32, of a word that is an array's, or a
    // member (its own notation says them as a number: `_7.field_480`)
    bool word_start(Value range) const
    {
        if (p.raw_view() || !range.is(Op::RANGE, 2) || !range[1].is_small() || range[1].small_val() < 1 || range[1].small_val() > 31)
            return false;
        const auto place = env.memory().place(range[0], 0, Value::small(32));
        return place && place->kind != MemoryPlace::Kind::length && !(place->base.nil() && env.taken(std::format("mem{}", place->at)));
    }

    // the index of an element: its terms, its constant (adds_terms' forms);
    // alone: the context of the one term there is, if there is one
    void index_sum(std::span<const IndexTerm> terms, i64 n, int alone = P_NONE)
    {
        const auto term = [&](const IndexTerm& t, const EvmInt& k, int ctx) {
            if (t.masked.nil()) {
                mul_parts(k, t.fs, ctx);
                return;
            }
            // (k times some bits of a value, moved down)
            const Value down = Value::small(-t.masked[1].small_val());
            if (k == 1) {
                mask_shl(t.masked[0], t.masked[1], down, t.masked[3], ctx);
                return;
            }
            Wrap w(o, P_MUL, ctx);
            print_int(k, P_MUL);
            op_form(" * ");
            mask_shl(t.masked[0], t.masked[1], down, t.masked[3], P_MUL + 1);
        };
        const bool sum = terms.size() + (n != 0) > 1;
        bool first = true;
        for (const IndexTerm& t : terms) {
            const bool minus = !first && t.k.sign() < 0;
            if (!first)
                o.put(minus ? " - " : " + ");
            term(t, minus ? -t.k : t.k, !sum ? alone : minus ? P_ADD + 1 : P_ADD);
            first = false;
        }
        if (first) {
            print_int(EvmInt(n), P_NONE);
        } else if (n != 0) {
            o.put(n < 0 ? " - " : " + ");
            print_int(EvmInt(n < 0 ? -n : n), P_ADD + 1);
        }
    }

    // bytes of memory where bytes are listed (a data's element): a word's
    // worth reads as the value it is, fewer stay the bytes they are
    bool object_word(Value el)
    {
        return el.is(Op::MEM, 1) && el[0].is(Op::RANGE, 2) && is_small(el[0][1], 32) &&
               object_place(el[0][0], 0, el[0][1]);
    }
    // all the bytes of an object that is bytes, read: `_5[all]`, the
    // _5.length bytes after its length (as a param's, `_data[all]`)
    bool object_bytes(Value range)
    {
        const Value at = range[0], n = range[1];
        // (its place: a word's, a number's)
        const Value of = at.is(Op::ADD, 2) && is_small(at[0], 32) ? at[1] : at.is_small() && at.small_val() >= 32 ? Value::small(at.small_val() - 32) : Value();
        if (p.raw_view() || of.nil() || !n.is(Op::MEM, 1) || !n[0].is(Op::RANGE, 2) || n[0][0] != of || !is_small(n[0][1], 32) ||
            !env.memory().is_bytes(of) || (of.is_small() && env.taken(std::format("mem{}", of.small_val()))))
            return false;
        if (of.is_small())
            o.col(Col::header, std::format("mem{}", of.small_val()));
        else
            exp(of, P_ATOM, false);
        o.col(Col::header, "[all]");
        return true;
    }
    // words of an array read or set together: `_7[0 len _103]`, its elements
    // from the 0th on, that many (as the storage's, `stor5[0 len stor5.length]`)
    bool object_words(Value range)
    {
        if (p.raw_view() || !range.is(Op::RANGE, 2) || is_small(range[1], 32))
            return false;
        const auto w = env.memory().words(range[0], range[1]);
        if (!w || (w->base.nil() && env.taken(std::format("mem{}", w->at))))
            return false;
        if (w->base.nil())
            o.col(Col::header, std::format("mem{}", w->at));
        else
            exp(w->base, P_ATOM, false);
        o.col(Col::header, "[");
        index_sum(w->from_terms, w->from, P_COND + 1);
        o.col(Col::header, " len ");
        index_sum(w->count_terms, w->count, P_COND + 1);
        o.col(Col::header, "]");
        return true;
    }
    // some of the bytes of an object that is bytes: `_5.data[4 len 32]`, from
    // the 4th after its length on (as the call's data, `call.data[4 len 32]`);
    // the word there `_5.data[4]`
    bool object_data(Value at, i64 k, Value len)
    {
        if (p.raw_view())
            return false;
        const auto b = env.memory().data(at, k, len);
        if (!b || (b->base.nil() && env.taken(std::format("mem{}", b->at))))
            return false;
        if (b->base.nil())
            o.col(Col::header, std::format("mem{}", b->at));
        else
            exp(b->base, P_ATOM, false);
        o.col(Col::header, ".data[");
        if (b->index.nil()) {
            print_int(EvmInt(b->from), P_NONE);
        } else {
            pret(b->index);
            if (b->from != 0) {
                o.put(" + ");
                print_int(EvmInt(b->from), P_NONE);
            }
        }
        if (!is_small(len, 32)) {
            o.col(Col::header, " len ");
            part(len);
        }
        o.col(Col::header, "]");
        return true;
    }
    void memory_bytes(Value range)
    {
        o.col(Col::header, "mem[");
        if (!is_small(range[1], 32)) {
            part(range[0]);
            o.col(Col::header, " len ");
            part(range[1]);
        } else {
            pret(range[0]);
        }
        o.col(Col::header, "]");
    }

    // python's with_width + prettify: an element of a data
    void element(Value el)
    {
        if (el.is(Op::MEM, 1) && el[0].is(Op::RANGE, 2)) {
            if (!object_word(el) && !object_bytes(el[0]) && !object_words(el[0]) && !object_data(el[0][0], 0, el[0][1]))
                memory_bytes(el[0]);
            return;
        }
        if (el.is(Op::SIZED, 2)) {
            pretty_bytes(el[0], el[1], P_NONE);
            return;
        }
        if (mem::is_bytes(el) || el.is_int()) {
            pret(el);
            return;
        }
        // a word without its width (a stage's slip): python's sizeof
        const auto w = mem::implicit_width(el);
        if (w && *w != 32) {
            o.col(Col::gray, "Bytes(");
            o.put(std::to_string(*w));
            o.col(Col::gray, ", ");
            pret(el);
            o.col(Col::gray, ")");
            return;
        }
        pret(el);
    }

    // python's arr_text: an ARR of text as a string literal
    std::optional<std::string> arr_text(Value e)
    {
        if (!e.is(Op::ARR) || e.size() < 1 || !e[0].is_small())
            return std::nullopt;
        const i64 l = e[0].small_val();
        DataBytes b;
        for (const Value t : e.args().subspan(1)) {
            // (past 16 MiB of bytes no text, as pretty_memory's)
            if (b.size >= kTextBytesMax)
                return std::nullopt;
            auto c = elem_bytes(t);
            if (!c)
                return std::nullopt;
            b.add(std::move(*c));
        }
        // len(b) >= l, not any(b[l:]), pretty_text(b[:l]) - python's
        // slices of a negative l
        const i64 size = i64(b.size);
        if (size < l)
            return std::nullopt;
        const u64 end = u64(l >= 0 ? l : std::max<i64>(0, l + size));
        if (!b.zero_from(end))
            return std::nullopt;
        // (no more bytes than the text's words: the literal is ABI-encoded
        // so - python's dropped zero words after them)
        if (u64(size) > (end + 31) / 32 * 32)
            return std::nullopt;
        // (an empty one: no text of python's, which wants a letter or a digit)
        if (l == 0)
            return std::string("''");
        return b.text(end);
    }

    // python's raw_text(el, printed): Bytes(n, 'text') when it's bytes of text
    void raw_text(Value el, Out& item)
    {
        if (item.s.empty() || item.s[0] != '\'')
            return;
        const auto b = elem_bytes(el);
        if (!b)
            return;
        Out r = item.sub();
        r.put("Bytes(" + std::to_string(b->size()) + ", ");
        r.append(item);
        r.put(')');
        item = std::move(r);
    }

    // python's pretty_memory
    // (r12) a word of text, five letters or more, and zeroes: the text and how
    // many of these; nullopt: another
    struct TextWord {
        std::string text;
        u64 zeros;
        // the number it is: a role, a key of 32 bytes given to a call, `'admin' << 216`
        std::string number() const { return text + " << " + std::to_string(8 * zeros); }
    };
    static std::optional<TextWord> text_and_zeros(Value el)
    {
        const auto c = elem_bytes(el);
        if (!c || c->zeros || c->rest.size() != 32)
            return std::nullopt;
        const auto end = std::find_if(c->rest.rbegin(), c->rest.rend(), [](u8 b) { return b != 0; });
        const usize len = usize(c->rest.rend() - end);
        if (len < 5 || len == 32)
            return std::nullopt;
        auto t = pretty_text(std::span<const u8>(c->rest).first(len));
        if (!t)
            return std::nullopt;
        return TextWord{std::move(*t), 32 - len};
    }

    void memory(Value e, const MemoryOpts& m, std::vector<Out>& res)
    {
        if (e.is_none() || e.nil())
            return;
        if (!e.is(Op::DATA)) {
            Out item = o.sub();
            if (m.selector)
                if (const auto t = text_and_zeros(e)) {
                    item.put(t->number());
                    res.push_back(std::move(item));
                    return;
                }
            {
                ExpImpl sub(p, item);
                if (e.is(Op::MEM, 1))
                    sub.element(e);
                else
                    sub.exp(e, P_NONE, false);
            }
            if (m.abi_text)
                raw_text(e, item);
            res.push_back(std::move(item));
            return;
        }
        std::vector<Value> els;
        flat_elements(e, els);
        memory_elements(els, m, res);
    }

    ExpImpl(Printer& pr, Out& other) : p(pr), o(other), env(pr.env_) {}

    void memory_joined(Value e, const MemoryOpts& m)
    {
        std::vector<Out> items;
        memory(e, m, items);
        for (usize i = 0; i < items.size(); ++i) {
            if (i)
                o.put(", ");
            o.append(items[i]);
        }
    }

    // ---- calldata: python's get_param_name ----
    void calldataload(Value e)
    {
        const Value loc = e[0];
        if (loc.is_small()) {
            if (const auto* w = env_word(loc.small_val())) {
                o.col(Col::green, w->name);
                return;
            }
        } else if (loc.is(Op::ADD, 2) && loc[0].is_small()) {
            const i64 off = loc[0].small_val();
            const Value base = loc[1];
            const ParamWordView pw = param_of(base);
            if (pw.word) {
                // a param is where the data it points to is (after the selector)
                if (off == 4 && pw.word->has_length) {
                    o.col(Col::green, pw.word->name + ".length");
                    return;
                }
                if (off >= 36 && (off - 36) % 32 == 0 && pw.word->array_of_words) {
                    o.col(Col::green, std::format("{}[{}]", pw.word->name, (off - 36) / 32));
                    return;
                }
            }
        }
        o.put("cd[");
        pret(loc);
        o.put(']');
    }

    // (r12) what calldataload, the storage's forms print as a name of the
    // contract's or the function's (`owner`, `amount`, `_data.length`), what a
    // leaf does (`block.timestamp`), or that in a cast (`address(owner)`)
    bool names(Value e) const noexcept
    {
        while (e.is(Op::MASK_SHL, 4) && e[0].is_small() && is_small(e[1], 0) && is_small(e[2], 0))
            e = e[3];
        if (e.is_leaf() || e.is_name(NameKind::PARAM) || e.is(Op::ST) || e.is(Op::STORAGE) || e.is(Op::LENGTH))
            return true;
        if (!e.is(Op::CALLDATALOAD, 1))
            return false;
        const Value loc = e[0];
        if (loc.is_small())
            return env_word(loc.small_val()) != nullptr;
        if (!loc.is(Op::ADD, 2) || !loc[0].is_small())
            return false;
        const i64 off = loc[0].small_val();
        const ParamWord* w = param_of(loc[1]).word;
        return w && ((off == 4 && w->has_length) || (off >= 36 && (off - 36) % 32 == 0 && w->array_of_words));
    }

    struct ParamWordView {
        const ParamWord* word = nullptr;
    };
    // (python's raw view: no param names)
    const ParamWord* env_word(i64 loc) const noexcept { return p.raw_view() ? nullptr : env.word_at(loc); }
    ParamWordView param_of(Value v) const noexcept
    {
        if (p.raw_view())
            return {};
        if (v.is(Op::CALLDATALOAD, 1) && v[0].is_small())
            return {env.word_at(v[0].small_val())};
        if (v.is_name(NameKind::PARAM))
            return {env.word_of_param(v.name_id())};
        return {};
    }

    // python's str() of a term of its IR (a storage read before the storage
    // analysis, which the prettifier doesn't know): python_repr's
    void pyrepr(Value v)
    {
        std::string s;
        python_repr(s, v);
        o.put(s);
    }

    // ---- round 5: branchless selects ----

    // A branchless select: b ^ (c * (a ^ b)) with c 0 or 1 (a comparison, a
    // bool, a bit...) is a where c holds, else b - for any a and b. The
    // forms of the normal form: b ^ (c * (a ^ b)), b ^ (b * c) (a = 0), and
    // of two numbers b ^ (k * c) (a = b ^ k); c the product of the bool
    // factors. An arm is a value, or a number made of the constants.
    struct Arm {
        Value v;                  // NIL when n is the arm
        std::optional<EvmInt> n;  // a word
    };
    struct Select {
        Arm a, b;
        std::vector<Value> conds;  // the condition: all of them hold (0 or 1 each)
        int minmax = 0;            // 1: min(a, b), 2: max(a, b) - c an unsigned order of a and b
        u32 arm = 0, factor = 0;   // b is x (0) or y (1); in the other, a product, the factor that holds a
    };

    // v holds a SafeMath call (a check that reverts): python's `a if c else
    // b` runs one arm, the bytecode's select both - an arm that may revert
    // keeps the select's arithmetic; min(a, b) runs both arms, a then b: one
    // of them may (two may revert in the other order), or both where they
    // revert alike (fail_alike)
    static bool has_safemath(Value v, std::unordered_set<u64>& seen)
    {
        if (!v.is_expr())
            return false;
        if (v.is(Op::SAFEMATH))
            return true;
        if (!seen.insert(v.raw()).second)
            return false;
        check_stack();
        for (const Value a : v.args())
            if (has_safemath(a, seen))
                return true;
        return false;
    }

    // (r12) every SafeMath call in v reverts with one data, how (NIL: none
    // seen yet) - a Panic(17) whichever fails, in whatever order
    static bool fail_alike(Value v, const SafeMathTable* t, Value& how, std::unordered_set<u64>& seen)
    {
        if (!v.is_expr() || !seen.insert(v.raw()).second)
            return true;
        check_stack();
        if (v.is(Op::SAFEMATH)) {
            const i64 id = v[0].is_small() ? v[0].small_val() : -1;
            if (!t || id < 0 || usize(id) >= t->fns.size())
                return false;
            for (const SafeMathTable::Check& c : t->fns[usize(id)].checks) {
                if (c.message || !c.fail.is(Op::REVERT, 1) || (!how.nil() && how != c.fail))
                    return false;
                how = c.fail;
            }
        }
        for (const Value a : v.args())
            if (!fail_alike(a, t, how, seen))
                return false;
        return true;
    }

    std::optional<Select> as_select(Value x, Value y) { return select_of(x, y, env.safemath()); }
    static std::optional<Select> select_of(Value x, Value y, const SafeMathTable* t)
    {
        for (u32 i = 0; i < 2; ++i) {
            const Value b = i ? y : x, m = i ? x : y;
            if (!m.is(Op::MUL) || m.size() < 2)
                continue;
            for (u32 j = 0; j < m.size(); ++j) {
                const Value f = m[j];
                Select s;
                s.arm = i;
                s.factor = j;
                if (f.is(Op::XOR, 2) && (f[0] == b || f[1] == b) && f[0] != f[1])
                    s.a.v = f[0] == b ? f[1] : f[0];
                else if (f == b && !b.is_int())
                    s.a.n = EvmInt(i64(0));
                else if (f.is_int() && b.is_int())
                    s.a.n = (EvmInt(b) ^ EvmInt(f)).word();
                else
                    continue;
                s.b.v = b;
                // the other factors: 0 or 1 each (an int factor isn't: a
                // product's are never 0 or 1)
                bool bools = true;
                for (u32 k = 0; k < m.size() && bools; ++k) {
                    if (k == j)
                        continue;
                    bools = !m[k].is_int() && is_bool(m[k]);
                    s.conds.push_back(m[k]);
                }
                if (!bools || s.conds.empty())
                    continue;
                if (!s.a.v.nil() && !s.b.v.nil() && s.conds.size() == 1) {
                    Value lo, hi;
                    if (order_of(s.conds[0], lo, hi)) {
                        if (lo == s.a.v && hi == s.b.v)
                            s.minmax = 1;
                        else if (lo == s.b.v && hi == s.a.v)
                            s.minmax = 2;
                    }
                }
                std::unordered_set<u64> seen_a, seen_b;
                const bool sa = !s.a.v.nil() && has_safemath(s.a.v, seen_a);
                const bool sb = !s.b.v.nil() && has_safemath(s.b.v, seen_b);
                if (s.minmax && sa && sb) {
                    Value how;
                    std::unordered_set<u64> seen;
                    if (!fail_alike(s.a.v, t, how, seen) || !fail_alike(s.b.v, t, how, seen))
                        return std::nullopt;
                } else if (!s.minmax && (sa || sb)) {
                    return std::nullopt;
                }
                return s;
            }
        }
        return std::nullopt;
    }
    std::optional<Select> as_select(Value e)
    {
        if (!e.is(Op::XOR, 2))
            return std::nullopt;
        return as_select(e[0], e[1]);
    }
    // (r12) e as the choice it prints (output.hpp choice_of)
    static std::optional<Choice> choice(Value e, const SafeMathTable* t)
    {
        Choice c;
        if (c.abs = abs_operand(e); !c.abs.nil())
            return c;
        auto s = e.is(Op::XOR, 2) ? select_of(e[0], e[1], t) : std::nullopt;
        if (!s)
            return std::nullopt;
        c.a = s->a.v;
        c.b = s->b.v;
        c.conds = std::move(s->conds);
        c.minmax = s->minmax != 0;
        c.arm = s->arm;
        c.factor = s->factor;
        return c;
    }

    // c as an unsigned order of lo and hi, lo below hi (or equal: the same
    // for a select of the two)
    static bool order_of(Value c, Value& lo, Value& hi)
    {
        bool neg = false;
        for (;;) {
            if (c.is(Op::ISZERO, 1)) {
                neg = !neg;
                c = c[0];
            } else if (c.is(Op::BOOL, 1)) {
                c = c[0];
            } else {
                break;
            }
        }
        if (!c.is_expr() || c.size() != 2)
            return false;
        switch (c.op()) {
            case Op::LT:
            case Op::LE:
                lo = c[0];
                hi = c[1];
                break;
            case Op::GT:
            case Op::GE:
                lo = c[1];
                hi = c[0];
                break;
            default:
                return false;
        }
        if (neg)
            std::swap(lo, hi);  // not (x < y): y <= x
        return true;
    }

    // an arm (width: the bytes of the value it is part of - its numbers in
    // their bytes' hex, a selector's)
    void print_arm(const Arm& x, int ctx, i64 width)
    {
        std::optional<EvmInt> n = x.n;
        if (!n && x.v.is_int())
            n = EvmInt(x.v).word();
        if (n) {
            if (width >= 1 && width < 32 && fits_bytes(*n, width) && !n->is_zero()) {
                bytes_hex(*n, width);
                return;
            }
            print_int(*n, ctx);
            return;
        }
        exp(x.v, ctx, false);
    }

    // python's `a if c else b` (P_COND), or min(a, b) / max(a, b) when c is
    // an unsigned order of a and b
    void print_select(const Select& s, int ctx, i64 width)
    {
        if (s.minmax) {
            o.put(s.minmax == 1 ? "min(" : "max(");
            pret(s.a.v);
            o.put(", ");
            pret(s.b.v);
            o.put(')');
            return;
        }
        Wrap w(o, P_COND, ctx);
        print_arm(s.a, P_OR, width);
        op_form(" if ");
        if (s.conds.size() == 1) {
            exp(s.conds[0], P_OR, true);
        } else {
            for (usize i = 0; i < s.conds.size(); ++i) {
                if (i)
                    op_form(" and ");
                exp(s.conds[i], P_AND + 1, true);
            }
        }
        op_form(" else ");
        print_arm(s.b, P_COND, width);
    }

    // the select is 0 (zero) or isn't
    void select_zero(const Select& s, int ctx, bool zero)
    {
        Wrap w(o, P_CMP, ctx);
        print_select(s, P_CMP + 1, 0);
        if (zero)
            op_form(" == ");
        else
            o.put(" != ");
        o.put('0');
    }

    // ---- round 5: slices at the top of a word ----

    // a slice of m bytes (1 <= m < 32) of memory or of return data, the top m
    // bytes of the word at its place: its place, m
    static bool slice_of(Value s, Value& at, i64& m)
    {
        Value len;
        if (s.is(Op::MEM, 1) && s[0].is(Op::RANGE, 2)) {
            at = s[0][0];
            len = s[0][1];
        } else if (s.is(Op::RETURNDATA_BYTES, 3)) {
            at = s[1];
            len = s[2];
        } else {
            return false;
        }
        if (!len.is_small() || len.small_val() < 1 || len.small_val() > 31)
            return false;
        m = len.small_val();
        return true;
    }

    // the word at a slice's place (its 32 bytes)
    void word_of_slice(Value s, Value at)
    {
        if (s.is(Op::MEM)) {
            if (object_place(at, 0, Value::small(32)) || object_data(at, 0, Value::small(32)))
                return;
            o.col(Col::header, "mem[");
            pret(at);
            o.col(Col::header, "]");
            return;
        }
        returned_bytes(s[0], [&] { pret(at); }, Value::small(32));
    }

    // Bytes a call returned, the last call's: ext_call.return_data[at len n],
    // a word without its length - or those a variable holds (r12:
    // RETURNDATA_BYTES(name, ...), SETBYTES' bytes of an earlier call): `_2[at
    // len n]`, its length always said, a word's too: bytes, not a key.
    template <class At>
    void returned_bytes(Value of, At&& at, Value len)
    {
        const bool named = of.is_name();
        if (named)
            name(of);
        else
            o.put("ext_call.return_data");
        o.put('[');
        at();
        if (named || !is_small(len, 32)) {
            o.put(" len ");
            pret(len);
        }
        o.put(']');
    }

    // a slice's place that reads short (a number, a name, a name and a
    // number): the word at it is named twice in W == uintN(W)
    static bool short_place(Value at)
    {
        const auto simple = [](Value v) { return v.is_name() || v.is_leaf(); };
        return at.is_int() || simple(at) || (at.is(Op::ADD, 2) && at[0].is_int() && simple(at[1]));
    }

    // k * S, S a slice of m bytes (S < 2^(8m)), k with no more than 256 - 8m
    // factors 2: it is 0 exactly when S is, when the word W at S's place is
    // below 2^(256 - 8m) - the ABI decoder's range check of a word, printed
    // W == uintN(W) (N = 256 - 8m, 160: address) where W's place reads short;
    // else, and for a short slice (N past 160: the test of a few bytes), as
    // S's own test (not mem[p len 12]). Its zero test (zero) or its truth.
    bool top_slice_test(Value e, int ctx, bool zero)
    {
        if (!e.is(Op::MUL, 2) || !e[0].is_int())
            return false;
        const Value s = e[1];
        Value at;
        i64 m = 0;
        if (!slice_of(s, at, m))
            return false;
        const EvmInt k = EvmInt(e[0]).word();
        if (k.is_zero())
            return false;
        const u64 bits = u64(256 - 8 * m);
        u64 twos = 0;
        while (twos <= bits && !k.test_bit(twos))
            ++twos;
        if (twos > bits)
            return false;
        if (bits > 160 || !short_place(at)) {
            if (zero) {
                Wrap w(o, P_NOT, ctx);
                o.put("not ");
                exp(s, P_NOT, true);
            } else {
                exp(s, ctx, true);
            }
            return true;
        }
        Wrap w(o, P_CMP, ctx);
        word_of_slice(s, at);
        if (zero)
            op_form(" == ");
        else
            o.put(" != ");
        const auto t = mask_to_type(i64(bits));
        o.col(Col::gray, t ? std::string(*t) + "(" : std::format("uint{}(", bits));
        word_of_slice(s, at);
        o.col(Col::gray, ")");
        return true;
    }

    // (r12) The same of the calldata, whose word's first m bytes are its top
    // bits, Mask(8m, 256 - 8m, cd[p]): those bytes and the constant's,
    // `call.data[p len 1] != 0x22`. (The calldata's first four: call.func_hash.)
    bool calldata_top_eq(Value x, Value y, int ctx, bool ne)
    {
        Value p = x, c = y;
        if (!c.is_int())
            std::swap(p, c);
        if (!p.is(Op::MASK_SHL, 4) || !c.is_int() || !p[0].is_small() || !p[1].is_small() || !is_small(p[2], 0) ||
            !p[3].is(Op::CALLDATALOAD, 1) || is_small(p[3][0], 0))
            return false;
        const i64 bits = p[0].small_val(), off = p[1].small_val();
        if (bits <= 0 || bits >= 256 || bits % 8 || bits + off != 256)
            return false;
        const EvmInt k = EvmInt(c).word();
        if (!k.mod_2exp(u64(off)).is_zero())
            return false;
        Wrap w(o, P_CMP, ctx);
        array_form("call.data", p[3][0], Value::small(bits / 8));
        if (ne)
            o.put(" != ");
        else
            op_form(" == ");
        bytes_hex(k >> u64(off), bits / 8);
        return true;
    }

    // k * S == K, S a slice of m bytes and k = 2^(256 - 8m) or its negative
    // (S at the top of a word, the bytes' order of a bytesN): S == the m
    // bytes K's top ones say, in hex (a selector, 0x150b7a02) - exactly when
    // K's other bits are 0 (else the test is never true: left as it is)
    // (r12) S == K itself, S of four bytes: the bytes K is, `mem[p len 4] ==
    // 0xc4a64d17`, a selector's, not the number 3299233047 (those that end a word
    // are a number)
    bool top_slice_eq(Value x, Value y, int ctx, bool ne)
    {
        if (calldata_top_eq(x, y, ctx, ne))
            return true;
        Value p = x, c = y;
        Value at;
        i64 m = 0;
        if (p.is_int())
            std::swap(p, c);
        if (c.is_int() && slice_of(p, at, m)) {
            const EvmInt n = EvmInt(c).word();
            if (m != 4 || !fits_bytes(n, m) || n.is_zero() || ends_word(p))
                return false;
            Wrap w(o, P_CMP, ctx);
            exp(p, P_CMP + 1, false);
            if (ne)
                o.put(" != ");
            else
                op_form(" == ");
            bytes_hex(n, m);
            return true;
        }
        if (!(p.is(Op::MUL, 2) && c.is_int()))
            std::swap(p, c);
        if (!(p.is(Op::MUL, 2) && c.is_int() && p[0].is_int()))
            return false;
        if (!slice_of(p[1], at, m))
            return false;
        const u64 sh = u64(256 - 8 * m);
        const EvmInt k = EvmInt(p[0]).word(), top = EvmInt::pow2(sh);
        bool neg = false;
        if (k == top)
            neg = false;
        else if (k == (-top).word())
            neg = true;
        else
            return false;
        const EvmInt kk = EvmInt(c).word();
        if (!kk.mod_2exp(sh).is_zero())
            return false;
        EvmInt v = kk >> sh;
        if (neg)
            v = (-v).mod_2exp(u64(8 * m));
        Wrap w(o, P_CMP, ctx);
        exp(p[1], P_CMP + 1, false);
        if (ne)
            o.put(" != ");
        else
            op_form(" == ");
        bytes_hex(v, m);
        return true;
    }

    // k * S1 - k * S2, slices of m bytes, k = 2^(256 - 8m): 0 exactly when
    // S1 == S2 (two bytes4 compared at the top of their words). Its zero
    // test (zero) or its truth.
    bool top_slices_eq(Value e, int ctx, bool zero)
    {
        if (!e.is(Op::ADD, 2) || !e[0].is(Op::MUL, 2) || !e[1].is(Op::MUL, 2) || !e[0][0].is_int() ||
            !e[1][0].is_int())
            return false;
        Value at;
        i64 m1 = 0, m2 = 0;
        if (!slice_of(e[0][1], at, m1) || !slice_of(e[1][1], at, m2) || m1 != m2)
            return false;
        const EvmInt top = EvmInt::pow2(u64(256 - 8 * m1)), neg = (-top).word();
        const EvmInt k0 = EvmInt(e[0][0]).word(), k1 = EvmInt(e[1][0]).word();
        if (!((k0 == top && k1 == neg) || (k0 == neg && k1 == top)))
            return false;
        Wrap w(o, P_CMP, ctx);
        exp(k0 == top ? e[0][1] : e[1][1], P_CMP + 1, false);
        if (zero)
            op_form(" == ");
        else
            o.put(" != ");
        exp(k0 == top ? e[1][1] : e[0][1], P_CMP + 1, false);
        return true;
    }

    // ---- round 5: zero tests of a negated sum ----

    // a product whose constant is negative (python prints it -k * ...)
    static bool negative_term(Value x)
    {
        return x.is(Op::MUL) && x.size() >= 2 && x[0].is_int() && display_int(EvmInt(x[0])).sign() < 0;
    }

    // the test of a statement (if, require, while; or its not): -x is
    // nonzero exactly when x is - a negated sum or product printed as the
    // sum or product (the bytecode's zero test of 0 - x: `if a + b:`, not
    // `if -a - b:`). Only there: in an and, a divisor's test (`y / (-a - b)
    // and -a - b`) keeps the divisor's form.
    static bool negates(Value e)
    {
        if (!e.is(Op::ADD))
            return negative_term(e);
        static const EvmInt big = EvmInt::pow2(128);
        const bool constant = e[0].is_int();
        if (e.size() == u32(constant) || !negative_term(e[constant]))
            return false;
        const EvmInt real = constant ? to_real_int(EvmInt(e[0])) : EvmInt();
        return real < big && real > -big;
    }
    bool negated_truth(Value e, int ctx)
    {
        if (negative_term(e)) {
            mul_minus(e, ctx);
            return true;
        }
        return e.is(Op::ADD) && negated_sum(e, ctx);
    }

    // (r12) the truth of a difference: a - b isn't 0 exactly when a isn't b - the
    // terms it adds on one side, those it takes off on the other, sums of words
    // both: `while _735 != _740`, `if _9 != _69 + _param3`, `_33 == 10**18` for
    // `not -_33 + 10**18` (zero: that it is 0, `==`); the side of its first term
    // first. Not a sum printed factored, nor one with a big constant (a hash).
    bool difference(Value e, int ctx, bool zero)
    {
        if (!e.is(Op::ADD) || alg::factor_sum(e))
            return false;
        std::span<const Value> terms = e.args();
        std::optional<EvmInt> real;
        if (!terms.empty() && terms[0].is_int()) {
            real = to_real_int(EvmInt(terms[0]));
            terms = terms.subspan(1);
        }
        static const EvmInt big = EvmInt::pow2(128);
        if (real && (*real >= big || *real <= -big))
            return false;
        usize off = real && real->sign() < 0, on = real && real->sign() > 0;
        for (const Value x : terms)
            ++(negative_term(x) ? off : on);
        if (!off || !on)
            return false;
        Wrap w(o, P_CMP, ctx);
        auto side = [&](bool minus, usize n) {
            const int c = n > 1 ? P_ADD : P_CMP + 1;
            bool first = true;
            for (const Value x : terms) {
                if (negative_term(x) != minus)
                    continue;
                if (!first)
                    o.put(" + ");
                first = false;
                if (minus)
                    mul_minus(x, c);
                else
                    exp(x, c, false);
            }
            if (real && real->sign() != 0 && (real->sign() < 0) == minus) {
                if (!first)
                    o.put(" + ");
                print_word(minus ? -*real : *real, c);
            }
        };
        const bool away = !terms.empty() && negative_term(terms[0]);
        side(away, away ? off : on);
        if (zero)
            op_form(" == ");
        else
            o.put(" != ");
        side(!away, away ? on : off);
        return true;
    }

    // ... and of one with a big constant that prints its first term taken away:
    // the two sides compared all the same. Not where every term is taken away,
    // nor a sum that prints as a product.
    bool sides_compared(Value e, int ctx, bool zero)
    {
        if (!e.is(Op::ADD))
            return false;
        std::span<const Value> terms = e.args();
        std::optional<EvmInt> real;
        if (!terms.empty() && terms[0].is_int()) {
            real = to_real_int(EvmInt(terms[0]));
            terms = terms.subspan(1);
        }
        if (terms.empty() || !negative_term(terms[0]))
            return false;
        // (the constant as adds_terms prints it: ` - 5`, any other added)
        const bool taken = real && real->sign() < 0 && *real > -EvmInt::pow2(128);
        if ((!real || taken) && std::all_of(terms.begin(), terms.end(), negative_term))
            return false;
        if (alg::factor_sum(e))
            return false;
        Wrap w(o, P_CMP, ctx);
        const auto side = [&](bool away) {
            bool first = true;
            for (const Value x : terms) {
                if (negative_term(x) != away)
                    continue;
                if (!std::exchange(first, false))
                    o.put(" + ");
                if (away)
                    mul_minus(x, P_ADD);
                else
                    exp(x, P_ADD, false);
            }
            if (real && taken == away) {
                if (!first)
                    o.put(" + ");
                print_word(away ? -*real : real->word(), P_ADD);
            }
        };
        side(true);
        if (zero)
            op_form(" == ");
        else
            o.put(" != ");
        side(false);
        return true;
    }

    // the sum's negative, as python's pretty_adds prints it, when the sum's
    // first term is negative (a zero test of 0 - x: -a - b is nonzero exactly
    // when a + b is) - a big constant (a hash) left as it is
    bool negated_sum(Value e, int ctx)
    {
        std::span<const Value> terms = e.args();
        std::optional<EvmInt> real;
        if (!terms.empty() && terms[0].is_int()) {
            real = to_real_int(EvmInt(terms[0]));
            terms = terms.subspan(1);
        }
        if (!negates(e))
            return false;
        // (r12: a sum whose products share a factor, some of them positive, as the
        // lines that compute with it print it: `_50 * (-_129 + _267 + _268)`)
        if (!std::all_of(terms.begin(), terms.end(), negative_term) && alg::factor_sum(e))
            return false;
        Wrap w(o, P_ADD, ctx);
        bool first = true;
        for (const Value x : terms) {
            if (negative_term(x)) {
                if (!first)
                    o.put(" + ");
                mul_minus(x, P_ADD);
            } else {
                o.put(" - ");
                exp(x, P_ADD + 1, false);
            }
            first = false;
        }
        if (real) {
            const EvmInt r = -*real;
            if (r.sign() > 0) {
                o.put(" + ");
                print_word(r, P_ADD);
            } else if (r.sign() < 0) {
                o.put(" - ");
                print_word(-r, P_ADD + 1);
            }
        }
        return true;
    }

    // ---- the expression ops ----
    void expr(Value e, int ctx, bool rem_bool)
    {
        const Op op = e.op();
        const u32 n = e.size();
        switch (op) {
            case Op::SIZED:
                if (n == 2) {
                    pretty_bytes(e[0], e[1], ctx);
                    return;
                }
                break;
            case Op::DATA:
                // the bytes of its elements one after the other
                o.put("concat(");
                memory_joined(e, {});
                o.put(')');
                return;
            case Op::RANGE:
                if (n == 2) {
                    part(e[0]);
                    o.put(' ');
                    o.col(Col::header, "len");
                    o.put(' ');
                    part(e[1]);
                    return;
                }
                break;
            case Op::SIGNEXTEND:
                if (n == 2) {
                    if (e[0].is_small()) {
                        o.col(Col::gray, std::format("int{}(", 8 * (e[0].small_val() + 1)));
                        pret(e[1]);
                        o.col(Col::gray, ")");
                        return;
                    }
                    o.put("signextend(");
                    pret(e[0]);
                    o.put(", ");
                    pret(e[1]);
                    o.put(')');
                    return;
                }
                break;
            case Op::ARR:
                if (n >= 1) {
                    o.col(Col::gray, "Array(len=");
                    pret(e[0]);
                    o.col(Col::gray, ", data=");
                    std::vector<Out> items;
                    // ("data",) + terms, but the zeroes that pad them to a word
                    // (the ABI's: the text's Array pads its data)
                    std::span<const Value> terms = e.args().subspan(1);
                    if (padding_at_end(terms, e[0]))
                        terms = terms.first(terms.size() - 1);
                    memory_terms(terms, {}, items, e[0]);
                    for (usize i = 0; i < items.size(); ++i) {
                        if (i)
                            o.put(", ");
                        o.append(items[i]);
                    }
                    // (no content, an empty array's: no bytes)
                    if (items.empty())
                        o.put("''");
                    o.col(Col::gray, ")");
                    return;
                }
                break;
            case Op::BLOCKHASH: return call_form("block.hash", e);
            case Op::EXTCODEHASH: return call_form("ext_code.hash", e);
            case Op::EXTCODESIZE: return call_form("ext_code.size", e);
            case Op::BALANCE: return call_form("eth.balance", e);
            case Op::BLOBHASH: return call_form("blobhash", e);
            case Op::EXTCODE_BYTES:
                if (n == 2 && e[1].is(Op::RANGE, 2)) {
                    // the bytes of the code of the account
                    o.put("ext_code(");
                    pret(e[0]);
                    o.put(").data[");
                    part(e[1][0]);
                    o.put(" len ");
                    part(e[1][1]);
                    o.put(']');
                    return;
                }
                break;
            case Op::MAX: return call_form("max", e);
            case Op::MIN: return call_form("min", e);
            case Op::BYTE: return call_form("byte", e);
            case Op::CLZ: return call_form("clz", e);
            case Op::ADDMOD: return call_form("addmod", e);
            case Op::MULMOD: return call_form("mulmod", e);
            case Op::MULHI: return call_form("mulhi", e);
            case Op::MULDIV: return call_form("muldiv", e);
            case Op::TLOAD:
                if (n == 1) {
                    o.col(Col::gray, "transient[");
                    pret(e[0]);
                    o.col(Col::gray, "]");
                    return;
                }
                break;
            case Op::CODE_BYTES:
                if (n == 2) {
                    o.put("code.data[");
                    part(e[0]);
                    o.put(" len ");
                    part(e[1]);
                    o.put(']');
                    return;
                }
                break;
            case Op::SHA3: {
                // of the bytes of its terms one after the other
                std::span<const Value> terms = e.args();
                if (terms.size() == 1 && terms[0].is(Op::DATA))
                    terms = terms[0].args();
                o.put("sha3(");
                std::vector<Out> items;
                memory_terms(terms, {}, items);
                for (usize i = 0; i < items.size(); ++i) {
                    if (i)
                        o.put(", ");
                    o.append(items[i]);
                }
                o.put(')');
                return;
            }
            case Op::CALLDATA_BYTES:
                if (n == 2) {
                    // a param's bytes: p[all]
                    if (e[0].is(Op::ADD, 2) && is_small(e[0][0], 36)) {
                        const ParamWordView pw = param_of(e[0][1]);
                        if (pw.word && e[1].is(Op::CALLDATALOAD, 1) && e[1][0].is(Op::ADD, 2) &&
                            is_small(e[1][0][0], 4) && e[1][0][1] == e[0][1]) {
                            o.col(Col::green, pw.word->name + "[");
                            o.put("all");
                            o.col(Col::green, "]");
                            return;
                        }
                    }
                    array_form("call.data", e[0], e[1]);
                    return;
                }
                break;
            case Op::RETURNDATA_BYTES:
                if (n == 3) {
                    returned_bytes(e[0], [&] { pret(e[1]); }, e[2]);
                    return;
                }
                break;
            case Op::MEM:
                if (n == 1 && e[0].is(Op::RANGE, 2)) {
                    if (object_place(e[0][0], 0, e[0][1]) || object_bytes(e[0]) || object_words(e[0]))
                        return;
                    // (whether more than 20 of them are zero is a question about
                    // the value before them, a bytes4's: `not mem[idx + 4 len 28]`)
                    if (ends_word(e) && (e[0][1].small_val() <= 20 || !rem_bool)) {
                        low_bytes_at(e[0][0], 0, e[0][1].small_val());
                        return;
                    }
                    if (object_data(e[0][0], 0, e[0][1]))
                        return;
                    if (word_start(e[0])) {
                        // (the first bytes of an array's word, as the number they are)
                        Wrap w(o, P_SHIFT, ctx);
                        object_place(e[0][0], 0, Value::small(32));
                        op_form(" >> ");
                        print_int(EvmInt(256 - 8 * e[0][1].small_val()), P_NONE);
                        return;
                    }
                    memory_bytes(e[0]);
                    return;
                }
                break;
            case Op::STORAGE_RANGE:
                if (n == 2) {
                    slot_range(e[0], e[1]);
                    return;
                }
                break;
            case Op::WORDS:
                if (n == 3 && e[0].is_small() && e[1].is_small()) {
                    // words each read as a value of a type: `address[](mem[p len
                    // 32 * n])`, the array they are
                    const i64 bits = e[1].small_val();
                    switch (mem::WordKind(e[0].small_val())) {
                        case mem::WordKind::Low:
                            o.put(bits == 160 ? std::string("address[](") : std::format("uint{}[](", bits));
                            break;
                        case mem::WordKind::Signed: o.put(std::format("int{}[](", bits)); break;
                        case mem::WordKind::High: o.put(std::format("bytes{}[](", bits / 8)); break;
                        case mem::WordKind::Truth: o.put("bool[]("); break;
                        case mem::WordKind::Packed: o.put(std::format("uint{}[](packed ", bits)); break;
                        case mem::WordKind::Same: {
                            // the same number in each word: `repeat(96, n)`
                            // (n the words the bytes hold: no node made here)
                            const Value len = elem_len(e[2]);
                            o.put("repeat(");
                            o.put(std::to_string(bits));
                            o.put(", ");
                            if (len.is_small()) {
                                o.put(std::to_string(len.small_val() / 32));
                            } else if (len.is(Op::MUL, 2) && len[0] == Value::small(32)) {
                                exp(len[1], P_NONE, false);
                            } else {
                                o.put('(');
                                exp(len, P_NONE, false);
                                o.put(") / 32");
                            }
                            o.put(')');
                            return;
                        }
                    }
                    std::vector<Out> items;
                    memory_terms(e[2].is(Op::DATA) ? e[2].args() : std::span<const Value>(&e.args()[2], 1), {}, items);
                    for (usize i = 0; i < items.size(); ++i) {
                        if (i)
                            o.put(", ");
                        o.append(items[i]);
                    }
                    o.put(')');
                    return;
                }
                break;
            case Op::WORDWISE:
                // (its remark, `# word by word`, is the line's: lines.cpp)
                if (n == 3) {
                    exp(e[0], ctx, rem_bool);
                    return;
                }
                break;
            case Op::CALLDATALOAD:
                if (n == 1) {
                    calldataload(e);
                    return;
                }
                break;
            case Op::STORAGE:
                if (n == 3) {
                    if (p.raw_view()) {
                        // python's VM's term, which its prettifier doesn't know
                        pyrepr(e);
                        return;
                    }
                    storage_read(e[0], e[1], e[2], ctx);
                    return;
                }
                break;
            case Op::LENGTH:
                if (n == 1) {
                    bytes_length(e[0], ctx);
                    return;
                }
                break;
            case Op::LOC:
                if (n == 1) {
                    exp(e[0], ctx, false);
                    return;
                }
                break;
            case Op::ST:
                if (n == 3) {
                    st(e[0], e[1], e[2]);
                    return;
                }
                break;
            case Op::SLOT_OF:
                if (n == 1) {
                    // the slot a place of the storage is at (a storage pointer's value)
                    loc(e[0]);
                    o.col(Col::green, ".slot");
                    return;
                }
                break;
            case Op::SALL:
                if (n == 1) {
                    // the bytes of a bytes (or string) of the storage
                    loc(e[0]);
                    o.col(Col::green, "[all]");
                    return;
                }
                break;
            case Op::SV:
            case Op::SI:
            case Op::SL:
            case Op::SBL:
            case Op::SF:
            case Op::SR:
            case Op::SW:
                // (a place alone: only inside ST, SET, SALL, SLOT_OF)
                loc(e);
                return;
            case Op::SAFEMATH:
                if (n >= 2 && e[0].is_small() && e[0].small_val() >= 0) {
                    safemath_call(e);
                    return;
                }
                break;
            case Op::MASK_SHL:
                if (n == 4) {
                    mask_shl(e[0], e[1], e[2], e[3], ctx);
                    return;
                }
                break;
            case Op::MASK:
                if (n == 3) {
                    mask(e[0], e[1], e[2], ctx);
                    return;
                }
                break;
            case Op::BOOL:
                if (n == 1) {
                    bool_case(e[0], ctx);
                    return;
                }
                break;
            case Op::SAR:
                if (n == 2) {
                    // the arithmetic shift (>>′, like the other signed operations)
                    Wrap w(o, P_SHIFT, ctx);
                    exp(e[1], P_SHIFTED, false);
                    op_form(" >>′ ");
                    exp(e[0], P_SHIFT_BY, false);
                    return;
                }
                break;
            case Op::NOT:
                if (n == 1) {
                    // bitwise, as in python: `not` is the logical one (iszero)
                    Wrap w(o, P_UNARY, ctx);
                    o.col(Col::bold, "~");
                    exp(e[0], P_UNARY, false);
                    return;
                }
                break;
            case Op::ADD:
                adds(e, ctx);
                return;
            case Op::MUL:
                if (!truth_product(e, ctx, !rem_bool))
                    mul(e, ctx);
                return;
            case Op::DIV:
                if (n == 2 && is_small(e[1], 1)) {
                    exp(e[0], ctx, false);
                    return;
                }
                arith(op, e, ctx, rem_bool);
                return;
            case Op::EXP:
                if (n == 2) {
                    Wrap w(o, P_POW, ctx);
                    exp(e[0], P_POW + 1, false);
                    o.put("**");
                    exp(e[1], P_POW, false);
                    return;
                }
                break;
            case Op::LAND:
            case Op::LOR: {
                // python's and / or (postprocess.short_circuits): the operand
                // that decides - printed as the value it is where it may be the
                // one given (the last of an and, any of an or), unless only its
                // truth counts
                const bool land = op == Op::LAND;
                const int prec = land ? P_AND : P_OR;
                Wrap w(o, prec, ctx);
                for (u32 i = 0; i < n; ++i) {
                    if (i)
                        op_form(land ? " and " : " or ");
                    exp(e[i], prec, rem_bool || (land && i + 1 < n));
                }
                return;
            }
            case Op::FAND:
            case Op::FOR:
                arith(op == Op::FAND ? Op::AND : Op::OR, e, ctx, true);
                return;
            case Op::ISZERO:
                if (n == 1) {
                    iszero_case(e[0], ctx);
                    return;
                }
                break;
            case Op::XOR:
                if (n == 2)
                    if (const Value x = abs_operand(e); !x.nil()) {
                        call_form_of("abs", x);
                        return;
                    }
                if (n == 2)
                    if (auto sel = as_select(e[0], e[1])) {
                        print_select(*sel, ctx, 0);
                        return;
                    }
                arith(op, e, ctx, rem_bool);
                return;
            case Op::EQ:
                if (n == 2) {
                    // b == c * (a ^ b): the select of a and b is 0
                    if (auto sel = as_select(e[0], e[1])) {
                        select_zero(*sel, ctx, true);
                        return;
                    }
                    if (top_slice_eq(e[0], e[1], ctx, false))
                        return;
                }
                arith(op, e, ctx, rem_bool);
                return;
            case Op::OR:
                // bytes of memory read one by one and put back together
                if (Value at; i64 len = byte_chain(e, at))
                    return mem_read(at, len);
                arith(op, e, ctx, rem_bool);
                return;
            case Op::SUB:
            case Op::SDIV:
            case Op::MOD:
            case Op::SMOD:
            case Op::SHL:
            case Op::SHR:
            case Op::AND:
            case Op::SGE:
            case Op::SLE:
            case Op::SGT:
            case Op::SLT:
            case Op::LT:
            case Op::GT:
            case Op::LE:
            case Op::GE:
                arith(op, e, ctx, rem_bool);
                return;
            default:
                break;
        }
        generic(e);
    }

    // anything else: its op and operands (python's str(exp) of a tuple it can't print)
    void generic(Value e)
    {
        o.put(op_name(e.op()));
        o.put('(');
        for (u32 i = 0; i < e.size(); ++i) {
            if (i)
                o.put(", ");
            pret(e[i]);
        }
        o.put(')');
    }

    // ---- lot 9's storage forms (python pretty_loc, prettify's st, sall) ----

    // a mapping's key hashed as bytes, concat(...), where they are the 32
    // bytes of a word: the word - mem[0], ext_call.return_data[0], a variable
    // - hashed the same
    static Value word_key(Value k) noexcept
    {
        if (!k.is(Op::DATA, 1))
            return k;
        Value w = k[0];
        if (w.is(Op::SIZED, 2) && is_small(w[0], 32)) {
            // (32 bytes of a word: it; fewer bytes, zeroes before them: no word
            // of its own)
            if (!mem::is_bytes(w[1]))
                return w[1];
            w = w[1];
        }
        const bool range = w.is(Op::MEM) || w.is(Op::CALLDATA_BYTES) || w.is(Op::RETURNDATA_BYTES);
        const std::optional<u64> n = range ? mem::width_u64(w) : mem::implicit_width(w).transform([](u32 x) { return u64(x); });
        return n == std::optional<u64>(32) ? w : k;
    }

    // a mapping's key, in its brackets
    void key(Value k)
    {
        // (zero bytes and some of the memory: the low bytes of the word there)
        if (k.is(Op::DATA, 2))
            if (const auto low = low_bytes_after(k[0], k[1]); low && low->zeros == 0) {
                low_bytes_at(low->q, 0, low->n);
                return;
            }
        pret(word_key(k));
    }

    // the words of n slots (python's storage range, stor[slot len n]: its
    // storage of a RANGE); from an element of an array of one slot an
    // element (a bytes' words) on: name[i len n], and up to another of its
    // elements, that one not (none when it is no further): name[i ..< j];
    // from a word of an array's data: name.words[i len n], name.words[i ..< j]
    void slot_range(Value first, Value n)
    {
        if (first.is(Op::SI, 2) || first.is(Op::SW, 2)) {
            loc(first[0]);
            o.col(Col::green, first.is(Op::SW) ? ".words[" : "[");
            part(first[1]);
            if (n.is(Op::SLOTS_TO, 2) && n[0] == first && n[1].is(first.op(), 2) && n[1][0] == first[0]) {
                o.col(Col::header, " ..< ");
                part(n[1][1]);
                o.col(Col::green, "]");
                return;
            }
        } else {
            o.col(Col::green, "stor[");
            part(first);
        }
        o.col(Col::header, " len ");
        part(n);
        o.col(Col::green, "]");
    }

    // python's pretty_loc: a place of the storage - name[key].field_n,
    // name.length, stor[slot]
    void loc(Value l)
    {
        check_stack();
        switch (l.op()) {
            case Op::SV:
                if (l.size() == 1 && l[0].is_name()) {
                    o.col(Col::green, env.name_text(l[0]));
                    return;
                }
                break;
            case Op::SI:
                if (l.size() == 2) {
                    loc(l[0]);
                    o.col(Col::green, "[");
                    key(l[1]);
                    o.col(Col::green, "]");
                    return;
                }
                break;
            case Op::SL:
            case Op::SBL:
                if (l.size() == 1) {
                    loc(l[0]);
                    o.col(Col::green, ".length");
                    return;
                }
                break;
            case Op::SF:
                if (l.size() == 2) {
                    loc(l[0]);
                    o.col(Col::green, ".field_");
                    pret(l[1]);
                    return;
                }
                break;
            case Op::SR:
                if (l.size() == 1) {
                    o.col(Col::green, "stor[");
                    pret(l[0]);
                    o.col(Col::green, "]");
                    return;
                }
                break;
            case Op::SW:
                if (l.size() == 2) {
                    loc(l[0]);
                    o.col(Col::green, ".words[");
                    pret(l[1]);
                    o.col(Col::green, "]");
                    return;
                }
                break;
            default:
                break;
        }
        // (python's str(loc): no place)
        if (l.is_expr())
            generic(l);
        else
            pret(l);
    }

    // python's st: an access of the storage - the place, cast when fewer
    // bits are read than the place has
    void st(Value size, Value l, Value width)
    {
        // (a member of a variable's struct a getter names: its bits, no cast)
        if (const std::string* m = env.member_name(l, size)) {
            loc(l[0]);
            o.col(Col::green, "." + *m);
            return;
        }
        if (size == width || width.is_none() || width.nil()) {
            loc(l);
            return;
        }
        // (address or uint{pret(size)})(text)
        Out name = o.sub();
        if (is_small(size, 160)) {
            name.put("address");
        } else {
            name.put("uint");
            ExpImpl sub(p, name);
            sub.pret(size);
        }
        name.put('(');
        if (o.add_color)
            o.code(Col::gray);
        o.append(name);
        if (o.add_color)
            o.end();
        loc(l);
        o.col(Col::gray, ")");
    }

    // a call of a function of the contract's SafeMath (lot 8): its operands,
    // then the messages it fails with, string literals
    void safemath_call(Value e)
    {
        const SafeMathTable* t = env.safemath();
        const u32 index = u32(std::min<i64>(e[0].small_val(), i64(UINT32_MAX)));
        const bool known = t && index < t->fns.size();
        const u32 operands = known ? t->fns[index].params : std::min<u32>(2, e.size() - 1);
        o.put("SafeMath.");
        o.put(known ? safemath_name(*t, index) : std::format("f{}", index));
        o.put('(');
        for (u32 i = 1; i < e.size(); ++i) {
            if (i > 1)
                o.put(", ");
            if (i <= operands) {
                pret(e[i]);
            } else if (const auto m = error_message_text(e[i])) {
                o.put(*m);
            } else {
                pret(e[i]);
            }
        }
        o.put(')');
    }

    // ("data",) + terms through pretty_memory
    // (lead: the length word an Array's data comes after)
    void memory_terms(std::span<const Value> terms, const MemoryOpts& m, std::vector<Out>& items, Value lead = Value())
    {
        // as a DATA's elements (flattened)
        std::vector<Value> els;
        for (const Value t : terms) {
            if (t.is(Op::DATA) && !has_arr(t))
                flat_elements(t, els);
            else
                els.push_back(t);
        }
        memory_elements(els, m, items, 0, lead);
    }
    // (start: the items of els from that element on, as they are after the
    // elements before it; lead: the length word that comes just before
    // els[0], an Array's - the text it holds is printed as text)
    void memory_elements(std::span<const Value> els, const MemoryOpts& m, std::vector<Out>& items, usize start = 0,
                         Value lead = Value());

    // ---- an ABI encoding's head words (an event's data by its types) ----
    bool abi_words(Value data, std::span<const AbiSlot> slots, std::vector<Out>& items);
    bool head_words(std::span<const Value> els, std::span<const AbiSlot> slots, std::vector<Out>& items);
    bool data_words(Value data, std::vector<Out>& items);
    bool word_value(std::span<const WordPiece> ps, Out& item);
    bool low_bytes(const WordPiece& q);
    static bool byte_source(Value el) noexcept;
    void source_bytes(Value el, u64 from, u64 n);

    void call_form(std::string_view name, Value e)
    {
        o.put(name);
        o.put('(');
        for (u32 i = 0; i < e.size(); ++i) {
            if (i)
                o.put(", ");
            pret(e[i]);
        }
        o.put(')');
    }

    void call_form_of(std::string_view name, Value x)
    {
        o.put(name);
        o.put('(');
        pret(x);
        o.put(')');
    }

    // x + (x >>' 255) ^ x >>' 255: the absolute value of the signed word x
    // (x added its sign, xor'ed with it; -2^255 stays 2^255) - x, or NIL
    // where e isn't that. A sum of several terms is x's own terms, then the
    // sign.
    static Value abs_operand(Value e)
    {
        if (!e.is(Op::XOR, 2))
            return Value();
        for (u32 i = 0; i < 2; ++i) {
            const Value sign = e[i], sum = e[1 - i];
            if (!sign.is(Op::SAR, 2) || !sign[0].is_small() || sign[0].small_val() != 255 || !sum.is(Op::ADD))
                continue;
            const Value x = sign[1];
            const u32 m = sum.size();
            for (u32 k = 0; k < m; ++k) {
                if (sum[k] != sign)
                    continue;
                if (m == 2 ? sum[1 - k] == x : x.is(Op::ADD) && x.size() == m - 1) {
                    bool same = true;
                    for (u32 j = 0; m > 2 && j + 1 < m && same; ++j)
                        same = sum[j < k ? j : j + 1] == x[j];
                    if (same)
                        return x;
                }
                break;
            }
        }
        return Value();
    }

    void mem_read(Value at, i64 len)
    {
        if (object_place(at, 0, Value::small(len)) || object_data(at, 0, Value::small(len)))
            return;
        o.col(Col::header, "mem[");
        if (len != 32) {
            part(at);
            o.col(Col::header, " len ");
            o.put(std::to_string(len));
        } else {
            pret(at);
        }
        o.col(Col::header, "]");
    }

    // an address as a sum: its number, and its other terms
    static i64 address_split(Value a, std::vector<Value>& rest)
    {
        if (a.is_small())
            return a.small_val();
        if (!a.is(Op::ADD))
            return (rest.push_back(a), 0);
        i64 c = 0;
        for (Value t : a.args())
            if (t.is_small())
                c += t.small_val();
            else
                rest.push_back(t);
        return c;
    }

    // n bytes of memory, each read alone, shifted to its place and or'ed
    // together: byte i of n from the top is `(mem[a + i len 1] & 0xff) <<
    // 8 * (n - 1 - i)` (the last one not shifted). That is the number the
    // n bytes at `a` are, mem[a len n], and the same bytes: its length n
    // (2 to 32), a the place of its first byte; 0 where e isn't that.
    static i64 byte_chain(Value e, Value& at)
    {
        const u32 n = e.size();
        if (n < 2 || n > 32)
            return 0;
        std::vector<Value> ats(n);
        std::vector<bool> seen(n, false);
        for (Value t : e.args()) {
            i64 shift = 0;
            if (t.is(Op::MASK_SHL, 4) && t[0].is_small() && t[0].small_val() == 8 && t[1].is_small() &&
                t[1].small_val() == 0 && t[2].is_small()) {
                shift = t[2].small_val();
                t = t[3];
            }
            if (shift < 0 || shift % 8 || shift / 8 >= n || !t.is(Op::MEM, 1) || !t[0].is(Op::RANGE, 2) || !is_small(t[0][1], 1))
                return 0;
            const u32 i = n - 1 - u32(shift / 8);
            if (seen[i])
                return 0;
            seen[i] = true;
            ats[i] = t[0][0];
        }
        std::vector<Value> r0, ri;
        const i64 c0 = address_split(ats[0], r0);
        for (u32 i = 1; i < n; ++i) {
            ri.clear();
            if (address_split(ats[i], ri) != c0 + i64(i) || ri != r0)
                return 0;
        }
        at = ats[0];
        return n;
    }

    // python's array ops (call.data, ext_call.return_data): x[off] or x[off len n]
    void array_form(std::string_view name, Value off, Value len)
    {
        o.put(name);
        o.put('[');
        if (!is_small(len, 32)) {
            part(off);
            o.put(" len ");
            part(len);
        } else {
            pret(off);
        }
        o.put(']');
    }

    // ---- storage, before lot 9's names (python's storage.raw: the access
    // as the slot it is) ----
    void stor_slot(Value slot)
    {
        if (slot.is(Op::LOC, 1))
            slot = slot[0];
        o.col(Col::green, "stor[");
        pret(slot);
        o.col(Col::green, "]");
    }

    // python storage.raw of the length of a bytes (solidity's: the slot's
    // low bit says short or long): (stor[k] & 256 * (not uint1(stor[k])) - 1) / 2
    void bytes_length(Value key, int ctx)
    {
        if (key.is(Op::LOC, 1))
            key = key[0];
        Wrap w(o, P_MUL, ctx);
        o.put('(');
        stor_slot(key);
        op_form(" & ");
        print_int(EvmInt(i64(256)), P_MUL);
        op_form(" * ");
        o.put("(not ");
        o.col(Col::gray, "uint1(");
        stor_slot(key);
        o.col(Col::gray, ")");
        o.put(')');
        o.put(" - ");
        print_int(EvmInt(i64(1)), P_ADD + 1);
        o.put(')');
        op_form(" / ");
        print_int(EvmInt(i64(2)), P_MUL + 1);
    }

    // python raw(size, off, idx): st(size, sr(idx), 256), st(size, sf(sr(idx),
    // off), 256 - off); at an offset computed at runtime mask_shl(size, off,
    // -off, st(256, sr(idx), 256)); a bytes' length mask_shl(size, off, -off,
    // its formula)
    void storage_read(Value size, Value off, Value slot, int ctx)
    {
        if (slot.is(Op::LENGTH, 1)) {
            const Value key = slot[0];
            if (is_small(size, 256) && is_small(off, 0)) {
                bytes_length(key, ctx);
                return;
            }
            if (off.is_small()) {
                mask_shl_v(size, off, Value::small(-off.small_val()), [&](int c) { bytes_length(key, c); }, false, false,
                           ctx);
                return;
            }
            o.put("Mask(");
            pret(size);
            o.put(", ");
            pret(off);
            o.put(", ");
            bytes_length(key, P_NONE);
            o.put(')');
            return;
        }
        if (size.is_small() && off.is_small() && off.small_val() >= 0) {
            const i64 s = size.small_val(), f = off.small_val();
            const i64 width = 256 - f;
            const bool cast = s != width;
            if (cast) {
                o.col(Col::gray, s == 160 ? std::string("address(") : std::format("uint{}(", s));
            }
            stor_slot(slot);
            if (f > 0) {
                o.col(Col::green, ".field_");
                o.put(std::to_string(f));
            }
            if (cast)
                o.col(Col::gray, ")");
            return;
        }
        if (off.is_small()) {
            mask_shl_v(size, off, Value::small(-off.small_val()), [&](int) { stor_slot(slot); }, false, false, ctx);
            return;
        }
        // bits at an offset computed at runtime: Mask(size, off, stor[idx]) >> off
        Wrap w(o, P_SHIFT, ctx);
        mask_v(size, off, [&](int) { stor_slot(slot); }, false, P_SHIFTED);
        op_form(" >> ");
        exp(off, P_SHIFT_BY, false);
    }

    // ---- masks: python's mask_shl and mask cases ----
    // (the value masked: a Value, or a form python made of one - a storage
    // read - printed by a callback val(ctx); wide: it may have more than 256
    // bits (python's may_be_wide); data: it is a DATA)

    // python's ("mask", size, off, val) printed at ctx
    void mask(Value size, Value off, Value val, int ctx)
    {
        mask_v(size, off, [&](int c) { exp(val, c, false); }, alg::may_be_wide(val), ctx);
    }

    template <class F>
    void mask_v(Value size, Value off, F&& val, bool wide, int ctx)
    {
        if (is_small(off, 0)) {
            if (is_small(size, 256) && !wide) {
                val(ctx);
                return;
            }
            if (size.is_small()) {
                const i64 s = size.small_val();
                if (s != 1 && s != 256) {
                    // (the lowest bit of a number isn't a bool: x % 2, below)
                    std::optional<std::string> type_name;
                    if (s == 255)
                        type_name = "uint255";
                    else if (auto t = mask_to_type(s))
                        type_name = std::string(*t);
                    else if (s > 0 && s < 256 && s % 8 == 0)
                        type_name = std::format("uint{}", s);
                    if (type_name) {
                        o.col(Col::gray, *type_name + "(");
                        val(P_NONE);
                        o.col(Col::gray, ")");
                        return;
                    }
                }
            }
        }
        if (size.is_small() && is_small(off, 0) && size.small_val() < 64) {
            // ("mod", val, 2**size)
            Wrap w(o, P_MUL, ctx);
            val(P_MUL);
            op_form(" % ");
            const i64 s = size.small_val();
            print_int(s >= 0 ? EvmInt::pow2(u64(s)) : EvmInt(i64(0)), P_MUL + 1);
            return;
        }
        o.put("Mask(");
        pret(size);
        o.put(", ");
        pret(off);
        o.put(", ");
        val(P_NONE);
        o.put(')');
    }

    // ("div", X, 2**k) with X printed by f at a ctx
    template <class F>
    void div_pow2(F&& x, u64 k, int ctx)
    {
        Wrap w(o, P_MUL, ctx);
        x(P_MUL);
        op_form(" / ");
        print_int(EvmInt::pow2(k), P_MUL + 1);
    }

    void mask_shl(Value size, Value off, Value shl, Value val, int ctx)
    {
        const bool concrete = size.is_small() && off.is_small() && shl.is_small();
        const i64 s = concrete ? size.small_val() : 0, f = concrete ? off.small_val() : 0, h = concrete ? shl.small_val() : 0;
        // a storage access (lot 9's ST) under a mask, shifted right by its
        // offset: its bits from off on
        if (concrete && f > 0 && h == -f && val.is(Op::ST, 3) && val[0].is_small()) {
            const i64 bits = val[0].small_val();
            const i64 top = s + f;
            const bool usual = top == 8 || top == 16 || top == 32 || top == 64 || top == 128 || top == 256;
            // python's other_2: no wider than the mask's top, off 1..8: val / 2**off
            if (f <= 8 && usual && bits <= top) {
                div_pow2([&](int c) { exp(val, c, false); }, u64(f), ctx);
                return;
            }
            // prettify's: of fewer bits than the mask's top - val / 2**off
            // (off < 8), val >> off
            if (bits <= top) {
                if (f < 8) {
                    div_pow2([&](int c) { exp(val, c, false); }, u64(f), ctx);
                    return;
                }
                Wrap w(o, P_SHIFT, ctx);
                exp(val, P_SHIFTED, false);
                op_form(" >> ");
                print_int(EvmInt(f), P_NONE);
                return;
            }
        }
        // ceil32 / floor32 - (r12) twice, four times one (`2 * ceil32(n)`, two
        // buffers of n bytes: one mask moved up, the bits past the word's top
        // out of both)
        if (concrete && f == 5 && h >= 0 && h <= 8 && s + f + h == 256 && (h > 0 || (val.is(Op::ADD, 2) && is_small(val[0], 31)))) {
            const bool up = val.is(Op::ADD, 2) && is_small(val[0], 31);
            const auto rounded = [&] {
                o.put(up ? "ceil32(" : "floor32(");
                pret(up ? val[1] : val);
                o.put(')');
            };
            if (h == 0) {
                rounded();
                return;
            }
            Wrap w(o, P_MUL, ctx);
            print_int(EvmInt::pow2(u64(h)), P_MUL);
            op_form(" * ");
            rounded();
            return;
        }
        // the first bytes of an object's word where they are in it: the word,
        // its other bits cleared (`Mask(32, 224, _5[idx])`, a bytes4)
        if (concrete && f == 0 && s > 0 && s + h == 256 && val.is(Op::MEM, 1) && word_start(val[0]) && 8 * val[0][1].small_val() == s) {
            mask_v(Value::small(s), Value::small(h), [&](int) { object_place(val[0][0], 0, Value::small(32)); }, false, ctx);
            return;
        }
        // as many bits as are read of a member: its cast says them (not
        // address(address(_7.field_256)))
        if (concrete && f == 0 && h == 0 && casts_itself(val, s)) {
            exp(val, ctx, false);
            return;
        }
        // python's other_2: address(caller) is caller...
        if (concrete && s == 160 && f == 0 && h == 0 && val.is_leaf()) {
            switch (val.op()) {
                case Op::CALLER:
                case Op::ORIGIN:
                case Op::ADDRESS:
                case Op::COINBASE:
                    leaf(val);
                    return;
                default:
                    break;
            }
        }
        // the first 4 bytes of the calldata, as msg.sig
        if (concrete && s == 32 && f == 224 && val.is(Op::CALLDATALOAD, 1) && is_small(val[0], 0)) {
            if (h == 0) {
                o.col(Col::green, "call.func_hash");
                return;
            }
            if (h == -224) {
                Wrap w(o, P_SHIFT, ctx);
                o.col(Col::green, "call.func_hash");
                o.put(" >> 224");
                return;
            }
        }
        mask_shl_v(size, off, shl, [&](int c) { exp(val, c, false); }, alg::may_be_wide(val), val.is(Op::DATA), ctx);
    }

    template <class F>
    void mask_shl_v(Value size, Value off, Value shl, F&& val, bool wide, bool data, int ctx)
    {
        const bool concrete = size.is_small() && off.is_small() && shl.is_small();
        const i64 s = concrete ? size.small_val() : 0, f = concrete ? off.small_val() : 0, h = concrete ? shl.small_val() : 0;
        if (concrete && s == 251 && f == 5 && h == 0) {
            o.put("floor32(");
            val(P_NONE);
            o.put(')');
            return;
        }
        // python's other_2: Mask(size, off, e) >> off for off in 1..8 and a
        // usual top: uintN(e) / 2**off
        if (concrete && h == -f && f >= 1 && f <= 8) {
            const i64 top = s + f;
            if (top == 8 || top == 16 || top == 32 || top == 64 || top == 128 || top == 256) {
                div_pow2([&](int c) { mask_v(Value::small(top), Value::small(0), val, wide, c); }, u64(f), ctx);
                return;
            }
        }
        if (concrete) {
            // python A: of a word, the top of the mask its top, a small offset: a division
            if (s + f == 256 && f == -h && f < 8 && !wide) {
                if (f <= 0) {
                    val(ctx);
                    return;
                }
                div_pow2(val, u64(f), ctx);
                return;
            }
            // python B: moved left by its offset (< 8): the bits in place, times 2**shl
            if (f == h && f < 8) {
                const bool keep_mask = s + f != 256 || f != 0 || wide;
                auto inner = [&](int c) {
                    if (keep_mask)
                        mask_v(size, off, val, wide, c);
                    else
                        val(c);
                };
                if (h == 0) {
                    inner(ctx);
                    return;
                }
                if (h <= 8 && h >= -8) {
                    // ("mul", val, 2**shl)
                    if (h < 0) {
                        // (python's float 2**-k: a division, exactly)
                        div_pow2(inner, u64(-h), ctx);
                        return;
                    }
                    Wrap w(o, P_MUL, ctx);
                    inner(P_MUL);
                    op_form(" * ");
                    print_int(EvmInt::pow2(u64(h)), P_MUL + 1);
                    return;
                }
                Wrap w(o, P_SHIFT, ctx);
                inner(P_SHIFTED);
                op_form(h > 0 ? " << " : " >> ");
                print_int(EvmInt(i64(h > 0 ? h : -h)), P_SHIFT_BY);
                return;
            }
            // python D: val >> offset, with the bits above size cut off
            if (f == -h && f >= 8 && f < 256 && s > 0 && s <= 256 - f && !data) {
                auto shifted = [&]() {
                    val(P_SHIFTED);
                    op_form(" >> ");
                    print_int(EvmInt(f), P_NONE);
                };
                if (s + f == 256) {
                    Wrap w(o, P_SHIFT, ctx);
                    shifted();
                    return;
                }
                if (s == 1) {
                    // its lowest bit: not a bool (bool(x) is x != 0)
                    Wrap w(o, P_MUL, ctx);
                    o.put('(');
                    shifted();
                    o.put(')');
                    op_form(" % ");
                    o.put('2');
                    return;
                }
                std::optional<std::string> type_name;
                if (auto t = mask_to_type(s))
                    type_name = std::string(*t);
                else if (s % 8 == 0)
                    type_name = std::format("uint{}", s);
                if (type_name) {
                    o.col(Col::gray, *type_name + "(");
                    shifted();
                    o.col(Col::gray, ")");
                    return;
                }
            }
        }
        // python F: the mask, then the shift
        auto the_mask = [&](int c) { mask_v(size, off, val, wide, c); };
        if (is_small(shl, 0)) {
            the_mask(ctx);
            return;
        }
        const int sign = shift_sign(shl);
        if (sign == 1) {
            if (concrete && s + h == 256 && f == 0) {
                // the bits that the multiplication keeps: ("mul", 2**shl, val)
                mul_pow2(u64(h), val, ctx);
                return;
            }
            if (shl.is_small() && shl.small_val() < 7) {
                mul_pow2(u64(shl.small_val()), the_mask, ctx);
                return;
            }
            Wrap w(o, P_SHIFT, ctx);
            the_mask(P_SHIFTED);
            op_form(" << ");
            exp(shl, P_SHIFT_BY, false);
            return;
        }
        if (sign == -1) {
            if (shl.is_small() && -shl.small_val() <= 8) {
                div_pow2(the_mask, u64(-shl.small_val()), ctx);
                return;
            }
            Wrap w(o, P_SHIFT, ctx);
            the_mask(P_SHIFTED);
            op_form(" >> ");
            negated_amount(shl, P_SHIFT_BY);
            return;
        }
        // a shift that may be one way or the other
        o.put("shift(");
        the_mask(P_NONE);
        o.put(", ");
        pret(shl);
        o.put(')');
    }

    // ("mul", 2**k, X): 2**k * X, or X << k past 2**32
    template <class F>
    void mul_pow2(u64 k, F&& x, int ctx)
    {
        if (k > 32) {
            Wrap w(o, P_SHIFT, ctx);
            x(P_SHIFTED);
            op_form(" << ");
            print_int(EvmInt(i64(k)), P_SHIFT_BY);
            return;
        }
        Wrap w(o, P_MUL, ctx);
        print_int(EvmInt::pow2(k), P_MUL);
        op_form(" * ");
        x(P_MUL + 1);
    }

    // python's shift_sign, structurally: 1 a left shift (a word), -1 a right one
    static int shift_sign(Value shl) noexcept
    {
        if (shl.is_small())
            return shl.small_val() > 0 ? 1 : shl.small_val() < 0 ? -1 : 0;
        if (shl.is(Op::MUL) && shl.size() >= 2 && shl[0].is_small() && shl[0].small_val() < 0)
            return -1;
        if (shl.is(Op::ADD) && shl.size() >= 2 && shl[0].is_small() && shl[0].small_val() < 0) {
            // -k + x: a right shift when every term is minus something
            for (const Value t : shl.args().subspan(1))
                if (!(t.is(Op::MUL) && t.size() >= 2 && t[0].is_small() && t[0].small_val() < 0))
                    return 0;
            return -1;
        }
        // masks, reads of a few bytes: words
        switch (shl.op()) {
            case Op::MASK_SHL:
            case Op::CALLDATALOAD:
            case Op::MEM:
            case Op::STORAGE:
                return 1;
            default:
                return 0;
        }
    }

    // python's minus_op(shl) printed: the amount of a right shift
    void negated_amount(Value shl, int ctx)
    {
        if (shl.is_small()) {
            print_int(EvmInt(-shl.small_val()), ctx);
            return;
        }
        if (shl.is(Op::MUL) && shl.size() >= 2 && shl[0].is_int()) {
            mul_minus(shl, ctx);
            return;
        }
        Wrap w(o, P_UNARY, ctx);
        o.put('-');
        exp(shl, P_UNARY, false);
    }
};

void ExpImpl::memory_elements(std::span<const Value> els, const MemoryOpts& m, std::vector<Out>& items, usize start,
                              Value lead)
{
    // pretty_memory of ("data",) + els: built as a view over the elements
    // (the same as memory() of a DATA of them)
    if (els.empty())
        return;
    // (a DATA node isn't made: memory() reads the elements through flat_elements)
    std::vector<Value> copy(els.begin(), els.end());
    const usize n = copy.size();
    usize idx = start;
    // Text that follows its length word, padded with zeros to a word: the
    // elements from `at` are exactly the words of `len` bytes, the bytes
    // before len text and those after it zeroes (an element of a constant
    // word of text and zeroes, `0x616374696f6e4b6579000...` for `9, 'actionKey'`).
    // Printed as the text and the zeroes that pad it, the same bytes (an
    // Array(len, data) pads its own data at its end).
    struct Str {
        usize end;
        std::string text;
        u64 pad;
    };
    const auto string_at = [&](usize at, u64 len) -> std::optional<Str> {
        if (len == 0 || len > kStringBytesMax)
            return std::nullopt;
        const u64 size = (len + 31) / 32 * 32;
        DataBytes b;
        usize end = at;
        while (end < n && b.size < size) {
            auto c = elem_bytes(copy[end]);
            if (!c)
                return std::nullopt;
            b.add(std::move(*c));
            ++end;
        }
        if (b.size != size || !b.zero_from(len))
            return std::nullopt;
        // (r12: a separator too, '/' or ': ' - its length says it is one)
        auto t = b.text(len, true);
        if (!t)
            return std::nullopt;
        return Str{end, std::move(*t), size - len};
    };
    const bool array_data = lead.is_small() && lead.small_val() > 0;
    const auto put_string = [&](Out& item, Str& r, bool array_end) {
        item.put(r.text);
        items.push_back(std::move(item));
        if (r.pad && !(array_end && r.end == n)) {
            Out zeros = o.sub();
            zeros.col(Col::gray, "Bytes(");
            zeros.put(std::to_string(r.pad));
            zeros.col(Col::gray, ", ");
            zeros.put('0');
            zeros.col(Col::gray, ")");
            items.push_back(std::move(zeros));
        }
    };
    while (idx < n) {
        poll();
        Out item = o.sub();
        if (idx == 0 && start == 0 && array_data)
            if (auto r = string_at(0, u64(lead.small_val()))) {
                put_string(item, *r, !m.pad_text);
                idx = r->end;
                continue;
            }
        // zero bytes, then the bytes of memory that make a word with them, 12
        // and an address's 20: the low bytes of the word there; (r12) of
        // another number, or after words of zeroes, where the data is in words
        // there (16 zeroes and 16 bytes of a packed one are two values)
        if (idx + 1 < n)
            if (const auto low = low_bytes_after(copy[idx], copy[idx + 1]);
                low && ((low->n == 20 && low->zeros == 0) || in_words(copy, start, idx))) {
                if (low->zeros) {
                    Out zeros = o.sub();
                    zeros.put(low->zeros == 32 ? std::string("0") : std::format("Bytes({}, 0)", low->zeros));
                    items.push_back(std::move(zeros));
                }
                ExpImpl sub(p, item);
                sub.low_bytes_at(low->q, 0, low->n);
                items.push_back(std::move(item));
                idx += 2;
                continue;
            }
        if (m.selector && idx == 0) {
            if (const auto sel = selector_int(copy[0])) {
                const u32 s = u32(sel->mod_2exp(32).to_u64().value_or(0));
                // (named when what follows can be its params)
                if (!known_fname(item, env.db(), s, data_width(std::span<const Value>(copy).subspan(1))))
                    item.put(std::format("{:#010x}", s));
                items.push_back(std::move(item));
                idx += 1;
                continue;
            }
        }
        // a word of k constant bytes and of the top bytes of x, then x's
        // low k bytes (mstore(0, sel << 224) then mstore(4, x)): those k
        // bytes, then x - the same bytes, an error's selector and its word
        if (idx + 1 < n)
            if (const auto ov = overlapped(copy[idx], copy[idx + 1])) {
                if (m.selector && idx == 0 && ov->k == 4 && ov->bytes == 32) {
                    const u32 s = u32(ov->top.to_u64().value_or(0));
                    if (!known_fname(item, env.db(), s, data_width(std::span<const Value>(copy).subspan(idx + 1))))
                        item.put(std::format("{:#010x}", s));
                } else {
                    ExpImpl sub(p, item);
                    sub.sized_number(ov->top, ov->k);
                }
                items.push_back(std::move(item));
                Out word = o.sub();
                {
                    ExpImpl sub(p, word);
                    if (ov->bytes < 32)
                        word.col(Col::gray, std::format("Bytes({}, ", ov->bytes));
                    if (ov->bits == 256)
                        sub.exp(ov->x, P_NONE, false);
                    else
                        sub.mask_shl(Value::small(ov->bits), Value::small(0), Value::small(0), ov->x, P_NONE);
                    if (ov->bytes < 32)
                        word.col(Col::gray, ")");
                }
                items.push_back(std::move(word));
                idx += 2;
                continue;
            }
        const Value el = copy[idx];
        const bool first = idx == 0 || (idx == 1 && sized4(copy[0]));
        if (m.abi_text && first && idx == n - 1) {
            if (auto t = arr_text(el)) {
                item.put(*t);
                items.push_back(std::move(item));
                idx += 1;
                continue;
            }
        }
        // past 16 MiB of the bytes of its elements, an element is printed as
        // it is (the asm's PM_BYTES_MAX)
        bool as_element = false;
        if (first && idx + 1 < n) {
            const auto w0 = word_int(el);
            const auto w1 = word_int(copy[idx + 1]);
            if (w0 && *w0 == 32 && w1 && w1->sign() > 0) {
                // size = 32 * ((length + 31) // 32); a length past 2^40 is
                // past any data, its bytes made all the same (as the asm)
                const bool big = w1->bit_length() > 40;
                const u64 length = big ? ~u64(0) : w1->to_u64().value_or(0);
                const u64 size = big ? ~u64(0) : 32 * ((length + 31) / 32);
                DataBytes b;
                usize end = idx + 2;
                while (end < n && b.size < size) {
                    if (b.size >= kTextBytesMax) {
                        as_element = true;
                        break;
                    }
                    auto chunk = elem_bytes(copy[end]);
                    if (!chunk)
                        break;
                    b.add(std::move(*chunk));
                    end += 1;
                }
                if (!as_element && b.size == size && end == n && b.zero_from(length)) {
                    if (auto t = b.text(length)) {
                        if (!m.abi_text)
                            item.put(std::format("Array(len={}, data={})", length, *t));
                        else
                            item.put(*t);
                        items.push_back(std::move(item));
                        idx = end;
                        continue;
                    }
                }
            }
        }
        // a length word, then the text of that length padded to a word
        if (!as_element && idx + 1 < n)
            if (const auto w = word_int(el); w && w->sign() > 0 && w->bit_length() <= 16)
                if (auto r = string_at(idx + 1, w->to_u64().value_or(0))) {
                    {
                        ExpImpl sub(p, item);
                        sub.element(el);
                    }
                    items.push_back(std::move(item));
                    Out text = o.sub();
                    put_string(text, *r, false);
                    idx = r->end;
                    continue;
                }
        // (r12) the last bytes of a data that shows a text before them: its
        // end - a message's `)`, no letter in it - and the zeroes that pad it
        if (!as_element && idx + 1 == n && el.is(Op::SIZED, 2) && el[0].is_small() && el[0].small_val() < 32 &&
            std::any_of(items.begin(), items.end(), [](const Out& x) { return !x.s.empty() && x.s[0] == '\''; }))
            if (const auto c = elem_bytes(el); c && c->zeros == 0) {
                const auto end = std::find_if(c->rest.rbegin(), c->rest.rend(), [](u8 b) { return b != 0; });
                const usize len = usize(c->rest.rend() - end);
                if (len > 0 && len < c->rest.size())
                    if (auto t = pretty_text(std::span<const u8>(c->rest).first(len), true)) {
                        Str r{n, std::move(*t), c->rest.size() - len};
                        put_string(item, r, false);
                        idx = n;
                        continue;
                    }
            }
        if (!as_element) {
            // bytes that are text, as parts of the data (hashed, say): no
            // zero is text, so the first element with one ends the search
            usize end = idx;
            DataBytes b;
            bool zero = false;
            while (end < n) {
                if (b.size >= kTextBytesMax) {
                    as_element = true;
                    break;
                }
                auto c = elem_bytes(copy[end]);
                if (!c)
                    break;
                zero = zero || c->zeros > 0 || std::ranges::find(c->rest, u8(0)) != c->rest.end();
                b.add(std::move(*c));
                ++end;
                if (zero)
                    break;
            }
            if (!as_element && !zero && b.size >= 4) {
                if (auto t = b.text(b.size)) {
                    if (m.abi_text && first && end == n)
                        item.put(std::format("Bytes({}, {})", b.size, *t));
                    else
                        item.put(*t);
                    items.push_back(std::move(item));
                    idx = end;
                    continue;
                }
            }
        }
        // (r12) a word of text and zeroes: past a text, its end, and the bytes
        // that pad it (`'SafeERC20: ERC20 operation did n', 'ot succeed', Bytes(22,
        // 0)`); alone, the number it is
        if (const auto t = text_and_zeros(el)) {
            if (!items.empty() && !items.back().s.empty() && items.back().s[0] == '\'') {
                Str r{idx + 1, t->text, t->zeros};
                put_string(item, r, false);
            } else {
                item.put(t->number());
                items.push_back(std::move(item));
            }
            idx += 1;
            continue;
        }
        {
            ExpImpl sub(p, item);
            sub.element(el);
        }
        if (m.abi_text && first && idx == n - 1)
            raw_text(el, item);
        items.push_back(std::move(item));
        idx += 1;
    }
}

// ---- an ABI encoding's head words -------------------------------------------------------------

namespace {

// The bytes [from, to) of a constant element written to out: an int word,
// SIZED(n, int) of an int that fits, the contract's bytes, the zeroes
// before the word of SIZED(n > 32, word) - false when they aren't known
bool piece_const(const WordPiece& q, u8* out)
{
    const Value e = q.el;
    const Value b = e.is(Op::SIZED, 2) && e[1].is_bytes() ? e[1] : e;
    if (b.is_bytes()) {
        const auto s = b.bytes();
        if (s.size() != q.width)
            return false;
        std::copy(s.begin() + i64(q.from), s.begin() + i64(q.to), out);
        return true;
    }
    if (e.is(Op::SIZED, 2) && !e[1].is_int() && !mem::is_bytes(e[1])) {
        if (q.width <= 32 || q.to > q.width - 32)
            return false;
        std::fill(out, out + (q.to - q.from), u8(0));
        return true;
    }
    const auto eb = elem_bytes(e);
    if (!eb || eb->size() != q.width)
        return false;
    for (u64 j = q.from; j < q.to; ++j)
        out[j - q.from] = j < eb->zeros ? u8(0) : eb->rest[j - eb->zeros];
    return true;
}

// an element the data's items print as text: the contract's bytes, or
// SIZED(n, int) of n bytes, that are text (pretty_bytes, bytes_node)
bool elem_text(Value e)
{
    const Value b = e.is(Op::SIZED, 2) && e[1].is_bytes() ? e[1] : e;
    if (b.is_bytes())
        return pretty_text(b.bytes(), true).has_value();
    if (!e.is(Op::SIZED, 2) || !e[0].is_small() || is_small(e[0], 32) || !e[1].is_int())
        return false;
    const EvmInt v = display_int(EvmInt(e[1]));
    if (!fits_bytes(v, e[0].small_val()))
        return false;
    const auto s = int_sig_bytes(v);
    return i64(s.size()) == e[0].small_val() && pretty_text(s, true).has_value();
}

}  // namespace

// The data as the heads of an ABI encoding of parameters in these slots
// (an event's data, by the types of its inputs that aren't topics): its
// elements one after the other, an ARR one word where its offset is (its
// tail after the heads: exec's), word i parameter i's - the one value it is
// (word_value), the ARR a dynamic one is encoded as. A parameter's name goes
// beside its item: false when the data isn't that many words, a word isn't
// one value, or an ARR isn't where a dynamic parameter's offset is.
bool ExpImpl::abi_words(Value data, std::span<const AbiSlot> slots, std::vector<Out>& items)
{
    std::vector<Value> els;
    if (data.is(Op::DATA)) {
        // (a DATA in it with an ARR counts that ARR's offset from its own
        // start: not these heads)
        for (const Value e : data.args())
            if (e.is(Op::DATA) && has_arr(e))
                return false;
        flat_elements(data, els);
    } else if (!data.is_none() && !data.nil()) {
        els.push_back(data);
    }
    return head_words(els, slots, items);
}

// abi_words of a data's elements
bool ExpImpl::head_words(std::span<const Value> els, std::span<const AbiSlot> slots, std::vector<Out>& items)
{
    struct Part {
        Value el;
        u64 at, width;
        bool text;
    };
    std::vector<Part> parts;
    const u64 size = 32 * u64(slots.size());
    u64 at = 0;
    for (const Value e : els) {
        poll();
        const std::optional<u64> w = e.is(Op::ARR) ? std::optional<u64>(32) : elem_width(e);
        if (!w || *w > size - at)
            return false;
        if (*w)
            parts.push_back({e, at, *w, elem_text(e)});
        at += *w;
    }
    if (at != size)
        return false;
    std::vector<Out> words;
    usize first = 0;  // the first part that ends past the word's start
    for (usize i = 0; i < slots.size(); ++i) {
        poll();
        const u64 lo = 32 * u64(i), hi = lo + 32;
        while (first < parts.size() && parts[first].at + parts[first].width <= lo)
            ++first;
        std::vector<WordPiece> ps;
        for (usize j = first; j < parts.size() && parts[j].at < hi; ++j) {
            const Part& q = parts[j];
            ps.push_back({q.el, q.width, std::max(lo, q.at) - q.at, std::min(hi, q.at + q.width) - q.at, q.text});
        }
        const bool arr = std::ranges::any_of(ps, [](const WordPiece& q) { return q.el.is(Op::ARR); });
        Out item = o.sub();
        if (slots[i] == AbiSlot::dynamic) {
            // its offset's word: an ARR's
            if (!arr || ps.size() != 1)
                return false;
            std::vector<Out> one;
            memory_elements(std::span<const Value>(&ps[0].el, 1), {}, one);
            if (one.size() != 1)
                return false;
            item = std::move(one[0]);
        } else if (arr || !word_value(ps, item)) {
            return false;
        }
        words.push_back(std::move(item));
    }
    for (Out& w : words)
        items.push_back(std::move(w));
    return true;
}

// The data as its words, an item each, when it is cut elsewhere - a piece
// that starts or ends inside a word (zeroes and the low bytes of a value,
// zeroes across words) - and each word is one value (word_value): its
// elements of known widths from its start, to the last word one of them
// ends at (64 words at most), the elements after them (an ARR, a length
// not known...) as they print after them; false otherwise (the data's
// items are then its elements, as python's)
bool ExpImpl::data_words(Value data, std::vector<Out>& items)
{
    constexpr u64 MAX_WORDS = 64;
    std::vector<Value> els;
    if (data.is(Op::DATA))
        flat_elements(data, els);
    else if (!data.is_none() && !data.nil())
        els.push_back(data);
    usize head = 0;  // the elements of whole words at its start
    u64 at = 0, words = 0;
    bool straddles = false, straddled = false, known = true;
    for (usize i = 0; i < els.size(); ++i) {
        const std::optional<u64> w = els[i].is(Op::ARR) ? std::nullopt : elem_width(els[i]);
        if (!w || *w > 32 * MAX_WORDS - at) {
            known = false;
            break;
        }
        straddles = straddles || (*w && (at % 32 || *w % 32));
        at += *w;
        if (at % 32 == 0) {
            head = i + 1;
            words = at / 32;
            straddled = straddles;
        }
    }
    // (bytes known to be no whole number of words are no ABI encoding's:
    // values packed in pieces, not words)
    if (!straddled || (known && at % 32))
        return false;
    std::vector<Out> out;
    const std::vector<AbiSlot> slots(usize(words), AbiSlot::word);
    if (!head_words(std::span<const Value>(els).first(head), slots, out))
        return false;
    memory_elements(els, {}, out, head);
    for (Out& w : out)
        items.push_back(std::move(w));
    return true;
}

// A word of a data (its pieces, in order) as the one value it is: an
// element of 32 bytes as the data's items print it; constant bytes as their
// number (not text, which the items print as text); zeroes, then the low
// bytes of a value (low_bytes) - false for anything else: two values in one
// word, a value's high bytes...
bool ExpImpl::word_value(std::span<const WordPiece> ps, Out& item)
{
    if (ps.size() == 1 && ps[0].from == 0 && ps[0].to == 32 && ps[0].width == 32) {
        std::vector<Out> one;
        memory_elements(std::span<const Value>(&ps[0].el, 1), {}, one);
        if (one.size() != 1)
            return false;
        item = std::move(one[0]);
        return true;
    }
    // the constant bytes, and the one piece that isn't (ps.size(): none)
    u8 w[32] = {};
    usize value = ps.size();
    u64 pos = 0;
    for (usize i = 0; i < ps.size(); ++i) {
        const WordPiece& q = ps[i];
        if (piece_const(q, w + pos)) {
            if (q.text)
                return false;
        } else if (value == ps.size()) {
            value = i;
        } else {
            return false;
        }
        pos += q.to - q.from;
    }
    if (value == ps.size()) {
        // (bytes that start with text: the items print them as text)
        usize run = 0;
        while (run < 32 && w[run])
            ++run;
        if (run && pretty_text(std::span<const u8>(w, run), true))
            return false;
        ExpImpl x(p, item);
        x.print_int(EvmInt::from_be(std::span<const u8>(w, 32)), P_NONE);
        return true;
    }
    // zeroes, then the value to the word's end
    if (value != ps.size() - 1)
        return false;
    const u64 zeros = 32 - (ps[value].to - ps[value].from);
    for (u64 j = 0; j < zeros; ++j)
        if (w[j])
            return false;
    ExpImpl x(p, item);
    return x.low_bytes(ps[value]);
}

// The low bytes of a value that end a word after zeroes (q: the word's
// last piece) as that value: SIZED(n, x) of a word x, x's low bytes - x
// when it has no more (implicit_width), else uintN(x); a byte source's
// (memory, return data, calldata, code) - its word when they're 32 bytes,
// else uintN of them
bool ExpImpl::low_bytes(const WordPiece& q)
{
    const u64 m = q.to - q.from;
    const Value el = q.el;
    if (el.is(Op::SIZED, 2) && !mem::is_bytes(el[1]) && !el[1].is_int()) {
        // x's low n bytes (after n - 32 zeroes when n > 32): its last m
        if (q.to != q.width)
            return false;
        const Value x = el[1];
        const auto iw = mem::implicit_width(x);
        if (m >= 32 || (iw && *iw <= m)) {
            exp(x, P_NONE, false);
            return true;
        }
        mask_v(Value::small(i64(8 * m)), Value::small(0), [&](int c) { exp(x, c, false); }, alg::may_be_wide(x),
               P_NONE);
        return true;
    }
    if (!byte_source(el))
        return false;
    if (el.is(Op::MEM) && q.from < (u64(1) << 32)) {
        // (the low bytes of a member, of a word of memory: its cast)
        if (object_place(el[0][0], i64(q.from), Value::small(i64(m))))
            return true;
        if (past_high_bytes(el[0][0], i64(q.from), i64(m))) {
            low_bytes_at(el[0][0], i64(q.from), i64(m));
            return true;
        }
    }
    if (m == 32) {
        source_bytes(el, q.from, 32);
        return true;
    }
    mask_v(Value::small(i64(8 * m)), Value::small(0), [&](int) { source_bytes(el, q.from, m); }, false, P_NONE);
    return true;
}

// memory, a call's return data, the calldata, the code: bytes of a place
bool ExpImpl::byte_source(Value el) noexcept
{
    switch (el.op()) {
        case Op::MEM: return el.size() == 1 && el[0].is(Op::RANGE, 2);
        case Op::RETURNDATA_BYTES: return el.size() == 3;
        case Op::CALLDATA_BYTES:
        case Op::CODE_BYTES: return el.size() == 2;
        default: return false;
    }
}

// the bytes [from, from + n) of a byte source, as its own form prints them
// (a word of them without its length)
void ExpImpl::source_bytes(Value el, u64 from, u64 n)
{
    const EvmInt len = EvmInt::from_u64(n);
    switch (el.op()) {
        case Op::MEM:
            if (from < (u64(1) << 32) && object_data(el[0][0], i64(from), Value::small(i64(n))))
                return;
            o.col(Col::header, "mem[");
            plus(el[0][0], from, P_NONE);
            if (n != 32) {
                o.col(Col::header, " len ");
                print_int(len, P_NONE);
            }
            o.col(Col::header, "]");
            return;
        case Op::CODE_BYTES:
            o.put("code.data[");
            plus(el[0], from, P_NONE);
            o.put(" len ");
            print_int(len, P_NONE);
            o.put(']');
            return;
        default: {
            if (el.op() == Op::RETURNDATA_BYTES) {
                returned_bytes(el[0], [&] { plus(el[1], from, P_NONE); }, Value::small(i64(n)));
                return;
            }
            o.put("call.data[");
            plus(el[0], from, P_NONE);
            if (n != 32) {
                o.put(" len ");
                print_int(len, P_NONE);
            }
            o.put(']');
            return;
        }
    }
}

// ---- Printer's entries ---------------------------------------------------------------------

void Printer::exp(Value e, int ctx, bool rem_bool)
{
    ExpImpl x(*this);
    x.exp(e, ctx, rem_bool);
}

bool Printer::names(Value e) { return ExpImpl(*this).names(e); }

std::optional<Choice> as_choice(Value e, const SafeMathTable* t) { return ExpImpl::choice(e, t); }

void Printer::memory(Value e, const MemoryOpts& m, std::vector<Out>& items)
{
    ExpImpl x(*this);
    x.memory(e, m, items);
}

void Printer::memory_elements(std::span<const Value> els, const MemoryOpts& m, std::vector<Out>& items)
{
    ExpImpl x(*this);
    std::vector<Value> flat;
    for (const Value e : els) {
        if (e.is(Op::DATA) && !has_arr(e))
            flat_elements(e, flat);
        else
            flat.push_back(e);
    }
    x.memory_elements(flat, m, items);
}

void Printer::integer(const EvmInt& v, int ctx)
{
    ExpImpl x(*this);
    x.print_int(v, ctx);
}

void Printer::bytes_of_width(Value val, i64 n)
{
    ExpImpl x(*this);
    x.bytes_of_width(val, n);
}

bool Printer::memory_object(Value at, Value len)
{
    ExpImpl x(*this);
    return x.object_place(at, 0, len);
}

void Printer::memory_bytes(Value range)
{
    ExpImpl x(*this);
    x.memory_bytes(range);
}

bool Printer::memory_words(Value range)
{
    ExpImpl x(*this);
    return x.object_words(range) || x.object_data(range[0], 0, range[1]);
}

bool Printer::text_word(Value val, i64 len)
{
    if (len <= 0 || len > 32 || !word_int(val))
        return false;
    ExpImpl x(*this);
    const Value els[] = {val};
    std::vector<Out> items;
    MemoryOpts m;
    m.pad_text = true;
    x.memory_elements(els, m, items, 0, Value::small(len));
    // (the text first, a quoted string: else it was no text)
    if (items.empty() || items[0].s.empty() || items[0].s[0] != '\'')
        return false;
    for (usize i = 0; i < items.size(); ++i) {
        if (i)
            o_.put(", ");
        o_.append(items[i]);
    }
    return true;
}

void Printer::memory_joined(Value e, const MemoryOpts& m)
{
    std::vector<Out> items;
    memory(e, m, items);
    for (usize i = 0; i < items.size(); ++i) {
        if (i)
            o_.put(", ");
        o_.append(items[i]);
    }
}
void Printer::slot_range(Value first, Value n)
{
    ExpImpl(*this, o_).slot_range(first, n);
}

bool Printer::abi_words(Value data, std::span<const AbiSlot> slots, std::vector<Out>& items)
{
    ExpImpl x(*this);
    return x.abi_words(data, slots, items);
}

bool Printer::data_words(Value data, std::vector<Out>& items)
{
    ExpImpl x(*this);
    return x.data_words(data, items);
}

void Printer::negated(Value e, int ctx)
{
    ExpImpl x(*this);
    // python: prettify(is_zero(e), rem_bool=True)
    const ExpImpl::SB s = x.simplify_bool(e);
    if (s.neg)
        x.exp(s.v, ctx, true);
    else
        x.is_zero(s.v, ctx, true);
}

bool prints_select(Value e, const SafeMathTable* t)
{
    return e.is(Op::XOR, 2) && (ExpImpl::select_of(e[0], e[1], t) || !ExpImpl::abs_operand(e).nil());
}

}  // namespace pan::output::detail
