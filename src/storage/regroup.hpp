// The stores of whole variables (lot 9 only; regroup.cpp, python Regroup).
#pragma once

#include <optional>
#include <span>
#include <vector>

#include "core/memo.hpp"
#include "storage/internal.hpp"

namespace pan::storage::detail {

// python slot_class(): what the slots of the same place of a variable have
// in common - the steps to them without their keys and indexes
struct ClassStep {
    enum class Kind : u8 { Map, Data, Off };
    Kind kind = Kind::Off;
    bool bytes_key = false;   // Map
    bool slot_first = false;  // Map: its order
    EvmInt stride, c;         // Off: linear(offset)'s stride and constant
    bool operator==(const ClassStep& o) const {
        return kind == o.kind && bytes_key == o.bytes_key && slot_first == o.slot_first && stride == o.stride &&
               c == o.c;
    }
};
struct SlotClass {
    Word256 root{};
    std::vector<ClassStep> steps;
    bool operator==(const SlotClass&) const = default;
};

class Regroup {
public:
    // the classes of the accesses - and the lines that have each, its weight
    // in the choice of the fields -, the variables of each class whose
    // accesses are all at known bits
    Regroup(const Accesses& accesses, std::span<const u32> lines, Parser& parser);
    // the trace with its stores per variable (python Regroup.trace)
    Value trace(Value t);
    // the variables of the slot of one of the accesses, two or more of them;
    // none: one, a bytes' length and data, no known ones
    std::span<const Range> variables(const Access& a) const noexcept;

private:
    static constexpr u32 NO_CLASS = ~u32(0);
    struct Store {
        u32 cls;
        i64 size, off;
        Value val, idx, line;
    };
    u32 class_id(const SlotClass& c);
    std::optional<u32> class_of(const Access& a) const noexcept;  // NO_CLASS: none
    bool has_fields(u32 id) const noexcept;
    bool is_one_word(u32 id) const noexcept;
    std::optional<Store> store(Value line) const;
    Value itself(Value line);
    std::vector<Value> run(std::span<const Value> lines);

    std::vector<SlotClass> classes_;
    std::vector<std::vector<RootAccess>> accs_;  // per class: (size, off, written)
    std::vector<std::vector<Range>> fields_;     // per class with fields
    std::vector<u32> has_fields_, one_word_;
    Memo<Key3, u32> cls_;  // access -> class + 1 (NO_CLASS + 1 = 0: none... see class_of)
    Memo<Value, Value> memo_;
};

}  // namespace pan::storage::detail
