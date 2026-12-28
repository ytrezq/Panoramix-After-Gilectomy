// The data several stages share beside the traces: what the final trace
// doesn't say and the execution needs (ir.md section 4.6) - the dispatcher's
// conditions for each function, where its parameters sit in the calldata,
// the call sites and loops a trace's ids refer to. The stages' own results
// (the storage layout: lot 9; the SafeMath table: lot 8; the contract's
// result: lot 12) are declared in their headers.
#pragma once

#include <optional>
#include <span>
#include <vector>

#include "core/base.hpp"
#include "core/value.hpp"

namespace pan {

struct CodeMap;  // the decoder's bitmaps (lot 1)
namespace sigdb {
class Database;  // src/sigdb.hpp
}

// the language the code's metadata names (evm/metadata.rl): reported (the
// JSON's "lang"), never an input of a decision - the bytecode with another
// metadata, or none, decompiles the same
enum class Lang : u8 { Unknown, Solidity, Vyper };

struct CallFacts;  // what holds at every call of an internal function (core/call_facts.hpp)

// the contract's read-only data, shared by the parallel jobs
struct ContractShared {
    std::span<const u8> code;
    const CodeMap* map = nullptr;        // lot 1
    const sigdb::Database* db = nullptr;  // may be null
    // --exact-memory: the memory model takes the words of the contract's state (a storage
    // slot read whole) for words that may be anything, not below 2^64 as the memory model
    // assumes of what a memory position is made of (alg::Top::MemoryState)
    bool exact_memory = false;
    // the internal functions': none until every trace is made (the driver's
    // second making of theirs and of their callers' reads it); the one at an
    // entry (null: none known)
    const std::vector<CallFacts>* calls = nullptr;
    const CallFacts* calls_of(u32 entry) const noexcept;  // (core/call_facts.hpp)
};

// INVALID(reason, pc): why the path ends invalid
enum class InvalidReason : u32 {
    OPCODE = 1,
    ASSERT_FAIL,
    JUMP,
    JUMPDEST,
    STACK_UNDERFLOW,
    RETURNDATACOPY,
    STACK_OVERFLOW,  // a push past the EVM's 1024 words
};
// UNDEFINED(reason, pc): why the VM stopped exploring a path (the run is then inconclusive)
// (STACK: a word below the entry's stack read, or the stack's overflow, where
// the paths to the entry leave a different number of words there)
enum class UndefinedReason : u32 { UNFINISHED = 1, COMPUTED_JUMP, AMBIGUOUS_CALL, STACK };

enum class AbiKind : u8 { Word, Uint, Int, Address, Bool, BytesN, Bytes, String, Array, Tuple, Unknown };

// Name(PARAM, k) -> FunctionInfo::params[k]
struct ParamInfo {
    u32 calldata_offset = 0;
    AbiKind kind = AbiKind::Word;
    u16 bits = 256;  // uintN/intN/bytesN: N (bits); others 256
    bool dynamic = false;
    std::optional<u32> abi_index;  // its position in the known signature
};

// the dispatcher's path to the function (kept beside its trace)
struct EntryCondition {
    std::optional<u32> selector;  // none: the fallback, an internal function
    Value checks;                 // a LIST of bool exprs that held on the dispatcher's path
    bool nonpayable = false;      // `if callvalue: revert` before the body
    Value value_fails;            // the halting line of that check: REVERT(data) or INVALID(reason, pc);
                                  // NIL = REVERT of no data
    Value entry_lines;            // a TRACE: the dispatcher's lines before the body (setmems)
    Value vm_state;               // the VM's state at entry_pc (lot 5's, opaque; NIL for internals)
    // the words some paths to the entry leave below vm_state's stack (solc's
    // default function, reached with the selector left on the stack or not):
    // where the code would read them, or overflow the stack with them, it
    // depends on the path - the VM stops there, UNDEFINED(STACK, pc)
    u32 stack_below = 0;
};

// a call line's id -> what it was (CALL_SUCCESS / RETURNDATA_BYTES(id, ...) refer to it)
struct CallSite {
    u32 id = 0;
    Op kind = Op::NONE;  // CALL, CALLCODE, DELEGATECALL, STATICCALL, CREATE, CREATE2, PRECOMPILED
    u32 pc = 0;
};

// Name(LOOP_ID, id) -> the loop
struct LoopInfo {
    u32 id = 0;
    u32 head_pc = 0;
};

struct FunctionInfo {
    enum class Kind : u8 { Selector, Fallback, Internal };
    Kind kind = Kind::Selector;
    u32 selector = 0;  // Kind::Selector
    u32 entry_pc = 0;  // where its body starts (an internal function: its entry)
    EntryCondition entry;
    std::vector<ParamInfo> params;
    std::vector<CallSite> calls;
    std::vector<LoopInfo> loops;
    bool payable = false, read_only = false, is_const = false, getter = false, name_known = false;
    // the signature the database gives its selector isn't its own, by what
    // its code asks of the calldata (analysis/signature.hpp): no name, no
    // params from it
    bool name_unfit = false;
    std::optional<u32> problem;  // the index of its error message, if it failed
    Value trace;                 // the current stage's trace (a TRACE list)
};

}  // namespace pan
