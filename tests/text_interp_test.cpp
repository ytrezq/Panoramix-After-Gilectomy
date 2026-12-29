// validate/text_interp.cpp: the decompiled text run against the world, its
// effects - the meaning of each construct.
#include "validate/text_interp.hpp"
#include "validate/scan.hpp"
#include "validate/text_check.hpp"
#include "validate/text_parser.hpp"

#include "validate_test_util.hpp"

#include <algorithm>
#include <string>
#include <variant>

using namespace validate;
using namespace validate::text;

namespace
{
Word word(std::string_view s)
{
    return *parse_number(s);
}

Bytes calldata(std::string_view signature, std::initializer_list<Word> args)
{
    Bytes out;
    const auto sel = selector_of(signature);
    for (int i = 3; i >= 0; --i)
        out.push_back(static_cast<std::uint8_t>(sel >> (8 * i)));
    for (const auto& a : args)
        append_word(out, a);
    return out;
}

Bytes words(std::initializer_list<Word> ws)
{
    Bytes out;
    for (const auto& w : ws)
        append_word(out, w);
    return out;
}

Bytes abi_error(std::string_view text)
{
    Bytes out{0x08, 0xc3, 0x79, 0xa0};
    append_word(out, 32);
    append_word(out, text.size());
    out.insert(out.end(), text.begin(), text.end());
    out.resize(out.size() + (32 - text.size() % 32) % 32, 0);
    return out;
}

/// A text, run in the empty world.
struct Text
{
    explicit Text(const std::string& text)
      : program(parse(text)), interp(program)
    {
        for (const auto& e : program.errors)
            MESSAGE(e);
        CHECK(program.errors.empty());
    }

    Effects call(Bytes data, Word value = 0)
    {
        CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        c.value = value;
        c.calldata = std::move(data);
        return interp.run(state, c);
    }

    SeededWorld world{WorldConfig{.random = false}};
    State state{world, world.contract_address(), Bytes{0x00}};
    Program program;
    Interpreter interp;
};

template <typename T>
std::vector<T> events_of(const Effects& e)
{
    std::vector<T> out;
    for (const auto& ev : e.events)
        if (const auto* x = std::get_if<T>(&ev))
            out.push_back(*x);
    return out;
}
}  // namespace

TEST_CASE("text interp: the storage - mappings, packed values, arrays, fields")
{
    Text t(
        "def storage:\n"
        "  balanceOf is mapping of uint256 at storage 1\n"
        "  small is array of uint8 at storage 3\n"
        "  stor8 is uint112 at storage 8\n"
        "  stor8_112 is uint112 at storage 8 offset 112\n"
        "  pairs is array of struct of 2 slots at storage 9\n"
        "\n"
        "def set(uint256 v): # not payable\n"
        "  balanceOf[caller] = v\n"
        "  stor8_112 = v\n"
        "  small[33] = v\n"
        "  uint64(pairs[2].field_256) = v\n"
        "  pairs.length++\n"
        "\n"
        "def get(): # not payable\n"
        "  return balanceOf[caller], stor8_112, stor8, small[33], pairs[2].field_256, pairs.length\n");
    const auto caller = t.world.actors().front();
    const auto set = t.call(calldata("set(uint256)", {Word{0x1234567}}));
    CHECK(set.end.status == Status::stop);
    Bytes key = words({caller, 1});
    CHECK(set.storage_diff.at(keccak256(key)) == 0x1234567);
    CHECK(set.storage_diff.at(8) == Word{0x1234567} << 112);
    const Word data3 = keccak256(words({3}));
    CHECK(set.storage_diff.at(data3 + 1) == Word{0x67} << 8);  // 33 = 32 + 1: the slot 1, the byte 1
    const Word data9 = keccak256(words({9}));
    CHECK(set.storage_diff.at(data9 + 5) == 0x1234567);  // the element 2 of 2 slots, its slot 1
    CHECK(set.storage_diff.at(9) == 1);
    const auto get = t.call(calldata("get()", {}));
    CHECK(get.end.status == Status::return_);
    CHECK(get.end.data == words({0x1234567, 0x1234567, 0, 0x67, 0x1234567, 1}));
}

TEST_CASE("text interp: stor[x].words[i] - the data of the array, or the string, at a slot a variable holds (r12)")
{
    Text t("def storage:\n"
           "  stor8 is uint256 at storage 8\n"
           "\n"
           "def set(uint256 v): # not payable\n"
           "  _1 = v\n"
           "  stor[_1].words[2] = 7\n"
           "  stor[_1].words[3].field_128 = 9\n"
           "  stor[_1].words[4 ..< 6] = 5, 6\n"
           "  mem[0 len 64] = stor[_1].words[2 len 2]\n"
           "  stor[v + 1] = 0x6162630000000000000000000000000000000000000000000000000000000006\n"
           "  return stor[_1].words[4], stor[_1].words[5], mem[0], mem[32], stor[_1 + 1].length\n");
    const auto set = t.call(calldata("set(uint256)", {Word{11}}));
    const Word at = keccak256(words({11}));
    // (the length of the string there: 3, not its word)
    CHECK(set.end.data == words({5, 6, 7, Word{9} << 128, 3}));
    CHECK(set.storage_diff.size() == 5);
    CHECK(set.storage_diff.at(at + 2) == 7);
    CHECK(set.storage_diff.at(at + 3) == Word{9} << 128);
}

TEST_CASE("text interp: name[all] = 'abc' - a string of the storage put whole, of 1 to 31 bytes (r12)")
{
    const std::string head =
        "def storage:\n"
        "  name is bytes at storage 6\n"
        "  stor7 is mapping of struct of 2 slots at storage 7\n"
        "    stor7[key].field_256 is bytes\n"
        "  stor8 is uint256 at storage 8\n"
        "\n"
        "def set(uint256 v): # not payable\n";
    Text t(head + "  name[all] = 'ostiumLP'\n"
                  "  stor7[v].field_256[all] = Bytes(2, 0x0102)\n");
    const auto set = t.call(calldata("set(uint256)", {Word{5}}));
    CHECK(set.end.status == Status::stop);
    CHECK(set.storage_diff.at(6) == word("0x6f737469756d4c50000000000000000000000000000000000000000000000010"));
    const Word at = keccak256(words({5, 7}));
    CHECK(set.storage_diff.at(at + 1) == word("0x0102000000000000000000000000000000000000000000000000000000000004"));
    CHECK(set.storage_diff.size() == 2);
    // (a longer one has its bytes elsewhere; a number's variable has none)
    for (const char* line : {"  name[all] = 'abcdefghijklmnopqrstuvwxyz012345'\n", "  stor8[all] = 'abc'\n", "  v[all] = 'abc'\n"})
    {
        Text bad(head + line);
        CHECK(bad.call(calldata("set(uint256)", {Word{5}})).end.status == Status::unsupported);
    }
}

TEST_CASE("text interp: round 5 (06) - a mapping hashed slot first under a header of no order: `mapping (slot first) of`")
{
    // each mapping's own order (the decompiler reads it per access): key
    // first, slot first, and a mapping key first of mappings slot first
    Text t(
        "def storage:\n"
        "  balanceOf is mapping of uint256 at storage 1\n"
        "  roots is mapping (slot first) of uint256 at storage 5\n"
        "  nested is mapping of mapping (slot first) of uint256 at storage 7\n"
        "\n"
        "def set(uint256 v): # not payable\n"
        "  balanceOf[caller] = v\n"
        "  roots[caller] = v\n"
        "  nested[caller][v] = v\n"
        "\n"
        "def get(uint256 v): # not payable\n"
        "  return roots[caller], nested[caller][v]\n");
    const auto caller = t.world.actors().front();
    const auto set = t.call(calldata("set(uint256)", {Word{0x1234567}}));
    CHECK(set.end.status == Status::stop);
    CHECK(set.storage_diff.size() == 3);
    CHECK(set.storage_diff.at(keccak256(words({caller, 1}))) == 0x1234567);
    CHECK(set.storage_diff.at(keccak256(words({5, caller}))) == 0x1234567);
    const Word parent = keccak256(words({caller, 7}));
    CHECK(set.storage_diff.at(keccak256(words({parent, 0x1234567}))) == 0x1234567);
    const auto get = t.call(calldata("get(uint256)", {Word{0x1234567}}));
    CHECK(get.end.data == words({0x1234567, 0x1234567}));
    // a `mapping (slot first)` hashes its slot first (python's `def storage
    // (vyper):` named a language for all of them: no header names one now)
    Text v(
        "def storage:\n"
        "  balanceOf is mapping (slot first) of uint256 at storage 1\n"
        "\n"
        "def set(uint256 v): # not payable\n"
        "  balanceOf[caller] = v\n");
    const auto vset = v.call(calldata("set(uint256)", {Word{7}}));
    CHECK(vset.storage_diff.at(keccak256(words({1, v.world.actors().front()}))) == 7);
}

TEST_CASE("text interp: review t01 - empty and several Arrays, _paramN's places")
{
    Text t(
        "def empty(): # not payable\n"
        "  return ''\n"
        "\n"
        "def two(): # not payable\n"
        "  return caller, Array(len=0, data=''), Array(len=3, data='abc')\n"
        "\n"
        "def unknown12345678(address _param2, uint256 _param4): # not payable\n"
        "  return _param2, _param4\n");
    const auto caller = t.world.actors().front();
    CHECK(t.call(calldata("empty()", {})).end.data == words({32, 0}));
    Bytes abc = words({caller, 96, 128, 0, 3});
    abc.insert(abc.end(), {'a', 'b', 'c'});
    abc.resize(abc.size() + 29, 0);
    CHECK(t.call(calldata("two()", {})).end.data == abc);
    // an unknown function's _paramN: the N-th word, whatever it reads
    Bytes unknown{0x12, 0x34, 0x56, 0x78};
    for (const Word w : {Word{5}, Word{6}, Word{7}, Word{8}})
        append_word(unknown, w);
    CHECK(t.call(unknown).end.data == words({6, 8}));
}

TEST_CASE("text interp: the keywords the text also uses as names - storage variables, params, locals")
{
    // (Aragon's Voting: `delegate is mapping of struct of 1 slot at storage
    // 6`, `delegate[_15].field_160 = _12`, `delegate[caller] = 0`)
    Text t(
        "def storage:\n"
        "  delegate is mapping of struct of 1 slot at storage 6\n"
        "  log is uint256 at storage 7\n"
        "  not is uint256 at storage 8\n"
        "\n"
        "def set(address call, uint256 if): # not payable\n"
        "  delegate[call].field_160 = if\n"
        "  log += if\n"
        "  log++\n"
        "  if if > 5:\n"
        "      log--\n"
        "  not = log + delegate[call].field_160\n"
        "  and = not + 1\n"
        "  return address(delegate[call].field_0), log, not, and, not and\n"
        "\n"
        "def clear(address call): # not payable\n"
        "  delegate[call] = 0\n");
    const Word who{0x1234};
    const Word slot = keccak256(words({who, 6}));
    const auto a = t.call(calldata("set(address,uint256)", {who, 9}));
    CHECK(a.end.status == Status::return_);
    // log 9 + 1 - 1, not 9 + 9, and 19, `not and` (the operator) 0
    CHECK(a.end.data == words({0, 9, 18, 19, 0}));
    CHECK(a.storage_diff.at(slot) == Word{9} << 160);
    CHECK(a.storage_diff.at(7) == 9);
    CHECK(a.storage_diff.at(8) == 18);
    const auto b = t.call(calldata("set(address,uint256)", {who, 2}));
    // log 9 + 2 + 1 (2 <= 5), not 12 + 2
    CHECK(b.end.data == words({0, 12, 14, 15, 0}));
    const auto c = t.call(calldata("clear(address)", {who}));
    CHECK(c.end.status == Status::stop);
    CHECK(c.storage_diff.at(slot) == 0);
}

TEST_CASE("text interp: an unparsed call line - its function unsupported, the functions after it run")
{
    // (the asm prints an address constant past 160 bits as 40 `?`: Vyper
    // 0.3.1's immutables read from the code's tail; the line `with:` its
    // gas and args lines go on)
    const Program program = parse(
        "def f(): # not payable\n"
        "  call ????????????????????????????????????????.transfer(address recipient, uint256 amount) with:\n"
        "       gas gas_remaining\n"
        "      args caller, 5\n"
        "  return 1\n"
        "\n"
        "def g(): # not payable\n"
        "  return 2\n");
    REQUIRE(program.errors.size() == 1);
    CHECK(program.errors[0].starts_with("line 2:"));
    Interpreter interp{program};
    const SeededWorld world{WorldConfig{.random = false}};
    State state{world, world.contract_address(), Bytes{0x00}};
    auto call = [&](Bytes data) {
        CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        c.calldata = std::move(data);
        return interp.run(state, c);
    };
    CHECK(call(calldata("f()", {})).end.status == Status::unsupported);
    const auto g = call(calldata("g()", {}));
    CHECK(g.end.status == Status::return_);
    CHECK(g.end.data == words({2}));
}

TEST_CASE("text interp: the ends - revert texts, Panic, require, assert, payable")
{
    Text t(
        "def a(uint256 x): # not payable\n"
        "  require x\n"
        "  assert x - 1\n"
        "  if x == 2:\n"
        "      revert with 'too much'\n"
        "  if x == 3:\n"
        "      revert with Panic(17)  # arithmetic overflow or underflow\n"
        "  if x == 4:\n"
        "      revert with 0x12345678, x\n"
        "  return 'ok'\n"
        "\n"
        "def b(): # not payable (invalid)\n"
        "  stop\n");
    CHECK(t.call(calldata("a(uint256)", {0})).end.status == Status::revert);
    CHECK(t.call(calldata("a(uint256)", {0})).end.data.empty());
    CHECK(t.call(calldata("a(uint256)", {1})).end.status == Status::invalid);
    CHECK(t.call(calldata("a(uint256)", {2})).end.data == abi_error("too much"));
    Bytes panic{0x4e, 0x48, 0x7b, 0x71};
    append_word(panic, 17);
    CHECK(t.call(calldata("a(uint256)", {3})).end.data == panic);
    Bytes custom{0x12, 0x34, 0x56, 0x78};
    append_word(custom, 4);
    CHECK(t.call(calldata("a(uint256)", {4})).end.data == custom);
    // return 'text': ABI-encoded
    const Bytes ok = abi_error("ok");
    CHECK(t.call(calldata("a(uint256)", {5})).end.data == Bytes(ok.begin() + 4, ok.end()));
    // not payable: no data when sent ether, an invalid opcode for old compilers
    const auto sent = t.call(calldata("a(uint256)", {5}), 1);
    CHECK(sent.end.status == Status::revert);
    CHECK(sent.end.data.empty());
    CHECK(t.call(calldata("b()", {}), 1).end.status == Status::invalid);
    CHECK(t.call(calldata("b()", {}), 0).end.status == Status::stop);
}

TEST_CASE("text interp: loops, labels, python's and/or")
{
    Text t(
        "def sum(uint256 n): # not payable\n"
        "  s = 0\n"
        "  idx = 0\n"
        "  while idx < n:\n"
        "      idx = idx + 1\n"
        "      if idx == 3:\n"
        "          continue\n"
        "      if idx > 5:\n"
        "          break\n"
        "      s = s + idx\n"
        "      continue\n"
        "  t = 0\n"
        "  loop1: while t < 2:\n"
        "      t = t + 1\n"
        "      u = 0\n"
        "      while u < 10:\n"
        "          u = u + 1\n"
        "          continue loop1\n"
        "  return s, t, 0 and n, n or 7, 5 and n\n");
    // 1 + 2 + 4 + 5
    CHECK(t.call(calldata("sum(uint256)", {10})).end.data == words({12, 2, 0, 10, 10}));
    CHECK(t.call(calldata("sum(uint256)", {0})).end.data == words({0, 2, 0, 7, 0}));
}

TEST_CASE("text interp: memory, data, Bytes, Array, sha3")
{
    Text t(
        "def m(uint256 x): # not payable\n"
        "  mem[64] = 128\n"
        "  mem[128 len 4] = Bytes(4, 0x12345678)\n"
        "  mem[132 len 36] = Bytes(4, 0xa9059cbb), x\n"
        "  if x == 1:\n"
        "      return memory\n"
        "        from 128\n"
        "         len 40\n"
        "  if x == 2:\n"
        "      return Array(len=2, data=7, 8)\n"
        "  if x == 3:\n"
        "      return sha3(Bytes(2, 0x1901), x), mem[128 len 4] + 0, mem[mem[64] + 4]\n"
        "  return Bytes(3, 0x616263), 'de', concat(Bytes(1, 0x66), Bytes(1, 0x67))\n");
    Bytes mem{0x12, 0x34, 0x56, 0x78, 0xa9, 0x05, 0x9c, 0xbb};
    append_word(mem, 1);
    CHECK(t.call(calldata("m(uint256)", {1})).end.data == mem);
    CHECK(t.call(calldata("m(uint256)", {2})).end.data == words({32, 2, 7, 8}));
    Bytes h{0x19, 0x01};
    append_word(h, 3);
    // mem[128 len 4] as a word: its 4 bytes; mem[mem[64] + 4]: 0xa9059cbb then x
    const auto three = t.call(calldata("m(uint256)", {3})).end.data;
    CHECK(three == words({keccak256(h), 0x12345678,
                          word("0xa9059cbb00000000000000000000000000000000000000000000000000000000")}));
    CHECK(t.call(calldata("m(uint256)", {4})).end.data == Bytes{'a', 'b', 'c', 'd', 'e', 'f', 'g'});
}

TEST_CASE("text interp: a run of writes as one line - zeroes, words copied in their order where the two places meet (r12)")
{
    // what the folder writes of lines one after the other (tests/r12_joined_writes_test.cpp has the lines): the same
    // bytes as these lines, below each
    Text t(
        "def m(uint256 x): # not payable\n"
        "  mem[64] = 128\n"
        "  mem[128 len 128] = call.data[4 len 128]\n"
        "  if x == 1:\n"
        "      mem[160 len 64] = 0\n"
        "  if x == 2:\n"
        "      mem[160] = 0\n"
        "      mem[192] = 0\n"
        "  if x == 3:\n"
        "      mem[160 len 96] = mem[128 len 96]  # word by word\n"
        "  if x == 4:\n"
        "      mem[160] = mem[128]\n"
        "      mem[192] = mem[160]\n"
        "      mem[224] = mem[192]\n"
        "  if x == 5:\n"
        "      mem[160 len 96] = mem[128 len 96]\n"
        "  if x == 6:\n"
        "      mem[128 len 96] = mem[160 len 96]  # word by word\n"
        "  if x == 7:\n"
        "      mem[128 len 96] = mem[160 len 96]\n"
        "  if x == 8:\n"
        "      mem[192 len 64] = call.data[4 len 64]\n"
        "  return mem[128 len 128]\n");
    const auto of = [&](unsigned x) { return t.call(calldata("m(uint256)", {x, 21, 22, 23})).end.data; };
    CHECK(of(1) == words({1, 0, 0, 23}));
    CHECK(of(2) == words({2, 0, 0, 23}));
    // (a word written is the next one read: the first over all of them)
    CHECK(of(3) == words({3, 3, 3, 3}));
    CHECK(of(4) == words({4, 4, 4, 4}));
    // (a copy of the bytes: they are read before one is written - another result, so the remark says what is run)
    CHECK(of(5) == words({5, 5, 21, 22}));
    // (down: no word written is read later, one result)
    CHECK(of(6) == words({21, 22, 23, 23}));
    CHECK(of(7) == words({21, 22, 23, 23}));
    CHECK(of(8) == words({8, 21, 8, 21}));
    // words of the calldata, of what a call returned: each at its own offset, mod 2^256 - the last word there is, then
    // the first -, where the range's bytes end with the calldata
    Text u(
        "def m(uint256 x, uint256 y): # not payable\n"
        "  if x == 1:\n"
        "      mem[128 len 64] = call.data[y len 64]  # word by word\n"
        "  if x == 2:\n"
        "      mem[128] = call.data[y]\n"
        "      mem[160] = call.data[y + 32]\n"
        "  if x == 3:\n"
        "      mem[128 len 64] = call.data[y len 64]\n"
        "  return mem[128 len 64]\n");
    const auto at = [&](unsigned x, Word y) { return u.call(calldata("m(uint256,uint256)", {x, y})).end.data; };
    const Bytes data = calldata("m(uint256,uint256)", {1, 4});
    const Word head = load_word(data, 0);
    for (unsigned x : {1u, 2u, 3u})
        CHECK(at(x, 4) == words({x, 4}));
    CHECK(at(1, Word{0} - 32) == words({0, head}));
    CHECK(at(2, Word{0} - 32) == words({0, head}));
    CHECK(at(3, Word{0} - 32) == words({0, 0}));
    // words of any value side by side, a function's bytes before them, a text among them
    Text d(
        "def m(uint256 x): # not payable\n"
        "  if x == 1:\n"
        "      mem[128 len 100] = Bytes(4, 0x7d9d6074), caller, x + 1, bool(x)\n"
        "  if x == 2:\n"
        "      mem[128] = 0x7d9d607400000000000000000000000000000000000000000000000000000000\n"
        "      mem[132] = caller\n"
        "      mem[164] = x\n"
        "      mem[196] = 1\n"
        "  if x == 3:\n"
        "      mem[128 len 100] = Bytes(4, 0x7d9d6074), 9, 'actionKey', Bytes(23, 0), caller\n"
        "  if x == 4:\n"
        "      mem[128] = 0x7d9d607400000000000000000000000000000000000000000000000000000000\n"
        "      mem[132] = 9\n"
        "      mem[164] = 'actionKey', Bytes(23, 0)\n"
        "      mem[196] = caller\n"
        "  return mem[128 len 100]\n");
    const auto of_data = [&](unsigned x) { return d.call(calldata("m(uint256)", {x})).end.data; };
    CHECK(of_data(1).size() == 100);
    CHECK(of_data(1) == of_data(2));
    CHECK(of_data(3) == of_data(4));
}

TEST_CASE("text interp: round 5 package 22 - text after its length word and the zeroes that pad it, an address word of memory")
{
    // what the printer writes (tests/r5_text_words_test.cpp) is the same bytes as the words it replaces
    Text t(
        "def s(uint256 x): # not payable\n"
        "  mem[64] = 128\n"
        "  mem[128] = caller\n"
        "  if x == 1:\n"
        "      return Array(len=9, data='actionKey', Bytes(23, 0), 64)\n"
        "  if x == 2:\n"
        "      return 7, 9, 'actionKey', Bytes(23, 0), 64\n"
        "  if x == 4:\n"
        "      return Array(len=5, data='hello', Bytes(27, 0), 0)\n"
        "  return 7, address(mem[128]), Bytes(12, 0), mem[140 len 20], sha3(address(mem[128]), 27)\n");
    const Word key = word("0x616374696f6e4b65790000000000000000000000000000000000000000000000");
    CHECK(t.call(calldata("s(uint256)", {1})).end.data == words({32, 9, key, 64}));
    CHECK(t.call(calldata("s(uint256)", {2})).end.data == words({7, 9, key, 64}));
    CHECK(t.call(calldata("s(uint256)", {4})).end.data ==
          words({32, 5, word("0x68656c6c6f000000000000000000000000000000000000000000000000000000"), 0}));
    const auto caller = t.world.actors().front();
    Bytes h;
    append_word(h, caller);
    append_word(h, 27);
    CHECK(t.call(calldata("s(uint256)", {3})).end.data == words({7, caller, caller, keccak256(h)}));
}

TEST_CASE("text interp: stor[slot len n] - the words of n slots (a copy loop of the storage)")
{
    const Program program = parse(
        "def m(uint256 n): # not payable\n"
        "  mem[64] = 128\n"
        "  mem[128 len 32 * n] = stor[5 len n]\n"
        "  if n == 2:\n"
        "      return stor[sha3(7) + 1 len 2], stor[3 len 0]\n"
        "  return memory\n"
        "    from 128\n"
        "     len 32 * n\n");
    for (const auto& e : program.errors)
        MESSAGE(e);
    CHECK(program.errors.empty());
    Interpreter interp{program};
    const SeededWorld world{WorldConfig{.seed = 7, .random = true}};
    for (const unsigned n : {0u, 1u, 2u, 3u})
    {
        State state{world, world.contract_address(), Bytes{0x00}};
        CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        c.calldata = calldata("m(uint256)", {n});
        const Effects e = interp.run(state, c);
        Bytes want;
        Bytes seven;
        append_word(seven, 7);
        for (unsigned i = 0; i < n; ++i)
            append_word(want, n == 2 ? world.storage(world.contract_address(), keccak256(seven) + 1 + i)
                                     : world.storage(world.contract_address(), Word{5 + i}));
        INFO("n = ", n);
        CHECK(e.end.status == Status::return_);
        CHECK(e.end.data == want);
    }
}

TEST_CASE("text interp: address[](data) - the words of the data, each read as a value of the type")
{
    const Program program = parse(
        "def m(uint256 n): # not payable\n"
        "  mem[64] = 128\n"
        "  mem[128 len 32 * n] = call.data[36 len 32 * n]\n"
        "  return address[](mem[128 len 32 * n]), uint8[](mem[128 len 32 * n]), int16[](mem[128 len 32 * n]), "
        "bytes4[](mem[128 len 32 * n]), bool[](mem[128 len 32 * n], stor[3 len 1]), address[](7)\n");
    for (const auto& e : program.errors)
        MESSAGE(e);
    CHECK(program.errors.empty());
    Interpreter interp{program};
    const SeededWorld world{WorldConfig{.seed = 7, .random = true}};
    for (const unsigned n : {0u, 1u, 3u})
    {
        State state{world, world.contract_address(), Bytes{0x00}};
        CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        c.calldata = calldata("m(uint256)", {n, ~Word{0}, 0, (Word{0x12345678} << 224) | 0x8fff});
        const Effects e = interp.run(state, c);
        const Word in[3] = {~Word{0}, 0, (Word{0x12345678} << 224) | 0x8fff};
        Bytes want;
        for (unsigned i = 0; i < n; ++i)
            append_word(want, in[i] & ((Word{1} << 160) - 1));
        for (unsigned i = 0; i < n; ++i)
            append_word(want, in[i] & 0xff);
        for (unsigned i = 0; i < n; ++i)
            append_word(want, i == 0 ? ~Word{0} : i == 1 ? Word{0} : ~Word{0} - 0x7000);
        for (unsigned i = 0; i < n; ++i)
            append_word(want, (in[i] >> 224) << 224);
        for (unsigned i = 0; i < n; ++i)
            append_word(want, in[i] != 0 ? 1 : 0);
        append_word(want, world.storage(world.contract_address(), 3) != 0 ? 1 : 0);
        append_word(want, 7);
        INFO("n = ", n);
        CHECK(e.end.status == Status::return_);
        CHECK(e.end.data == want);
    }
    // the type names alone, and calls of names that end like one
    const Program other = parse(
        "def f(address[] _a, uint8[] _b): # not payable\n"
        "  return _a.length, uint8(_b.length)\n");
    CHECK(other.errors.empty());
    CHECK(!parse("def g(): # not payable\n  return address[](mem[0 len 20])\n").functions.empty());
    // values packed in the words of slots, as many as the slots said
    const Program packed = parse(
        "def p(uint256 n): # not payable\n"
        "  return uint32[](packed stor[3 len n]), uint24[](packed stor[3 len 12]), bool[](uint8[](packed stor[3 len 2]))\n");
    CHECK(packed.errors.empty());
    Interpreter values{packed};
    for (const unsigned n : {0u, 1u, 9u, 20u})
    {
        State state{world, world.contract_address(), Bytes{0x00}};
        CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        c.calldata = calldata("p(uint256)", {n});
        const Effects e = values.run(state, c);
        const auto field = [&](unsigned i, unsigned bits) {
            const unsigned per = 256 / bits;
            return (world.storage(world.contract_address(), 3 + i / per) >> (bits * (i % per))) & ((Word{1} << bits) - 1);
        };
        Bytes want;
        for (unsigned i = 0; i < n; ++i)
            append_word(want, field(i, 32));
        for (unsigned i = 0; i < 12; ++i)
            append_word(want, field(i, 24));
        for (unsigned i = 0; i < 2; ++i)
            append_word(want, field(i, 8) != 0 ? 1 : 0);
        INFO("n = ", n);
        CHECK(e.end.status == Status::return_);
        CHECK(e.end.data == want);
    }
    // a remark past the word a string is kept in
    CHECK(parse("def h(): # not payable\n  stor5 = 0x4e4f5f55524c000000000000000000000000000000000000000000000000000c  # 'NO_URL'\n  stop\n").errors.empty());
}

TEST_CASE("text interp: stor[slot len n] = data - the n slots set at once (a copy loop of the storage)")
{
    const Program program = parse(
        "def m(uint256 n): # not payable\n"
        "  mem[128 len 32 * n] = call.data[36 len 32 * n]\n"
        "  stor[5 len n] = mem[128 len 32 * n]\n"
        "  stor[100 len 2] = 0\n"
        "  stor[200 len 2] = stor[4 len 2]\n"
        "  return stor[3 len n + 3], stor[99 len 4], stor[200 len 2]\n");
    for (const auto& e : program.errors)
        MESSAGE(e);
    CHECK(program.errors.empty());
    Interpreter interp{program};
    const SeededWorld world{WorldConfig{.seed = 11, .random = true}};
    const Word self = world.contract_address();
    auto slot = [&](unsigned s) { return world.storage(self, Word{s}); };
    for (const unsigned n : {0u, 1u, 3u})
    {
        State state{world, self, Bytes{0x00}};
        CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        c.calldata = calldata("m(uint256)", {n});
        for (unsigned i = 0; i < n; ++i)
            append_word(c.calldata, Word{0x1000 + i});
        const Effects e = interp.run(state, c);
        INFO("n = ", n);
        REQUIRE(e.end.status == Status::return_);
        // slots 3, 4 as they were, 5.. the words given, then as they were;
        // 99 as it was, 100 and 101 cleared, 102; 200 and 201: slots 4 and 5
        // as the copy found them
        Bytes want;
        append_word(want, slot(3));
        append_word(want, slot(4));
        for (unsigned i = 0; i < n; ++i)
            append_word(want, Word{0x1000 + i});
        append_word(want, slot(5 + n));
        append_word(want, slot(99));
        append_word(want, 0);
        append_word(want, 0);
        append_word(want, slot(102));
        append_word(want, slot(4));
        append_word(want, n > 0 ? Word{0x1000} : slot(5));
        CHECK(e.end.data == want);
    }
}

TEST_CASE("text interp: review 2026-11-02 F1 - a Bytes(n, v) of a large n, its value short or padded")
{
    // the printer writes a wide Bytes(n, v) as its significant digits alone
    // (and up to four words as python's 2n digits): both are the n bytes
    Text t(
        "def m(uint256 x): # not payable\n"
        "  if x == 1:\n"
        "      return Bytes(129, 0x1)\n"
        "  if x == 2:\n"
        "      return Bytes(129, 0x" + std::string(257, '0') + "1)\n"
        "  if x == 3:\n"
        "      return Bytes(1048576, 0x1234)\n"
        "  return Bytes(64, 0x" + std::string(127, '0') + "1)\n");
    Bytes b129(129, 0);
    b129.back() = 1;
    CHECK(t.call(calldata("m(uint256)", {1})).end.data == b129);
    CHECK(t.call(calldata("m(uint256)", {2})).end.data == b129);
    const auto wide = t.call(calldata("m(uint256)", {3})).end.data;
    REQUIRE(wide.size() == 1048576);
    CHECK(wide[1048574] == 0x12);
    CHECK(wide[1048575] == 0x34);
    CHECK(std::all_of(wide.begin(), wide.end() - 2, [](std::uint8_t c) { return c == 0; }));
    Bytes b64(64, 0);
    b64.back() = 1;
    CHECK(t.call(calldata("m(uint256)", {4})).end.data == b64);
}

TEST_CASE("text interp: logs, external calls, precompiles, creations")
{
    Text t(
        "def l(address to, uint256 v) payable: \n"
        "  log Transfer(\n"
        "        address indexed from=caller,\n"
        "        address indexed to=address(to),\n"
        "        uint256 value=v)\n"
        "  log 0xabcd: v, indexed 7\n"
        "  log v\n"
        "  call to.transfer(address to, uint256 amount) with:\n"
        "     value 3 wei\n"
        "       gas gas_remaining\n"
        "      args caller, v\n"
        "  require ext_call.success\n"
        "  h = sha256hash(Bytes(3, 0x616263)) # precompiled\n"
        "  require sha256hash.result\n"
        "  create2 contract with 0 wei\n"
        "                  salt: 5\n"
        "                  code: Bytes(1, 0)\n"
        "  return h, return_data.size, create2.new_address\n");
    const auto caller = t.world.actors().front();
    const auto to = word("0x1111111111111111111111111111111111111111");
    const auto e = t.call(calldata("l(address,uint256)", {to, 9}), 10);
    INFO(to_string(e));
    REQUIRE(e.end.status == Status::return_);
    const auto logs = events_of<Log>(e);
    REQUIRE(logs.size() == 3);
    CHECK(logs[0].topics == std::vector<Word>{word("0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef"),
                                caller, to});
    CHECK(logs[0].data == words({9}));
    CHECK(logs[1].topics == std::vector<Word>{0xabcd, 7});
    CHECK(logs[2].topics.empty());
    CHECK(logs[2].data == words({9}));
    const auto calls = events_of<ExternalCall>(e);
    REQUIRE(calls.size() == 2);
    CHECK(calls[0].target == to);
    CHECK(calls[0].value == 3);
    Bytes input{0xa9, 0x05, 0x9c, 0xbb};
    append_word(input, caller);
    append_word(input, 9);
    CHECK(calls[0].input == input);
    CHECK(calls[1].precompile);
    CHECK(calls[1].target == 2);
    const auto creations = events_of<Creation>(e);
    REQUIRE(creations.size() == 1);
    CHECK(creations[0].salt == Word{5});
    CHECK(e.end.data == words({word("0xba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), 0,
                               creations[0].address}));
}

TEST_CASE("text interp: a call's bytes in a variable (r12)")
{
    // the identity precompile returns what it is given: each call its own bytes
    Text t("def b(uint256 x): # not payable\n"
           "  static call 0x4 with:\n"
           "       gas gas_remaining\n"
           "      args x, 7\n"
           "  _1 = ext_call.return_data[all]\n"
           "  static call 0x4 with:\n"
           "       gas gas_remaining\n"
           "      args 9\n"
           "  if x == 1:\n"
           "      _1 = ext_call.return_data[all]\n"
           "  if x == 2:\n"
           "      return _1[0 len 32] + 1\n"
           "  return _1[31 len 34], ext_call.return_data[0 len 32]\n");
    const auto call = [&](const Word& x) { return t.call(calldata("b(uint256)", {x})).end.data; };
    Bytes three{3};
    append_word(three, 7);
    three.push_back(0);  // (zeroes past its end)
    append_word(three, 9);
    CHECK(call(3) == three);
    Bytes one{9};
    one.resize(34, 0);
    append_word(one, 9);
    CHECK(call(1) == one);
    CHECK(call(2) == words({3}));

    // (read only: a part of them isn't set)
    Text set("def b(uint256 x): # not payable\n  _1 = ext_call.return_data[all]\n  _1[0 len 32] = 5\n  stop\n");
    CHECK(set.call(calldata("b(uint256)", {1})).end.status == Status::unsupported);
}

TEST_CASE("text interp: SafeMath, internal functions, constants, the fallback")
{
    Text t(
        "const name = 'Uniswap V2'\n"
        "\n"
        "def SafeMath:\n"
        "  def sub(a, b, errorMessage):\n"
        "      if b > a:\n"
        "          revert with errorMessage\n"
        "      return a - b\n"
        "  def add(a, b):  # fails with Panic\n"
        "      if a > -b - 1:\n"
        "          revert with Panic(17)  # arithmetic overflow or underflow\n"
        "      return a + b\n"
        "\n"
        "def s(uint256 x): # not payable\n"
        "  _1 = internal_0x10(x % 8, 2)\n"
        "  return SafeMath.sub(x, 5, 'too low'), SafeMath.add(x, 1), _1\n"
        "\n"
        "def _fallback(?) payable: # default function\n"
        "  return calldata.size\n"
        "\n"
        "#\n"
        "#  Internal functions\n"
        "#\n"
        "\n"
        "def internal_0x10(_param1, _param2): # recursive, a call takes 4 of the 1024 words of the stack\n"
        "  if _param1 <= 1:\n"
        "      return _param2\n"
        "  _3 = internal_0x10(_param1 - 1, _param2 * 2)\n"
        "  return _3\n");
    CHECK(t.call(calldata("s(uint256)", {7})).end.data == words({2, 8, 128}));
    CHECK(t.call(calldata("s(uint256)", {3})).end.data == abi_error("too low"));
    Bytes panic{0x4e, 0x48, 0x7b, 0x71};
    append_word(panic, 17);
    CHECK(t.call(calldata("s(uint256)", {~Word{0}})).end.data == panic);
    const Bytes name = abi_error("Uniswap V2");
    CHECK(t.call(calldata("name()", {})).end.data == Bytes(name.begin() + 4, name.end()));
    CHECK(t.call(calldata("name()", {}), 1).end.status == Status::revert);
    CHECK(t.call(Bytes{1, 2}).end.data == words({2}));
    CHECK(t.call(calldata("nothing()", {5})).end.data == words({36}));
}

TEST_CASE("text interp: what can't be run precisely is unsupported")
{
    Text t(
        "def u(uint256 x): # not payable\n"
        "  if x == 1:\n"
        "      return msize\n"
        "  if x == 2:\n"
        "      ...  # Decompilation aborted, sorry: (\"decompilation didn't finish\",)\n"
        "  return y\n");
    CHECK(t.call(calldata("u(uint256)", {1})).end.status == Status::unsupported);
    CHECK(t.call(calldata("u(uint256)", {2})).end.status == Status::unsupported);
    CHECK(t.call(calldata("u(uint256)", {3})).end.status == Status::unsupported);
    const auto& u = t.interp.unsupported();
    CHECK(u[static_cast<std::size_t>(Unsupported::msize)] == 1);
    CHECK(u[static_cast<std::size_t>(Unsupported::aborted)] == 1);
    CHECK(u[static_cast<std::size_t>(Unsupported::unset_variable)] == 1);
}

TEST_CASE("text interp: review 2026-11-02 F5 - bytes nested past the depth limit are an error, not a crash")
{
    // concat( in concat(, Array( in Array(, Bytes( in Bytes( (and an
    // expression in an expression): the parser nests without a cap
    // (iterative), the interpreter's data(), elem() and eval() recurse -
    // past the depth limit an Unsupported, where a hostile text would
    // overflow the C++ stack. The limit is a count of the levels and their
    // bytes of stack: with the sanitizers' frames the count alone (10000)
    // is reached long after the stack's end (eval's ~2000 levels)
    const auto nested = [](std::string_view open, std::string_view close, std::size_t n, std::string_view inner) {
        std::string s;
        s.reserve(n * (open.size() + close.size()) + inner.size());
        for (std::size_t i = 0; i < n; ++i)
            s += open;
        s += inner;
        for (std::size_t i = 0; i < n; ++i)
            s += close;
        return s;
    };
    const std::size_t n = 100000;
    Text t(
        "def m(uint256 x): # not payable\n"
        "  if x == 1:\n"
        "      return " + nested("concat(", ")", n, "Bytes(1, 0x66)") + "\n"
        "  if x == 2:\n"
        "      return " + nested("Array(len=1, data=", ")", n, "Bytes(1, 0x66)") + "\n"
        "  if x == 3:\n"
        "      return " + nested("Bytes(1, ", ")", n, "0x66") + "\n"
        "  return " + nested("(1 + ", ")", n, "x") + "\n");
    for (const Word x : {Word{1}, Word{2}, Word{3}, Word{4}})
        CHECK(t.call(calldata("m(uint256)", {x})).end.status == Status::unsupported);
    CHECK(t.interp.unsupported()[static_cast<std::size_t>(Unsupported::depth)] == 4);
    // within the limit (the sanitizers' frames: a few KiB a level): the bytes
    Text ok(
        "def m(uint256 x): # not payable\n"
        "  if x == 1:\n"
        "      return " + nested("concat(", ")", 500, "Bytes(1, 0x66)") + "\n"
        "  if x == 2:\n"
        "      return " + nested("Bytes(1, ", ")", 500, "0x66") + "\n"
        "  return " + nested("(1 + ", ")", 500, "x") + "\n");
    CHECK(ok.call(calldata("m(uint256)", {1})).end.data == Bytes{0x66});
    CHECK(ok.call(calldata("m(uint256)", {2})).end.data == Bytes{0x66});
    CHECK(ok.call(calldata("m(uint256)", {3})).end.data == words({503}));
}

TEST_CASE("text interp: the members of a struct param, the params' places")
{
    Text t(
        "def fill((uint256,address,uint256) order, uint256 x): # not payable\n"
        "  return order.amount, order.maker, x\n"
        "\n"
        "def unknown12345678(uint256 _param1, uint256 _param2): # not payable\n"
        "  return _param1, _param2\n"
        "\n"
        "def _fallback(?) payable: # default function\n"
        "  return _param2\n");
    const auto fill = calldata("fill((uint256,address,uint256),uint256)", {1, 2, 3, 4});
    // the members' names are the ABI's: unsupported without them
    CHECK(t.call(fill).end.status == Status::unsupported);
    t.interp.set_param_names([](std::uint32_t) -> std::optional<std::vector<NameTree>> {
        return std::vector<NameTree>{{"order", {{"salt", {}}, {"maker", {}}, {"amount", {}}}}, {"x", {}}};
    });
    CHECK(t.call(fill).end.data == words({3, 2, 4}));

    // which functions' params the text doesn't place
    const auto& fs = t.program.functions;
    REQUIRE(fs.size() == 3);
    CHECK(!fs[0].places_unknown);
    CHECK(fs[1].places_unknown);
    CHECK(fs[2].places_unknown);
    CHECK(fs[2].params.size() == 2);  // _param1, _param2: those it reads
    CHECK(!fs[2].params[1].typed);

    // an unknown function's params: the first words, unless placed by side
    // information
    Bytes unknown{0x12, 0x34, 0x56, 0x78};
    for (const Word w : {Word{5}, Word{6}, Word{7}, Word{8}})
        append_word(unknown, w);
    CHECK(t.interp.function_for(unknown) == 1u);
    CHECK(t.call(unknown).end.data == words({5, 6}));
    const ParamPlace places[] = {{68, {}}, {100, {}}};
    CHECK(!place_params(t.program, 0x12345678u, std::span(places).first(1)));  // not as many
    CHECK(!fs[1].placed);
    CHECK(place_params(t.program, 0x12345678u, places));
    CHECK(fs[1].placed);
    CHECK(t.call(unknown).end.data == words({7, 8}));
    // a known function's params are where its signature says
    CHECK(!place_params(t.program, selector_of("fill((uint256,address,uint256),uint256)"), places));

    // the fallback's _paramN: the words it reads
    Bytes other{1, 2, 3, 4};
    for (const Word w : {Word{5}, Word{6}, Word{7}})
        append_word(other, w);
    CHECK(t.interp.function_for(other) == 2u);
    CHECK(t.interp.function_for(Bytes{1, 2}) == 2u);
    CHECK(t.call(other).end.data == words({6}));
    // (side information types them; _param2 is the second word wherever the
    // words it reads are - the text names them by their places)
    const ParamPlace fallback[] = {{4, {}}, {68, {}}, {100, {}}};  // more than it reads: fine
    CHECK(place_params(t.program, std::nullopt, fallback));
    CHECK(t.call(other).end.data == words({6}));
}

TEST_CASE("text interp: side information - the types of the fallback's params")
{
    Text t(
        "def _fallback(?) payable: # default function\n"
        "  return _param1, _param2.length\n");
    Bytes cd{1, 2, 3, 4};
    for (const Word w : {Word{7}, Word{0x40}, Word{3}})  // _param2: its offset 0x40, its length 3
        append_word(cd, w);
    // _param2 a word: it has no length
    CHECK(t.call(cd).end.status == Status::unsupported);
    // the side information's lines (text_check --params), the types read
    // as a signature's
    const auto side = parse_side_info("0x12345678 68 100:uint256\n_fallback 4:uint256 36:array\n");
    REQUIRE(side);
    REQUIRE(side->size() == 2);
    CHECK((*side)[0].selector == 0x12345678u);
    CHECK((*side)[0].places.size() == 2);
    CHECK((*side)[0].places[0].offset == 68);
    CHECK((*side)[0].places[0].type.empty());
    CHECK((*side)[0].places[1].type == "uint256");
    CHECK(!(*side)[1].selector);
    CHECK((*side)[1].places[1].offset == 36);
    CHECK((*side)[1].places[1].type == "array");
    CHECK(!parse_side_info("0x1234 4:\n"));
    CHECK(!parse_side_info("_fallback 4"));  // the line's end
    std::vector<ParamPlace> places;
    for (const auto& p : (*side)[1].places)
        places.push_back({p.offset, parse_type(p.type)});
    CHECK(place_params(t.program, std::nullopt, places));
    CHECK(t.call(cd).end.data == words({7, 3}));
}

TEST_CASE("text parser: a param's type alone")
{
    const auto word = parse_type("uint256");
    REQUIRE(word);
    CHECK(!word->dynamic);
    CHECK(word->words == 1);
    const auto array = parse_type("array");
    REQUIRE(array);
    CHECK(array->dynamic);
    CHECK(array->has_length);
    CHECK(array->is_array);
    const auto tuples = parse_type("(uint256,bytes)[]");
    REQUIRE(tuples);
    CHECK(tuples->dynamic);
    CHECK(tuples->is_array);
    CHECK(tuples->elem_dynamic);
    const auto fixed = parse_type("(uint256,address)[3]");
    REQUIRE(fixed);
    CHECK(!fixed->dynamic);
    CHECK(fixed->words == 6);
    CHECK(fixed->canonical == "(uint256,address)[3]");
    CHECK(!parse_type("tuple"));  // the JSON's word for a tuple: no type of a signature
    CHECK(!parse_type("uint256 x"));
    CHECK(!parse_type(""));
    CHECK(!parse_type("uint256) + (1"));
}
