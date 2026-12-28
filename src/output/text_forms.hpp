// What a function's text will show, counted on its ast (make_ast's - before
// the storage's forms - walked as the printer lays it out): what stays raw -
// memory read as it is where a decoded value could stand -, what is named -
// the functions called, the events, the errors, the strings -, how long and
// how deep it prints. Two traces of one function (the driver's: its code
// explored joining the arms of its tests again, or following each path
// alone) are compared by it: the text to print is the one a reader follows
// better, never one that hides what the other shows. It decides between two
// exact texts: nothing here has to be proven. About the forms, never about
// a language or a compiler.
#pragma once

#include <vector>

#include "core/base.hpp"
#include "core/contract.hpp"
#include "core/value.hpp"

namespace pan::output {

struct TextForms {
    u64 lines = 0;       // the lines it prints, about: one a line of the trace, an if, a loop
    u64 raw_reverts = 0, raw_errors = 0;  // reverts of memory as it is; of an Error's or a custom error's words, some of them so
    u64 raw_returns = 0, raw_logs = 0;    // returns, events whose data are memory as it is
    u64 raw_args = 0, raw_fns = 0;        // calls whose arguments, whose function are read from memory
    u64 raw_keys = 0;    // hashes of memory
    u64 differences = 0; // lengths that are the difference of two places
    u64 mem_refs = 0, mem_writes = 0;     // reads and writes of memory, each as it prints
    u64 copies = 0;      // loops that copy memory
    u64 labels = 0;      // continues of a loop around their own
    u64 long_lines = 0, chars = 0;        // the lines past the long line's width, all lines' characters, about
    u32 depth = 0;       // the deepest nesting, and its sum over the lines
    u64 depth_sum = 0;
    std::vector<u64> shown;  // what is named: the hashes of (kind, value), sorted, each once

    // a's text reads no worse than b's: shorter, nothing b names left out, and
    // no count that tools/readability.py would find grown (its RULES, with
    // their slacks, and the forms that stand for one another, COMBINED)
    static bool no_worse(const TextForms& a, const TextForms& b);
};

// fn's, simplified: its ast made for it, by deadline_ns (monotonic; 0: none)
TextForms text_forms(const FunctionInfo& fn, i64 deadline_ns = 0);

}  // namespace pan::output
