// The EVM's precompiled contracts, by address (the VM's calls, the printer's).
#pragma once

#include "core/base.hpp"

namespace pan {

// The EVM's precompiles (Osaka's: 0x01 to 0x11, P256VERIFY at 0x100): what a
// call gives one is its input, no call of a function - no selector in it.
constexpr bool evm_precompile(u64 address) noexcept { return (address >= 1 && address <= 0x11) || address == 0x100; }

// The bytes a call to a precompile returns whenever it succeeds, whatever its
// input: SHA-256 (2), RIPEMD-160 (3, its 20 bytes in a word) and the pairing
// check (8) a word, the points of alt_bn128's addition (6) and
// multiplication (7) two. Every fork that has RETURNDATASIZE has them
// (Byzantium brought the four). -1 for the others: ecrecover (1) returns a
// word or nothing, the identity (4) and the exponentiation (5) as much as
// they are asked; what later forks added (9 on) is an account without code -
// a call succeeds and returns nothing - on a chain that hasn't it.
constexpr i64 fixed_output(u64 address) noexcept {
    switch (address) {
        case 2:
        case 3:
        case 8: return 32;
        case 6:
        case 7: return 64;
        default: return -1;
    }
}

}  // namespace pan
