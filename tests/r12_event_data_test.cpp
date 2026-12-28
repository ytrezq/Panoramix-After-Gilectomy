// Round 12, package 9 (T2): the data of an event no database knows, which one
// dynamic tuple encodes as well as the words the ABI reading finds in it,
// states no array (simplify/passes.cpp one_tuple).
#include "r8_support.hpp"

#include <string>

#include "output/output.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
using namespace r8;

namespace {

std::string lines(std::string_view s) { return output::print_trace(V(s)); }
bool has(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

}  // namespace

// T2 (c00567's and c00572's createNewVerifierOnlyUpgrade): an event no
// database knows, its data one struct {T[] (empty), address, bytes (36)} -
// read as `32, Array(len=128, ...), address`, the offset of the bytes a length
TEST_CASE("r12 event data: data that one dynamic tuple encodes as well is the 32, then that encoding") {
    Fixture fx;
    const std::string rest = " (sized 32 96) (sized 32 (calldataload 4)) (sized 32 128) (sized 32 0) (sized 32 36)"
                             " (sized 4 0xd77346a6) (sized 32 (calldataload 36)) (sized 28 0))";
    const Value tuple = V("(data (sized 32 32)" + rest), inner = simplify::abi_arrays(V("(data" + rest));
    REQUIRE(has_op(inner, Op::ARR));
    const Value read = simplify::abi_arrays(tuple);
    CHECK(read == mk(Op::DATA, tuple[0], inner));
    CHECK(simplify::abi_arrays(read) == read);
    // the same bytes: the machine's, the offsets of a data in another from its start
    CHECK(same_runs(mk_trace({mk(Op::RETURN, tuple)}), mk_trace({mk(Op::RETURN, read)})));
    const std::string text = lines("{(log1 " + dump(tuple) + " 0xf99295381dac86f7e79e1e12b8c8a5ed4a9bd97e8d7b3d8b2a1f3e3d8f3b6b11)}");
    CHECK_FALSE(has(text, "len=128"));
    CHECK(has(output::print_trace(mk_trace({mk(Op::RETURN, read)})), "32, concat(Array(len=0, data=''), cd[4], Array(len=36, data="));
    // the number 32 and a bytes: the words after the 32 are no encoding of their own
    const Value number = simplify::abi_arrays(
        V("(data (sized 32 32) (sized 32 64) (sized 32 36) (sized 4 0xd77346a6) (sized 32 (calldataload 36)) (sized 28 0))"));
    CHECK(number[1].is(Op::ARR));
    // a lone array, its offset the 32
    const Value lone = simplify::abi_arrays(V("(data (sized 32 32) (sized 32 2) (sized 32 (calldataload 4)) (sized 32 (calldataload 36)))"));
    CHECK(has_op(lone, Op::ARR));
}

TEST_CASE("r12 event data: the words of an event of static types, that encoding among them") {
    Fixture fx;
    // (abi_static_words: the arrays of data within data read back)
    const std::string rest = " (sized 32 64) (sized 32 128) (sized 32 32) (sized 32 7) (sized 32 32) (sized 32 9))";
    const Value words = V("(data (sized 32 32)" + rest), read = simplify::abi_arrays(words);
    REQUIRE(read[1].is(Op::DATA));
    const auto back = output::abi_static_words(read, 7);
    REQUIRE(back);
    CHECK(*back == words);
    CHECK_FALSE(output::abi_static_words(read, 6));
}
