// What is known of the calls of a contract's internal functions, proven once
// every trace is made (simplify/internals.hpp).
#pragma once

#include <vector>

#include "core/base.hpp"
#include "core/contract.hpp"

namespace pan {

// What holds at every call of an internal function (an INTERNAL line) and at
// every return of one (its LEAVEs), proven over all the contract's traces
// (simplify/internals.hpp); numbers only: each job reads it on its own context
struct CallFacts {
    struct Word {  // the word of memory at a constant address: at least so much
        u64 address = 0;
        i64 least = 0;
        bool operator==(const Word&) const = default;
    };
    struct Item {  // an argument, a result, by its index: at least so much
        u32 index = 0;
        i64 least = 0;
        bool operator==(const Item&) const = default;
    };
    u32 entry = 0;
    std::vector<Word> words;  // where it is called
    std::vector<Item> args;
    std::vector<Word> kept;  // where it returns
    std::vector<Item> results;
    // the classes of state (simplify/effects.hpp, S_*) a run of it - the
    // functions it calls included - may read, and may write
    u32 reads = ~u32{0}, writes = ~u32{0};
};

inline const CallFacts* ContractShared::calls_of(u32 entry) const noexcept {
    if (calls)
        for (const CallFacts& c : *calls)
            if (c.entry == entry) return &c;
    return nullptr;
}

}  // namespace pan
