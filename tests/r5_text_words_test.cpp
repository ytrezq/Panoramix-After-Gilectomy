// Round 5, package 22: two forms of the words of a data (a call's, a revert's,
// a return's, a hash's), the memory pass's pieces printed as what they are.
//
// 1. An address read back from memory the memory pass can't resolve is 12 zero
//    bytes and 20 bytes of memory: the low 20 bytes of the word at 12 bytes
//    before them, `address(mem[p])` - not `Bytes(12, 0), mem[p + 12 len 20]`
//    (c00621, c00679, c00698, c00757, c00893... 20 functions of the review
//    corpus whose calls the loop floors now decode).
// 2. Text that follows its length word, padded with zeros to a word, is the
//    text and the zeroes that pad it - `9, 'actionKey', Bytes(23, 0)`, an
//    Array's own `Array(len=12, data='Bound result')` - not the word's hex
//    (c00966's revokeRole and 10 others, uniswa410's console.log strings: the
//    dump that held the strings is gone where the call's data is decoded).
#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "output/output.hpp"
#include "output/print.hpp"

using namespace pan;
using namespace pan::output;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture()
    {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture()
    {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

// a trace's lines, as a function's body prints them
std::string L(std::string_view s) { return print_trace(V(s)); }

// 'Bound result' (12 bytes) and 'actionKey' (9), each as the word that holds it
constexpr const char* kBound = "0x426f756e6420726573756c740000000000000000000000000000000000000000";
constexpr const char* kKey = "0x616374696f6e4b65790000000000000000000000000000000000000000000000";

}  // namespace

TEST_CASE("r5 text words: an address word of memory is address(mem[p])")
{
    Fixture f;
    // the low 20 bytes of the word at 128, past the 12 zeroes' bytes
    CHECK(L("{(return (data (sized 12 0) (mem (range 140 20))))}") == "  return address(mem[128])\n");
    // a place with a constant of 12 or more: that word's
    CHECK(L("{(return (data (sized 12 0) (mem (range (add 44 tmp1) 20))))}") == "  return address(mem[_1 + 32])\n");
    CHECK(L("{(setmem (range tmp2 32) (data (sized 12 0) (mem (range (add 12 tmp1) 20))))}") ==
          "  mem[_2] = address(mem[_1])\n");
    // among other elements of a call's data, and in a hash
    CHECK(L("{(return (data 7 (sized 12 0) (mem (range 172 20)) 8))}") == "  return 7, address(mem[160]), 8\n");
    CHECK(L("{(return (sha3 (data (sized 12 0) (mem (range 140 20)) 27)))}") == "  return sha3(address(mem[128]), 27)\n");
    // not where the word before it would start below 0, or isn't the place's
    // (a constant of less than 12, no constant), or the bytes aren't 20
    CHECK(L("{(return (data (sized 12 0) (mem (range 8 20))))}") == "  return Bytes(12, 0), mem[8 len 20]\n");
    CHECK(L("{(return (data (sized 12 0) (mem (range (add 4 tmp1) 20))))}") ==
          "  return Bytes(12, 0), mem[_1 + 4 len 20]\n");
    CHECK(L("{(return (data (sized 12 0) (mem (range tmp1 20))))}") == "  return Bytes(12, 0), mem[_1 len 20]\n");
    CHECK(L("{(return (data (sized 12 0) (mem (range 140 21))))}") == "  return Bytes(12, 0), mem[140 len 21]\n");
    CHECK(L("{(return (data (sized 11 0) (mem (range 140 20))))}") == "  return Bytes(11, 0), mem[140 len 20]\n");
}

TEST_CASE("r5 text words: text after its length word is text, and the zeroes that pad it")
{
    Fixture f;
    // an Array of text: its own data's padding is the Array's
    CHECK(L(std::string("{(return (data (sized 32 caller) (arr 12 (sized 32 ") + kBound + "))))}") ==
          "  return caller, Array(len=12, data='Bound result')\n");
    // in the data of a call or a revert: the length, the text, the padding
    CHECK(L(std::string("{(return (data 5 9 (sized 32 ") + kKey + ") 0))}") ==
          "  return 5, 9, 'actionKey', Bytes(23, 0), 0\n");
    // a text of several words (36 bytes: its second word's 32 - 4 padding)
    CHECK(L("{(return (data 36 (sized 32 0x6162636465666768696a6b6c6d6e6f707172737475767778797a303132333435) "
            "(sized 32 0x3637383900000000000000000000000000000000000000000000000000000000) 1))}") ==
          "  return 36, 'abcdefghijklmnopqrstuvwxyz0123456789', Bytes(28, 0), 1\n");
    // an Array holding more than its text: the text, its padding, the rest
    CHECK(L(std::string("{(return (data (sized 32 caller) (arr 12 (sized 32 ") + kBound + ") 224 0)))}") ==
          "  return caller, Array(len=12, data='Bound result', Bytes(20, 0), 224, 0)\n");
    // a length that isn't the text's: two words, the second the number the text
    // and its zeroes are (r12) - no bytes of that length
    CHECK(L(std::string("{(return (data 8 (sized 32 ") + kKey + ")))}") == "  return 8, 'actionKey' << 184\n");
    CHECK(L(std::string("{(return (data 10 (sized 32 ") + kKey + ")))}") == "  return 10, 'actionKey' << 184\n");
    // bytes past the length that aren't zeroes
    CHECK(L("{(return (data 9 (sized 32 0x616374696f6e4b65790000000000000000000000000000000000000000000001)))}")
              .find("'actionKey'") == std::string::npos);
    // a text that isn't (control characters), a length of 0 or of a word's worth of nothing
    CHECK(L("{(return (data 3 (sized 32 0x0102030000000000000000000000000000000000000000000000000000000000)))}")
              .find("'") == std::string::npos);
    CHECK(L(std::string("{(return (data 0 (sized 32 ") + kKey + ")))}") == "  return 0, 'actionKey' << 184\n");
}
