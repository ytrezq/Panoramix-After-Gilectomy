// The variables of a function's loops, one name each (lot 9 only; round 12).
//
// The loops of a function number their variables from the same first one: the
// variable 1 is a slot of the storage in a loop, a position of the memory in
// the next. What is asked of every value a variable is set to (keys.cpp) is
// asked of one variable's, a web: the SETVARs of a name whose values may meet
// at a read. A name of several webs gets a name for each here, and back after.
//
// Why the names can return: a web's name is read and set where the variable
// was, but in a form that is written out where its own variable was read
// (keys.cpp's T) - there another web's SETVAR, made in between, would be read
// once the names are back: it counts as one of the variable's (others).
#pragma once

#include <span>
#include <vector>

#include "core/memo.hpp"
#include "core/smallvec.hpp"
#include "core/value.hpp"

namespace pan::storage::detail {

class Webs {
public:
    explicit Webs(Value trace);
    // the trace, each web of a loops' variable of several under its own name
    Value trace() const noexcept { return trace_; }
    // the trace has lines whose SETVARs aren't followed: the names as they were
    bool lost() const noexcept { return lost_; }
    // t with the variables' names
    Value restored(Value t);
    // the names of the other webs of the variable `name` is one of
    std::vector<Value> others(Value name) const;

private:
    // a variable's index -> the SETVARs that may have set it, by their numbers
    using Env = std::vector<std::vector<u32>>;

    u32 variable(Value name);
    void sets_in(Value t, std::vector<u32>& out);
    void numbered(Value sets, std::vector<u32>& out);
    Value walk(Value t, Env& env);
    Value line(Value l, Env& env);
    Value set_all(Value sets, Env& env, bool leaves);
    Value read(Value e, const Env& env);
    Value renamed(Value e, const Env& env, Memo<Value, Value>& memo);
    u32 root(u32 set);
    static void meet(Env& a, const Env& b);

    Value trace_;
    std::vector<Value> names_;           // the loops' variables
    Memo<Value, u32> index_;             // ... a name -> its index + 1
    std::vector<bool> kept_;             // ... of one web, or not known: its name stays
    std::vector<u32> parent_, of_;       // per SETVAR of one: its web's (union-find), its variable
    u32 next_ = 0;                       // the SETVARs met in this walk
    bool naming_ = false, lost_ = false; // the second walk; lines this one doesn't know
    Memo<Value, u32> fresh_at_;          // a web's name -> its index in fresh_ + 1
    std::vector<std::pair<Value, u32>> fresh_;  // (a web's name, its variable)
    std::vector<Value> web_name_;        // per SETVAR that is a web's root: its name
    Memo<Value, Value> back_;
};

}  // namespace pan::storage::detail
