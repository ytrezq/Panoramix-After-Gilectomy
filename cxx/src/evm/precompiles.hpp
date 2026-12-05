// The EVM's precompiled contracts, by address (the VM's calls, the printer's).
#pragma once

#include "core/base.hpp"

namespace pan {

// The EVM's precompiles (Osaka's: 0x01 to 0x11, P256VERIFY at 0x100): what a
// call gives one is its input, no call of a function - no selector in it.
constexpr bool evm_precompile(u64 address) noexcept { return (address >= 1 && address <= 0x11) || address == 0x100; }

}  // namespace pan
