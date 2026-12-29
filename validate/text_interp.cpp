// The interpreter of the decompiled text (text_interp.hpp).
#include "validate/text_interp.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace validate::text
{
namespace
{
constexpr std::uint32_t error_selector = 0x08c379a0;  // Error(string)
constexpr std::uint32_t panic_selector = 0x4e487b71;  // Panic(uint256)

/// The end of a call, thrown from wherever it happens (a revert in a
/// SafeMath function inside an expression...).
struct Halt
{
    End end;
};

/// A construct the text doesn't say precisely enough to run.
struct Unsup
{
    Unsupported why;
};

Word mask_of(unsigned bits) noexcept
{
    return bits >= 256 ? ~Word{0} : (Word{1} << bits) - 1;
}

/// The number of up to 32 bytes, big-endian.
Word from_be(BytesView b) noexcept
{
    std::uint8_t buf[32] = {};
    const std::size_t n = std::min<std::size_t>(b.size(), 32);
    std::memcpy(buf + 32 - n, b.data() + (b.size() - n), n);
    return intx::be::load<Word>(buf);
}

void put_word(Bytes& out, const Word& w)
{
    const auto b = to_bytes(w);
    out.insert(out.end(), b.begin(), b.end());
}

/// The n bytes of a number: its low n bytes, zeroes above its word.
void put_low(Bytes& out, const Word& w, std::size_t n)
{
    const auto b = to_bytes(w);
    if (n > 32)
    {
        out.insert(out.end(), n - 32, 0);
        out.insert(out.end(), b.begin(), b.end());
    }
    else
        out.insert(out.end(), b.end() - static_cast<std::ptrdiff_t>(n), b.end());
}

/// The last n bytes of b, zeroes before when it's shorter.
void put_last(Bytes& out, BytesView b, std::size_t n)
{
    if (b.size() >= n)
        out.insert(out.end(), b.end() - static_cast<std::ptrdiff_t>(n), b.end());
    else
    {
        out.insert(out.end(), n - b.size(), 0);
        out.insert(out.end(), b.begin(), b.end());
    }
}

void put_selector(Bytes& out, std::uint32_t sel)
{
    out.push_back(static_cast<std::uint8_t>(sel >> 24));
    out.push_back(static_cast<std::uint8_t>(sel >> 16));
    out.push_back(static_cast<std::uint8_t>(sel >> 8));
    out.push_back(static_cast<std::uint8_t>(sel));
}

/// A string ABI-encoded: its offset, its length, its bytes padded to words.
void put_abi_string(Bytes& out, BytesView s)
{
    put_word(out, Word{32});
    put_word(out, Word{s.size()});
    out.insert(out.end(), s.begin(), s.end());
    out.insert(out.end(), (32 - s.size() % 32) % 32, 0);
}

constexpr Word sign_bit = Word{1} << 255;

bool slt(const Word& a, const Word& b) noexcept
{
    return (a ^ sign_bit) < (b ^ sign_bit);
}

Word sar(const Word& x, const Word& shift) noexcept
{
    const bool neg = (x & sign_bit) != 0;
    if (shift >= 256)
        return neg ? ~Word{0} : Word{0};
    const auto s = static_cast<unsigned>(shift);
    if (!neg)
        return x >> s;
    return ~((~x) >> s);
}

Word signextend(const Word& b, const Word& x) noexcept
{
    if (b >= 31)
        return x;
    const auto bit = static_cast<unsigned>(b) * 8 + 7;
    const Word m = mask_of(bit + 1);
    return ((x >> bit) & 1) != 0 ? (x | ~m) : (x & m);
}

/// A word of the bits of a cast: the low `bits` sign-extended.
Word cast_int(const Word& x, unsigned bits) noexcept
{
    if (bits >= 256 || bits == 0)
        return x;
    const Word m = mask_of(bits);
    return ((x >> (bits - 1)) & 1) != 0 ? (x | ~m) : (x & m);
}

/// A word read as a value of a type (Op::words' aux).
Word read_as(const Word& w, unsigned how) noexcept
{
    const unsigned bits = how % 512;
    switch (how / 512)
    {
    case 0: return w & mask_of(bits);
    case 1: return cast_int(w, bits);
    case 2: return w & ~mask_of(256 - bits);
    default: return w != 0 ? Word{1} : Word{0};
    }
}

/// A word as a size in bytes the memory or the data can hold (else the
/// limit of the EVM: out of gas).
std::size_t size_of(const Word& n, std::uint64_t limit)
{
    if (n > Word{limit})
        throw Halt{End::exhausted("a size beyond the memory limit")};
    return static_cast<std::size_t>(n);
}

bool is_value(const SType& t) noexcept
{
    return t.kind == SType::value;
}

/// The bits a loc of type t is, read whole: a value's, else a word.
unsigned value_width(const Program& p, std::uint32_t t) noexcept
{
    return t != none && is_value(p.types[t]) ? p.types[t].width : 256;
}

/// The bits an element of type t takes in an array (a packed value's).
unsigned elem_width(const Program& p, std::uint32_t t) noexcept
{
    if (t == none)
        return 256;
    const auto& st = p.types[t];
    if (is_value(st) && st.width < 256 && st.width >= 8 && 256 % st.width == 0)
        return st.width;
    return 256;
}

/// The slots an element of type t takes in an array (a struct's).
unsigned stride_of(const Program& p, std::uint32_t t) noexcept
{
    if (t == none)
        return 1;
    const auto& st = p.types[t];
    return st.kind == SType::struct_ && st.width > 1 ? st.width : 1;
}

/// The place of a storage access: its slot, its bits, its type.
struct Loc
{
    Word slot;
    unsigned bit = 0;
    unsigned width = 256;
    std::uint32_t type = none;
    bool bytes_length = false;  // the length of a bytes: computed from its slot
};
}  // namespace

std::string_view to_string(Unsupported u) noexcept
{
    switch (u)
    {
    case Unsupported::msize: return "msize";
    case Unsupported::aborted: return "decompilation aborted";
    case Unsupported::unparsed: return "a line the parser couldn't read";
    case Unsupported::member: return "a member of a struct param (names unknown)";
    case Unsupported::mask_range: return "Mask of a size or offset out of range";
    case Unsupported::wide_number: return "bytes of more than 32 used as a number";
    case Unsupported::data_size: return "a memory write of data of another size";
    case Unsupported::unset_variable: return "a variable read before it is set";
    case Unsupported::storage_path: return "a storage place its type can't place";
    case Unsupported::param_path: return "a param place its type can't place";
    case Unsupported::recursion: return "internal functions nested too deep";
    case Unsupported::results: return "a function without the results it is used for";
    case Unsupported::no_function: return "no function for the selector, no fallback";
    case Unsupported::lvalue: return "an assignment to something that can't be set";
    case Unsupported::depth: return "blocks or expressions nested too deep";
    case Unsupported::bytes_encoding: return "a storage bytes of an invalid encoding";
    case Unsupported::other: return "other";
    case Unsupported::count: break;
    }
    return "?";
}

/// One call, run.
class Run
{
public:
    Run(Interpreter& in, Session& s)
      : in_(in), P(*in.program_), s_(s), lim_(in.limits_), ctx_(s.context())
    {}

    End call(const Function* fn);

private:
    enum class Ctl : std::uint8_t
    {
        next,
        continue_,
        break_,
        leave,
    };
    struct Flow
    {
        Ctl kind = Ctl::next;
        std::uint16_t label = 0;
    };

    struct Frame
    {
        const Function* fn = nullptr;
        std::vector<Word> vars;
        std::vector<std::uint8_t> set;  // 0: not yet; 1: to a word; 2: to a call's bytes (data)
        std::vector<std::pair<std::uint32_t, Bytes>> data;
        std::vector<Word> args;  // an internal function's params
    };

    struct SmFrame
    {
        const SafeMathDef* def = nullptr;
        Word values[2];
        std::span<const ExprId> messages;
    };

    /// Counts a step (or ends the call: its budget is spent).
    void step()
    {
        if (++steps_ > lim_.steps)
            throw Halt{End::exhausted("the steps' limit")};
    }

    /// A level of nesting (blocks, expressions, bytes): the C++ stack, as a
    /// count of the levels and as their bytes below the call's entry - the
    /// frames of a build with sanitizers are many times a release's, and
    /// the count alone would let a hostile text overflow the stack first.
    struct Deeper
    {
        explicit Deeper(Run& r) : r_(r)
        {
            const auto sp = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
            if (++r_.depth_ > r_.lim_.depth || (sp < r_.stack_base_ && r_.stack_base_ - sp > r_.lim_.stack))
                throw Unsup{Unsupported::depth};
        }
        ~Deeper() { --r_.depth_; }
        Run& r_;
    };

    const Expr& ex(ExprId e) const { return P.exprs[e]; }
    ExprId kid(ExprId e, unsigned i) const { return P.kids[P.exprs[e].kids + i]; }

    // values
    Word eval(ExprId e);
    Word eval_binary(const Expr& x, ExprId e);
    Word var(std::uint32_t id);
    const Bytes& var_data(std::uint32_t id);
    void set_data(std::uint32_t id, const Bytes& b);
    Word number_of_bytes(ExprId e);

    // bytes
    bool sized(ExprId e) const;
    ExprId resolve(ExprId e) const;
    void elem(ExprId e, Bytes& out);
    void data(std::span<const ExprId> list, Bytes& out);
    Bytes abi_data(std::span<const ExprId> list);
    Bytes revert_data(const Stmt& s);

    // memory, calldata, return data, code
    Bytes mem_read(const Word& at, const Word& n);
    void mem_write(const Word& at, BytesView b);
    static void copy_out(BytesView src, const Word& at, std::size_t n, Bytes& out);

    // the storage and the params
    bool storage_path(ExprId e) const;
    bool param_path(ExprId e) const;
    bool memory_path(ExprId e) const;
    struct MemRange {
        Word at, len;
    };
    std::optional<MemRange> mem_range(ExprId e);
    struct MemPlace
    {
        Word at;             // a word of memory
        unsigned bit = 0;    // its bits from this one on
        unsigned width = 256;
    };
    MemPlace mem_place(ExprId e);
    Word object(ExprId e);
    void mem_store(const MemPlace& l, const Word& value, unsigned bits);
    Loc loc(ExprId e);
    Word read(const Loc& l);
    void write(const Loc& l, const Word& value, unsigned bits);
    struct Place
    {
        std::uint32_t pos = 0;
        const PType* type = nullptr;
        const Interpreter::IdTree* names = nullptr;  // its components' names (the database's)
    };
    Place param_place(ExprId e);
    Word param_value(ExprId e);
    const std::vector<Interpreter::IdTree>* names_of_params();

    // statements
    Flow block(const std::vector<StmtId>& b);
    Flow exec(StmtId id);
    void assign(ExprId lhs, const Word& value);
    void assign_memory(const Stmt& s);
    Word first_slot(ExprId range);
    Word element_slot(ExprId element);
    Word slot_count(ExprId range);
    void assign_word_by_word(const Stmt& s);
    void assign_storage_range(const Stmt& s);
    void assign_bytes(const Stmt& s);
    void call_stmt(const Stmt& s);
    void create_stmt(const Stmt& s);
    void precompiled(const Stmt& s);
    void internal_call(const Stmt& s);
    Word safemath(ExprId e);
    Frame& frame() { return frames_.back(); }

    Interpreter& in_;
    const Program& P;
    Session& s_;
    const InterpLimits& lim_;
    const CallContext& ctx_;
    std::uint64_t steps_ = 0;
    std::uint32_t depth_ = 0;
    std::uintptr_t stack_base_ = 0;  // the stack at the call's entry (Deeper)
    std::vector<Frame> frames_;
    std::vector<SmFrame> sm_;
    std::vector<Word> leave_;
    Bytes mem_;
    Bytes ret_;
    Word last_success_ = 0;
    Word create_address_ = 0;
    const std::vector<Interpreter::IdTree>* names_ = nullptr;
    bool names_asked_ = false;
};

// --- values ------------------------------------------------------------------------------

Word Run::var(std::uint32_t id)
{
    Frame& f = frame();
    if (id >= f.vars.size() || f.set[id] != 1)
        throw Unsup{Unsupported::unset_variable};
    return f.vars[id];
}

const Bytes& Run::var_data(std::uint32_t id)
{
    Frame& f = frame();
    if (id < f.set.size() && f.set[id] == 2)
        for (const auto& [v, b] : f.data)
            if (v == id)
                return b;
    throw Unsup{Unsupported::unset_variable};
}

void Run::set_data(std::uint32_t id, const Bytes& b)
{
    Frame& f = frame();
    if (id >= f.vars.size())
        throw Unsup{Unsupported::lvalue};
    f.set[id] = 2;
    for (auto& [v, old] : f.data)
        if (v == id)
        {
            old = b;
            return;
        }
    f.data.emplace_back(id, b);
}

Word Run::number_of_bytes(ExprId e)
{
    Bytes b;
    elem(e, b);
    if (b.size() > 32)
        throw Unsup{Unsupported::wide_number};
    return from_be(b);
}

Word Run::eval(ExprId e)
{
    step();
    const Deeper d(*this);
    const Expr& x = ex(e);
    switch (x.op)
    {
    case Op::num: return P.nums[x.aux];
    case Op::big:
    {
        // modulo 2**256: its low 32 bytes
        const Bytes& b = P.strs[x.aux];
        return from_be(BytesView(b).subspan(b.size() > 32 ? b.size() - 32 : 0));
    }
    case Op::str: return number_of_bytes(e);
    case Op::var: return var(x.aux);
    case Op::param:
    case Op::member:
        return param_value(e);
    case Op::stor_var:
    case Op::stor_raw:
        return read(loc(e));
    case Op::field:
    case Op::index:
    case Op::length:
        if (memory_path(e))
        {
            const MemPlace l = mem_place(e);
            return (from_be(mem_read(l.at, Word{32})) >> l.bit) & mask_of(l.width);
        }
        if (x.op != Op::field && param_path(e))
            return param_value(e);
        return read(loc(e));
    case Op::slot:
    {
        // the slot of a place, from its first bit on (a storage pointer's value)
        const Loc l = loc(kid(e, 0));
        if (l.bit != 0 || l.bytes_length)
            throw Unsup{Unsupported::storage_path};
        return l.slot;
    }
    case Op::all: return number_of_bytes(e);
    case Op::selector: return Word{x.aux};
    case Op::sm_param:
        if (sm_.empty())
            throw Unsup{Unsupported::other};
        if (x.aux < sm_.back().def->words)
            return sm_.back().values[x.aux];
        return number_of_bytes(e);
    case Op::caller: return ctx_.caller;
    case Op::origin: return ctx_.origin;
    case Op::gas_price: return ctx_.gas_price;
    case Op::call_value: return ctx_.value;
    case Op::func_hash: return load_word(ctx_.calldata, 0) & (mask_of(32) << 224);
    case Op::calldata_size: return Word{ctx_.calldata.size()};
    case Op::return_data_size: return Word{ret_.size()};
    case Op::this_address: return s_.address();
    case Op::gas: return s_.gas();  // (a read of its own: the Session's gas left there)
    case Op::chain_id: return s_.block().chain_id;
    case Op::msize: throw Unsup{Unsupported::msize};
    case Op::number: return s_.block().number;
    case Op::timestamp: return s_.block().timestamp;
    case Op::coinbase: return s_.block().coinbase;
    case Op::difficulty: return s_.block().prevrandao;
    case Op::gas_limit: return s_.block().gas_limit;
    case Op::base_fee: return s_.block().base_fee;
    case Op::blob_base_fee: return s_.block().blob_base_fee;
    case Op::call_success: return last_success_;
    case Op::create_address: return create_address_;
    case Op::neg: return Word{0} - eval(kid(e, 0));
    case Op::bit_not: return ~eval(kid(e, 0));
    case Op::not_: return eval(kid(e, 0)) == 0 ? Word{1} : Word{0};
    case Op::land:
    {
        const Word a = eval(kid(e, 0));
        return a == 0 ? a : eval(kid(e, 1));
    }
    case Op::lor:
    {
        const Word a = eval(kid(e, 0));
        return a != 0 ? a : eval(kid(e, 1));
    }
    case Op::select: return eval(kid(e, 0)) != 0 ? eval(kid(e, 1)) : eval(kid(e, 2));
    case Op::to_bool: return eval(kid(e, 0)) != 0 ? Word{1} : Word{0};
    case Op::cast_uint: return eval(kid(e, 0)) & mask_of(x.aux);
    case Op::cast_int: return cast_int(eval(kid(e, 0)), x.aux);
    case Op::mask:
    {
        const Word size = eval(kid(e, 0));
        const Word off = eval(kid(e, 1));
        const Word v = eval(kid(e, 2));
        if (size > 256 || off > 256)
            throw Unsup{Unsupported::mask_range};
        const auto sz = static_cast<unsigned>(size);
        const auto of = static_cast<unsigned>(off);
        return of >= 256 ? Word{0} : v & (mask_of(sz) << of);
    }
    case Op::ceil32: return (eval(kid(e, 0)) + 31) & ~Word{31};
    case Op::floor32: return eval(kid(e, 0)) & ~Word{31};
    case Op::min:
    case Op::max:
    {
        Word r = eval(kid(e, 0));
        for (unsigned i = 1; i < x.n; ++i)
        {
            const Word v = eval(kid(e, i));
            r = x.op == Op::min ? std::min(r, v) : std::max(r, v);
        }
        return r;
    }
    case Op::abs:
    {
        const Word v = eval(kid(e, 0));
        const Word s = sar(v, Word{255});
        return (v + s) ^ s;
    }
    case Op::byte:
    {
        const Word i = eval(kid(e, 0));
        const Word v = eval(kid(e, 1));
        return i >= 32 ? Word{0} : (v >> (248 - 8 * static_cast<unsigned>(i))) & 0xff;
    }
    case Op::clz:
    {
        const Word v = eval(kid(e, 0));
        return v == 0 ? Word{256} : Word{intx::clz(v)};
    }
    case Op::signextend:
    {
        const Word b = eval(kid(e, 0));
        return signextend(b, eval(kid(e, 1)));
    }
    case Op::shift:
    {
        // shift(x, n): x << n when n is positive as a signed number, x >> -n else
        const Word v = eval(kid(e, 0));
        const Word n = eval(kid(e, 1));
        return (n & sign_bit) == 0 ? v << n : v >> (Word{0} - n);
    }
    case Op::addmod:
    {
        const Word a = eval(kid(e, 0)), b = eval(kid(e, 1)), m = eval(kid(e, 2));
        return m == 0 ? Word{0} : intx::addmod(a, b, m);
    }
    case Op::mulmod:
    {
        const Word a = eval(kid(e, 0)), b = eval(kid(e, 1)), m = eval(kid(e, 2));
        return m == 0 ? Word{0} : intx::mulmod(a, b, m);
    }
    case Op::mulhi:
    {
        const Word a = eval(kid(e, 0)), b = eval(kid(e, 1));
        return static_cast<Word>(intx::umul(a, b) >> 256);
    }
    case Op::muldiv:
    {
        const Word a = eval(kid(e, 0)), b = eval(kid(e, 1)), m = eval(kid(e, 2));
        return m == 0 ? Word{0} : static_cast<Word>(intx::udivrem(intx::umul(a, b), m).quot);
    }
    case Op::sha3:
    {
        Bytes b;
        data(std::span<const ExprId>(P.kids.data() + x.kids, x.n), b);
        return keccak256(b);
    }
    case Op::concat:
    case Op::bytes:
    case Op::words:
    case Op::repeat:
    case Op::mem_range:
    case Op::stor_range:
    case Op::call_data:
    case Op::return_data:
    case Op::return_data_all:
    case Op::var_data:
    case Op::mem_words:
    case Op::code_data:
    case Op::ext_code_copy:
        return number_of_bytes(e);
    case Op::balance: return s_.balance(to_address(eval(kid(e, 0))));
    case Op::ext_code_size: return s_.code_size(to_address(eval(kid(e, 0))));
    case Op::ext_code_hash: return s_.code_hash(to_address(eval(kid(e, 0))));
    case Op::block_hash: return s_.block_hash(eval(kid(e, 0)));
    case Op::blob_hash: return s_.blob_hash(eval(kid(e, 0)));
    case Op::safemath: return safemath(e);
    case Op::mem: return from_be(mem_read(eval(kid(e, 0)), Word{32}));
    case Op::cd: return load_word(ctx_.calldata, eval(kid(e, 0)));
    case Op::transient: return s_.tload(eval(kid(e, 0)));
    case Op::array:
    case Op::panic:
    case Op::ext_code:
    case Op::range:
    case Op::range_to:
    case Op::select_if:
    case Op::callee_sig:
    case Op::callee_mem:
    case Op::data_words:
        throw Unsup{Unsupported::other};
    default:
        return eval_binary(x, e);
    }
}

Word Run::eval_binary(const Expr& x, ExprId e)
{
    const Word a = eval(kid(e, 0));
    const Word b = eval(kid(e, 1));
    switch (x.op)
    {
    case Op::add:
    case Op::sadd: return a + b;
    case Op::sub: return a - b;
    case Op::mul:
    case Op::smul: return a * b;
    case Op::div: return b == 0 ? Word{0} : a / b;
    case Op::mod: return b == 0 ? Word{0} : a % b;
    case Op::sdiv: return b == 0 ? Word{0} : intx::sdivrem(a, b).quot;
    case Op::smod: return b == 0 ? Word{0} : intx::sdivrem(a, b).rem;
    case Op::pow: return intx::exp(a, b);
    case Op::shl: return a << b;
    case Op::shr: return a >> b;
    case Op::sar: return sar(a, b);
    case Op::bit_and: return a & b;
    case Op::bit_or: return a | b;
    case Op::bit_xor: return a ^ b;
    case Op::eq: return a == b ? Word{1} : Word{0};
    case Op::ne: return a != b ? Word{1} : Word{0};
    case Op::lt: return a < b ? Word{1} : Word{0};
    case Op::gt: return a > b ? Word{1} : Word{0};
    case Op::le: return a <= b ? Word{1} : Word{0};
    case Op::ge: return a >= b ? Word{1} : Word{0};
    case Op::slt: return slt(a, b) ? Word{1} : Word{0};
    case Op::sgt: return slt(b, a) ? Word{1} : Word{0};
    case Op::sle: return !slt(b, a) ? Word{1} : Word{0};
    case Op::sge: return !slt(a, b) ? Word{1} : Word{0};
    default: throw Unsup{Unsupported::other};
    }
}

// --- bytes --------------------------------------------------------------------------------

ExprId Run::resolve(ExprId e) const
{
    // errorMessage: the message the SafeMath function is called with
    const Expr& x = ex(e);
    if (x.op == Op::sm_param && !sm_.empty() && x.aux >= sm_.back().def->words)
    {
        const auto i = x.aux - sm_.back().def->words;
        if (i < sm_.back().messages.size())
            return sm_.back().messages[i];
    }
    return e;
}

bool Run::sized(ExprId e) const
{
    switch (ex(resolve(e)).op)
    {
    case Op::str:
    case Op::big:
    case Op::bytes:
    case Op::words:
    case Op::repeat:
    case Op::mem_range:
    case Op::stor_range:
    case Op::call_data:
    case Op::return_data:
    case Op::return_data_all:
    case Op::var_data:
    case Op::mem_words:
    case Op::code_data:
    case Op::ext_code_copy:
    case Op::concat:
    case Op::array:
    case Op::selector:
    case Op::panic:
    case Op::all:
        return true;
    default:
        return false;
    }
}

void Run::copy_out(BytesView src, const Word& at, std::size_t n, Bytes& out)
{
    // n bytes of src from at, zeroes past its end
    const std::size_t start = out.size();
    out.resize(start + n, 0);
    if (at < Word{src.size()})
    {
        const auto a = static_cast<std::size_t>(at);
        const std::size_t k = std::min(n, src.size() - a);
        if (k) std::memcpy(out.data() + start, src.data() + a, k);  // (no memcpy of 0 bytes from/to null)
    }
}

void Run::elem(ExprId e0, Bytes& out)
{
    step();
    const Deeper d(*this);  // (Bytes( in Bytes(...: the C++ stack)
    const ExprId e = resolve(e0);
    const Expr& x = ex(e);
    switch (x.op)
    {
    case Op::str:
    case Op::big:
    {
        const Bytes& b = P.strs[x.aux];
        out.insert(out.end(), b.begin(), b.end());
        return;
    }
    case Op::selector: put_selector(out, x.aux); return;
    case Op::panic:
        put_selector(out, panic_selector);
        put_word(out, eval(kid(e, 0)));
        return;
    case Op::bytes:
    {
        const auto n = size_of(eval(kid(e, 0)), lim_.memory);
        const ExprId v = kid(e, 1);
        Bytes vb;
        if (sized(v))
            elem(v, vb);
        else
            put_word(vb, eval(v));
        put_last(out, vb, n);
        return;
    }
    case Op::words:
    {
        // each word of the data, read as a value of a type
        Bytes b;
        data(std::span<const ExprId>(P.kids.data() + x.kids, x.n), b);
        if (b.size() % 32)
            throw Unsup{Unsupported::other};
        // (packed: as many values as words, 256 / bits of them in each of the first)
        const bool packed = x.aux / 512 == 4;
        const unsigned bits = x.aux % 512;
        if (packed && (bits == 0 || bits > 128))
            throw Unsup{Unsupported::other};
        for (std::size_t i = 0; i < b.size(); i += 32)
        {
            step();
            if (packed)
            {
                const std::size_t k = i / 32, per = 256 / bits;
                put_word(out, (from_be(BytesView(b).subspan(32 * (k / per), 32)) >> (bits * (k % per))) & mask_of(bits));
                continue;
            }
            put_word(out, read_as(from_be(BytesView(b).subspan(i, 32)), x.aux));
        }
        return;
    }
    case Op::repeat:
    {
        const Word v = eval(kid(e, 0));
        const auto n = size_of(eval(kid(e, 1)), lim_.memory / 32);
        for (std::size_t i = 0; i < n; ++i)
        {
            step();
            put_word(out, v);
        }
        return;
    }
    case Op::mem_range:
    case Op::mem_words:
    {
        const auto r = *mem_range(e);
        const Bytes b = mem_read(r.at, r.len);
        out.insert(out.end(), b.begin(), b.end());
        return;
    }
    case Op::stor_range:
    {
        // the words of the slots from slot on, n of them
        const Word slot = first_slot(e);
        const auto n = size_of(slot_count(e), lim_.memory / 32);
        for (std::size_t i = 0; i < n; ++i)
        {
            step();
            const auto b = to_bytes(s_.sload(slot + Word{i}));
            out.insert(out.end(), b.begin(), b.end());
        }
        return;
    }
    case Op::call_data:
    {
        const Word at = eval(kid(e, 0));
        copy_out(ctx_.calldata, at, size_of(eval(kid(e, 1)), lim_.memory), out);
        return;
    }
    case Op::return_data:
    {
        const Word at = eval(kid(e, 0));
        copy_out(ret_, at, size_of(eval(kid(e, 1)), lim_.memory), out);
        return;
    }
    case Op::return_data_all: out.insert(out.end(), ret_.begin(), ret_.end()); return;
    case Op::var_data:
    {
        if (const auto r = mem_range(e))
        {
            const Bytes b = mem_read(r->at, r->len);
            out.insert(out.end(), b.begin(), b.end());
            return;
        }
        const Word at = eval(kid(e, 0));
        copy_out(var_data(x.aux), at, size_of(eval(kid(e, 1)), lim_.memory), out);
        return;
    }
    case Op::code_data:
    {
        const Word at = eval(kid(e, 0));
        copy_out(s_.code(), at, size_of(eval(kid(e, 1)), lim_.memory), out);
        return;
    }
    case Op::ext_code_copy:
    {
        const Bytes code = s_.code_of(to_address(eval(kid(e, 0))));
        const Word at = eval(kid(e, 1));
        copy_out(code, at, size_of(eval(kid(e, 2)), lim_.memory), out);
        return;
    }
    case Op::concat:
    case Op::array:
        data(std::span<const ExprId>(&e, 1), out);
        return;
    case Op::all:
    {
        const ExprId base = kid(e, 0);
        if (const auto r = mem_range(e))
        {
            const Bytes b = mem_read(r->at, r->len);
            out.insert(out.end(), b.begin(), b.end());
            return;
        }
        if (param_path(base))
        {
            // p[all]: the p.length bytes after the length
            const Word p = param_value(base);
            const Word len = load_word(ctx_.calldata, p + 4);
            copy_out(ctx_.calldata, p + 36, size_of(len, lim_.memory), out);
            return;
        }
        // a bytes of the storage: its length's bytes, in its slot (short)
        // or from keccak(slot) (long)
        const Loc l = loc(base);
        if (l.type == none || P.types[l.type].kind != SType::bytes)
            throw Unsup{Unsupported::storage_path};
        const Word w = s_.sload(l.slot);
        if ((w & 1) == 0)
        {
            const auto len = static_cast<std::size_t>((w & 0xff) >> 1);
            if (len > 31)
                throw Unsup{Unsupported::bytes_encoding};
            const auto b = to_bytes(w);
            out.insert(out.end(), b.begin(), b.begin() + static_cast<std::ptrdiff_t>(len));
            return;
        }
        if ((w >> 1) < 32)
            throw Unsup{Unsupported::bytes_encoding};
        const auto len = size_of(w >> 1, lim_.memory);
        const auto slot = keccak256(to_bytes(l.slot));
        for (std::size_t i = 0; i * 32 < len; ++i)
        {
            const auto b = to_bytes(s_.sload(slot + Word{i}));
            out.insert(out.end(), b.begin(), b.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(32, len - i * 32)));
        }
        return;
    }
    default:
        put_word(out, eval(e));
        return;
    }
}

void Run::data(std::span<const ExprId> list, Bytes& out)
{
    // the elements one after the other - an Array(len=l, data=...) ABI-
    // encoded: its offset there, its length and its data (padded to a word)
    // after all of them (runtrace.evb's)
    step();
    const Deeper d(*this);  // (concat( in concat(, Array( in Array(: the C++ stack)
    Bytes heads;
    std::vector<std::size_t> offsets;
    std::vector<Bytes> tails;
    for (const ExprId e0 : list)
    {
        const ExprId e = resolve(e0);
        if (ex(e).op == Op::array && list.size() > 0)
        {
            offsets.push_back(heads.size());
            heads.resize(heads.size() + 32, 0);
            Bytes tail;
            put_word(tail, eval(kid(e, 0)));
            const Expr& x = ex(e);
            if (x.n > 1)
                data(std::span<const ExprId>(P.kids.data() + x.kids + 1, x.n - 1u), tail);
            tail.resize(32 + (tail.size() - 32 + 31) / 32 * 32, 0);
            tails.push_back(std::move(tail));
        }
        else if (ex(e).op == Op::concat)
        {
            const Expr& x = ex(e);
            data(std::span<const ExprId>(P.kids.data() + x.kids, x.n), heads);
        }
        else
            elem(e, heads);
    }
    std::size_t pos = heads.size();
    for (std::size_t i = 0; i < offsets.size(); ++i)
    {
        const auto w = to_bytes(Word{pos});
        std::memcpy(heads.data() + offsets[i], w.data(), 32);
        pos += tails[i].size();
    }
    out.insert(out.end(), heads.begin(), heads.end());
    for (const auto& t : tails)
        out.insert(out.end(), t.begin(), t.end());
}

Bytes Run::abi_data(std::span<const ExprId> list)
{
    // the data of a return, a revert, a constant: a string that is all of
    // it (after a 4-byte selector) is ABI-encoded
    Bytes out;
    std::size_t first = 0;
    if (!list.empty())
    {
        const Expr& x = ex(resolve(list[0]));
        if (x.op == Op::selector || (x.op == Op::bytes && ex(kid(resolve(list[0]), 0)).op == Op::num
                                        && P.nums[ex(kid(resolve(list[0]), 0)).aux] == 4))
            first = 1;
    }
    if (list.size() == first + 1 && ex(resolve(list[first])).op == Op::str)
    {
        if (first == 1)
            elem(list[0], out);
        put_abi_string(out, P.strs[ex(resolve(list[first])).aux]);
        return out;
    }
    data(list, out);
    return out;
}

Bytes Run::revert_data(const Stmt& s)
{
    if (s.list.empty())
        return {};
    if (s.aux == 1 || (s.list.size() == 1 && ex(resolve(s.list[0])).op == Op::str))
    {
        // revert with 'text': Error(string) of it
        Bytes out;
        put_selector(out, error_selector);
        put_abi_string(out, P.strs[ex(resolve(s.list[0])).aux]);
        return out;
    }
    return abi_data(s.list);
}

// --- memory ------------------------------------------------------------------------------------

Bytes Run::mem_read(const Word& at, const Word& n)
{
    if (n == 0)
        return {};
    if (at >= Word{1} << 32 || n >= Word{1} << 32 || at + n > Word{lim_.memory})
        throw Halt{End::exhausted("memory")};
    const auto a = static_cast<std::size_t>(at);
    const auto len = static_cast<std::size_t>(n);
    Bytes out(len, 0);
    if (a < mem_.size())
        std::memcpy(out.data(), mem_.data() + a, std::min(len, mem_.size() - a));
    return out;
}

void Run::mem_write(const Word& at, BytesView b)
{
    if (b.empty())
        return;
    if (at >= Word{1} << 32 || at + Word{b.size()} > Word{lim_.memory})
        throw Halt{End::exhausted("memory")};
    const auto a = static_cast<std::size_t>(at);
    if (mem_.size() < a + b.size())
        mem_.resize((a + b.size() + 31) / 32 * 32, 0);
    std::memcpy(mem_.data() + a, b.data(), b.size());
}

// --- the storage and the params -------------------------------------------------------------------

bool Run::storage_path(ExprId e) const
{
    for (;;)
    {
        const Expr& x = ex(e);
        switch (x.op)
        {
        case Op::stor_var:
        case Op::stor_raw:
            return true;
        case Op::index:
        case Op::length:
        case Op::field:
        case Op::data_words:
        case Op::all:
            e = kid(e, 0);
            continue;
        default:
            return false;
        }
    }
}

/// A place of memory named from the word that says where its object is: a
/// local variable, an internal function's param, a word of memory (mem[a], or
/// such a place itself), the constant of mem128.
bool Run::memory_path(ExprId e) const
{
    for (;;)
    {
        const Expr& x = ex(e);
        switch (x.op)
        {
        case Op::var:
        case Op::mem:
        case Op::memory_at:
            return true;
        case Op::param:
            return !frames_.empty() && frames_.back().fn->kind == Function::internal;
        case Op::index:
        case Op::length:
        case Op::field:
        case Op::all:
            e = kid(e, 0);
            continue;
        default:
            return false;
        }
    }
}

/// Where the object a path starts from is.
Word Run::object(ExprId e)
{
    return ex(e).op == Op::memory_at ? P.nums[ex(e).aux] : eval(e);
}

/// The range of memory e is: mem[a len n]; x[all], the x.length bytes after
/// the length; x[a len n], n words of an array from its a-th on. Nothing for
/// another - the bytes a variable holds, a param's.
std::optional<Run::MemRange> Run::mem_range(ExprId e)
{
    const Expr& x = ex(e);
    const auto words = [&](const Word& base, ExprId from, ExprId n) {
        const Word at = base + 32 + 32 * eval(from);
        return MemRange{at, 32 * eval(n)};
    };
    switch (x.op)
    {
    case Op::mem_range:
    {
        const Word at = eval(kid(e, 0));
        return MemRange{at, eval(kid(e, 1))};
    }
    case Op::mem_words: return words(object(kid(e, 0)), kid(e, 1), kid(e, 2));
    case Op::var_data:
        if (x.aux >= frame().set.size() || frame().set[x.aux] != 1)
            return std::nullopt;
        return words(var(x.aux), kid(e, 0), kid(e, 1));
    case Op::all:
    {
        if (!memory_path(kid(e, 0)))
            return std::nullopt;
        const Word at = object(kid(e, 0));
        return MemRange{at + 32, from_be(mem_read(at, Word{32}))};
    }
    default: return std::nullopt;
    }
}

Run::MemPlace Run::mem_place(ExprId e)
{
    step();
    const Expr& x = ex(e);
    const Word base = object(kid(e, 0));
    switch (x.op)
    {
    case Op::length: return {base};
    case Op::index: return {base + 32 * eval(kid(e, 1)) + 32};
    case Op::field: return {base + Word{32} * (x.aux / 256), x.aux % 256, 256 - x.aux % 256};
    default: throw Unsup{Unsupported::other};
    }
}

/// The low `bits` bits of a value set at a place of memory, its other bits kept.
void Run::mem_store(const MemPlace& l, const Word& value, unsigned bits)
{
    Word w = value;
    if (l.bit != 0 || bits < 256)
    {
        const Word m = mask_of(std::min(bits, l.width)) << l.bit;
        w = (from_be(mem_read(l.at, Word{32})) & ~m) | ((value << l.bit) & m);
    }
    mem_write(l.at, to_bytes(w));
}

bool Run::param_path(ExprId e) const
{
    for (;;)
    {
        const Expr& x = ex(e);
        switch (x.op)
        {
        case Op::param:
            return true;
        case Op::index:
        case Op::length:
        case Op::member:
        case Op::all:
            e = kid(e, 0);
            continue;
        default:
            return false;
        }
    }
}

Loc Run::loc(ExprId e)
{
    step();
    const Expr& x = ex(e);
    switch (x.op)
    {
    case Op::stor_var:
    {
        const auto& d = P.storage[x.aux];
        return {d.slot, d.offset, value_width(P, d.type), d.type, false};
    }
    case Op::stor_raw:
        return {eval(kid(e, 0)), 0, 256, none, false};
    case Op::field:
    {
        // .field_N: from the bit N on - the slot N / 256 after
        // the place - of the type of the member there, when its struct has one
        const Loc l = loc(kid(e, 0));
        const unsigned bit = x.aux % 256;
        std::uint32_t type = none;
        if (l.type != none && l.bit == 0 && bit == 0)
            for (const auto& [slot, t] : P.types[l.type].members)
                if (slot == x.aux / 256)
                    type = t;
        return {l.slot + Word{x.aux / 256}, bit, 256 - bit, type, false};
    }
    case Op::length:
    {
        const Loc l = loc(kid(e, 0));
        // (at a slot no variable is at, stor[_3].length: a string's or a bytes', decoded - a list's there is the word, stor[_3])
        if (l.type == none && l.bit == 0 && !l.bytes_length)
            return {l.slot, 0, 256, none, true};
        if (l.type == none)
            throw Unsup{Unsupported::storage_path};
        const auto k = P.types[l.type].kind;
        if (k == SType::array)
            return {l.slot, 0, 256, none, false};
        if (k == SType::bytes)
            return {l.slot, 0, 256, none, true};
        throw Unsup{Unsupported::storage_path};
    }
    case Op::data_words:
    {
        // the data of an array, a struct, as the slots they are: from the first on
        const Loc l = loc(kid(e, 0));
        if (l.bit != 0 || l.bytes_length)
            throw Unsup{Unsupported::storage_path};
        // (of a slot no variable is at, stor[_3].words[i]: the data of the array or the string there)
        if (l.type == none)
            return {keccak256(to_bytes(l.slot)), 0, 256, none, false};
        const auto k = P.types[l.type].kind;
        if (k != SType::array && k != SType::fixed && k != SType::struct_)
            throw Unsup{Unsupported::storage_path};
        return {k == SType::array ? keccak256(to_bytes(l.slot)) : l.slot, 0, 256, none, false};
    }
    case Op::index:
    {
        const Loc l = loc(kid(e, 0));
        const ExprId key = kid(e, 1);
        if (l.bytes_length)
            throw Unsup{Unsupported::storage_path};
        if (ex(kid(e, 0)).op == Op::data_words)
            return {l.slot + eval(key), 0, 256, none, false};
        if (l.type == none)
        {
            // a place of no type indexed (stor[s][key], .field_N[key]): the
            // element of a mapping there hashed key first - a storage
            // pointer's mapping (storage.hpp's SI)
            Bytes in;
            if (sized(key))
                elem(key, in);
            else
                put_word(in, eval(key));
            put_word(in, l.slot);
            return {keccak256(in), 0, 256, none, false};
        }
        const SType& t = P.types[l.type];
        switch (t.kind)
        {
        case SType::mapping:
        {
            // keccak(key . slot) - slot . key for a `mapping (slot first)`;
            // a key of bytes is hashed as its bytes
            Bytes kb;
            if (sized(key))
                elem(key, kb);
            else
                put_word(kb, eval(key));
            Bytes in;
            if (t.slot_first)
            {
                put_word(in, l.slot);
                in.insert(in.end(), kb.begin(), kb.end());
            }
            else
            {
                in = std::move(kb);
                put_word(in, l.slot);
            }
            return {keccak256(in), 0, value_width(P, t.elem), t.elem, false};
        }
        case SType::array:
        case SType::fixed:
        {
            const Word start = t.kind == SType::array ? keccak256(to_bytes(l.slot)) : l.slot;
            const Word i = eval(key);
            const unsigned w = elem_width(P, t.elem);
            if (w < 256)
            {
                // packed: 256 / w in a slot, from its lowest bits
                const unsigned per = 256 / w;
                return {start + i / per, w * static_cast<unsigned>(i % per), w, t.elem, false};
            }
            return {start + i * Word{stride_of(P, t.elem)}, 0, value_width(P, t.elem), t.elem, false};
        }
        case SType::bytes:
            return {keccak256(to_bytes(l.slot)) + eval(key), 0, 256, none, false};
        default:
            throw Unsup{Unsupported::storage_path};
        }
    }
    default:
        throw Unsup{Unsupported::storage_path};
    }
}

Word Run::read(const Loc& l)
{
    const Word w = s_.sload(l.slot);
    if (l.bytes_length)
    {
        // the length of a bytes: its slot halved - the low byte of a short
        // one (its lowest bit 0), all of a long one
        return (w & 1) == 0 ? (w & 0xff) >> 1 : w >> 1;
    }
    return (w >> l.bit) & mask_of(l.width);
}

void Run::write(const Loc& l, const Word& value, unsigned bits)
{
    if (l.bytes_length)
        throw Unsup{Unsupported::lvalue};
    if (l.bit == 0 && bits >= 256)
    {
        s_.sstore(l.slot, value);
        return;
    }
    const Word m = mask_of(bits) << l.bit;
    const Word old = s_.sload(l.slot);
    s_.sstore(l.slot, (old & ~m) | ((value << l.bit) & m));
}

const std::vector<Interpreter::IdTree>* Run::names_of_params()
{
    if (!names_asked_)
    {
        names_asked_ = true;
        const Function* fn = frames_.empty() ? nullptr : frames_.front().fn;
        if (fn != nullptr && fn->kind == Function::regular)
            names_ = in_.id_trees(static_cast<std::uint32_t>(fn - P.functions.data()));
    }
    return names_;
}

Run::Place Run::param_place(ExprId e)
{
    // the calldata offset of a static place of a param: the param, an
    // element of a static array, a member of a static tuple (by the names
    // of the signature database)
    const Expr& x = ex(e);
    const Function* fn = frame().fn;
    switch (x.op)
    {
    case Op::param:
    {
        if (fn->kind == Function::internal || x.aux >= fn->params.size())
            throw Unsup{Unsupported::param_path};
        const Param& p = fn->params[x.aux];
        const auto* names = names_of_params();
        const Interpreter::IdTree* tree = names != nullptr && x.aux < names->size() ? &(*names)[x.aux] : nullptr;
        return {p.position, &p.type, tree};
    }
    case Op::index:
    {
        const Place b = param_place(kid(e, 0));
        const PType* t = b.type;
        if (!t->is_array || t->dynamic || t->count == 0 || t->components.empty())
            throw Unsup{Unsupported::param_path};
        const Word k = eval(kid(e, 1));
        if (k >= Word{t->count})
            throw Unsup{Unsupported::param_path};
        // (the names of an array's elements: its own, the element's fields)
        return {b.pos + 32 * static_cast<std::uint32_t>(k) * t->elem_words, &t->components[0], b.names};
    }
    case Op::member:
    {
        const Place b = param_place(kid(e, 0));
        const PType* t = b.type;
        if (b.names == nullptr || t->dynamic || t->is_array || b.names->components.size() != t->components.size())
            throw Unsup{Unsupported::member};
        std::uint32_t pos = b.pos;
        for (std::size_t i = 0; i < t->components.size(); ++i)
        {
            if (b.names->components[i].name == x.aux)
                return {pos, &t->components[i], &b.names->components[i]};
            pos += 32 * t->components[i].words;
        }
        throw Unsup{Unsupported::member};
    }
    default:
        throw Unsup{Unsupported::param_path};
    }
}

Word Run::param_value(ExprId e)
{
    const Expr& x = ex(e);
    Frame& f = frame();
    if (x.op == Op::param && f.fn->kind == Function::internal)
    {
        if (x.aux >= f.args.size())
            throw Unsup{Unsupported::param_path};
        return f.args[x.aux];
    }
    switch (x.op)
    {
    case Op::length:
    {
        // p.length: the word of calldata at 4 + p
        const ExprId base = kid(e, 0);
        const Place b = param_place(base);
        if (!b.type->has_length)
            throw Unsup{Unsupported::param_path};
        return load_word(ctx_.calldata, load_word(ctx_.calldata, Word{b.pos}) + 4);
    }
    case Op::index:
    {
        const ExprId base = kid(e, 0);
        const Place b = param_place(base);
        if (b.type->is_array && b.type->dynamic)
        {
            // an element of a dynamic array of words: at p + 36 + 32 k
            if (b.type->elem_words != 1 || b.type->elem_dynamic)
                throw Unsup{Unsupported::param_path};
            const Word p = load_word(ctx_.calldata, Word{b.pos});
            return load_word(ctx_.calldata, p + 36 + 32 * eval(kid(e, 1)));
        }
        return load_word(ctx_.calldata, Word{param_place(e).pos});
    }
    default:
        return load_word(ctx_.calldata, Word{param_place(e).pos});
    }
}

// --- statements ---------------------------------------------------------------------------------------

void Run::assign(ExprId lhs, const Word& value)
{
    if (in_.trace_)
        in_.trace_(0, &value);
    const Expr& x = ex(lhs);
    switch (x.op)
    {
    case Op::var:
    {
        Frame& f = frame();
        if (x.aux >= f.vars.size())
            throw Unsup{Unsupported::lvalue};
        f.vars[x.aux] = value;
        f.set[x.aux] = 1;
        return;
    }
    case Op::mem:
    {
        const auto b = to_bytes(value);
        mem_write(eval(kid(lhs, 0)), b);
        return;
    }
    case Op::transient:
        s_.tstore(eval(kid(lhs, 0)), value);
        return;
    case Op::cast_uint:
        // uint8(x.field_8) = v: its low bits only
        if (storage_path(kid(lhs, 0)))
        {
            const Loc l = loc(kid(lhs, 0));
            write(l, value, std::min<unsigned>(x.aux, 256));
            return;
        }
        if (memory_path(kid(lhs, 0)))
        {
            mem_store(mem_place(kid(lhs, 0)), value, x.aux);
            return;
        }
        throw Unsup{Unsupported::lvalue};
    default:
        if (memory_path(lhs) && x.op != Op::all)
        {
            const MemPlace l = mem_place(lhs);
            mem_store(l, value, l.width);
            return;
        }
        if (storage_path(lhs) && x.op != Op::all)
        {
            const Loc l = loc(lhs);
            write(l, value, l.width);
            return;
        }
        throw Unsup{Unsupported::lvalue};
    }
}

void Run::assign_memory(const Stmt& s)
{
    const Expr& x = ex(s.a);
    if (x.op != Op::mem && x.op != Op::mem_range && x.op != Op::mem_words && x.op != Op::var_data)
    {
        // x[k] = data, x.field_256 = data: the 32 bytes of its word
        Bytes b;
        if (s.list.size() == 1 && !sized(s.list[0]))
            return assign(s.a, eval(s.list[0]));
        const bool cast = x.op == Op::cast_uint;
        const MemPlace l = mem_place(cast ? kid(s.a, 0) : s.a);
        const unsigned bits = cast ? x.aux : l.width;
        data(s.list, b);
        if (8 * b.size() != bits)
            throw Unsup{Unsupported::data_size};
        return mem_store(l, from_be(b), bits);
    }
    const auto to = x.op == Op::mem ? std::optional(MemRange{eval(kid(s.a, 0)), Word{32}}) : mem_range(s.a);
    if (!to)
        throw Unsup{Unsupported::lvalue};
    const Word at = to->at;
    const auto len = size_of(to->len, lim_.memory);
    Bytes b;
    if (s.list.size() == 1 && !sized(s.list[0]))
    {
        // a number: its low n bytes
        put_low(b, eval(s.list[0]), len);
    }
    else
    {
        data(s.list, b);
        if (b.size() != len)
            throw Unsup{Unsupported::data_size};
    }
    mem_write(at, b);
}

// where a stor_range starts: its slot; the slot of an element of an array of
// one slot an element (name[i len n], name[i ..< j])
Word Run::first_slot(ExprId range)
{
    return ex(range).aux == 0 ? eval(kid(range, 0)) : element_slot(kid(range, 0));
}

// how many slots a stor_range has: those said; those from its first up to
// the slot of its end, none when it is no further (both words mod 2^256)
Word Run::slot_count(ExprId range)
{
    if (ex(range).aux != 2)
        return eval(kid(range, 1));
    const Word from = element_slot(kid(range, 0)), to = element_slot(kid(range, 1));
    return from < to ? to - from : Word{0};
}

Word Run::element_slot(ExprId first)
{
    if (ex(kid(first, 0)).op == Op::data_words)
        return loc(first).slot;
    const Loc base = loc(kid(first, 0));
    if (base.type == none)
        throw Unsup{Unsupported::storage_path};
    const SType& t = P.types[base.type];
    const bool one = t.kind == SType::bytes || ((t.kind == SType::array || t.kind == SType::fixed) &&
                                                elem_width(P, t.elem) == 256 && stride_of(P, t.elem) == 1);
    const Loc l = loc(first);
    if (!one || l.bit != 0 || l.bytes_length)
        throw Unsup{Unsupported::storage_path};
    return l.slot;
}

// mem[d len n] = mem[p len n]  # word by word: each word read - as a value of a
// type where the range is in address[](...) - once those before it are written;
// from the last one down where the remark says so. The last word of n bytes
// that are no whole number of them: its first bytes alone written. An object's
// bytes, x[all], an array's words, x[a len n], are the range they are. Of
// call.data[p len n], of a call's return data: each word at its own offset, p + 32 k
// mod 2^256 - the range's bytes unless one of these sums wraps.
void Run::assign_word_by_word(const Stmt& s)
{
    const auto target = mem_range(s.a);
    if (!target)
        throw Unsup{Unsupported::lvalue};
    const Word to = target->at;
    const auto n = size_of(target->len, lim_.memory);
    std::vector<unsigned> how;  // the outermost first
    ExprId v = s.list.at(0);
    for (; ex(v).op == Op::words && ex(v).n == 1; v = kid(v, 0))
        how.push_back(ex(v).aux);
    // (both ranges as they are before the copy)
    const Op source = ex(v).op;
    const auto memory = mem_range(v);
    if (!memory && source != Op::call_data && source != Op::return_data && source != Op::var_data)
        throw Unsup{Unsupported::other};
    const Word from = memory ? memory->at : eval(kid(v, 0));
    if (size_of(memory ? memory->len : eval(kid(v, 1)), lim_.memory) != n || (n % 32 != 0 && (s.aux == 2 || !how.empty())))
        throw Unsup{Unsupported::data_size};
    const std::size_t words = (n + 31) / 32;
    for (std::size_t i = 0; i < words; ++i)
    {
        step();
        const std::size_t k = 32 * (s.aux == 2 ? words - 1 - i : i);
        Word w = memory                    ? from_be(mem_read(from + k, Word{32}))
                 : source == Op::call_data ? load_word(ctx_.calldata, from + k)
                                           : load_word(source == Op::return_data ? ret_ : var_data(ex(v).aux), from + k);
        for (std::size_t h = how.size(); h-- > 0;)
            w = read_as(w, how[h]);
        const auto b = to_bytes(w);
        mem_write(to + k, BytesView(b.data(), std::min<std::size_t>(32, n - k)));
    }
}

// stor[slot len n] = data: the n slots from slot on set to the words of its
// 32 n bytes (all made first); a number: its low 32 n bytes
/// name[all] = 'abc': the value of a bytes or a string of the storage, of 1 to
/// 31 bytes: its slot's word, them and twice as many
void Run::assign_bytes(const Stmt& s)
{
    const ExprId base = kid(s.a, 0);
    if (!storage_path(base))
        throw Unsup{Unsupported::lvalue};
    const Loc l = loc(base);
    if (l.type == none || P.types[l.type].kind != SType::bytes)
        throw Unsup{Unsupported::storage_path};
    Bytes b;
    data(std::span<const ExprId>(&s.b, 1), b);
    if (b.empty() || b.size() > 31)
        throw Unsup{Unsupported::bytes_encoding};
    const auto twice = static_cast<std::uint8_t>(2 * b.size());
    b.resize(32, 0);
    b[31] = twice;
    s_.sstore(l.slot, load_word(b, Word{0}));
}

void Run::assign_storage_range(const Stmt& s)
{
    const Word slot = first_slot(s.a);
    const auto n = size_of(slot_count(s.a), lim_.memory / 32);
    Bytes b;
    if (s.list.size() == 1 && !sized(s.list[0]))
        put_low(b, eval(s.list[0]), 32 * n);
    else
    {
        data(s.list, b);
        if (b.size() != 32 * n)
            throw Unsup{Unsupported::data_size};
    }
    for (std::size_t i = 0; i < n; ++i)
    {
        step();
        s_.sstore(slot + Word{i}, load_word(b, Word{32 * i}));
    }
}

void Run::call_stmt(const Stmt& s)
{
    Word target;
    Bytes input;
    const Expr& x = ex(s.a);
    if (x.op == Op::callee_sig)
    {
        target = eval(kid(s.a, 0));
        put_selector(input, x.aux);
    }
    else if (x.op == Op::callee_mem)
    {
        target = eval(kid(s.a, 0));
        elem(kid(s.a, 1), input);
        if (input.size() != 4)
            throw Unsup{Unsupported::other};
    }
    else
        target = eval(s.a);
    if (s.b != none)
    {
        // funct x: the low 4 bytes of x
        Bytes f;
        if (sized(s.b))
            elem(s.b, f);
        else
            put_word(f, eval(s.b));
        put_last(input, f, 4);
    }
    const Word value = s.c != none ? eval(s.c) : Word{0};
    if (s.has_args)
        data(s.list, input);
    auto r = s_.call(static_cast<CallKind>(s.aux), to_address(target), value, input);
    last_success_ = r.success ? 1 : 0;
    ret_ = std::move(r.output);
}

void Run::create_stmt(const Stmt& s)
{
    const Word value = s.a != none ? eval(s.a) : Word{0};
    const Word salt = s.b != none ? eval(s.b) : Word{0};
    Bytes code;
    data(s.list, code);
    auto r = s_.create(static_cast<CreateKind>(s.aux), value, code, salt);
    create_address_ = r.success ? r.address : Word{0};
    ret_ = std::move(r.output);
}

void Run::precompiled(const Stmt& s)
{
    Bytes input;
    data(s.list, input);
    auto r = s_.call(CallKind::staticcall, Word{s.aux}, 0, input);
    last_success_ = r.success ? 1 : 0;
    ret_ = std::move(r.output);
    // the variable: the first word it returns (zeroes past it)
    Frame& f = frame();
    const auto id = s.vars.at(0);
    f.vars.at(id) = load_word(ret_, 0);
    f.set.at(id) = 1;
}

void Run::internal_call(const Stmt& s)
{
    const Function& callee = P.functions[s.aux];
    std::vector<Word> args;
    for (const ExprId e : s.list)
        args.push_back(eval(e));
    if (args.size() != callee.params.size())
        throw Unsup{Unsupported::results};
    // the EVM's stack: 1024 words, `frame` of them a call - past them, it
    // fails where the text can't tell exactly
    if (frames_.size() > lim_.internal_depth
        || (callee.frame != 0 && frames_.size() * callee.frame > 1024))
        throw Unsup{Unsupported::recursion};
    Frame f;
    f.fn = &callee;
    f.vars.assign(callee.vars.size(), 0);
    f.set.assign(callee.vars.size(), 0);
    f.args = std::move(args);
    frames_.push_back(std::move(f));
    const Flow flow = block(callee.body);
    frames_.pop_back();
    std::vector<Word> results;
    if (flow.kind == Ctl::leave)
        results = std::move(leave_);
    if (results.size() < s.vars.size())
        throw Unsup{Unsupported::results};
    Frame& caller = frame();
    for (std::size_t i = 0; i < s.vars.size(); ++i)
    {
        caller.vars.at(s.vars[i]) = results[i];
        caller.set.at(s.vars[i]) = 1;
    }
}

Word Run::safemath(ExprId e)
{
    const Expr& x = ex(e);
    const SafeMathDef& d = P.safemath[x.aux];
    SmFrame f;
    f.def = &d;
    for (unsigned i = 0; i < d.words && i < 2 && i < x.n; ++i)
        f.values[i] = eval(kid(e, i));
    if (x.n > d.words)
        f.messages = std::span<const ExprId>(P.kids.data() + x.kids + d.words, x.n - d.words);
    sm_.push_back(f);
    const Flow flow = block(d.body);
    sm_.pop_back();
    if (flow.kind != Ctl::leave || leave_.size() != 1)
        throw Unsup{Unsupported::results};
    return leave_[0];
}

Run::Flow Run::block(const std::vector<StmtId>& b)
{
    const Deeper d(*this);
    for (const StmtId id : b)
    {
        const Flow f = exec(id);
        if (f.kind != Ctl::next)
            return f;
    }
    return {};
}

Run::Flow Run::exec(StmtId id)
{
    step();
    const Stmt& s = P.stmts[id];
    if (in_.trace_)
        in_.trace_(s.line, nullptr);
    switch (s.kind)
    {
    case St::assign:
    {
        const Op op = ex(s.a).op;
        if (s.aux != 0)
            assign_word_by_word(s);
        else if (op == Op::mem_range || (!s.list.empty() && op != Op::stor_range))
            assign_memory(s);
        else if (op == Op::stor_range)
            assign_storage_range(s);
        else if (op == Op::all)
            assign_bytes(s);
        else if (op == Op::var && ex(s.b).op == Op::return_data_all)
            set_data(ex(s.a).aux, ret_);  // _2 = ext_call.return_data[all]: its bytes
        else
            assign(s.a, eval(s.b));
        return {};
    }
    case St::add_assign: assign(s.a, eval(s.a) + eval(s.b)); return {};
    case St::sub_assign: assign(s.a, eval(s.a) - eval(s.b)); return {};
    case St::inc: assign(s.a, eval(s.a) + 1); return {};
    case St::dec: assign(s.a, eval(s.a) - 1); return {};
    case St::if_:
        if (s.a == none)
            throw Unsup{Unsupported::unparsed};
        return block(eval(s.a) != 0 ? s.body : s.orelse);
    case St::while_:
        for (;;)
        {
            if (eval(s.a) == 0)
                return {};
            const Flow f = block(s.body);
            if (f.kind == Ctl::next)
                continue;  // the end of its body: back to the condition
            if (f.kind == Ctl::continue_ && (f.label == 0 || f.label == s.aux))
                continue;
            if (f.kind == Ctl::break_)
                return {};
            return f;  // a continue of an outer loop, a leave
        }
    case St::continue_: return {Ctl::continue_, s.aux};
    case St::break_: return {Ctl::break_, 0};
    case St::require:
        if (eval(s.a) == 0)
            throw Halt{End::reverted({})};
        return {};
    case St::assert_:
        if (eval(s.a) == 0)
            throw Halt{End::invalid(Fault::invalid_instruction)};
        return {};
    case St::revert: throw Halt{End::reverted(revert_data(s))};
    case St::return_: throw Halt{End::returned(abi_data(s.list))};
    case St::revert_memory:
    case St::return_memory:
    {
        const Word from = eval(s.a);
        const Word n = s.aux == 1 ? eval(s.b) - from : eval(s.b);
        Bytes b = mem_read(from, n);
        throw Halt{s.kind == St::revert_memory ? End::reverted(std::move(b)) : End::returned(std::move(b))};
    }
    case St::stop: throw Halt{End::stop()};
    case St::invalid: throw Halt{End::invalid(Fault::invalid_instruction)};
    case St::selfdestruct:
        s_.selfdestruct(to_address(eval(s.a)));
        throw Halt{End::stop()};
    case St::log:
    {
        std::vector<Word> topics;
        for (const ExprId t : s.list2)
            topics.push_back(eval(t));
        Bytes b;
        data(s.list, b);
        s_.log(topics, b);
        return {};
    }
    case St::call: call_stmt(s); return {};
    case St::create: create_stmt(s); return {};
    case St::precompiled: precompiled(s); return {};
    case St::internal_call: internal_call(s); return {};
    case St::leave:
    {
        std::vector<Word> values;
        for (const ExprId e : s.list)
            values.push_back(eval(e));
        leave_ = std::move(values);
        return {Ctl::leave, 0};
    }
    case St::aborted: throw Unsup{s.aux == 1 ? Unsupported::unparsed : Unsupported::aborted};
    }
    throw Unsup{Unsupported::other};
}

End Run::call(const Function* fn)
{
    stack_base_ = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
    try
    {
        if (fn == nullptr)
            throw Unsup{Unsupported::no_function};
        if (!fn->payable && ctx_.value != 0)
        {
            // sent ether, it reverts with no data - or runs an invalid opcode
            return fn->value_invalid ? End::invalid(Fault::invalid_instruction) : End::reverted({});
        }
        Frame f;
        f.fn = fn;
        f.vars.assign(fn->vars.size(), 0);
        f.set.assign(fn->vars.size(), 0);
        frames_.push_back(std::move(f));
        if (fn->kind == Function::constant)
            return End::returned(abi_data(fn->data));
        block(fn->body);
        return End::stop();
    }
    catch (const Halt& h)
    {
        return h.end;
    }
    catch (const Unsup& u)
    {
        ++in_.unsupported_[static_cast<std::size_t>(u.why)];
        return End::unsupported(std::string(to_string(u.why)));
    }
}

// --- the interpreter ----------------------------------------------------------------------------------

namespace
{
/// A name tree as the ids of the text's names: the binding of the database's
/// names to the text's, once.
Interpreter::IdTree id_tree(const NameTree& tree, const std::unordered_map<std::string_view, std::uint32_t>& ids)
{
    Interpreter::IdTree t;
    if (const auto it = ids.find(tree.name); it != ids.end())
        t.name = it->second;
    for (const auto& c : tree.components)
        t.components.push_back(id_tree(c, ids));
    return t;
}
}  // namespace

const std::vector<Interpreter::IdTree>* Interpreter::id_trees(std::uint32_t function)
{
    if (!param_names_)
        return nullptr;
    auto [it, added] = id_trees_.try_emplace(function);
    if (added)
    {
        if (name_ids_.empty())
            for (std::uint32_t i = 0; i < program_->names.size(); ++i)
                name_ids_.emplace(program_->names[i], i);
        if (const auto names = param_names_(program_->functions[function].selector))
        {
            std::vector<IdTree> trees;
            for (const auto& t : *names)
                trees.push_back(id_tree(t, name_ids_));
            it->second = std::move(trees);
        }
    }
    return it->second ? &*it->second : nullptr;
}

Interpreter::Interpreter(const Program& program, InterpLimits limits)
  : program_(&program), limits_(limits)
{
    for (std::uint32_t i = 0; i < program.functions.size(); ++i)
    {
        const auto& f = program.functions[i];
        if (f.kind == Function::regular || f.kind == Function::constant)
            by_selector_.emplace_back(f.selector, i);
        else if (f.kind == Function::fallback && !fallback_)
            fallback_ = i;
    }
    std::ranges::sort(by_selector_);
}

std::optional<std::uint32_t> Interpreter::function_of(std::uint32_t selector) const
{
    const auto it = std::ranges::lower_bound(by_selector_, std::pair{selector, 0u});
    if (it != by_selector_.end() && it->first == selector)
        return it->second;
    return std::nullopt;
}

std::optional<std::uint32_t> Interpreter::function_for(const Bytes& calldata) const
{
    std::optional<std::uint32_t> fn;
    if (calldata.size() >= 4)
        fn = function_of(static_cast<std::uint32_t>(load_word(calldata, 0) >> 224));
    return fn ? fn : fallback_;
}

Effects Interpreter::run(Session& session)
{
    const auto fn = function_for(session.context().calldata);
    Run run(*this, session);
    End end = run.call(fn ? &program_->functions[*fn] : nullptr);
    return session.finish(std::move(end));
}

Effects Interpreter::run(State& state, const CallContext& call)
{
    Session session(state, call);
    return run(session);
}
}  // namespace validate::text
