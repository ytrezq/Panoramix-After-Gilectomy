// TEMPORARY (agent 6, r12): never committed - turns one rule of mine off
#pragma once
#include <cstdlib>
#include <cstring>
namespace pan {
inline bool off66(char c) {
    static const char* const e = std::getenv("OFF66");
    return e && std::strchr(e, c);
}
}  // namespace pan
