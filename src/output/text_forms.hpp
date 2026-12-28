// What a function's text will show, counted on its ast (make_ast's and the
// checked arithmetic's calls - before the storage's forms - walked as the
// printer lays it out): what stays raw -
// memory read as it is where a decoded value could stand -, what is named -
// the functions called, the events, the errors, the strings -, how long and
// how deep it prints. Two traces of one function (the driver's: its code
// explored joining the arms of its tests again, or following each path
// alone) are compared by it: the text to print is the one a reader follows
// better, never one that hides what the other shows. It decides between two
// exact texts: nothing here has to be proven. About the forms, never about
// a language or a compiler.
#pragma once

#include <string>
#include <vector>

#include "core/base.hpp"
#include "core/contract.hpp"
#include "core/value.hpp"

namespace pan::output {

struct TextForms {
    u64 lines = 0;       // the lines it prints, about: one a line of the trace, an if, a loop
    u64 cuts = 0;        // where the exploration stopped
    u64 raw_reverts = 0, raw_errors = 0;  // reverts of memory as it is; of an Error's words, not all of them known
    u64 raw_returns = 0, raw_logs = 0;    // returns, events whose data are memory as it is
    u64 raw_args = 0, raw_fns = 0;        // calls whose arguments, whose function are read from memory
    u64 raw_keys = 0;    // hashes that start with memory as it is
    u64 differences = 0; // the free pointer's word taken from a place, lengths that are the difference of two
    u64 join_lengths = 0;  // memory from the free pointer's word on, a variable in its length
    u64 selects = 0;     // `x ^ c * (x ^ y)`
    u64 split_words = 0; // a word printed as its 28 first bytes and its 4 last
    u64 slices = 0;      // slices of memory, of the return data, moved up in a word: `mem[p len 16] << 128`
    u64 rounded = 0;     // lines of four lengths rounded to a word or more
    u64 gas_reads = 0;   // the gas left read in an expression
    u64 mem_refs = 0, mem_writes = 0;     // reads and writes of memory, each as it prints
    u64 copies = 0;      // loops that copy memory
    u64 labels = 0;      // continues of a loop around their own
    u64 long_lines = 0, chars = 0;        // the lines past the long line's width, all lines' characters, about
    u32 depth = 0;       // the deepest nesting, and its sum over the lines
    u64 depth_sum = 0;
    std::vector<u64> shown;  // what is named: the hashes of (kind, value), sorted, each once
    std::vector<std::vector<u8>> texts;  // the strings, sorted, each once

    // a's text reads no worse than b's: nothing b names left out, and going
    // on where b's stops - or, stopping no more often, shorter, with no count
    // that tools/readability.py would find grown (its RULES, with their
    // slacks, and the forms that stand for one another, COMBINED)
    static bool no_worse(const TextForms& a, const TextForms& b) { return !worse(a, b); }
    // the first of those that says otherwise: its name (null: none)
    static const char* worse(const TextForms& a, const TextForms& b);
    // the counts of both that aren't 0, for a log: `lines 38/40, nesting ..`
    static std::string compared(const TextForms& a, const TextForms& b);
};

// fn's, simplified: its ast made for it, by deadline_ns (monotonic; 0: none)
TextForms text_forms(const FunctionInfo& fn, i64 deadline_ns = 0);

}  // namespace pan::output
