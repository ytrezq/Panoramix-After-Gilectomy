// A signature database of a few functions, built from a dump of their
// entries in a directory of its own (round 12's tests of names).
#pragma once

#include <doctest/doctest.h>

#include <lzma.h>

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "core/base.hpp"
#include "sigdb.hpp"
#include "sigdb_impl.hpp"

namespace r12 {

inline pan::u32 selector_of(std::string_view signature) {
    const auto h = pan::sigdb::keccak256(signature);
    return pan::u32(h[0]) << 24 | pan::u32(h[1]) << 16 | pan::u32(h[2]) << 8 | pan::u32(h[3]);
}

// a line of the dump: the function `name` of params of `types`, named a, b, c...
inline std::string dump_line(std::string_view name, std::vector<std::string> types) {
    std::string sig = std::string(name) + "(", inputs;
    for (std::size_t i = 0; i < types.size(); ++i) {
        sig += (i ? "," : "") + types[i];
        inputs += std::format("{}{{\"name\": \"{}\", \"type\": \"{}\"}}", i ? ", " : "", char('a' + i), types[i]);
    }
    return std::format("{{\"selector\": \"0x{:08x}\", \"abi\": {{\"name\": \"{}\", \"type\": \"function\", \"inputs\": [{}]}}}}\n",
                       selector_of(sig + ")"), name, inputs);
}

struct MiniDb {
    std::filesystem::path dir;
    std::unique_ptr<pan::sigdb::Database> db;

    explicit MiniDb(std::string_view dump) {
        static std::atomic<int> n{0};
        static const unsigned tag = std::random_device{}();
        dir = std::filesystem::temp_directory_path() / ("r12_sigdb." + std::to_string(tag) + "." + std::to_string(n++));
        std::filesystem::create_directories(dir);
        std::string xz(dump.size() + dump.size() / 2 + 4096, '\0');
        std::size_t pos = 0;
        REQUIRE(lzma_easy_buffer_encode(6, LZMA_CHECK_CRC64, nullptr, reinterpret_cast<const std::uint8_t*>(dump.data()),
                                        dump.size(), reinterpret_cast<std::uint8_t*>(xz.data()), &pos, xz.size()) == LZMA_OK);
        xz.resize(pos);
        {
            std::ofstream f(dir / "abi_dump.xz", std::ios::binary | std::ios::trunc);
            f.write(xz.data(), std::streamsize(xz.size()));
            REQUIRE(f.good());
        }
        pan::sigdb::build(dir / "abi_dump.xz", dir / "sigdb2.bin");
        db = pan::sigdb::Database::open(dir / "sigdb2.bin");
    }
    ~MiniDb() {
        db.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

}  // namespace r12
