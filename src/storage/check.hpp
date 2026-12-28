// The check of the printed accesses (lot 9 only; check.cpp).
#pragma once

#include "algebra/eval.hpp"
#include "core/memo.hpp"
#include "storage/internal.hpp"
#include "storage/storage.hpp"

namespace pan::storage::detail {

// python checks(): whether a form reads as the access it prints - proven to
// denote the slot and the bits the access reads for every value of what
// they are computed from, else refused (the access is then printed raw).
// One per analysis: the canonical expressions are memoized.
class Checker {
public:
    // held: the variables of the accesses' slots as what they hold there
    // (both places compared once each tag is its value)
    explicit Checker(const Held* held = nullptr) : held_(held) {}
    bool check(const StorageLayout& layout, Value f, const Access& a);
    // whether loc - SI(base, i), base an array of one slot an element or a
    // bytes, its words - is at `slot`, bit 0: the slots from it on are the
    // elements' from i on
    bool check_range(const StorageLayout& layout, Value loc, Value slot);
    // whether loc is at `slot`, bit 0
    bool check_slot(const StorageLayout& layout, Value loc, Value slot);
    // the number a word made of constants alone is, hashes of them among
    // these; NIL: none
    Value constant(Value v) {
        const Value n = canon(v);
        return n.is_int() ? alg::word_int(n) : Value();
    }
    u64 proven() const noexcept { return proven_; }
    u64 refused() const noexcept { return refused_; }

private:
    Value canon(Value v);        // a word
    Value bytes_canon(Value v);  // what may be bytes
    bool same(Value a, Value b);
    bool refuse() noexcept {
        ++refused_;
        return false;
    }
    const Held* held_ = nullptr;
    Memo<Value, Value> canon_, bytes_;
    u64 proven_ = 0, refused_ = 0;
};

}  // namespace pan::storage::detail
