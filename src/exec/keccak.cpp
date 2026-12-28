// keccak-256 (the EVM's SHA3, not FIPS-202's SHA3-256: the padding byte is
// 0x01): Keccak-f[1600], rate 136 bytes. machine.hpp: keccak256,
// keccak256_each.
#include <cstring>

#include "exec/machine.hpp"

namespace pan::exec {

namespace {

constexpr usize kRate = 136;

constexpr u64 kRoundConstants[24] = {
    0x0000000000000001ull, 0x0000000000008082ull, 0x800000000000808aull, 0x8000000080008000ull,
    0x000000000000808bull, 0x0000000080000001ull, 0x8000000080008081ull, 0x8000000000008009ull,
    0x000000000000008aull, 0x0000000000000088ull, 0x0000000080008009ull, 0x000000008000000aull,
    0x000000008000808bull, 0x800000000000008bull, 0x8000000000008089ull, 0x8000000000008003ull,
    0x8000000000008002ull, 0x8000000000000080ull, 0x000000000000800aull, 0x800000008000000aull,
    0x8000000080008081ull, 0x8000000000008080ull, 0x0000000080000001ull, 0x8000000080008008ull,
};

// eight states side by side: a lane of each (the compiler's vectors: whatever
// registers the machine has)
constexpr usize kSide = 8;
typedef u64 u64x8 __attribute__((vector_size(8 * kSide)));

template <class L>
inline L rotl(L x, int n) noexcept { return (x << n) | (x >> (64 - n)); }

// One round from a to b, L a lane (u64) or eight (u64x8): theta's columns
// mixed in as each lane is moved (rho, pi), then chi along the row it moves
// to. In a loop over the lanes, moved one after the other in place, a round
// is a chain of 24 loads and stores: three times as slow.
template <class L>
inline void round_to(const L* __restrict a, L* __restrict b, u64 constant) noexcept {
    const L c0 = a[0] ^ a[5] ^ a[10] ^ a[15] ^ a[20], c1 = a[1] ^ a[6] ^ a[11] ^ a[16] ^ a[21],
            c2 = a[2] ^ a[7] ^ a[12] ^ a[17] ^ a[22], c3 = a[3] ^ a[8] ^ a[13] ^ a[18] ^ a[23],
            c4 = a[4] ^ a[9] ^ a[14] ^ a[19] ^ a[24];
    const L d0 = c4 ^ rotl(c1, 1), d1 = c0 ^ rotl(c2, 1), d2 = c1 ^ rotl(c3, 1), d3 = c2 ^ rotl(c4, 1),
            d4 = c3 ^ rotl(c0, 1);
    auto row = [b](int y, L e0, L e1, L e2, L e3, L e4) {
        b[y] = e0 ^ (~e1 & e2);
        b[y + 1] = e1 ^ (~e2 & e3);
        b[y + 2] = e2 ^ (~e3 & e4);
        b[y + 3] = e3 ^ (~e4 & e0);
        b[y + 4] = e4 ^ (~e0 & e1);
    };
    row(0, a[0] ^ d0, rotl(a[6] ^ d1, 44), rotl(a[12] ^ d2, 43), rotl(a[18] ^ d3, 21), rotl(a[24] ^ d4, 14));
    row(5, rotl(a[3] ^ d3, 28), rotl(a[9] ^ d4, 20), rotl(a[10] ^ d0, 3), rotl(a[16] ^ d1, 45), rotl(a[22] ^ d2, 61));
    row(10, rotl(a[1] ^ d1, 1), rotl(a[7] ^ d2, 6), rotl(a[13] ^ d3, 25), rotl(a[19] ^ d4, 8), rotl(a[20] ^ d0, 18));
    row(15, rotl(a[4] ^ d4, 27), rotl(a[5] ^ d0, 36), rotl(a[11] ^ d1, 10), rotl(a[17] ^ d2, 15), rotl(a[23] ^ d3, 56));
    row(20, rotl(a[2] ^ d2, 62), rotl(a[8] ^ d3, 55), rotl(a[14] ^ d4, 39), rotl(a[15] ^ d0, 41), rotl(a[21] ^ d1, 2));
    b[0] ^= constant;
}

template <class L>
void keccak_f(L a[25]) noexcept {
    L b[25];
    for (int r = 0; r < 24; r += 2) {
        round_to(a, b, kRoundConstants[r]);
        round_to(b, a, kRoundConstants[r + 1]);
    }
}

inline u64 load_le64(const u8* p) noexcept {
    u64 v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

// the last block of a message: its n bytes left (n < kRate), padded
void last_block(u8 block[kRate], const u8* p, usize n) noexcept {
    std::memset(block, 0, kRate);
    if (n) std::memcpy(block, p, n);
    block[n] ^= 0x01;
    block[kRate - 1] ^= 0x80;
}

// the hash a state holds: its first four lanes (each little-endian)
Word256 digest(const u64 lanes[4]) noexcept {
    u8 out[32];
    for (int i = 0; i < 4; ++i)
        for (int b = 0; b < 8; ++b) out[8 * i + b] = u8(lanes[i] >> (8 * b));
    return Word256::from_be(std::span<const u8>(out, 32));
}

}  // namespace

Word256 keccak256(std::span<const u8> data) noexcept {
    u64 a[25] = {};
    const u8* p = data.data();
    usize n = data.size();
    while (n >= kRate) {
        for (usize i = 0; i < kRate / 8; ++i) a[i] ^= load_le64(p + 8 * i);
        keccak_f(a);
        p += kRate;
        n -= kRate;
    }
    u8 last[kRate];
    last_block(last, p, n);
    for (usize i = 0; i < kRate / 8; ++i) a[i] ^= load_le64(last + 8 * i);
    keccak_f(a);
    return digest(a);
}

void keccak256_each(std::span<const u8> messages, usize size, std::span<Word256> out) noexcept {
    usize done = 0;
    if (size < kRate)
        for (; done + kSide <= out.size(); done += kSide) {
            u64x8 a[25] = {};
            for (usize k = 0; k < kSide; ++k) {
                u8 last[kRate];
                last_block(last, messages.data() + (done + k) * size, size);
                for (usize i = 0; i < kRate / 8; ++i) a[i][k] = load_le64(last + 8 * i);
            }
            keccak_f(a);
            for (usize k = 0; k < kSide; ++k) {
                const u64 lanes[4] = {a[0][k], a[1][k], a[2][k], a[3][k]};
                out[done + k] = digest(lanes);
            }
        }
    for (; done < out.size(); ++done) out[done] = keccak256(messages.subspan(done * size, size));
}

}  // namespace pan::exec
