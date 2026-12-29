// Round 12, package 9: a STORE of what the slot holds since the last one is no
// line, a mask of the field's own width on it or not, a part of what a wider
// one put there (storage/stores.cpp; c00806's `uint72(stor0[_475].field_176) =
// _10`, then `= uint72(_10)`) - each trace run before and after.
#include "r8_support.hpp"

#include <string>

#include "storage/stores.hpp"

using namespace pan;
using namespace r8;

TEST_CASE("r12 same store: a field written with what it holds is no line") {
    Fixture f;
    const auto left = [](const std::string& text) {
        const Value t = V(text), u = storage::detail::split_stores(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        int n = 0;
        for (const Value l : u.args()) n += l.is(Op::STORE, 4);
        return n;
    };
    const std::string set = "(setvar tmp1 (mask_shl 72 0 0 (calldataload 4))) ";
    // c00806's `uint72(stor0[_475].field_176) = _10`, then `= uint72(_10)`
    CHECK(left("{" + set + "(store 72 176 3 tmp1) (store 72 176 3 (mask_shl 72 0 0 tmp1)) (stop)}") == 1);
    CHECK(left("{" + set + "(store 72 176 3 (mask_shl 72 0 0 tmp1)) (store 72 176 3 tmp1) (stop)}") == 1);
    // a part of what a wider write put there
    CHECK(left("{" + set + "(store 256 0 3 tmp1) (store 16 0 3 (mask_shl 16 0 0 tmp1)) (stop)}") == 1);
    CHECK(left("{" + set + "(store 256 0 3 tmp1) (store 16 16 3 (mask_shl 16 16 -16 tmp1)) (stop)}") == 1);
    // another field between; the slot's next field
    CHECK(left("{" + set + "(store 72 176 3 tmp1) (store 8 0 3 1) (store 72 176 3 (mask_shl 72 0 0 tmp1)) (stop)}") == 2);
    // other bits of it, another value, the same field written between, another slot, a wider field
    CHECK(left("{" + set + "(store 256 0 3 tmp1) (store 16 16 3 (mask_shl 16 0 0 tmp1)) (stop)}") == 2);
    CHECK(left("{" + set + "(store 72 176 3 tmp1) (store 72 176 3 (mask_shl 71 0 0 tmp1)) (stop)}") == 2);
    CHECK(left("{" + set + "(store 72 176 3 tmp1) (store 8 180 3 1) (store 72 176 3 (mask_shl 72 0 0 tmp1)) (stop)}") == 3);
    CHECK(left("{" + set + "(store 72 176 3 tmp1) (store 256 0 (calldataload 36) 1) (store 72 176 3 (mask_shl 72 0 0 tmp1)) (stop)}") == 3);
    CHECK(left("{" + set + "(store 72 176 3 tmp1) (store 72 176 4 (mask_shl 72 0 0 tmp1)) (stop)}") == 2);
    CHECK(left("{" + set + "(store 16 0 3 (mask_shl 16 0 0 tmp1)) (store 256 0 3 tmp1) (stop)}") == 2);
}
