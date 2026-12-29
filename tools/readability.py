#!/usr/bin/env python3
"""The readability of decompiled texts, measured and compared: the automatic
form of what the manual review's second round looked for (corpus/review/r2).

    tools/readability.py texts PANCXX SIGDB LIST OUT [-j N] [--timeout S]
    tools/readability.py measure DIR OUT.jsonl[.xz]
    tools/readability.py best OUT.jsonl[.xz] SET... 
    tools/readability.py compare OLD NEW [--allow FILE [--prune]] [--expect FILE...] [--report FILE.md] [--list FILE.jsonl] [--top N]
    tools/readability.py expect --texts DIR [--texts DIR...] FILE...
    tools/readability.py selftest

`expect` checks the expectations of FILEs (tests/readability/expect/*.txt:
lines `NAME FUNCTION has|lacks|most:N|least:N PATTERN`, BUILD.md) on the texts
of the DIRs. Pattern rules (PATTERN_RULES below) are counts of the lines a
regular expression matches, each added with the change that made it rarer
(one of EACH counts every match: `mem_refs`, the references to raw memory a
function's text prints).

`texts` decompiles the .hex files LIST names (a file of paths, a directory)
into OUT/NAME.txt, and into OUT.results.tsv the results of calls each text
names, or misreads - reads as the last call's though another's (none may:
status 3; src/output/returned.cpp). `best` writes the best each function has shown in the
SETs (oldest first; directories of texts or `measure` files): each count
its least, each string, call, event, error and form any of them showed -
the baseline a ratchet keeps (make readability-baseline). DIR holds such NAME.txt files (`pancxx decompile
--no-color`). OLD and NEW are such directories or `measure` files. `compare` exits with status 1 when NEW
has a regression that FILE doesn't allow.

What is measured, per function of a text:

- what the text shows decoded - the strings a revert gives, the names of the
  functions called, of the events logged, the custom errors (names or
  selectors; not a cast heading revert data, `revert with uint128(caller >>
  32) | 0x1de45ad1...`). One that OLD has and NEW hasn't is a regression: the
  revert, call or event is still there, as raw memory (a name that NEW shows
  by the selector the signature database gives it, or a selector by its
  name, isn't lost: --sigdb);
- counts of the forms a reader can't follow, each of which must not grow
  (the rules are RULES below): reverts, returns, call arguments, call
  functions and event data printed as raw memory; differences of two reads
  of the free memory pointer left unfolded; storage keys hashed from raw
  memory; arguments split in byte slices; copies left as loops, `while
  True` loops whose first statement is their exit test, loop labels,
  rotated loops; in `def storage`, structs of one slot and mappings named
  after a hashed slot alone at it; paths cut (below); words of memory
  named for the one read of the line after; GAS reads
  nothing uses, GAS read inside an expression; a loop variable carried as
  an offset of a hash; stores of the bytes after a selector; Error(string)
  reverts printed word by word; constants factored by a time unit, words of
  63 hex digits; lines over 240 characters or with four or more rounded
  lengths; raw memory writes; the nesting depth; the text's size.

The paths cut (`cut`) are the paths the decompiler didn't finish: its abort
lines, and the ifs without else, each the last line of its block, whose other
side leaves the block for an abort line and whose body may go on - a cut
path that ends far from its test, in an abort the folder shares with others
(`silent`: those ifs alone). The count is the same whether each cut path
ends with its own abort line or falls through to one: a fix lowers it by
fewer paths cut, not by fewer lines. Both are compared once both sides
measured them, as the pattern rules. A function the old text showed cut
(abort lines) and the new one whole has none of its counts compared - they
are those of more of it than the old text showed - and the baseline takes
them as they are; what it shows (strings, calls, events, errors, forms) is
compared.

A rule compares one function of OLD with the same function of NEW: the same
name, overloads paired by their parameters' types, then in the order printed.
A count's tolerance is there for the counts that follow the number of paths
printed. A line's nesting is its statement's: a line indented past a
statement that opens no block continues it (a wrapped revert's arguments,
aligned past `revert with`, are no deeper than the revert). The mean nesting
is compared when either side has 30 lines or more (below, a line or two more
moves it a lot), and is a regression only when the summed nesting grew too:
a mean that rose because shallow lines left the text (raw memory writes now
decoded) is none. A string, call, event or error a
function no longer shows isn't lost when the text shows it in a function
that didn't (a message moved to the call sites, a call into a helper's def),
or in the def of a helper the function calls (`SafeMath.add(x, y)`, its
message in `def SafeMath:`); one a helper's def no longer shows isn't lost
when a function shows it (back at the call sites, even one that showed it
already). A decoded form is a kind, not a thing with a
name: the `Array` another function gained is not the one a function lost.
The Error(string) reverts printed
word by word are counted with the raw reverts: a raw revert that became an
Error with its message decoded is no regression. The `while True` loops are
counted with the rotated loops (`while _x + 1 != N`, the first iteration
printed before the loop) and the labelled jumps (`continue loop1`): they are
the prints of a loop whose exit is no plain test at its head, and one that
was rotated or left by a labelled jump and is now `while True` is no
regression - a loop with a plain test that becomes `while True` is one, and
so is a loop that becomes rotated or labelled. A loop's label (`loop1:
while ...`) doesn't hide the loop. The long lines and the lines of rounded
lengths are counted with the copies left as loops: a loop that copied a
buffer word by word and is now the one write of what the buffer holds
(`mem[p len n] = selector, 64, sha3(...), ...`, long because it shows the
content) is no regression - a long line more with the loops as they were is
one; so is a long line or a line of rounded lengths that a raw memory form
(a call's data, a revert's, an event's, a return's, a free-pointer difference)
became: the decoded call prints 14 arguments where `mem[p len n]` stood, and
the count of the long lines is compared with that of the raw forms, the
copies left as loops and the long lines together. A GAS read inside an
expression is counted with the raw forms too: the read a raw revert's buffer
held, printed in the decoded revert that reads it. A call whose function is
a memory slice is counted with the calls' raw arguments: a call's data
printed as raw memory is its function when it is the four bytes of a
selector, its arguments otherwise (the length now known to be 4). A rule counted with others
is a regression only when its own count grew: a raw revert more is one of the
raw reverts, not also one of the Errors counted with them.

The allow file (`compare --prune` rewrites it: the lines no regression needs
dropped, the counts lowered): lines `NAME FUNCTION RULE [MOST]  # why`, the first three
shell patterns (`*` for any, `ensdom122_*`), MOST the most the count may
reach (for a lost_ rule, the number of items lost); a regression a line
allows is reported as allowed and doesn't fail the comparison. A known
regression listed with its count can't grow unnoticed.
"""
import argparse
import collections
import concurrent.futures
import fnmatch
import functools
import hashlib
import subprocess
import json
import lzma
import os
import re
import sys

LONG = 240
STRING = re.compile(r"'((?:[^'\\]|\\.)*)'")
CALL = re.compile(r'^(?:static call|delegate|call) (.*?) with:')
FN = re.compile(r'\.([A-Za-z_]\w*)\(')
# (the text's own: ext_code.size(a), block.hash(n), eth.balance(a), SafeMath.sub(a, b))
PLACE_NAME = re.compile(r'size|hash|balance|(?:add|sub|mul|div|mod)(?:Signed)?\d*')
LOG_NAME = re.compile(r'^log ([A-Za-z_]\w*)\(')
LOG_TOPIC = re.compile(r'^log (0x[0-9a-f]{8})[0-9a-f]*')
ERR_NAME = re.compile(r'^revert with ([A-Za-z_]\w*)\(')
ERR_SEL = re.compile(r'^revert with (0x[0-9a-f]{8})\b')
# (r6 29) the printer's casts: revert data that starts with one - the selector
# packed with an argument's high bits, `revert with uint128(caller >> 32) |
# 0x1de45ad1..., Bytes(4, uint32(caller)), owner` - shows no error's name
CAST = re.compile(r'u?int\d+|bytes\d+|address|bool')
# (r6 46) a log without a topic prints its data: data that starts with one of
# the printer's forms of bytes - `log Bytes(16, 0), mem[_2413 + 208 len 16],
# ...`, `log sha3(...), ...` - or with a cast - `log uint128(_124), ...`, the
# same word named - shows no event's name
LOG_DATA = re.compile(r'Bytes|sha3|Array')


# (the texts measured at once: the machine has 2 CPUs)
JOBS = 2


def event_name(x):
    """x names an event: not a cast nor the printer's form of a log's data."""
    return not (CAST.fullmatch(x) or LOG_DATA.fullmatch(x))
# a difference of free-pointer reads: `- mem[64]`, or in a length a name less
# a name (`len _7 - _5`, `len 32 * _6 - _23 + t - 160`) - (r8) the first not
# itself taken away: `len -_13 - _35 + t - 644`, `len v - 32 * _3 - _11 - 160`
# are two lengths off an end a loop moved, no read less another (the same
# bytes the text printed `mem[-_20 + 676 len _20 + t - 676]` under a name set
# to the sum, or `mem[_11 + 32 len -_11 + v - 32]` before their head was read)
# - (r12) in the order the terms print in, that of the names' numbers: `len
# -_424 + _960` is `len _960 - _971` once the pointer has another name (the
# key `ptr_diff` of the baselines counted the second alone, a third of them)
PTR_DIFF = re.compile(r'- mem\[64\]|len [^\]]*?(?:(?<!- )(?<!-)(?<!\* )\b(?:\w+ \* )*_\d+ - _\d+|-_\d+ \+ (?:\w+ \* )*_\d+)')
# (r12) the names the difference is of: those set in the function to sums of
# lengths alone - `_17 = ceil32(cd[...]) + 32 * _9 + 644`, no memory read, no
# loop's variable, no other name that isn't one - are no pointers: a call whose
# data printed as `mem[p len _17 - 192]` says once decoded how long its padding
# is, `len _17 - _19 - 644` (lengths_only)
VARIABLE = re.compile(r'\b_\d+\b')
LOOP_VAR = re.compile(r'\b(?:idx|[s-z]|var\d+)\b')
SPLIT = re.compile(r'Bytes\(28, .*?\), Bytes\(4, ')
GAS_VAR = re.compile(r'^(_\d+) = gas_remaining$')
OFFSET = re.compile(r'^\w+ = sha3\((.*)\) - (.+)$')
MEM_WRITE = re.compile(r'^mem\[.*\] = ')
PARTIAL = re.compile(r"^mem\[.* len 28\] = (?!')")  # (r12: a string of 28 characters is one)
TIME_CONST = re.compile(r'0x[0-9a-f]{9,} \* (60|3600|86400|604800|31536000)\b')
ROTATED = re.compile(r'^while _\w+ \+ 1 != \d+:')
ODD_HEX = re.compile(r'\b0x[0-9a-f]{63}\b')
GAS_LINE = re.compile(r'^(gas |_\d+ = gas_remaining$)')
HELPER = re.compile(r'\b([A-Za-z_]\w*)\.[A-Za-z_]\w*\(')   # SafeMath.add(: a call into a def's helper
INTERNAL = re.compile(r'\b(internal_0x[0-9a-f]+)\(')         # a call of an internal function with a def of its own
SELECTOR_SHOWN = re.compile(r'(?:unknown|0x)([0-9a-f]{8})')  # a call's or an error's selector, no name
PRECOMPILE = re.compile(r'0x(?:[1-9a-f]|1[01]|100)')        # the EVM's precompiles (0x01..0x11, 0x100)
MEAN_DEPTH_LINES = 30
LOOP_LABEL = re.compile(r'^loop\d+:\s+')
ROUNDED = ('ceil32(', 'floor32(', 'Mask(250, 5')
# an event's line that prints its signature, then its data as read (`log
# Name(type name, ...): data`), the types it declares; one of them dynamic
LOG_SIG = re.compile(r'^log [A-Za-z_]\w*\((.*?)\): ')
DYNAMIC_TYPE = re.compile(r'\bbytes\b|\bstring\b|\[\]')

# the counts, and how much one may grow: (name, absolute slack, relative slack, what it is)
RULES = [
    ('raw_revert', 0, 0.0, 'reverts printed as raw memory'),
    ('raw_return', 0, 0.0, 'returns printed as raw memory'),
    ('raw_args', 0, 0.0, "calls' arguments holding raw memory"),
    ('raw_fn', 0, 0.0, 'calls whose function is a memory slice'),
    ('raw_log', 0, 0.0, 'events whose data hold raw memory'),
    ('raw_stor', 0, 0.0, 'storage keys or hashes of raw memory'),
    ('split_args', 0, 0.0, 'arguments split in byte slices'),
    ('copy_loops', 0, 0.0, 'memory copies left as loops (that check nothing)'),
    ('labels', 0, 0.0, 'loop labels (continue loopN)'),
    ('unused_gas', 0, 0.0, 'GAS reads nothing uses'),
    ('offset_loop', 0, 0.0, 'loop variables carried as an offset of a hash'),
    ('partial_store', 0, 0.0, 'stores of the 28 bytes after a selector'),
    ('raw_error', 0, 0.0, 'Error(string) reverts printed word by word'),
    ('inline_gas', 0, 0.0, 'GAS read inside an expression'),
    ('time_const', 0, 0.0, 'big constants factored by a time unit'),
    ('rotated', 0, 0.0, 'rotated loops (while _x + 1 != N)'),
    ('identity', 0, 0.0, 'unused identity-precompile copies'),
    ('odd_hex', 0, 0.0, 'words printed with 63 hex digits'),
    ('long', 1, 0.10, "lines over %d characters (each variable's name no longer than storN)" % LONG),
    ('rounded', 1, 0.10, 'lines with four or more rounded lengths'),
    ('mem_writes', 2, 0.10, 'raw memory writes'),
    ('depth', 2, 0.0, 'the deepest nesting'),
    ('mean_depth', 50, 0.20, 'the mean nesting, in hundredths of a level'),
    ('chars', 2000, 0.25, "the function's size in characters"),
]
# the counts of the text's structure added after the first baselines:
# compared once both sides measured them, as the pattern rules (below)
#
# (r9) Three of them the first baselines' rules made precise - each counted
# what a change proven right brought as often as what it lost (the allow
# lines that said so, round 6's): `while_true` every `while True`, where the
# loss is a loop whose exit test heads it (head_test_loops); `structs` every
# struct of `def storage`, where the loss is the phantom field a split
# argument makes in one slot (review r2: a mapping of addresses read as a
# struct) - a struct of two slots or more is the fields the code reads at
# each; `hashed_decl` every mapping named after a hashed slot, where the loss
# is a slot the compiler hashed in advance, keccak(c . p), an element of the
# mapping at p (round 5, package 07) - alone at its slot, where the members
# of a namespace (ERC-7201's base + k) or a struct's fields lie at the slots
# next to each other (lone_hashed). Each a new key: the counts of the old
# ones not compared with them.
STRUCT_RULES = [
    ('cut', 0, 0.0, 'paths cut: abort lines, ifs whose other side falls through to one'),
    ('silent', 0, 0.0, 'paths cut that fall through to an abort far from their test'),
    ('while_head', 0, 0.0, '`while True` loops whose exit test is their first statement'),
    ('structs1', 0, 0.0, '`def storage` lines with a struct of one slot'),
    ('hashed_lone', 0, 0.0, '`def storage` mappings named after a hashed slot no other variable is next to'),
    ('word_once', 0, 0.0, 'words of memory named for the one read of the line after'),
    # (round 12, package 8: a struct's members that are mappings, arrays,
    # bytes have lines of their own under their variable's; what they are
    # typed as is measured apart from the variables')
    ('members1', 0, 0.0, "`def storage` lines of a struct's member with a struct of one slot"),
    ('stale_data', 0, 0.0, "reads of the last call's return data at a place named before that call"),
    ('ptr_diff2', 0, 0.0, 'differences of free-pointer reads left unfolded'),
    ('empty_place', 0, 0.0, "reads of memory at a name that is the empty bytes' word on one path, a buffer on another"),
    ('unset_name', 0, 0.0, 'variables a function reads and no line of it sets'),
]
STRUCT_KEYS = frozenset(r[0] for r in STRUCT_RULES)
# the forms of memory the text shows as it is, not decoded: what a long
# line or a line of rounded lengths often is the decoding of
RAW_FORMS = ('raw_revert', 'raw_return', 'raw_args', 'raw_fn', 'raw_log', 'ptr_diff2')
# a rule whose count is the sum of these, and a regression only when its
# own count grew too (raw_error: with the raw reverts; while_head: with the
# rotated loops and the labelled jumps - the three prints of a loop whose
# exit is no plain test at its head; long, rounded: with the copies left as
# loops - the loop, or the one long write of what it copied - and with the
# raw memory forms: a call's data, a revert's, an event's, a return's now
# decoded print what the buffer holds, `mem[p len n]` of the old text being
# 14 arguments of the new, one of them a sum of rounded lengths; inline_gas
# (r6 34): with the raw memory forms - a GAS read the raw form's buffer held,
# `_274 = gas_remaining` then `mem[mem[64] + 4] = _274 << 224` and `revert
# with memory from mem[64] len 36`, is the decoded revert's operand, `revert
# with 0x2882569d, gas_remaining << 224`, printed in the one line that reads
# it as the decompiler prints such a read (output::inline_gas_reads); raw_fn
# (r6 37): with the raw arguments - a call whose data the text prints as raw
# memory prints it as its function when those are the four bytes of a
# selector, as its arguments otherwise: `static call a with: args mem[p len
# q - p']` whose length now reads 4 is `static call a.mem[p len 4]`, the same
# raw call (raw_fn first: the groups after it take their sums with its count
# as best leaves it); ptr_diff2 (r6 50): with the hashes of raw memory - a
# hash whose data is now read as its parts prints the free pointer
# difference its raw length held, which the pattern doesn't see there:
# `sha3(mem[_23 + 32 len -_23 + u - 32])` is `sha3(128, ..., mem[_23 + 192
# len 32 * _6 - _23 + t - 160], ...)` (before the groups that count it too),
# and (r12) with the references to raw memory - a call whose data was `mem[p
# len _17 - p - 192]` is read as its arguments, one of them the offset of an
# array in them, `_17 - 32 * n - 228` (c00057) - (after raw_stor, whose count
# best raises first);
# long, rounded (r8): with the references to raw memory (mem_refs) - a
# copy's source, a hash's data, a storage key the text now reads as what
# the memory held prints it where `mem[p len n]` stood: a reference to raw
# memory fewer for a line made long (a part one side didn't measure isn't
# counted on either: parts_of) - and (r12) with the hashes of raw memory: a
# proposal's id, `sha3(mem[_47 + 32 len -_47 + u - 32])`, is the hash of its
# ten parts, two of them arrays still in memory; raw_stor (r10): with the references to raw
# memory too - a key hashed from a scratch word the text read into a name,
# `_5 = mem[0]` then `transient[sha3(_5, 0)]`, is the hash of the word the
# scratch held once the walk knows it, `sha3(mem[_186 + 32 * s + 32], 0)`:
# the same key of raw memory, the name's line gone - a hash of raw memory
# more for a reference fewer (after ptr_diff2: best takes ptr_diff2's residue
# with the least count of raw_stor, then raises raw_stor to keep its own sum
# - the other order would leave ptr_diff2 a count no text has); raw_args
# (r11): with the references to raw memory as well - a word of memory, or a
# hash of some, that a name held for a call's argument and for a write of the
# call's buffer, `_115 = mem[_226 + 36]` then `mem[_226 + 164 len 68] =
# Bytes(4, 0xa9059cbb), _115, _223` and `args _115, _223`, is read in the
# call's line once the walk knows the write dead (the bytes the call returned
# read where the code copied them: nothing reads the buffer any more), `args
# mem[_107 + 36], _223`: the same argument of raw memory, the name's line and
# the write gone - an args line of raw memory more for references fewer
# (before raw_fn: best raises raw_args to keep this sum, raw_fn then takes
# its residue with the count raw_args is left); raw_log (r12): with the
# references to raw memory too, for the same reason - `_24 = mem[_514 +
# 128]`, read by a write of the event's buffer and by the event, is read in
# the event's line once that write, which nothing reads, is gone; slice_check3
# (r12): likewise - a bytes4 a call returned, `_30 = mem[_29]` then `Mask(32,
# 224, _30)`, is `ext_call.return_data[0 len 4] << 224` once the walk knows
# what the word holds; word_once (r12): likewise - a word two lines read has a
# name; one of the two read as what it is, or gone with the write it was for,
# the name is read once and the text has a reference fewer); mem_writes
# (r12): with the other references to raw memory (mem_reads, part_count) - a loop
# of two trips that builds an array of structs prints its writes once per trip
# when it is run through, and what they wrote is known where it is read: c00054's
# `mem[mem[256] + 90 len 6] > mem[mem[224] + 90 len 6]` is the two slots'
# fields, 14 lines of a loop 8 plain writes: as many references to raw memory,
# or fewer; ptr_diff2 (r12): with the copies left as loops too - the bytes a loop
# copied, counted down from `idx = _84 - _85 - 32`, are `mem[_84 len _84 - _85 - 32]
# = mem[_85 + 32 len _84 - _85 - 32]` once it is a line: the difference the loop
# started from;
# long (r12): with the raw accesses of the storage as well (RAW_SLOTS) - three
# reads of an element's fields, `uint112(stor[_452].field_112)`, are longer by
# their names, `uint112(stor7[_369][_404].field_112)`: a line made long by the
# names of what it printed raw;
# size_min (r12) as raw_log: `_9 = return_data.size` is read where the next
# buffer is, `mem[_7 + ceil32(_9) len min(32, return_data.size)]`, that was
# `mem[mem[64] len min(32, return_data.size)]`: a name more, a word of memory
# fewer in each;
# slice_check3 (r12) as raw_log: `_592 = mem[_183 + 32]`, then `Mask(32, 224,
# _592)` in the event and in the write, is `mem[_183 + 32 len 4] << 224` in
# the event's line, the name's gone
# RAW_SLOTS (r12): each with the others - a slot written as its hash or its sum
# is as raw by the name of it: a line `_7 = sha3(caller, 5)` and four accesses
# `stor[_7 + 1]` are four more of slot_vars and four fewer of slot_hashes
RAW_SLOTS = ('slot_vars', 'slot_hashes', 'slot_consts', 'slot_sums', 'slot_words')
# (r12) the lines of `def storage` that are one kind of variable's, and what
# they are some of: more of them are no regression where as many are declared
# that weren't (accesses printed raw before)
DECLARED = {'members1': 'members', 'structs1': 'slots', 'hashed_lone': 'slots'}
# ... and `def storage` is no longer for them than a line each
DECLARED_CHARS = 160
COMBINED = {**{key: RAW_SLOTS for key in RAW_SLOTS},   # (first: `long` shares them, best)
            'mem_writes': ('mem_writes', 'mem_reads'),
            'raw_error': ('raw_error', 'raw_revert'), 'while_head': ('while_head', 'rotated', 'labels'),
            'raw_args': ('raw_args', 'mem_refs'), 'raw_log': ('raw_log', 'mem_refs'),
            'raw_fn': ('raw_fn', 'raw_args'), 'raw_stor': ('raw_stor', 'mem_refs'),
            'ptr_diff2': ('ptr_diff2', 'raw_stor', 'copy_loops', 'mem_refs'),
            'slice_check3': ('slice_check3', 'mem_refs'), 'word_once': ('word_once', 'mem_refs'),
            'size_min': ('size_min', 'mem_refs'),
            'long': ('long', 'copy_loops', 'mem_refs', 'raw_stor') + RAW_FORMS + RAW_SLOTS,
            'rounded': ('rounded', 'copy_loops', 'mem_refs', 'raw_stor') + RAW_FORMS,
            'inline_gas': ('inline_gas',) + RAW_FORMS}
# The rules counted by a pattern, line by line - each added with the change
# that lowered its count, so that the gain can't be lost unseen:
# Pattern(key, absolute slack, relative slack, what it is, the pattern (a
# regular expression searched in each line, stripped of its indentation),
# where ('code': every line of a function, its def line and a log's argument
# lines included; 'storage': the lines of `def storage`; 'shown': a function's
# lines as the text has them - the others read a place of memory said by its
# object's variable as the memory it is, as_memory), a line it counts, a line
# it doesn't). selftest checks each rule on its two lines. A comparison
# compares a rule only when both sides measured it: a measure file lists the
# pattern rules it measured (its first line), and `best` - make
# readability-baseline - takes a rule's counts from the sets that measured it,
# so a new rule is measured by the next baseline from the build's texts. A
# rule whose pattern changes takes a new key.
Pattern = collections.namedtuple('Pattern', 'key slack rel what pattern where counts ignores')
# (lazy_safemath's: a character that is no parenthesis and doesn't begin
# `SafeMath.`, a group in parentheses of such, eight deep at most; three
# deep it missed the lines whose first operand nests four - `require (10**18
# == (10**18 * a + 10**18 * (b * (c / d)) ...) / e or ...) and f * SafeMath`
# - which the printer's factoring brought to three, c00860: round 5 w8)
_NO_SM = r'(?:(?!SafeMath\.)[^()])'
_NO_SM_GROUP = r'\((?:%s)*\)' % _NO_SM
for _ in range(7):
    _NO_SM_GROUP = r'\((?:%s|%s)*\)' % (_NO_SM, _NO_SM_GROUP)
# (xor_select2's: a group in parentheses that holds an xor at its own level,
# groups inside it eight deep at most)
_XOR_CHAR = r'[^()]'
for _ in range(8):
    _XOR_CHAR = r'(?:[^()]|\(%s*\))' % _XOR_CHAR
_XOR_GROUP = r'\(%s*? \^ %s*\)' % (_XOR_CHAR, _XOR_CHAR)
# (slice_check3's: a place, brackets in it four deep at most)
_PLACE = r'[^\[\]]*'
for _ in range(4):
    _PLACE = r'(?:[^\[\]]|\[%s\])*' % _PLACE
# (neg_test's: a sum with a term added, before the next word of the line; the
# parentheses and brackets of its terms two deep at most)
_POSITIVE = (r'(?:(?! (?:or|and) )(?:[^()\[\]+]|\((?:[^()]|\([^()]*\))*\)|\[(?:[^\[\]]|\[[^\[\]]*\])*\]))* \+ ')
PATTERN_RULES = [
    # package 01 (round 5): a line whose first SafeMath call comes after an
    # `and` or an `or` of the line's top level (not one in parentheses
    # before it) - the text evaluates the call only where the left operand
    # lets it, so its checks don't run on every path unless a line before
    # evaluated it (tranche 2's bug 2: c00902's `if _param1 and
    # SafeMath.sub2(...) != ...` returned 0 where the contract reverts)
    # (round 5 w8: `lazy_safemath2` - the groups before the first SafeMath
    # eight deep, not three: the key `lazy_safemath` of the baselines counted
    # 0 in c00860 where four lines of that shape nested a level too deep to
    # be seen; the printer's factoring made them three)
    Pattern('lazy_safemath2', 0, 0.0, 'lines whose first SafeMath call follows an `and` / `or`',
            r'^(?=.*\bSafeMath\.)(?:%s|%s)*?\b(?:and|or)\b.*\bSafeMath\.\w+\(' % (_NO_SM, _NO_SM_GROUP), 'code',
            'if _param1 and SafeMath.sub2(ext_call.return_data[0], _1) != (-1 * _param1 * _1 + _param1 * '
            'ext_call.return_data[0]) / _param1:',
            'if (x * y - y * t) / 10**18 - (a < b or c < d) - 1 > SafeMath.dec((x * y - y * t) / 10**18):'),
    # Round 5, package 03 (an event's names only beside its inputs' values):
    # a log's data cut in pieces that straddle its words, the event's names
    # put on the pieces in order - t02's c00699/c00785 `int256 amount1=mem[620
    # len 20]`, `uint256 ltv=Bytes(62, 0)`: a name on bytes that aren't a word
    # (pieces are regrouped into the words they make, or no name is printed;
    # a topic is a word, whatever its value prints as)
    Pattern('event_piece_name', 0, 0.0, "an event's input named on a piece of its data that isn't a word",
            r'^(?:log \w+\()?[\w\[\](),]+ (?!indexed )\w+=(?:Bytes\((?!32,)\d+, |(?:mem|call\.data|'
            r'ext_call\.return_data|code\.data)\[[^\[\]]* len (?:[1-9]|[12]\d|3[01])\][,)]*$)', 'code',
            'int256 amount1=mem[620 len 20],', 'address indexed user=mem[204 len 20])'),
    # and the names of an event's signature beside values listed in another
    # order (the data, then the topics) when which inputs are topics isn't
    # known - c00737's `log FeesClaimed(address account, uint256 xdrAmount):
    # _14, indexed token`: the types alone
    Pattern('event_listed_names', 0, 0.0, "an event's names in its signature, its values listed after it",
            r'^log \w+\((?:[\w\[\]]+ \w+, )*[\w\[\]]+ \w+\): ', 'code',
            'log FeesClaimed(address account, uint256 xdrAmount): _14, indexed token',
            'log FeesClaimed(address, uint256): _14, indexed token'),
    # Round 5, package 08: the members of a struct whose base the code computes
    # (a hash a variable holds, a namespace's base keccak(..) & ~0xff) read as
    # the elements of fixed arrays at the members' offsets - `def storage`
    # declaring arrays the contract hasn't at slots 1..11 (c00616's stor1 ..
    # stor11, c00985's `fixed array of struct of 256 slots at storage 1`):
    # a fixed array of no length, no getter's name
    Pattern('stor_fixed', 0, 0.0, '`def storage`: fixed arrays of no length a slot names (stor<N>)',
            r'^stor\d+ is fixed array of [a-z]', 'storage',
            'stor3 is fixed array of uint256 at storage 3', 'stor51 is fixed array of 144 struct of 1 slot at storage 51'),
    # (Round 5, package 07's `hashed_decl` - every `def storage` mapping named
    # after a hashed slot - is hashed_lone since r9: STRUCT_RULES, lone_hashed.)
    # package 12 (round 5): a custom error whose selector hides in a constant
    # followed by memory (t02's P20) - the constant ends with the zero bytes
    # of a word whose other bytes are read from memory: the constant without
    # them, then that word (simplify/lines.cpp, constant_then_memory)
    Pattern('error_in_bytes', 0, 0.0, 'reverts of a constant ending with zero bytes, then memory',
            r'^revert with Bytes\(\d+, 0x[0-9a-f]*[1-9a-f]0?(?:00)+\),(?: mem\[|$)', 'code',
            'revert with Bytes(16, 0xa1726e40000000000000000000000000), mem[_46 + 32 * idx + 44 len 20]',
            'revert with 0xa1726e40, address(mem[_46 + 32 * idx + 44 len 20])'),
    # package 19 (round 5): a function of `def SafeMath:` made from a use whose operands are the
    # same value (x * x) compared a * b / a with a - read on its own, mul(a, b) failing wherever
    # b != a; such a use now calls a function made from distinct operands, or keeps its check
    Pattern('sm_same_operands', 0, 0.0, 'SafeMath product checks of a * b / a against a',
            r'\ba \* b / a [!=]= a\b|\ba [!=]= a \* b / a\b', 'code',
            'if a != a * b / a and a:', 'if b != a * b / a and a:'),
    # Package 09 (round 5, storage: packed slots): an element of a packed array
    # (i % per) * width bits into the slot i / per read as a mask of its slot's
    # word at that offset (c00683's uint32[]: 1,026 lines), or written as the
    # whole word with the element's bits cleared and or-ed in at a runtime
    # offset; a field updated in place written as whole-slot arithmetic that
    # keeps the slot's other bits (c00634: `stor207 = -2^128 * x + (stor207 >>
    # 128 << 128) | uint128(stor207)`). (The slot by its number, or as a word
    # of the array's data, `stor10.words[idx / 8]`: no element either.)
    Pattern('packed_reads', 0, 0.0, 'packed elements read as masks of their slot',
            r'Mask\(\d+, \d+ \* .*?, (?:stor\[|[^,]*\.words\[)', 'code',
            'mem[_25] = Mask(32, 32 * (idx % 8), stor[idx / 8 + sha3(10)]) >> 32 * (idx % 8)',
            'mem[_25] = stor10[idx]'),
    Pattern('packed_writes', 0, 0.0, 'packed elements written as their slot\'s word',
            r'^(?:stor|\S*\.words)\[.*\] = .*(256\*\*\(|<< \d+ \* \()', 'code',
            'stor[s / 8 + sha3(10)] = 256**(4 * (s % 8)) * x | ~(4294967295 * 256**(4 * (s % 8))) & stor[s / 8 + sha3(10)]',
            'stor10[s] = stor10[s + 1]'),
    Pattern('slot_arith', 0, 0.0, 'fields written as whole-slot arithmetic',
            r'^(\S+) = .*\b\1 >> \d+ << \d+', 'code',
            'stor207 = -340282366920938463463374607431768211456 * _param1 + (stor207 >> 128 << 128) | uint128(stor207)',
            'stor207_128 = stor207_128 - _param1'),
    # package 05 (round 5, memory: small forms) - a word of an address read
    # back from memory as its 12 zero bytes and a 20-byte slice, where the
    # word written there is known: a store of another slot no longer makes
    # the memory pass forget what it wrote (c00627's and c00632's flashLoan
    # tokens, `Array(len=1, data=address(storA170))`), a loop of a few
    # iterations copying masked words is unrolled (c00626's claimAllRewards)
    Pattern('addr_slice', 0, 0.0, 'address words read as 12 zero bytes and a 20-byte memory slice',
            r'Bytes\(12, 0\), mem\[[^]]* len 20\]', 'code',
            'args this.address, Array(len=1, data=Bytes(12, 0), mem[_155 + 44 len 20]), Array(len=1, data=_37)',
            'args this.address, Array(len=1, data=address(storA170)), Array(len=1, data=_37)'),
    # Round 5, package 15 (expression forms): forms printed as what they are.
    # A number written to fewer than 32 bytes of memory in decimal (a
    # selector's 2835717307 for 0xa9059cbb), not in its bytes' hex.
    Pattern('dec_bytes', 0, 0.0, 'numbers of fewer than 32 bytes written to memory in decimal',
            r'^mem\[.* len ([1-9]|[12]\d|3[01])\] = [1-9]\d*$', 'code',
            'mem[_270 + 32 len 4] = 3591776611', 'mem[_270 + 32 len 4] = 0xd6162963'),
    # A branchless select b ^ (c * (a ^ b)) of a c that is 0 or 1, not `a if c
    # else b` (min, max where c orders a and b): a product of a truth factor
    # (a comparison, not, bool(...), x % 2, and) and a group that holds an
    # xor, on one line. (Round 5 w8: `xor_select2`. The key `xor_select` took
    # any `) * ` or `* (` on a line that had an xor and a truth factor: the
    # abs of a signed word `x + (x >>' 255) ^ x >>' 255` of a factored
    # product `(a - b) * c`, and `(x / 10**18 + 1) * bool(f(.. ^ ..))`, now
    # counted as selects the printer's factoring hadn't made: c00671's
    # twelve functions 4-5 -> 6, c00767 2 -> 3. The abs forms are counted by
    # `abs_xor` below.)
    Pattern('xor_select2', 0, 0.0, 'branchless selects printed as xor arithmetic',
            r'^(?=.* \^ )(?=.*(?:\* %s|%s \* ))(?=.*( [<>]=?′? | [!=]= |\bnot |\bbool\(| %% 2\b| and ))' % (_XOR_GROUP, _XOR_GROUP),
            'code',
            'return uint40(block.timestamp ^ (i < block.timestamp) * (block.timestamp ^ i))',
            'if (_44 - _221) * _248 + ((_44 - _221) * _248 >>′ 255) ^ (_44 - _221) * _248 >>′ 255 >= 793231258909201900:'),
    # The absolute value of a signed word as arithmetic: x + (x >>' 255) ^ x
    # >>' 255 (x added its sign, xor'ed with it).
    Pattern('abs_xor', 0, 0.0, 'absolute values of signed words printed as an xor of their sign',
            r'>>′ 255\) \^ ', 'code',
            'if (_44 - _221) * _248 + ((_44 - _221) * _248 >>′ 255) ^ (_44 - _221) * _248 >>′ 255 >= 793231258909201900:',
            'return uint40(block.timestamp ^ (i < block.timestamp) * (block.timestamp ^ i))'),
    # (Round 5, package 26: the absolute value is printed `abs(x)`, the bytes
    # of memory read one by one `mem[a len n]`: both forms to 0.)
    # Bytes of memory read one by one and put back together: `uint8(mem[a len
    # 1]) << 24 | uint8(mem[a + 1 len 1]) << 16 | ...`, the slice mem[a len 4].
    Pattern('byte_chain', 0, 0.0, 'bytes of memory read one by one and or\'ed',
            r'\bmem\[[^\]]* len 1\]\)? << \d+ \| ', 'code',
            'if uint8(mem[164 len 1]) << 24 | uint8(mem[165 len 1]) << 16 | uint8(mem[166 len 1]) != 1:',
            'if mem[164 len 4] != 1 and uint8(mem[_5 len 1]) << 4 != 2:'),
    # The top bytes of a word times a power of two (the range check of a
    # decoded word, not `w == address(w)`; a bytes4 compared at the top of a
    # word). (Round 5 w8: `slice_check2`. The key `slice_check` took any
    # number before `* mem[.. len n]`: the `2 *` of `block.timestamp - 2 *
    # mem[p len 16]` that the printer's factoring put next to the slice, the
    # `35` of a name `_35 * mem[..]` - c00805's unknown58081034 9 -> 10. A
    # top-of-word slice is multiplied by a power of 256: 256, 65536, 2**24,
    # 2**32 and more. Round 12: `slice_check3`, a place with brackets of its
    # own seen - `mem[mem[32 * idx + 224] + 32 len 4] << 224` was none, and
    # `mem[_11 + 32 len 4] << 224`, the same slice once the word has a name,
    # one more: c00428 1 -> 6, 8 in both texts; `256 * mem[ceil32(cd[_12 + 4])
    # + 640 len 31]`, c00093's unknownc0aeff9f 1 -> 2.)
    Pattern('slice_check3', 0, 0.0, 'slices at the top of a word as products or shifts',
            r'(?<![\w*])-?(?:256|65536|16777216|\d{10,}) \* (mem|ext_call\.return_data)\[%(in)s len \d+\]|'
            r'(mem|ext_call\.return_data)\[%(in)s len \d+\] << \d+' % {'in': _PLACE}, 'code',
            'require not -1461501637330902918203684832716283019655932542976 * ext_call.return_data[0 len 12]',
            'if _63 < block.timestamp - 2 * mem[_17 + 528 len 16] + _35 * mem[_17 + 560 len 16]:'),
    # A statement's zero test of a negated sum (-a - b, nonzero exactly when
    # a + b is). (Round 12: each of its terms negative - `not -_214 - _1 + _2 >>
    # 128`, c00310's flash, tests a difference, `_2 - _214 - _1` where the names
    # come in another order.)
    Pattern('neg_test', 0, 0.0, 'zero tests of a negated sum',
            r'^(if|while) -(?!%(up)s)[^<>=!]*:$|^(require|assert) -(?!%(up)s)[^<>=!]*$|\bnot -(?!%(up)s)[^\d\s]' % {'up': _POSITIVE}, 'code',
            'if -mem[_11 + 192] - mem[_11 + 224]:', 'if mem[_11 + 192] + mem[_11 + 224]:'),
    # A selector OR'ed with the top of the word written over its end, not the
    # selector and the word.
    Pattern('or_selector', 0, 0.0, "selectors OR'ed with the word written after them",
            r'>> 32\)? \| 0x[0-9a-f]{8}0{56}\b', 'code',
            'revert with caller >> 32 | 0xe2517d3f00000000000000000000000000000000000000000000000000000000, ',
            'revert with 0xe2517d3f, caller, 0'),
    # Round 5, package 13 (a call's head and arguments): the params of a call cut where stores that
    # overlap wrote them - 12 zero bytes, a word moved up 96 bits, the next word's low 20 bytes -
    # instead of the words the callee reads (c00612, c00705, the 0x Settler family)
    Pattern('args_cut', 0, 0.0, 'call arguments cut where overlapping stores wrote them',
            r'^args (.*, )?Bytes\(12, 0\), [^,]* << 96, Bytes\(20, ', 'code',
            'args Bytes(12, 0), this.address << 96, Bytes(20, 0xbbbbbbb520d69a9775e85b458c58c648259fad5f)',
            'args this.address, 0xbbbbbbb520d69a9775e85b458c58c648259fad5f'),
    # Round 5, package 14 (P9): a product the algebra distributed over a sum,
    # printed as the sum of its products - two neighbouring products of a sum
    # sharing their first or last factor (`-1 * _4 * fee + _9 * fee`, `_47 *
    # a - _47 * b`); the printer takes the common factor out again
    # (algebra/factor.hpp: `(-_4 + _9) * fee`)
    Pattern('distributed', 0, 0.0, 'sums whose neighbouring products share a factor',
            r'(?<![\w.\]])([A-Za-z_][\w.]*) \* [\w.]+ [-+] \1 \* |\* ([A-Za-z_][\w.]*) [-+] (?:[\w.]+ \* )+\2(?![\w.\[(])',
            'code',
            '_4 = SafeMath.div(-1 * block.number * stor231 + latestHarvestBlock * stor231 + stor230 * stor231, stor230)',
            '_4 = SafeMath.div((-block.number + latestHarvestBlock + stor230) * stor231, stor230)'),
    # package 22 (round 5): text that follows its length word in a data
    # (a call's, a revert's, an Array's) is the text and the zeroes that pad
    # it - `9, 'actionKey', Bytes(23, 0)` - not its word's hex: the words of
    # text and zeroes after a number, in the lines of a call or a revert
    # (c00966's revokeRole lost 'actionKey' where the dump that held the
    # string went and the call's data was decoded)
    Pattern('text_word', 0, 0.0, 'a length, then its text as a hex word',
            r'\b\d+, (?=0x[0-9a-f]{64}\b)0x(?:[2-7][0-9a-f])+(?:00)+\b', 'code',
            'args Array(len=10, data=0x5265766f6b65526f6c65000000000000000000000000000000000000000000000, 9, '
            '0x616374696f6e4b65790000000000000000000000000000000000000000000000, 0)',
            "args Array(len=10, data='RevokeRole'), 9, 'actionKey', Bytes(23, 0), 0"),
    # Round 5, package 27 (the free pointer at a join): a data that starts
    # at the free pointer and whose length is a variable the arms of an IF
    # set (`_2866 = _221 + 324` / `_2866 = _2834 + ceil32(rds) + 324`) minus
    # that pointer read again - the length is what the call writes past the
    # pointer, `32 * n + 68`, the pointer's two reads cancel (c00743's
    # execute, c00673's functions that lost their calls). A loop's variable is
    # one as well (join_ptr2, round 12: `len s + ceil32(t) - mem[64] + 128`, the
    # same end in a text whose arms were joined named `_65`)
    # (r12: not `len _3 + 132`, a name for a rounded length and a number: a
    # length like another)
    Pattern('join_ptr2', 0, 0.0, 'data at the free pointer whose length is a join variable less the pointer',
            r'mem\[mem\[64\] len [a-z_]\w* [-+] (?!\d+\])', 'code',
            'args mem[mem[64] len _2866 + 32 * _2867 - mem[64] + 32]',
            'args Array(len=_2867, data=mem[mem[64] + 68 len 32 * _2867])'),
    # Round 5, package 06 (the order of a mapping's hash, read per access, not
    # per contract): a `def storage` header saying every mapping of the text
    # hashes its slot first, though some of them don't - t02's c00811, c00670,
    # c00731 (and npm's aave311_PoolLogic), mappings at slots they aren't at.
    # Then said only when every mapping is so, each mapping otherwise marked
    # `mapping (slot first) of`; round 6 (package 31): never - the header named
    # a language (`(vyper)`), each mapping says its order
    Pattern('slot_first_header', 0, 0.0, '`def storage` headers of a language (every mapping slot first)',
            r'^def storage \(\w+\):', 'storage', 'def storage (vyper):', 'def storage:'),
    # Round 6, package 31 (AGENTS.md rule 10: nothing specific to a language): the text names
    # no language and quotes no language's documentation - the SafeMath helpers whose checks
    # fail with a Panic said `# solidity >= 0.8`, the Panic codes' comments quoted Solidity's
    # documentation (`# If an arithmetic operation results in underflow or overflow outside of
    # an unchecked { ... } block.`): they say what the check is now (`# fails with Panic`,
    # `# arithmetic overflow or underflow`). (And no `def storage` header names one: above.)
    Pattern('lang_words', 0, 0.0, 'comments naming a language or quoting its documentation',
            r'  # .*(?:\b(?:[Ss]olidity|[Vv]yper|solc)\b|\bunchecked \{|\bIf you\b)', 'code',
            'def add(a, b):  # solidity >= 0.8', 'def add(a, b):  # fails with Panic'),
    # Round 6, package 30: raw memory read from a part of a word a variable
    # holds - a call's failure copied at uint24(mload(0x40)) after a store of
    # 32 bytes at 0x34 cut the pointer's word (Solady's safeTransfer) and
    # reverted from there: `revert with memory / from uint24(_2184) / len
    # return_data.size`, which is the call's return data (478 in 13 review
    # texts; none once the memory pass reads the part of the word as that
    # part of the variable)
    Pattern('raw_part', 0, 0.0, 'raw memory read from a part of a word a variable holds',
            r'^from uint\d+\(_\d+\)$', 'code', 'from uint24(_2184)', 'from _1349 + 28'),
    # Round 6, package 39: a hash's operands, a mapping's key, of zero bytes
    # then the low bytes of a value - the memory pass gave a narrow value's
    # word through its bytes (`mem[0] = Bytes(31, 0), mem[p len 1]`) and the
    # hash kept the pieces: `orderEpoch[concat(Bytes(12, 0), Bytes(20,
    # address(x)))]`, `sha3(Bytes(24, 0), Bytes(8, y), 5)` (30 texts) - the
    # word they are, `orderEpoch[address(x)]` (simplify_exp's zero_word)
    Pattern('zero_key', 0, 0.0, 'hash operands or keys of zero bytes then a value\'s bytes',
            r'\b(?:concat|sha3)\(Bytes\(\d+, 0\), Bytes\(\d+, ', 'code',
            'if orderEpoch[concat(Bytes(12, 0), Bytes(20, address(cd[rightOrder + 4])))][x] <= 3:',
            'if orderEpoch[address(cd[rightOrder + 4])][x] <= 3:'),
    # Round 8 (the memory pass's joins, loop heads and copies: the words two
    # paths leave different named, the loops' heads verified, the copies in
    # words read through; the variables of the words read twice kept): the
    # references to raw memory - each read or write the text prints as
    # `mem[...]`, every one in a line (EACH). The count the round lowered
    # (the user's bytecode c427b7fe: 106 references left after round 7, none
    # now); kept from growing, and counted with the long lines and the lines
    # of rounded lengths (COMBINED): what replaces `mem[p len n]` in a line
    # is what the memory held, written out.
    # (r12: a word's range check is one reference in either of its forms, `not
    # mem[p len 12]` and - where the place reads short - `mem[p] == address(mem[p])`)
    Pattern('mem_refs', 2, 0.10, 'references to raw memory (mem[...])',
            r'(\bmem\[[^\[\]]*\]) [!=]= (?:address|bool|uint\d+)\(\1\)|\bmem\[', 'code',
            '_7 = mem[_3 + 64]',
            '_7 = cd[_3 + 64]'),
    # (r12) The element of an array of memory a variable holds the place of,
    # spelled as the memory it is: `_5[idx]` says it (output/objects.hpp). A
    # word past the array's end - the next object's - is spelled so still.
    Pattern('raw_elements', 1, 0.10, 'elements of arrays spelled as memory (mem[_5 + 32 * idx + 32])',
            r'\bmem\[_\d+ \+ 32 \* (?:_\d+|[a-z]|idx) \+ 32\]', 'shown',
            'mem[_5 + 32 * idx + 32] = _7',
            '_5[idx] = _7'),
    # Round 12, package 8 (tranche 3's T28, T29): an access of the storage at
    # a slot a variable holds - the hash of a mapping's key, `_24 =
    # sha3(token, 9)`, `stor[_24].field_512` (16,409 accesses of the review
    # corpus' texts) - and one at a slot written as its hashes, the member
    # of a struct (`stor[sha3(k, sha3(id, 5) + 3)]`): what storage/held.cpp,
    # storage/keys.cpp and a struct's typed members print as the element,
    # `markets[token].field_512`, `stor5[id].field_768[k]`. What is left: a
    # variable of two mappings' elements (a storage pointer of the source),
    # the ranges of slots a copy or a delete covers. (The element of a mapping
    # at a slot a variable holds, `stor[_3][user]` with `_3 = 66` or 63 by a
    # flag, is none: a variable of the source, a storage pointer's mapping as
    # a param's, `stor[_param1][user]`.)
    Pattern('slot_vars', 0, 0.0, 'storage accesses at a slot a variable holds (stor[_N])',
            r'\bstor\[(?:_\d+|idx|[s-z]\w?)\b(?![^\[\]]*\bsha3\()(?!(?: \+ \d+)?\]\[)', 'code',
            'uint8(stor[_24].field_160) = 1',
            'uint8(markets[_2].field_160) = 1'),
    Pattern('slot_hashes', 0, 0.0, 'storage accesses at a slot written as its hash (stor[sha3(...)])',
            r'\bstor\[(?:[^\[\]]* \+ )?sha3\(', 'code',
            'if not uint8(stor[sha3(caller, sha3(cToken, 9) + 2)]):',
            'if not markets[cToken].field_512[caller]:'),
    # ... and one at a constant slot no variable of `def storage` covers as it
    # is read (`uint64(stor[0].field_64)`: a packed slot whose fields the
    # writes hid; storage/types.cpp, fields_read and number_fields). (The word
    # of a slot that has several variables, saved, compared or copied whole,
    # `stor[1] == _69`, is all of them and what is beside them: no name says
    # it. packed_slots)
    Pattern('slot_consts', 0, 0.0, 'storage accesses at a constant slot, of no variable (stor[0].field_64)',
            r'\bstor\[(?:0x[0-9a-f]+|\d+)\]', 'code',
            'if stor1_104 and uint64(stor[0].field_64) > -1 / stor1_104:',
            'if stor1_104 and stor0_64 > -1 / stor1_104:'),
    # ... and one at a slot computed otherwise: the code's own layout (c00964's
    # words at the caller's address << 96), raw in the source too - with the
    # others where a build names the sum (RAW_SLOTS)
    Pattern('slot_sums', 0, 0.0, 'storage accesses at a slot written as a sum (stor[(x << 96) + 64])',
            r'\bstor\[\((?![^\[\]]*\bsha3\()(?![^\[\]]*(?:\]\[| len ))', 'code',
            'stor[(caller << 96) + idx + 64] = 0', 'stor[(caller << 96) + idx + 64 len 2] = 0'),
    # ... and one at a slot the memory holds, the data of what is there among
    # them: `stor[mem[0]].words[1]` is `stor[sha3(mem[0]) + 1]` as slot_hashes
    # counts it (storage/forms.cpp, data_place)
    Pattern('slot_words', 0, 0.0, 'storage accesses at a slot read from the memory (stor[mem[0]])',
            r'\bstor\[(?:[^\[\]]* \+ )?mem\[', 'code',
            'stor[mem[0]].words[1] = 5', 'stor[_1].words[mem[0]] = 5'),
    # Round 12, package 6: a power as the loop that computes it - the base
    # squared, the exponent halved, each product checked: 299 of c00003's
    # 334 loops, 2,870 in 120 texts - the power it is, with the bound of its
    # exponent (loops/powers.cpp)
    Pattern('power_loops', 0, 0.0, 'powers computed by squaring in a loop (`s = s * s`)',
            r'^(\w+) = \1(?: \* \1|\*\*2)$', 'code', 's = s * s', 's = s * t'),
    # Round 12, package 4 (T8, T37): the length of a copy of what a call
    # returned, the smaller of the size asked for and the size returned,
    # where the decoder's test that follows says which - `min(32,
    # return_data.size)`, or the two paths that set it (`if 32 >
    # return_data.size:` / `_72 = return_data.size` / `_73 =
    # return_data.size`, one variable rounded, the other tested): 14,140
    # lines in the two corpora before the round's fixes.
    Pattern('size_min', 0, 0.0, 'lengths of returned bytes as a minimum or a name of return_data.size',
            r'\bmin\(\d+, return_data\.size\)|^_\d+ = return_data\.size$', 'code',
            'mem[_90 len min(64, return_data.size)] = ext_call.return_data[0 len min(64, return_data.size)]',
            'require return_data.size >= 64'),
    # Round 12, package 6: a new array's zeroes, read from past the end of the
    # call's data (4,424 lines): zeroes
    Pattern('past_calldata', 0, 0.0, "zeroes read from past the end of the call's data",
            r'\bcall\.data\[calldata\.size len ', 'code',
            'mem[160 len 32 * _1] = call.data[calldata.size len 32 * _1]',
            'mem[160 len 32 * _1] = call.data[_param1 + 36 len 32 * _1]'),
    # Round 12, package 6: the last partial word of a copy merged with the word
    # that was there, by a mask of its bytes (482 lines): those bytes copied
    Pattern('partial_words', 0, 0.0, 'the first bytes of a word kept by a mask (`& ~(256**k - 1)`)',
            r'& ~\(256\*\*', 'code',
            'mem[_5 + 32] = mem[_7 + 32] & ~(256**(-_8 + 32) - 1) | mem[_5 + 32] & 256**(-_8 + 32) - 1',
            'mem[_5 + 32 len _8] = mem[_7 + 32 len _8]'),
    # Round 12, package 9 (the arithmetic a reader can't follow).
    # A function of `def SafeMath:` says what it checks for every a and b: a
    # product's check without the `and a` its uses had made true says more -
    # it fails for a = 0, which no checked product does (c00024's mul3)
    Pattern('half_mul', 0, 0.0, 'SafeMath products whose check fails where a is 0',
            r'^(?:if|require|assert) (?:b [!=]= a \* b / a|a \* b / a [!=]= b)(?::|$)', 'code',
            'if b != a * b / a:', 'if b != a * b / a and a:'),
    # a checked product left written out: the product twice in its check, and
    # again wherever it is read (the call of a SafeMath function it is) -
    # 14,400 lines of 653 texts of the two corpora before (not one that divides
    # by another number: divided_back)
    Pattern('mul_guard', 0, 0.0, "products' checks written out, the product divided back",
            r'^(?:if|require|assert) (?!.{2000}|(?:a and |not a or )?(?:b [!=]= a \* b / a|a \* b / a [!=]= b)\b)'
            r'.*(?: [!=]= [^=<>/]* \* [^=<>/]* / | \* [^=<>/]* / [^=<>/]* [!=]= )', 'code',
            'if _4 != _4 * _7 / _7 and _7:', '_9 = SafeMath.mul(_4, _7)'),
    # the 512-bit product of two words, its high word taken from the remainder
    # by 2^256 - 1, then divided by hand over ten lines: mulhi, muldiv
    Pattern('high_word', 0, 0.0, 'whole products taken by hand (a remainder by 2^256 - 1)',
            r'\bmulmod\(.*, -1\)', 'code',
            '_9 = mulmod(_4, _7, -1) - _4 * _7 - (mulmod(_4, _7, -1) < _4 * _7)', '_9 = mulhi(_4, _7)'),
    # a choice written as a sum the test is a factor in (not a number's bit, `64 * (_4 < _7)`)
    Pattern('flag_sum', 0, 0.0, 'sums a comparison is a factor in',
            r'\((?:not )?[^()]* [<>]=?\u2032? [^()]*\) \* |'
            r'(?:[)\]]|(?<![\w.])[A-Za-z_][\w.]*) \* \((?:not )?[^()]* [<>]=?\u2032? [^()]*\)(?! \*)', 'code',
            '_9 = (_4 < _7) * _7 - (_4 < _7) * _4 + _4', '_9 = max(_4, _7) | 64 * (_4 < _7) | 10**18 * (_7 < _4)'),
]
PATTERNS = [(p, re.compile(p.pattern)) for p in PATTERN_RULES]
NUMBER = re.compile(r'(?:0x[0-9a-f]+|\d+(?:\*\*\d+)?)$')


def divided_back(s):
    """(mul_guard's, r12) whether some division in s (a line) may be of a product by
    what made it: `_2 != _7 * _2 / _7` - or of a sum of such -; not one by a
    number that is none of its factors, an amount scaled (`if min(_4, _2 * _7 /
    10**18) == 0`, `if 10015 * _2 / 10000 == _2`), nor of what is no product (`if
    x / 8 | (byte(w, _5) % 128 << 7 * w) / 8 == 1`)"""
    opens, start, close = [], {}, {}
    for i, ch in enumerate(s):
        if ch in '([':
            opens.append(i)
        elif ch in ')]' and opens:
            start[i] = opens.pop()
            close[start[i]] = i
    at = s.find(' / ')
    while at >= 0:
        k = at + 3
        while k < len(s) and s[k] not in ' ,:)]':
            k = close.get(k, k) + 1
        # (the factors of the product before it: back to what binds less)
        factors, end, j = [], at, at
        while j > 0 and s[j - 1] not in '([,':
            if s[j - 1] in ')]':
                j = start.get(j - 1, 0)
            elif s[j - 1] != ' ':
                j -= 1
            elif s.startswith(' * ', j - 3):
                factors.append(s[j:end])
                end = j = j - 3
            else:
                break
        factors.append(s[j:end])
        if len(factors) > 1:
            if not NUMBER.match(s[at + 3:k]) or s[at + 3:k] in factors:
                return True
        elif re.match(r'\w*\(.* \* ', factors[0]) and not re.search(r' (?:<<|>>|[&|^%]) ', factors[0]):
            # (their sum, a cast of it: `uint24(5 * _7) / _7 != 5`)
            return True
        at = s.find(' / ', at + 3)
    return False


# what a line that a rule's pattern finds must be too
ALSO = {'mul_guard': divided_back}
PATTERN_KEYS = frozenset(p.key for p in PATTERN_RULES)
# the pattern rules that count every match in a line, not the lines
EACH = frozenset({'mem_refs'} | set(RAW_SLOTS))
# (r12) The check of a word's type names the word twice where its place is
# short, `mem[_3 + 96] == uint128(mem[_3 + 96])`, its other bytes where it is a
# long sum, `not mem[ceil32(_2) + 224 len 16]` (exp.cpp: top_slice_test): a
# place that gets a name is no reference more
TYPE_CHECK = re.compile(r'(\bmem\[(?:[^\[\]]|\[[^\[\]]*\])*\]) [!=]= (?:address|bool|u?int\d+|Mask)\((?:\d+, \d+, )?\1\)')


def matches(rx, line):
    """the matches of a rule of EACH in a line, a word whose type is checked once"""
    if line.count('mem[') > 1:
        line = TYPE_CHECK.sub(r'\1', line)
    return len(rx.findall(line))


# every count compared: (name, absolute slack, relative slack, what it is)
ALL_RULES = RULES + STRUCT_RULES + [(p.key, p.slack, p.rel, p.what) for p in PATTERN_RULES]


def later_keys():
    """the rules compared once both sides measured them"""
    return PATTERN_KEYS | STRUCT_KEYS


def parts_of(parts, both):
    """the PARTS of a COMBINED group counted between two sides: not a rule
    added later (later_keys) that one of them didn't measure (BOTH: those
    both did) - its count on one side alone would say nothing of the sum"""
    return tuple(p for p in parts if p not in later_keys() | {'mem_reads'} or
                 ('mem_refs' if p == 'mem_reads' else p) in both) if parts else parts


def part_count(n, p):
    """the part P of a COMBINED group in the counts N: a rule's count, or
    mem_reads, the references to raw memory that aren't its writes"""
    if p == 'mem_reads':
        return max(0, n.get('mem_refs', 0) - n.get('mem_writes', 0))
    return n.get(p, 0)


# the mean nesting and the summed nesting it is compared with
NESTING = ('mean_depth', 'depth_sum')
# (r12) the characters a raw memory form decoded may bring: `args mem[mem[64]
# len _7 - mem[64] + 992]` of the old text is the line of 60 arguments of the
# new, each a word of a struct of the calldata (c00755: 6,699 characters). A
# baseline's size is that of the text with the fewest of these forms, as
# compared with next (best)
FORM_CHARS = 4000


# - and a storage slot found by its hash's words, `stor[_150]` that is
# `balances[_param1][caller].field_32`: its name and its keys in each line
def raw_forms(counts):
    return sum(counts.get(k, 0) for k in RAW_FORMS + ('raw_stor',))


SETS = [('strings', 'revert strings'), ('calls', 'called functions'), ('events', 'events'),
        ('errors', 'custom errors'), ('forms', 'decoded forms (Array(len=...))')]
# the sets whose items are kinds, not things with a name: an `Array` another
# function gained is not the one this function lost
KINDS = ('forms',)


def opener(path, mode):
    return lzma.open(path, mode + 't') if path.endswith('.xz') else open(path, mode)


def bracket_end(s, i):
    """the index of the ']' that closes the '[' at s[i], or -1"""
    depth = 0
    for j in range(i, len(s)):
        if s[j] == '[':
            depth += 1
        elif s[j] == ']':
            depth -= 1
            if not depth:
                return j
    return -1


# (r12) A place of an object of memory, by the variable that holds where the
# object is (src/output/objects.hpp): `_5[idx]`, `_5.length`, `_7.field_256`,
# `_7.field_512[s]`, `mem128[idx]`, `mem[576].length`, `_5.data[4 len 32]` - the
# bases, the steps after one (a string's text apart)
OBJECT = re.compile(r"'(?:[^'\\]|\\.)*'|\bmem\[|(?<![\w.])([A-Za-z_]\w*)(?=\.length\b|\.field_\d|\.data\[|\[)")
OBJECT_AT = re.compile(r'mem(0|[1-9]\d*)$')
STEP = re.compile(r'\.length\b|\.field_(\d+)|\.data(?=\[)|\[')
LOW_BITS = re.compile(r'(?<!\w)(?:address|uint(\d+))\($')
LOCAL_SET = re.compile(r'^((?:\w+, )*\w+) = ')
HOLDS_BYTES = re.compile(r'^(\w+) = ext_call\.return_data\[all\]$')
# the names the text gives a function's variables (src/output/names.cpp: kNice), the others a
# line sets are the storage's (`name = ...`, whose `name.field_1` is no memory)
LOCAL_NAME = re.compile(r'(?:_\d+|idx|[a-z]|var\d+)_*$')


def local_names(lines):
    """the variables a function sets, an internal function's params: the words
    that may hold a place of memory (`x[k]` of another name is calldata's or
    the storage's; `_2[k len n]` of one that holds the bytes a call returned,
    those bytes)"""
    names, held = set(), set()
    for raw in lines:
        m = LOCAL_SET.match(raw.strip())
        if m:
            names.update(x for x in m.group(1).split(', ') if LOCAL_NAME.match(x))
            m = HOLDS_BYTES.match(raw.strip())
            if m:
                held.add(m.group(1))
    names -= held
    if lines and lines[0].startswith('def internal_'):
        names.update(re.findall(r'\b_param\d+\b', lines[0]))
    return names


def top_split(s, seps):
    """[(the separator before, a part)] of s cut at the separators outside brackets"""
    out, depth, start, before, j = [], 0, 0, '', 0
    while j < len(s):
        if s[j] in '[(':
            depth += 1
        elif s[j] in '])':
            depth -= 1
        elif not depth:
            sep = next((x for x in seps if s.startswith(x, j)), None)
            if sep:
                out.append((before, s[start:j]))
                before, start, j = sep, j + len(sep), j + len(sep)
                continue
        j += 1
    return out + [(before, s[start:])]


def as_memory(s, names):
    """S with the places of memory's objects spelled as the memory they are,
    `_5[idx]` as `mem[_5 + 32 * idx + 32]`: what the rules that read `mem[`
    count, what an expectation that spells it finds - the same bytes, by the
    notation's definition (DESIGN.md)"""
    def plus(base, terms, c):
        if base.isdigit():
            base, c = '', c + int(base)
        text = ' + '.join(x for x in [base] + terms if x)
        return text + (' %s %d' % ('-+'[c > 0], abs(c)) if c else '') if text else str(c)

    def times32(number):
        """32 times it: its terms, its constant"""
        c, terms = 0, []
        for sign, x in top_split(number, [' + ', ' - ']):
            sign = -1 if sign == ' - ' else 1
            k = re.match(r'(\d+)(?: \* |$)', x)
            if k and k.end() == len(x):
                c += sign * 32 * int(x)
                continue
            k, x = (int(k.group(1)), x[k.end():]) if k else (1, x)
            if len(top_split(x, [' % ', ' / ', ' & ', ' | ', ' ^ ', ' << ', ' >> '])) > 1:
                x = '(%s)' % x
            terms.append('%d * %s' % (sign * 32 * k, x))
        return terms, c

    out, i = [], 0
    while True:
        m = OBJECT.search(s, i)
        if not m:
            return ''.join(out) + s[i:]
        j = m.end()
        if m.group(0)[0] == "'":
            out.append(s[i:j])
            i = j
            continue
        out.append(s[i:m.start()])
        i = j
        at = OBJECT_AT.match(m.group(1)) if m.group(1) else None
        if not m.group(1):
            e = bracket_end(s, j - 1)
            if e < 0:
                return ''.join(out) + s[m.start():]
            base = 'mem[%s]' % as_memory(s[j:e], names)
            j = e + 1
        elif m.group(1) in names:
            base = m.group(1)
        elif at:
            base = at.group(1)
        else:
            out.append(s[m.start():j])
            continue
        while True:
            t = STEP.match(s, j)
            if not t:
                break
            if t.group(1):
                bit, word = int(t.group(1)) % 256, int(t.group(1)) // 256 * 32
                j = t.end()
                if not bit:
                    base = 'mem[%s]' % plus(base, [], word)
                    continue
                # (bits inside the word: the cast around them says how many)
                n, cast = 256 - bit, LOW_BITS.search(''.join(out))
                if cast and s.startswith(')', j):
                    n = int(cast.group(1) or 160)
                    out = [''.join(out)[:cast.start()]]
                    j += 1
                base = 'mem[%s len %d]' % (plus(base, [], word + 32 - (bit + n) // 8), n // 8)
                break
            if t.group(0) == '.length':
                base = 'mem[%s]' % base
                j = t.end()
                continue
            data = t.group(0) == '.data'
            e = bracket_end(s, t.end() if data else j)
            inside = as_memory(s[(t.end() if data else j) + 1:e], names)
            parts = top_split(inside, [' len '])
            if e < 0 or len(parts) > 2:
                break
            j = e + 1
            if data:              # (some of the bytes after its length)
                terms, c = [], 32
                for _, x in top_split(parts[0][1], [' + ']):
                    c, terms = (c + int(x), terms) if x.isdigit() else (c, terms + [x])
                base = 'mem[%s%s]' % (plus(base, terms, c), ' len ' + parts[1][1] if len(parts) == 2 else '')
                break
            if len(parts) == 2:   # (some of an array's words)
                (first, c), (many, n) = times32(parts[0][1]), times32(parts[1][1])
                base = 'mem[%s len %s]' % (plus(base, first, c + 32), plus('', many, n))
                break
            if inside == 'all':
                base = 'mem[%s len mem[%s]]' % (plus(base, [], 32), base)
                break
            terms, c = times32(inside)
            base = 'mem[%s]' % plus(base, terms, c + 32)
        out.append(base)
        i = j


# (r9) a line of a loop's body that checks: a loop that checks what it
# copies - an element tested as it is copied (`require not mem[idx + 4 len
# 28]`: each a bytes4), a revert on the way - is no copy one line could be:
# not counted in copy_loops (the loops counted before, fewer: a baseline's
# count is never below a text's; the loop's exit, `if c: break`, no check).
# (r12) Nor is one that does more than copy: it hashes what it copies - each
# struct of an array, `mem[_6 + 32 * s + 32] = sha3(0xce00.., mem[_8 + 64 len
# 96])` -, stores, calls or logs. Such a loop was none while it checked its
# indexes; once they are known to be within the arrays the checks went, a copy
# it never was (c01040).
LOOP_TEST = re.compile(r'^(?:require |assert |revert\b|mem\[.*\] = sha3\(|(?:static )?call |delegate |codecall |log |'
                       r'(?!mem\[|_\d+ = |(?:idx|[s-z]|var\d+) = |(?:if|while|else|continue|break)\b)[A-Za-z_][^=]*? (?:[-+*]?=) |'
                       r'[A-Za-z_].*(?:\+\+|--)$)')
LOOP_EXIT = re.compile(r'^(?:return|revert|stop|break|selfdestruct)\b')
NAME = re.compile(r'[A-Za-z_]\w*')
NAME_ASSIGNED = re.compile(r'^([A-Za-z_]\w*) = ')
def is_copy(s):
    """a plain copy, `mem[...] = mem[...]`: the whole right-hand side one memory read"""
    if not s.startswith('mem['):
        return False
    e = bracket_end(s, 3)
    rest = s[e + 1:].lstrip() if e >= 0 else ''
    if not rest.startswith('= '):
        return False
    rhs = rest[2:].strip()
    return rhs.startswith('mem[') and bracket_end(rhs, 3) == len(rhs) - 1


def loop_copy(s):
    """a copy that a loop makes a word (or a few bytes) at a time. (r12) Not a
    write at a constant place - a word to hash, `mem[0] = mem[_5 + 32]` -, nor a
    copy of as many bytes as something says, a line already: each element an
    encoder writes, `mem[w + 32 len _768] = mem[_763 + 32 len _768]`"""
    if not is_copy(s):
        return False
    place = copy_place(s)
    depth, at = 0, -1
    for i, ch in enumerate(place):
        depth += {'[': 1, '(': 1, ']': -1, ')': -1}.get(ch, 0)
        if depth == 0 and place.startswith(' len ', i):
            at = i
    start, length = (place, '32') if at < 0 else (place[:at], place[at + 5:])
    return not start.isdigit() and length.isdigit()


def copy_place(s):
    """where a copy writes, `idx + 32 len 4` of `mem[idx + 32 len 4] = ...`"""
    return s[4:bracket_end(s, 3)]


def repeats_copy(w):
    """a loop (its entry in measure_function) repeats a plain copy and tests
    nothing. (r12) At a place it moves - one that reads a name it sets, or memory:
    `mem[32 * _ids.length + 160] = mem[32 * idx + 160]`, the scratch behind an
    array, is a word for a hash or a call (c00126)"""
    places = w[1] + [p for _, p in w[3]]
    return not w[2] and any('mem[' in p or not w[4].isdisjoint(NAME.findall(p)) for p in places)


def signature(defline):
    """the parameters' types of a `def` line, which tell overloads apart"""
    i = defline.find('(')
    if i < 0:
        return ''
    depth, cur, parts = 0, '', []
    for ch in defline[i + 1:]:
        if ch in '([':
            depth += 1
        elif ch in ')]':
            if not depth:
                break
            depth -= 1
        if ch == ',' and not depth:
            parts.append(cur)
            cur = ''
        else:
            cur += ch
    parts.append(cur)
    return ','.join(p.strip().rsplit(' ', 1)[0] for p in parts if p.strip())


def split_functions(text):
    """[(key, [lines])]: the text's `def` blocks, the same names ranked"""
    out, cur, seen = [], None, collections.Counter()
    for line in text.split('\n'):
        if line.startswith('def '):
            name = re.match(r'def (\w+)', line).group(1)
            seen[name] += 1
            cur = [name if seen[name] == 1 else '%s#%d' % (name, seen[name]), []]
            out.append(cur)
        if cur is not None:
            cur[1].append(line)
    return out


def static_event(s):
    """an event's line whose signature declares static types only: an Array
    in its data is no decoded form - its data hold no array, the Array was a
    word that looked like the offset of an empty tail (r5 02: Compound's
    Failure(9, 64, 0) as `9, Array(len=0, data='')`) - nor is its text a string"""
    m = LOG_SIG.match(s)
    return bool(m) and not DYNAMIC_TYPE.search(m.group(1))


def without_arrays(s):
    """s without its `Array(...)` forms (their parentheses matched, the
    quoted text in them skipped)"""
    out, i = [], 0
    while True:
        j = s.find('Array(', i)
        if j < 0:
            return ''.join(out) + s[i:]
        out.append(s[i:j])
        k, depth, quote = j + 5, 0, False
        while k < len(s):
            ch = s[k]
            if quote:
                if ch == '\\':
                    k += 1
                elif ch == "'":
                    quote = False
            elif ch == "'":
                quote = True
            elif ch == '(':
                depth += 1
            elif ch == ')':
                depth -= 1
                if not depth:
                    break
            k += 1
        i = k + 1


def line_strings(s):
    """the strings a line shows (an event's of static types: not those of
    the Arrays its data was misread as)"""
    return STRING.findall(without_arrays(s) if static_event(s) else s)

ABORT = 'Decompilation aborted'
# a statement that ends the run where it is (the printer's: an abort's `...`)
ENDS = re.compile(r'^(?:(?:return|revert|stop|invalid|continue|break)\b|selfdestruct\(|\.\.\.)')
CONTROL = re.compile(r'^(?:loop\d+:\s+)?(?:if |else:|while )')


def statements(lines, wrapped=False):
    """a def's body as statements [text, body]: a control line's (if, else,
    while) body its statements, any other line's deeper lines its own
    (wrapped arguments, a call's gas and args), not statements - its body
    when WRAPPED"""
    root = [None, []]
    stack = [(-1, root)]
    for raw in lines:
        s = raw.strip()
        if not s:
            continue
        ind = len(raw) - len(raw.lstrip(' '))
        while stack[-1][0] >= ind:
            stack.pop()
        node = [s, []]
        parent = stack[-1][1]
        if wrapped or parent[0] is None or CONTROL.match(parent[0]):
            parent[1].append(node)
        stack.append((ind, node))
    return root[1]


def goes_on(block):
    """the run may go on past a block's statements"""
    if not block:
        return True
    s = block[-1][0]
    if s == 'else:':   # (an if-else: either branch)
        return goes_on(block[-1][1]) or (len(block) >= 2 and goes_on(block[-2][1]))
    return not ENDS.match(s)


HANDED = re.compile(r'^_\d+ = _\d+$')


def silent_cuts(lines):
    """the ifs, each the last statement of its block, that leave it for an abort
    line where they do nothing: without else, the body one that may go on - or
    (r12) with one, both sides going on, one of them nothing but a value handed
    to another name, `_347 = _317`: the same path, and no line of its own where
    the two values have one name"""
    n = 0

    def hands_on(block):
        return bool(block) and all(HANDED.match(s) for s, _ in block)

    def walk(block, cont):
        nonlocal n
        for i, (s, body) in enumerate(block):
            j = i + 1
            if s.startswith('if ') and s.endswith(':'):
                two = j < len(block) and block[j][0] == 'else:'
                j += two
                nxt = block[j][0] if j < len(block) else cont
                if j >= len(block) and nxt is not None and ABORT in nxt and goes_on(body):
                    other = block[i + 1][1] if two else ()
                    n += not two or (goes_on(other) and (hands_on(body) or hands_on(other)))
                walk(body, nxt)
            elif s == 'else:':
                walk(body, block[j][0] if j < len(block) else cont)
            elif CONTROL.match(s):
                walk(body, None)   # (a loop's body: its end loops again or leaves, a break printed)
    walk(statements(lines), None)
    return n


LABELLED_JUMP = re.compile(r'^(?:break|continue) loop\d+$')


def loop_jumps(rows):
    """the jumps of ROWS ((indent, statement) pairs, a loop's lines) out of
    the loop or back to its head: an unlabelled break or continue no loop
    inside the rows holds ('break', 'continue'), a labelled one anywhere
    ('label': it leaves this iteration, for this loop or one around it)"""
    out = []
    inner = []   # the indents of the loops the rows open
    for ind, s in rows:
        while inner and ind <= inner[-1]:
            inner.pop()
        if LOOP_LABEL.sub('', s, count=1).startswith('while '):
            inner.append(ind)
        elif LABELLED_JUMP.match(s):
            out.append('label')
        elif s in ('break', 'continue') and not inner:
            out.append(s)
    return out


def head_test_loops(lines):
    """(r9) The `while True` loops whose exit test is their first statement -
    the plain `while` the test could head, lost: `if c: break` first; `if c:`
    whose block ends with `continue`, then `break` (`while c:` itself); `if
    c:` whose block does a thing then breaks, the loop's only way out (the
    thing after the loop). Not a loop whose first statement is no exit test:
    a loop-and-a-half (lines, then the test - the source's `while (true)`
    with its break, or a do-while), an assert first, a check whose branch
    reverts: no form with a plain test at the head is exact without copying
    lines (the style has no do-while). Nor one whose first if has an else."""
    rows = [(len(raw) - len(raw.lstrip(' ')), raw.strip()) for raw in lines if raw.strip()]
    n = 0
    for i, (ind, s) in enumerate(rows):
        if LOOP_LABEL.sub('', s, count=1) != 'while True:':
            continue
        end = i + 1
        while end < len(rows) and rows[end][0] > ind:
            end += 1
        body = rows[i + 1:end]
        if not body or not (body[0][1].startswith('if ') and body[0][1].endswith(':')):
            continue
        k = 1
        while k < len(body) and body[k][0] > body[0][0]:
            k += 1
        block, rest = body[1:k], body[k:]
        if not block or (rest and rest[0][1] == 'else:'):
            continue
        top = block[0][0]
        last = block[-1][1] if block[-1][0] == top else None   # (the block's last statement)
        if [r[1] for r in block] == ['break']:
            n += 1
        elif last == 'continue' and rest and rest[0][1] == 'break':
            n += 1
        elif last == 'break' and loop_jumps(block) == ['break'] and not loop_jumps(rest):
            n += 1
    return n


WORD_SET = re.compile(r'^(_\d+) = (mem\[.*\])$')
NAMED = re.compile(r'\b_\d+\b')
# a line that reads values: a write (`place = value`), a check
VALUE_LINE = re.compile(r'^(?:require |assert |if |elif )(.*?):?$|^[^=]*?(?<![=!<>]) = (.*)$')
# the forms of bytes the printer decodes: a word in them is no value read
BYTES_FORM = re.compile(r'\b(?:sha3|concat|Array|Bytes)\($')


def word_set(s):
    """`_N = mem[p]` - one word, the whole right-hand side: (name, p), else None"""
    m = WORD_SET.match(s)
    if not m or bracket_end(m.group(2), 3) != len(m.group(2)) - 1:
        return None
    place = m.group(2)[4:-1]
    depth = 0
    for j, ch in enumerate(place):
        depth += ch in '[(' or -(ch in '])')
        if not depth and place.startswith(' len ', j):
            return None
    return m.group(1), place


def value_reads(s, name):
    """the reads of NAME in the line S where a value stands: an operand of a
    write's value, of a check's condition - not in a place (inside brackets,
    or left of the `=`), not in bytes (a hash's, an array's), not past an
    `and` / `or` (which may not evaluate it: none after the first is
    counted), not the whole of what a write of memory stores (`mem[p] = _5`:
    a word read then stored is the variable written). None: no such line, or
    a read of NAME in a place or in bytes."""
    m = VALUE_LINE.match(s)
    if not m or s.startswith(('args ', 'gas ', 'value ', 'log ', 'return', 'revert', 'while ', 'call ', 'static call ',
                              'delegate ')):
        return None
    e = m.group(1) if m.group(1) is not None else m.group(2)
    if m.group(1) is None and re.search(r'\b%s\b' % name, s[:len(s) - len(e)]):
        return None     # (read in the place written)
    if m.group(1) is None and e == name and s.startswith('mem['):
        return None     # (the whole of what a write of memory stores: the variable written)
    n, stack = 0, []
    for mm in re.finditer(r'[\[\]()]| and | or |\b%s\b' % name, e):
        t = mm.group(0)
        if t in '[(':
            stack.append(t == '[' or bool(BYTES_FORM.search(e[:mm.end()])))
        elif t in '])':
            if stack:
                stack.pop()
        elif t in (' and ', ' or '):
            break
        elif any(stack):
            return None
        else:
            n += 1
    return n


def once_words(lines):
    """(r10) The words of memory a name holds for one read: `_70 = mem[p]`,
    then - right after it, or after lines that set such names, none a name p
    reads - a line that reads the name once where a value stands (`mem[p] =
    SafeMath.mul(_70, x) / 10**18`), the function's only read of it. A line
    and a name for a word read once: the naming names a word two reads of
    the trace share - a checked operation's test and the operation -, the
    SafeMath call folds the first; the read is printed in the line
    (output::inline_word_reads). The trace's own variables read so - set
    where the code read the word - are counted with them: the count is kept
    from growing, not at none."""
    rows = [(len(raw) - len(raw.lstrip(' ')), raw.strip()) for raw in lines if raw.strip()]
    seen = collections.Counter()     # (each name's places in the function)
    for _, s in rows:
        seen.update(NAMED.findall(s))
    n = 0
    for i, (ind, s) in enumerate(rows):
        w = word_set(s)
        if not w or seen[w[0]] != 2:
            continue
        j = i + 1
        while j < len(rows) and rows[j][0] == ind and word_set(rows[j][1]) and not re.search(
                r'\b%s\b' % word_set(rows[j][1])[0], w[1]):
            j += 1
        if j < len(rows) and rows[j][0] == ind and value_reads(rows[j][1], w[0]) == 1:
            n += 1
    return n


# (r12) a line that makes a call the text's ext_call.* are then of: a call, a
# creation, a precompile
CALL_LINE = re.compile(r'^(?:call|static call|delegate|codecall) .* with:$|^create2? contract with |# precompiled$')
DATA_READ = re.compile(r'\bmem\[|\bext_call\.return_data\[')
NAME_SET = re.compile(r'^(_\d+) = (.*)')


# (r12, package 9) the names of the ast's variables a line reads, sets
READ_NAME = re.compile(r"(?<![\w.'])_\d+\b")
NAMES_SET = re.compile(r'^((?:_\d+, )*_\d+) = ')
QUOTED = re.compile(r"'(?:[^'\\]|\\.)*'")


def unset_names(name, lines):
    """The variables (`_39`) the function reads that nothing in it sets - no
    line, no parameter: a text that says nothing of the word (c00938's
    `SafeMath.mul(_6, _7, concat(..., mem[_39 + 101 len 31]))`, a value of
    `_153` a pass gave a name of its own and left it)."""
    known, read = set(READ_NAME.findall(name)), set()
    for line in lines:
        s = QUOTED.sub("''", line.strip()).split('  # ')[0]
        m = NAMES_SET.match(s)
        if m:
            known.update(m.group(1).split(', '))
            s = s[m.end():]
        read.update(READ_NAME.findall(s))
    return len(read - known)


def stale_data(lines):
    """(r12, T1) The statements that read `ext_call.return_data[...]` at a
    place, or for a length, read from memory or from a call's return data
    before the last call made on the way to them (a name set to it, or to
    arithmetic on it): `_33 = ext_call.return_data[0]`, another call, then
    `ext_call.return_data[_33 + 32 len _34]` - the text's ext_call is the last
    call's, the names say where in an earlier one's data to read (the bytes an
    earlier call returned are `_2[_33 + 32 len _34]`, `_2 =
    ext_call.return_data[all]` set after it: src/output/returned.cpp). A call
    in a block that doesn't go on isn't on the way. Not counted: a place with
    the last call's own size in it (`[0 len min(return_data.size, _19)]`), the
    names that say where in memory a word of it is."""
    count, calls, named = 0, 0, {}

    def words(node):
        return ' '.join([node[0]] + [words(x) for x in node[1]])

    def walk(block, last):
        nonlocal count, calls
        i = 0
        while i < len(block):
            s, body = block[i]
            i += 1
            control = CONTROL.match(s)
            text = s if control else words((s, body))
            j = text.find('ext_call.return_data[')
            while j >= 0:
                e = bracket_end(text, j + 20)
                place = text[j + 21:e]
                while 'mem[' in place:
                    k = place.index('mem[')
                    end = bracket_end(place, k + 3)
                    place = place[:k] + (place[end + 1:] if end > 0 else '')
                if 'return_data.size' not in place and any(named.get(x, last) < last for x in NAMED.findall(place)):
                    count += 1
                    break
                j = text.find('ext_call.return_data[', j + 1)
            if s.startswith('if '):
                sides = [(body, walk(body, last))]
                if i < len(block) and block[i][0] == 'else:':
                    sides.append((block[i][1], walk(block[i][1], last)))
                    i += 1
                else:
                    sides.append(([], last))
                last = max([end for side, end in sides if goes_on(side)] or [last])
                continue
            if control:   # (a loop: left before its first call, or after)
                last = max(last, walk(body, last))
                continue
            m = NAME_SET.match(s)
            if m:
                named.pop(m.group(1), None)
                # (the free pointer says where a buffer is, whatever call it is
                # read before: no word of a call's data)
                if m.group(2) != 'mem[64]' and (
                        DATA_READ.search(m.group(2)) or any(x in named for x in NAMED.findall(m.group(2)))):
                    named[m.group(1)] = last
            if CALL_LINE.search(s):
                calls += 1
                last = calls
        return last
    walk(statements(lines, wrapped=True), 0)
    return count


EMPTY_SET = re.compile(r'^(_\d+) = (.*)')


def empty_places(lines):
    """(r12, T37) The statements that read memory at a name one path sets to
    96 - the word of the empty bytes of memory, solc's: what a call that
    returned nothing returned - and another to a buffer: `_6 = 96` / `_6 =
    ceil32(n) + 160`, then `mem[_6]`, `mem[_6 + 32 len mem[_6]]`. Each is
    something both paths know: `return_data.size`, `ext_call.return_data[0]`,
    a struct's field (simplify/joined.hpp). Not counted: the place a line
    writes, a name of a nested read (`mem[mem[_6 + 32]]` counts once)."""
    sets = {}
    for raw in lines:
        m = EMPTY_SET.match(raw.strip())
        if m:
            sets.setdefault(m.group(1), set()).add(m.group(2) == '96')
    names = sorted(k for k, v in sets.items() if len(v) == 2)
    if not names:
        return 0
    name = re.compile(r'\b(?:%s)\b' % '|'.join(names))
    n = 0
    for raw in lines:
        s = raw.strip()
        j = s.find('mem[')
        if j == 0:
            e = bracket_end(s, 3)
            if e > 0 and s.startswith(' = ', e + 1):
                j = s.find('mem[', 4)   # (written, not read)
        while j >= 0:
            e = bracket_end(s, j + 3)
            place = s[j + 4:e if e > 0 else len(s)]
            if name.search(place.split('mem[')[0].split(' len ')[0]):
                n += 1
                break
            j = s.find('mem[', j + 4)
    return n


HASHED_DECL = re.compile(r'^stor[0-9A-F]{4}(?:_\w+)? is mapping\b')
DECL_SLOT = re.compile(r' at storage (0x[0-9a-f]+|\d+)\b')
# (a member's line of `def storage` whose member has a getter's name)
NAMED_MEMBER = re.compile(r'^\w+(?:\[[^\[\]]*\])*\.(?!field_\d)\w+ is ')
MULTI_SLOT_STRUCT = re.compile(r'\bstruct of (?:[2-9]|[1-9]\d+) slots\b')
# (the word of a constant slot, no bits taken of it)
WHOLE_SLOT = re.compile(r'(?<![\w(])stor\[(0x[0-9a-f]+|\d+)\](?![.\[]| (?:[&|%/^]|>>|<<))')


def packed_slots(lines):
    """the slots the lines of a `def storage` declare several variables at"""
    slots = collections.Counter(int(m.group(1), 0) for m in map(DECL_SLOT.search, lines) if m)
    return frozenset(s for s, n in slots.items() if n > 1)


def short_names(lines):
    """(r12) What a line is without the names `def storage` (LINES) has of the
    getters, longer than the ones it gives by itself - `stor21`, `storA170`,
    `field_64`: a line is no longer for saying `poolStatsByEpoch[poolId]` where
    it said `stor21[poolId]` (0x020_Staking: 32 long lines, then 46, the same
    ones). None: no such name."""
    own = {}
    for raw in lines:
        s = raw.strip()
        m = DECL_SLOT.search(s)
        if m:
            digits = '%d' % int(m.group(1), 0) if int(m.group(1), 0) < 1 << 16 else ('%x' % int(m.group(1), 0))[:4].upper()
            own[s.split(' ', 1)[0]] = 'stor' + digits
        elif NAMED_MEMBER.search(s):
            own[s.split(' ', 1)[0].rsplit('.', 1)[-1]] = s.split(' at ', 1)[-1].split(' ', 1)[0]
    own = {k: v for k, v in own.items() if len(k) > len(v)}
    if not own:
        return None
    rx = re.compile(r'\b(?:%s)\b' % '|'.join(map(re.escape, sorted(own, key=len, reverse=True))))
    return lambda line: rx.sub(lambda m: own[m.group(0)], line)


def lone_hashed(lines):
    """(r9) The mappings of `def storage` named after a hashed slot that no
    other variable is next to (none at a slot less than 256 away): a slot the
    compiler hashed in advance, keccak(c . p) - the element c of the mapping
    at p - is alone at its slot (round 5, package 07: `stor9F87 is mapping of
    ...`, `poolIds[0x7ceb...]` folded); the members of a namespace (ERC-7201's
    base + k, c00670's `stor79B0_..` at +0..+6) and the fields of a struct lie
    next to each other, no hash of the code's constants (the decompiler names
    them after the base). A line that says what is hashed (round 12: a set's
    root, `stor5_root ... # sha3(5, Bytes(4, 0x978aab92))`) is none of them,
    nor a mapping a getter names a member of (`storE21B[key].ownerOf is
    address at field_256`: the mapping had the name)"""
    decls = []
    for raw in lines:
        s = raw.strip()
        m = DECL_SLOT.search(s)
        if m:
            decls.append([s, int(m.group(1), 0), False])
        elif decls and NAMED_MEMBER.search(s):
            decls[-1][2] = True
    return sum(1 for s, v, named in decls if HASHED_DECL.match(s) and '# sha3(' not in s and not named and
               not any(w != v and abs(w - v) < 256 for _, w, _ in decls))


def join_args(lines):
    """a call's `args` list that goes on in the lines after it (each line but
    the last ends with a comma: the printer's cut of a list past a long line)
    as one line"""
    out = []
    i = 0
    while i < len(lines):
        s = lines[i]
        i += 1
        if s.lstrip().startswith('args '):
            while s.rstrip().endswith(',') and i < len(lines):
                s = s.rstrip() + ' ' + lines[i].strip()
                i += 1
        out.append(s)
    return out


def lengths_only(name, sets, known):
    """whether each line of the function that sets name (sets: name -> what it
    is set to) makes it a sum of lengths (NAME_SET); known: the names decided"""
    if name not in known:
        known[name] = False   # (a name set to a sum of itself: no)
        known[name] = name in sets and not any(
            'mem[' in v or LOOP_VAR.search(v) or not all(lengths_only(n, sets, known) for n in VARIABLE.findall(v))
            for v in sets[name])
    return known[name]


def pointer_diff(s, lines, known):
    """whether the line prints a difference of free-pointer reads (PTR_DIFF)"""
    m = PTR_DIFF.search(s)
    if not m:
        return False
    if '- mem[64]' in s:
        return True
    if None not in known:
        known[None] = {}
        for x in lines:
            d = NAME_SET.match(x.strip())
            if d:
                known[None].setdefault(d.group(1), []).append(d.group(2))
    return any(not all(lengths_only(n, known[None], known) for n in VARIABLE.findall(m.group(0).rsplit('len ', 1)[-1]))
               for m in PTR_DIFF.finditer(s))


def measure_function(name, lines, packed=frozenset(), short=None):
    c = collections.Counter()
    # (the long lines of the text as it is: a list cut in lines is no long line;
    # nor is one long for the getters' names in it, short_names)
    long_lines = sum(1 for raw in lines if len(raw) > LONG and (short is None or len(short(raw)) > LONG))
    shown = join_args(lines)
    # (r12: what is said of memory by its object's variable is said of memory:
    # the rules read it so; the lines' sizes are those shown)
    names = local_names(shown)
    lines = [as_memory(raw, names) for raw in shown]
    sets = {k: set() for k, _ in SETS}
    helpers = set()      # the defs its calls run: SafeMath's helpers, internal functions
    slots = set()        # the slots `def storage` declares variables at
    body = '\n'.join(lines)
    # [indent, the places of the plain copies it repeats, tests what it copies, the
    # copies not seen to go round yet (indent, place), the names it sets]
    whiles = []
    stmt = None          # (indent, level) of a statement that opens no block
    raw_call = False     # the last call's function is a memory slice (counted: raw_fn)
    pointers = {}        # (pointer_diff's names)
    i = 0
    while i < len(lines):
        raw, seen = lines[i], shown[i]
        i += 1
        s = raw.strip()
        if not s:
            continue
        ind = len(raw) - len(raw.lstrip(' '))
        c['lines'] += 1
        c['chars'] += len(seen)
        if stmt and ind > stmt[0]:
            # (a line past a statement that opens no block continues it)
            level = stmt[1]
        else:
            level = (ind - 2) // 4 if ind >= 2 else 0
            stmt = None if ind < 2 or s.endswith(':') else (ind, level)
        c['depth'] = max(c['depth'], level)
        c['depth_sum'] += level
        if sum(seen.count(t) for t in ROUNDED) >= 4:
            c['rounded'] += 1
        while whiles and ind <= whiles[-1][0]:
            c['copy_loops'] += repeats_copy(whiles.pop())
        if whiles and (m := NAME_ASSIGNED.match(s)):
            for w in whiles:
                w[4].add(m.group(1))
        if whiles and whiles[-1][3]:
            # (r12: a copy on a way out of the loop isn't what it repeats: one
            # whose block - then, that one closed, the block around it - leaves
            # before any line of it goes round)
            w = whiles[-1]
            w[3] = [(min(k, ind), p) for k, p in w[3]]
            if s.startswith('continue'):
                w[1], w[3] = w[1] + [p for _, p in w[3]], []
            elif LOOP_EXIT.match(s):
                w[3] = [(k, p) for k, p in w[3] if k < ind]
        if name == 'storage':
            # (r9: a struct of one slot - a struct whose slots aren't said
            # counted as one)
            if 'struct' in s and not MULTI_SLOT_STRUCT.search(s):
                # (a member's line says no slot)
                c['structs1' if DECL_SLOT.search(s) else 'members1'] += 1
            slot = DECL_SLOT.search(s)
            if slot:
                slots.add(int(slot.group(1), 0))
                # (r12: the text its slot is the hash of, after it)
                sets['strings'].update(line_strings(s[slot.end():]))
            elif ind > 2:
                c['members'] += 1
            continue
        sets['strings'].update(line_strings(s))
        helpers.update(HELPER.findall(s), INTERNAL.findall(s))
        w = LOOP_LABEL.sub('', s, count=1)
        if w.startswith('while '):
            c['while'] += 1
            whiles.append([ind, [], 0, [], set()])
        elif whiles and loop_copy(s):
            whiles[-1][3].append((ind, copy_place(s)))
        elif whiles and (LOOP_TEST.match(s) or 'SafeMath.' in s):
            whiles[-1][2] = 1
        if s.startswith(('continue loop', 'break loop')):
            c['labels'] += 1
        if MEM_WRITE.match(s):
            c['mem_writes'] += 1
            c['partial_store'] += bool(PARTIAL.match(s))
        if 'gas_remaining' in s and not GAS_LINE.match(s):
            c['inline_gas'] += 1
        if TIME_CONST.search(s):
            c['time_const'] += 1
        if ROTATED.match(w):
            c['rotated'] += 1
        if 'copied = identity(' in s:
            c['identity'] += 1
        if ODD_HEX.search(s):
            c['odd_hex'] += 1
        if 'Array(len=' in s and not static_event(s):
            sets['forms'].add('Array')
        if ABORT in s:
            c['aborted'] += 1
        if pointer_diff(s, lines, pointers):
            c['ptr_diff2'] += 1
        if 'sha3(mem[' in s or 'concat(mem[' in s:
            c['raw_stor'] += 1
        if SPLIT.search(s):
            c['split_args'] += 1
        m = GAS_VAR.match(s)
        if m and len(re.findall(r'\b%s\b' % m.group(1), body)) == 1:
            c['unused_gas'] += 1
        m = OFFSET.match(s)
        if m and m.group(2).strip() in m.group(1):
            c['offset_loop'] += 1
        if s.startswith('revert with'):
            if s.startswith(('revert with memory', 'revert with mem[')):
                c['raw_revert'] += 1
            if s.startswith('revert with Error('):
                c['raw_error'] += 1
            sets['strings'].update(STRING.findall(s))
            m = ERR_NAME.match(s)
            if m and m.group(1) not in ('Panic', 'Error', 'Bytes') and not CAST.fullmatch(m.group(1)):
                sets['errors'].add(m.group(1))
            m = ERR_SEL.match(s)
            if m:
                sets['errors'].add(m.group(1))
        elif s.startswith(('return memory', 'return mem[')):
            c['raw_return'] += 1
        elif s.startswith('args ') and 'mem[' in s:
            # (r8: one raw call counted once - a buffer the text prints as
            # the function it can't name and the arguments it knows in part,
            # `call a.mem[p len 4] with: args mem[p + 4], _n, mem[p + 68 len
            # 192 * _n - 192], 1, x`, is the raw call `call a with: args
            # mem[p len 192 * mem[p + 36] + 68]` was: its function counted,
            # its arguments' raw memory not again)
            c['raw_args'] += not raw_call
            raw_call = False
        elif s.startswith('log '):
            st = s
            while st.count('(') > st.count(')') and i < len(lines):   # its arguments' lines
                st += ' ' + lines[i].strip()
                c['lines'] += 1
                c['chars'] += len(shown[i])
                c['depth_sum'] += level
                i += 1
            sets['strings'].update(line_strings(st))
            helpers.update(HELPER.findall(st), INTERNAL.findall(st))
            if 'mem[' in st:
                c['raw_log'] += 1
            m = LOG_NAME.match(st) or LOG_TOPIC.match(st)
            if m and event_name(m.group(1)):
                sets['events'].add(m.group(1))
        else:
            m = CALL.match(s)
            if m:
                head = m.group(1)
                raw_call = '.mem[' in head
                if raw_call:
                    c['raw_fn'] += 1
                # (r12: not a name in the place of a raw call's function)
                names = [] if raw_call else FN.findall(head)
                if names:
                    sets['calls'].add(names[-1])
                elif PRECOMPILE.fullmatch(head):
                    c['pcalls'] += 1   # (a precompile's call: no function)
    c['copy_loops'] += sum(repeats_copy(w) for w in whiles)
    if name != 'storage':
        c['silent'] = silent_cuts(lines[1:])
        c['cut'] = c['aborted'] + c['silent']
        c['while_head'] = head_test_loops(lines[1:])
        c['word_once'] = once_words(lines[1:])
        c['stale_data'] = stale_data(lines[1:])
        c['empty_place'] = empty_places(lines[1:])
        c['unset_name'] = unset_names(lines[0], lines[1:])
    else:
        c['hashed_lone'] = lone_hashed(lines)
        c['slots'] = len(slots)
    where = {'storage': lines} if name == 'storage' else {'code': lines, 'shown': shown}
    stripped = {k: [line.strip() for line in rows] for k, rows in where.items()}
    for p, rx in PATTERNS:
        if p.where in where:
            if p.key in EACH:
                k = sum(matches(rx, line) for line in where[p.where])
                if k and packed and p.key == 'slot_consts':
                    k -= sum(int(s, 0) in packed for line in where[p.where] for s in WHOLE_SLOT.findall(line))
            else:
                k = sum(1 for line in stripped[p.where] if rx.search(line) and (p.key not in ALSO or ALSO[p.key](line)))
            if k:
                c[p.key] = k
    c['long'] = long_lines
    if c['lines']:
        c['mean_depth'] = 100 * c['depth_sum'] // c['lines']
    m = {'n': {k: v for k, v in c.items() if v}, 's': {k: sorted(v) for k, v in sets.items() if v}}
    if helpers:
        m['h'] = sorted(helpers)
    return m


def measure_text(text):
    out = {}
    functions = split_functions(text)
    storage = next((lines for key, lines in functions if key == 'storage'), [])
    packed, short = packed_slots(storage), short_names(storage)
    for key, lines in functions:
        m = measure_function(key.split('#')[0], lines, packed, short)
        sig = signature(lines[0]) if lines else ''
        if sig:
            m['sig'] = sig
        out[key] = m
    return out


class Measures(dict):
    """a set's measures (text name -> functions) and the pattern rules it measured"""

    def __init__(self, data=(), measured=None):
        super().__init__(data)
        self.measured = frozenset(later_keys() if measured is None else measured)


def measured(data):
    """the pattern rules DATA measured (all of them: measures just made)"""
    return getattr(data, 'measured', later_keys())


@functools.lru_cache(None)
def tool_key():
    """this tool's version: another measure, another key"""
    with open(os.path.abspath(__file__), 'rb') as f:
        return hashlib.sha256(f.read()).digest()


def measure_file(path):
    """the measures of the text at path; with READABILITY_CACHE=DIR, those this
    very tool made of the same text before (most texts of a corpus are the
    same after a change)"""
    with open(path, errors='replace') as f:
        text = f.read()
    cache = os.environ.get('READABILITY_CACHE')
    if not cache:
        return measure_text(text)
    kept = os.path.join(cache, hashlib.sha256(tool_key() + text.encode('utf-8', 'surrogatepass')).hexdigest() + '.json')
    try:
        with open(kept) as f:
            return json.load(f)
    except (OSError, ValueError):
        pass
    data = json.loads(json.dumps(measure_text(text)))   # (as a `measure` file gives it back)
    os.makedirs(cache, exist_ok=True)
    tmp = '%s.%d' % (kept, os.getpid())
    with open(tmp, 'w') as f:
        json.dump(data, f, separators=(',', ':'))
    os.replace(tmp, kept)
    return data


def measure_dir(d, jobs=JOBS):
    """the measures of the texts of the directory d, JOBS texts at once (the
    largest first; by one process when there are few of them)"""
    names = sorted(f[:-4] for f in os.listdir(d) if f.endswith('.txt'))
    paths = {n: os.path.join(d, n + '.txt') for n in names}
    if jobs < 2 or len(names) < 8:
        return Measures({n: measure_file(paths[n]) for n in names})
    by_size = sorted(names, key=lambda n: -os.path.getsize(paths[n]))
    with concurrent.futures.ProcessPoolExecutor(jobs) as ex:
        done = dict(zip(by_size, ex.map(measure_file, [paths[n] for n in by_size])))
    return Measures({n: done[n] for n in names})


def load(path):
    if os.path.isdir(path):
        return measure_dir(path)
    out, rules = {}, ()   # (a file from before the pattern rules measured none)
    with opener(path, 'r') as f:
        for line in f:
            r = json.loads(line)
            if 'measured' in r:
                rules = r['measured']
            else:
                out[r['name']] = r['functions']
    return Measures(out, rules)


def save(data, path):
    with opener(path, 'w') as f:
        f.write(json.dumps({'measured': sorted(measured(data))}) + '\n')
        for name in sorted(data):
            f.write(json.dumps({'name': name, 'functions': data[name]}, sort_keys=True, separators=(',', ':')) + '\n')


def as_declared(o, n, both):
    """the counts O of a `def storage` for as many variables, and members of
    structs, as the counts N have: each of those more may be one of the lines
    a rule of DECLARED counts, and has its own characters - what compare takes
    N for no regression of O by. (Not where O didn't count them, nor the rules
    not in BOTH, that O didn't measure.)"""
    out = dict(o)
    for key, of in DECLARED.items():
        if key in both and of in n and (of in o or key == 'members1'):
            out[key] = o.get(key, 0) + max(0, n[of] - o.get(of, 0))
    if 'slots' in o and 'slots' in n:
        out['chars'] = o.get('chars', 0) + DECLARED_CHARS * max(0, n['slots'] - o['slots'])
    return out


def best(sets):
    """The best each function has shown in SETS (oldest first; the newest set
    holding a text names its functions, the older ones' paired with them as
    compare pairs them): each count its least, each kind of item all those
    shown. A later text compared with it may fall below none of them. A
    pattern rule's count is the least of the sets that measured it; the
    variables and the members declared, which are no rule's, are the newest's,
    the counts DECLARED compares with them for as many (as_declared)."""
    out = Measures(measured=frozenset().union(*(measured(s) for s in sets)))
    for name in set().union(*sets):
        have = [s for s in sets if name in s]
        ref = have[-1][name]
        known = set(measured(have[-1]))   # the pattern rules res holds a count of
        res = {}
        for fn, m in ref.items():
            res[fn] = dict(m, n={k: v for k, v in m['n'].items() if k not in later_keys() or k in known},
                           s={k: list(v) for k, v in m['s'].items()})
        for older_set in have[:-1]:
            older, om = older_set[name], measured(older_set)
            for fo, fn in pairs(older, ref):
                o, r = older[fo], res[fn]
                rn, on = r['n'], as_declared(o['n'], r['n'], om)
                if whole_now(o, r):
                    # (finished now: the counts of the whole, not the least of
                    # them and of the part an older text showed)
                    for k, v in o['s'].items():
                        r['s'][k] = sorted(set(r['s'].get(k, ())) | set(v))
                    continue
                # (a rule counting a sum: the least sum, its other parts their
                # own least - a raw revert in one text, an Error in another
                # are one revert)
                groups = {k: parts_of(ps, om & known) for k, ps in COMBINED.items()}
                sums = {k: min(sum(part_count(rn, p) for p in ps), sum(part_count(on, p) for p in ps))
                        for k, ps in groups.items()}
                # (the mean nesting and the sum it is compared with: one
                # text's, the one of the least mean)
                nest = min(tuple(x.get(k, 0) for k in NESTING) for x in (rn, on))
                chars = min((raw_forms(x), x.get('chars', 0)) for x in (rn, on))[1]
                for k in (set(rn) | set(on) | (om - known)):
                    if k in DECLARED.values():
                        rn.setdefault(k, on.get(k, 0))   # (no rule: the newest's)
                        continue
                    if k in later_keys() and k not in om:
                        continue          # (a rule the older set didn't measure)
                    if k in later_keys() and k not in known:
                        rn[k] = on.get(k, 0)   # (the first set that measured it)
                    else:
                        rn[k] = min(rn.get(k, 0), on.get(k, 0))
                # (r6, main: groups share parts - ptr_diff2 is a group's key and
                # a raw form of long, rounded and inline_gas: a part one group
                # raised to keep its sum makes another's residue fall below
                # zero, a count no text has; it is 0 then, its group's sum
                # the least by as much more)
                for k, ps in groups.items():
                    if k in ps:          # (not a rule one of the two didn't measure: its count is the other's)
                        rn[k] = max(0, sums[k] - sum(part_count(rn, p) for p in ps if p != k))
                rn.update(zip(NESTING, nest), chars=chars)
                for k in [k for k, v in rn.items() if not v]:
                    del rn[k]
                for k, v in o['s'].items():
                    r['s'][k] = sorted(set(r['s'].get(k, ())) | set(v))
            known |= om
        out[name] = res
    return out


def parse_allow(lines):
    """[(name, function, rule, most)]: allow lines `NAME FUNCTION RULE [MOST]`
    (MOST None when not given)"""
    rules = []
    for line in lines:
        line = line.split('#', 1)[0].split()
        if len(line) >= 3:
            most = int(line[3]) if len(line) >= 4 and line[3].isdigit() else None
            rules.append((line[0], line[1], line[2], most))
    return rules


def read_allow(path):
    if not path:
        return []
    with open(path) as f:
        return parse_allow(f)


def allowed(rules, name, fn, rule, value=None):
    """a line of rules allows the regression: its patterns match, and the new
    count (a lost_ rule: the number of items lost) is at most its MOST"""
    n = len(value) if isinstance(value, list) else value
    for r in rules:
        a, b, c = r[:3]
        most = r[3] if len(r) > 3 else None
        if fnmatch.fnmatchcase(name, a) and fnmatch.fnmatchcase(fn, b) and fnmatch.fnmatchcase(rule, c) and (
                most is None or (n is not None and n <= most)):
            return True
    return False


def prune_allow(lines, regs):
    """The allow file's lines with those no regression needs dropped and each
    MOST above what its regressions reach lowered to it - with the count in
    its comment (`# 5 -> 9`), or the items lost when it allows one regression.
    Returns (lines, dropped, lowered)."""
    out, dropped, lowered = [], 0, 0
    for line in lines:
        rule = parse_allow([line])
        if not rule:
            out.append(line)
            continue
        hits = [n for name, fn, r, o, n, ok in regs if allowed(rule, name, fn, r, n)]
        if not hits:
            dropped += 1
            continue
        top = max(len(n) if isinstance(n, list) else n for n in hits)
        if rule[0][3] is not None and top < rule[0][3]:
            lowered += 1
            head, sep, why = line.partition('#')
            head = re.sub(r'^(\s*\S+\s+\S+\s+\S+\s+)\d+', lambda m: m.group(1) + str(top), head)
            if len(hits) == 1 and isinstance(hits[0], list):
                why = ' ' + ', '.join(hits[0])
            elif len(hits) == 1:
                why = re.sub(r'^(\s*\d+ -> )\d+\s*$', lambda m: m.group(1) + str(top), why)
            line = head + sep + why
        out.append(line)
    return out, dropped, lowered


EXPECT_OP = re.compile(r'has|lacks|(most|least):(\d+)')


def read_expect(paths):
    """[(where, name, function, op, n, pattern, why)]: the lines of the expect
    files `NAME FUNCTION OP PATTERN`, the comment lines before each its why"""
    out = []
    for path in paths:
        why = []
        with open(path) as f:
            for no, line in enumerate(f, 1):
                s = line.strip()
                if not s:
                    why = []
                    continue
                if s.startswith('#'):
                    why.append(s.lstrip('#').strip())
                    continue
                parts = s.split(None, 3)
                m = EXPECT_OP.fullmatch(parts[2]) if len(parts) == 4 else None
                if not m:
                    raise SystemExit('%s:%d: not `NAME FUNCTION has|lacks|most:N|least:N PATTERN`: %s' % (path, no, s))
                try:
                    rx = re.compile(parts[3])
                except re.error as e:
                    raise SystemExit('%s:%d: %s' % (path, no, e))
                out.append(('%s:%d' % (path, no), parts[0], parts[1], m.group(1) or parts[2],
                            int(m.group(2)) if m.group(2) else None, rx, ' '.join(why)))
    return out


def check_expect(texts, expects, present=False):
    """[(where, name, function, what, why)]: the expectations TEXTS (name -> text)
    don't meet - a line of the matching defs (stripped) searched for the
    pattern: has, one at least; lacks, none; most:N, N at most; least:N, N at
    least. A text that isn't there meets none (present: the texts are a part
    of the corpora, those of the others left out)"""
    fails = []
    for where, name, fn, op, n, rx, why in expects:
        if name not in texts:
            if not present:
                fails.append((where, name, fn, 'no text %s' % name, why))
            continue
        defs = [lines for key, lines in split_functions(texts[name]) if fnmatch.fnmatchcase(key.split('#')[0], fn)]
        if not defs:
            fails.append((where, name, fn, 'no def %s' % fn, why))
            continue
        # (r12: a line as it is, or with the objects of memory spelled as the
        # memory they are - `_5[idx]`, `mem[_5 + 32 * idx + 32]`)
        hits = []
        for lines in defs:
            local = local_names(lines)
            for line in lines:
                if rx.search(line.strip()) or rx.search(as_memory(line.strip(), local)):
                    hits.append(line.strip())
        k = len(hits)
        ok = {'has': k >= 1, 'lacks': k == 0, 'most': k <= (n or 0), 'least': k >= (n or 0)}[op]
        if not ok:
            fails.append((where, name, fn, '%s%s %r: %d lines match%s' % (
                op, ':%d' % n if n is not None else '', rx.pattern, k,
                ' (%s)' % ' | '.join(h[:160] for h in hits[:3]) if hits else ''), why))
    return fails


def anonymous(x):
    return x.startswith(('0x', 'unknown'))


def sigdb_names(path):
    """selector -> the name the signature database (the CLI's sigdb2.bin,
    src/sigdb.cpp's format) gives it, as the texts print it (an event's
    entry too: its key, its topic's first 4 bytes, is the selector of the
    same signature); None when it has none (no entry, or an unverified one:
    a guess the texts never show)"""
    import mmap
    import struct
    with open(path, 'rb') as f:
        b = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    if b[:8] != b'PANSIGDB' or struct.unpack_from('<I', b, 8)[0] != 2:
        raise SystemExit('%s: not a signature database of version 2' % path)
    bits = struct.unpack_from('<I', b, 76)[0]
    buckets, index, records = struct.unpack_from('<QQQ', b, 80)

    def name(sel):
        lo, hi = struct.unpack_from('<II', b, buckets + 4 * (sel >> (32 - bits) if bits else 0))
        for i in range(lo, hi):
            s, off = struct.unpack_from('<II', b, index + 8 * i)
            if s > sel:
                break
            if s == sel:
                p = records + off
                head = b[p]   # the kind (bits 0-2: 2 an event, its topic next), the trust (bits 4-5: 2 unverified)
                if (head >> 4) & 3 == 2:
                    return None
                n, shift, p = 0, 0, p + 1 + (32 if head & 7 == 2 else 0)
                while True:   # (the name's length, a LEB128 varint)
                    n |= (b[p] & 127) << shift
                    shift += 7
                    p += 1
                    if b[p - 1] < 128:
                        break
                return b[p:p + n].decode('utf-8', 'replace')
        return None
    return name


def rank(key):
    return int(key.split('#')[1]) if '#' in key else 1


def pairs(olds, news):
    """[(old key, new key)]: the functions compared - the same name; overloads
    by their parameters' types first, then in the order printed"""
    def groups(fns):
        g = collections.defaultdict(list)
        for key in sorted(fns, key=rank):
            g[key.split('#')[0]].append(key)
        return g
    gn = groups(news)
    out = []
    for base, ks in groups(olds).items():
        cand = list(gn.get(base, ()))
        if len(ks) == 1 and len(cand) == 1:
            out.append((ks[0], cand[0]))
            continue
        left = []
        for k in ks:
            sig = olds[k].get('sig')
            m = next((c for c in cand if sig and news[c].get('sig') == sig), None)
            if m is None:
                left.append(k)
            else:
                cand.remove(m)
                out.append((k, m))
        out.extend(zip(left, cand))
    return out


def whole_now(o, n):
    """the old text of a function had paths cut (abort lines), the new one
    has none: the decompiler finished it"""
    return o['n'].get('aborted', 0) > 0 and not n['n'].get('aborted', 0)


def proof_of(expects, name, fn, rule, value):
    """the expectations that test a change a proven line accepts, None when
    one is missing: a proven line is a change proven right (the old text was
    readable only because it was wrong, or showed a path the code never
    runs), never a regression left to fix - and it holds only with the
    test that pins the new text. A lost_ rule: for each item lost, a `lacks`
    expectation on the function whose pattern finds the item; a count: an
    expectation on the function that the form is there (has, least:N) or
    bounded (most:N)."""
    base = fn.split('#')[0]
    mine = [e for e in expects if e[1] == name and fnmatch.fnmatchcase(base, e[2])]
    if rule.startswith('lost_'):
        items = value if isinstance(value, list) else []
        # (r6 29) a string as the text prints it too, quoted: the empty
        # string lost is found by `''`, which no stripped line of a def's
        # holds unless it shows that string
        def finds(e, x):
            return e[5].search(x) or (rule == 'lost_strings' and e[5].search("'%s'" % x))
        if not items or any(not any(e[3] == 'lacks' and finds(e, x) for e in mine) for x in items):
            return None
        return mine
    mine = [e for e in mine if e[3] in ('has', 'least', 'most')]
    return mine or None


def dead_path(expects, r):
    """(round 7) a lost_ regression whose every item a `lacks` expectation of
    the function finds: a path the code never runs (or a misread), proven by
    the expectation itself - its comment the proof, the expectation what keeps
    the item out (`expect` fails where a text shows it again). No allow line
    is needed for it: the baselines keep every item shown (best), so a proof
    by an allow line would stay in the allow list forever."""
    return expects is not None and r[2].startswith('lost_') and proof_of(expects, r[0], r[1], r[2], r[4]) is not None


def accepted(expects, r):
    """the regression r (compare_all's, r[5]: an allow line accepts it) is
    accepted: a dead path its expectations prove, or a line that accepts it
    and the expectation that tests the change (proof_of; none given: the line)"""
    if dead_path(expects, r):
        return True
    return bool(r[5]) and (expects is None or proof_of(expects, r[0], r[1], r[2], r[4]) is not None)


def compare(old, new, allow, names=None, expects=None):
    """the regressions [(name, function, rule, old, new, allowed)] and the totals
    (names: selector -> the database's name, sigdb_names; expects: the
    expectations, read_expect - a regression a line of ALLOW accepts stays one
    when no expectation tests it, proof_of; a lost_ one every item of which a
    `lacks` expectation finds is accepted without a line, dead_path)"""
    regs, tot_old, tot_new = compare_all(old, new, allow, names)
    if expects is not None:
        regs = [r[:5] + (accepted(expects, r),) for r in regs]
    return regs, tot_old, tot_new


def compare_all(old, new, allow, names=None):
    """compare, before the proofs are asked for"""
    regs = []
    tot_old, tot_new = collections.Counter(), collections.Counter()
    # (a pattern rule one side didn't measure isn't compared)
    both = measured(old) & measured(new)
    rules = [r for r in ALL_RULES if r[0] not in later_keys() - both]
    for name in sorted(new):
        if name not in old:
            continue
        for fn, m in new[name].items():
            for k, v in m['n'].items():
                tot_new[k] += v
        for fn, m in old[name].items():
            for k, v in m['n'].items():
                tot_old[k] += v
        pr = pairs(old[name], new[name])
        # what NEW shows in a function whose OLD didn't (or that OLD hasn't):
        # moved there, not lost from the text
        was = {fn: old[name][fo] for fo, fn in pr}
        gained = collections.Counter()
        for fn, n in new[name].items():
            o = was.get(fn)
            for key, _ in SETS:
                if key in KINDS:
                    continue
                for x in n['s'].get(key, ()):
                    if o is None or x not in o['s'].get(key, ()):
                        gained[key, x] += 1
        # what each def of NEW shows (a helper's def: `def SafeMath:`, an
        # internal function's), the defs its calls run
        shown, runs = {}, {}
        for fn, n in new[name].items():
            d = shown.setdefault(fn.split('#')[0], {})
            for key, _ in SETS:
                d.setdefault(key, set()).update(n['s'].get(key, ()))
            runs.setdefault(fn.split('#')[0], set()).update(n.get('h', ()))
        # the defs of helpers OLD's functions call: what one holds is its
        # callers' - a message it no longer shows that a function of NEW
        # shows went back to the call sites, even one that showed it already
        helpers = set()
        for m in old[name].values():
            helpers.update(m.get('h', ()))
        in_fns = {key: set() for key, _ in SETS}
        for fn, n in new[name].items():
            if fn.split('#')[0] not in helpers:
                for key, _ in SETS:
                    in_fns[key].update(n['s'].get(key, ()))
        # (r12) the declarations are those of every function's accesses: where
        # one had paths cut and has none now, they are more code's - the second
        # field of a slot that only the paths cut read
        more_shown = any(whole_now(old[name][fo], new[name][fn]) for fo, fn in pr)
        for fo, fn in pr:
            o, n = old[name][fo], new[name][fn]
            for key, _ in SETS:
                # (what the def of a helper it calls shows isn't lost - nor
                # what the ones that one calls do)
                reach, defs = set(), set(n.get('h', ()))
                todo = list(defs)
                while todo:
                    h = todo.pop()
                    reach |= shown.get(h, {}).get(key, set())
                    todo += runs.get(h, set()) - defs
                    defs |= runs.get(h, set())
                if fo.split('#')[0] in helpers and key not in KINDS:
                    reach |= in_fns[key]
                lost = sorted(set(o['s'].get(key, ())) - set(n['s'].get(key, ())) - reach)
                # (r12) a string NEW shows within a longer one isn't lost: the
                # bytes hashed, `'contract.addressrocketVault'`, hold the name
                # a write of its own, which nothing reads, held too
                if key == 'strings':
                    lost = [x for x in lost if not x or not any(x in y for y in n['s'].get(key, ()))]
                # a selector or topic that NEW shows by its name isn't lost
                named = [x for x in set(n['s'].get(key, ())) - set(o['s'].get(key, ())) if not anonymous(x)]
                for x in [x for x in lost if anonymous(x)][:len(named)]:
                    lost.remove(x)
                # (package 18) nor is a name the database gives a selector NEW
                # shows instead - withdrawn: the data passed can't be its
                # params - nor one a call to a precompile had, one for each
                # precompile's call more (no function: its address), the
                # selectors first
                # (r6 29) any selector NEW shows, and the other way: a selector
                # whose name NEW shows - a baseline that is the best of several
                # builds' texts holds both the name and the selector of one
                # function or error (one text showed the one, another the
                # other), and NEW shows one of them (`ROOT4146650865` and
                # `unknown00000000`: the call is there, its name withdrawn)
                if key in ('calls', 'errors') and names is not None:
                    shown_now = set(n['s'].get(key, ()))
                    for x in sorted(shown_now):
                        m = SELECTOR_SHOWN.fullmatch(x)
                        if m and names(int(m.group(1), 16)) in lost:
                            lost.remove(names(int(m.group(1), 16)))
                    for x in list(lost):
                        m = SELECTOR_SHOWN.fullmatch(x)
                        if m and names(int(m.group(1), 16)) in shown_now:
                            lost.remove(x)
                # (r6 29) a cast at the head of revert data - `revert with
                # uint128(caller >> 32) | 0x1de45ad1...` - that a baseline
                # measured before CAST was told apart holds as an error's name
                if key == 'errors':
                    lost = [x for x in lost if not CAST.fullmatch(x)]
                # (r6 46) likewise a log's data a baseline measured as an
                # event's name (`log Bytes(16, 0), mem[...]`: `Bytes`)
                if key == 'events':
                    lost = [x for x in lost if event_name(x)]
                # (r12) the text a slot is the hash of, said where its variable is declared
                if key == 'strings':
                    lost = [x for x in lost if x not in new[name].get('storage', {}).get('s', {}).get('strings', ())]
                if key == 'calls':
                    # (r12) nor is the name a baseline took from the place of a
                    # raw call's function: `call a.mem[_86 + floor32(
                    # ext_code.size(this.address) - 14) len 4]`
                    if o['n'].get('raw_fn', 0):
                        lost = [x for x in lost if not PLACE_NAME.fullmatch(x)]
                    for x in sorted(lost, key=lambda x: not anonymous(x))[
                            :max(0, n['n'].get('pcalls', 0) - o['n'].get('pcalls', 0))]:
                        lost.remove(x)
                for x in list(lost):
                    if gained[key, x] > 0:
                        gained[key, x] -= 1
                        lost.remove(x)
                if lost:
                    regs.append((name, fo, 'lost_' + key, len(o['s'].get(key, ())), lost,
                                 allowed(allow, name, fo, 'lost_' + key, lost)))
            # (a function whose old text had paths cut and whose new one has
            # none: its counts are those of more of it than the old text
            # showed, not compared - what it shows is)
            if whole_now(o, n) or fo == 'storage' and more_shown:
                continue
            for key, slack, rel, _ in rules:
                if key == 'mean_depth' and (
                        max(o['n'].get('lines', 0), n['n'].get('lines', 0)) < MEAN_DEPTH_LINES
                        # (the mean up, the sum not: shallow lines left)
                        or n['n'].get('depth_sum', 0) <= o['n'].get('depth_sum', 0)):
                    continue
                a, b = o['n'].get(key, 0), n['n'].get(key, 0)
                if b <= a + max(slack, rel * a):
                    continue
                if key == 'chars' and b <= a + max(slack, rel * a) + FORM_CHARS * (raw_forms(o['n']) - raw_forms(n['n'])):
                    continue
                # (a member that has a line now is no worse for being of one
                # slot: one more of those with as many lines is; nor is a
                # variable, at a slot none was declared at)
                if key == 'chars' and fo == 'storage' and 'slots' in o['n'] and b - a <= DECLARED_CHARS * (
                        n['n'].get('slots', 0) - o['n']['slots']):
                    continue
                of = DECLARED.get(key)
                if of and (of in o['n'] or key == 'members1') and b - a <= n['n'].get(of, 0) - o['n'].get(of, 0):
                    continue
                # (counted with others: the sum grew too, by more than the
                # tolerance of the rule's own count)
                parts = parts_of(COMBINED.get(key), both)
                if parts and sum(part_count(n['n'], p) for p in parts) <= sum(
                        part_count(o['n'], p) for p in parts) + max(slack, rel * a):
                    continue
                regs.append((name, fo, key, a, b, allowed(allow, name, fo, key, b)))
    return regs, tot_old, tot_new


GOOD = '''def storage:
  owner is address at storage 0

def execute(uint256 _param1): # not payable
  require calldata.size - 4 >=′ 32
  if not stor1[_param1]:
      revert with 'Governor: unknown proposal id'
  idx = 0
  while idx < stor2.length:
      mem[idx + 192] = stor2[idx]
      idx = idx + 32
  call timelock.queueTransaction(address target, uint256 value) with:
       gas gas_remaining
      args owner, _param1
  if not ext_call.success:
      revert with ext_call.return_data[0 len return_data.size]
  log ProposalExecuted(
        uint256 proposalId=_param1)
  return Array(len=stor2.length, data=mem[192 len stor2.length])
'''
BAD = '''def storage:
  owner is address at storage 0

def execute(uint256 _param1): # not payable
  require calldata.size - 4 >=′ 32
  _3 = gas_remaining
  _5 = mem[64]
  if not stor1[_param1]:
      mem[mem[64]] = 0x08c379a000000000000000000000000000000000000000000000000000000000
      revert with memory from mem[64] len _5 - mem[64] + 100
  idx = 0
  while True:
      if idx >= stor2.length:
          break
      mem[idx + 192] = mem[idx + 320]
      idx = idx + 32
  mem[_5 + 36 len 28] = owner >> 32
  call timelock.mem[_5 len 4] with:
       gas gas_remaining
      args Bytes(28, owner >> 32), Bytes(4, uint32(owner)), mem[_5 + 36 len 32]
  if not ext_call.success:
      revert with ext_call.return_data[0 len return_data.size]
  call timelock with:
       gas gas_remaining
      args mem[_5 + 68 len 36]
  log 0x712ae1383f79ac853f8d882153778e0260ef8f03b504e2866e0593e04d2b291f: mem[mem[64] len 32]
  return memory from mem[64] len _5 - mem[64] + 64
'''


def selftest():
    # (the snippets below are pieces of functions: they read variables no line
    # of theirs sets - unset_name's own tests are selftest_unset)
    unset_rule, globals()['unset_names'] = unset_names, lambda name, lines: 0
    good, bad = {'x': measure_text(GOOD)}, {'x': measure_text(BAD)}
    g, b = good['x']['execute'], bad['x']['execute']
    assert g['s'] == {'strings': ['Governor: unknown proposal id'], 'calls': ['queueTransaction'],
                      'events': ['ProposalExecuted'], 'forms': ['Array']}, g['s']
    assert g['n'].get('while') == 1 and 'copy_loops' not in g['n'] and 'raw_revert' not in g['n'], g['n']
    for key, want in (('raw_revert', 1), ('raw_return', 1), ('raw_args', 1), ('raw_fn', 1), ('raw_log', 1),
                      ('ptr_diff2', 2), ('split_args', 1), ('copy_loops', 1), ('while_head', 1),
                      ('unused_gas', 1), ('partial_store', 1), ('mem_writes', 3)):
        assert b['n'].get(key) == want, (key, b['n'].get(key))
    regs, _, _ = compare(good, bad, [])
    rules = {r[2] for r in regs}
    for want in ('lost_strings', 'lost_calls', 'lost_events', 'lost_forms', 'raw_revert', 'raw_fn', 'raw_log',
                 'raw_return', 'raw_args', 'ptr_diff2', 'split_args', 'copy_loops', 'while_head', 'unused_gas',
                 'partial_store'):
        assert want in rules, want
    assert not compare(good, good, [])[0] and not compare(bad, good, [])[0]
    assert all(r[5] for r in compare(good, bad, [('x', '*', '*')])[0])
    # MOST: the most the count may reach (a lost_ rule: the items lost)
    regs = compare(good, bad, parse_allow(['x execute ptr_diff2 2  # 0 -> 2']))[0]
    assert [r[5] for r in regs if r[2] == 'ptr_diff2'] == [True], regs
    regs = compare(good, bad, parse_allow(['x execute ptr_diff2 1']))[0]
    assert [r[5] for r in regs if r[2] == 'ptr_diff2'] == [False], regs
    regs = compare(good, bad, parse_allow(['x execute lost_strings 1', 'x execute lost_calls 0']))[0]
    assert {r[2]: r[5] for r in regs if r[2] in ('lost_strings', 'lost_calls')} == {
        'lost_strings': True, 'lost_calls': False}, regs
    # labels don't hide loops; a copy whose address reads memory twice over is a copy
    m = measure_text('def f(): # not payable\n  loop1: while True:\n      if idx > 3:\n          break\n'
                     '      mem[idx + 192] = mem[mem[mem[64] + 32] + idx]\n      idx = idx + 32\n')['f']['n']
    assert m.get('while') == 1 and m.get('while_head') == 1 and m.get('copy_loops') == 1, m
    # (r12) a string of 28 characters is no store of what follows a selector (c00966)
    for value, want in (("'SignalReduceLentImpactAmount'", None), ('owner >> 32', 1)):
        m = measure_text('def f(): # not payable\n  mem[_90 + 2500 len 28] = %s\n' % value)['f']['n']
        assert m.get('partial_store') == want, (value, m)
    # (r9) a loop that checks what it copies is no copy left as a loop
    for check, want in (('require not mem[idx + 4 len 28]', None), ('if mem[idx]:\n          revert with 0', None),
                        ('x = mem[idx] + 1', 1)):
        m = measure_text('def f(): # not payable\n  while idx < 3:\n      %s\n      mem[s] = mem[idx]\n'
                         '      idx = idx + 32\n      s = s + 32\n' % check)['f']['n']
        assert m.get('copy_loops') == want, (check, m)
    # (r12) nor is one that hashes it, stores, calls or logs
    for line, want in (('mem[_6 + 32 * s + 32] = sha3(0xce00, mem[_8 + 64 len 96])', None), ('stor[sha3(0, _1286)] = _1275', None),
                       ('balanceOf[address(_5)] += _6', None), ('stor2.length++', None), ('log Moved(uint256 n): _5', None),
                       ('_1275 = mem[mem[_15 + 32 * s + 32] + 64]', 1), ('t = t + 32', 1), ('var12 = var12 + 32', 1),
                       ('mem[u + 32] = uint96(mem[_1587 + 32])', 1)):
        m = measure_text('def f(): # not payable\n  while s < _639:\n      mem[_8 + 32 * s + 96] = mem[_672 + 32 * s + 32]\n      %s\n'
                         '      s = s + 1\n' % line)['f']['n']
        assert m.get('copy_loops') == want, (line, m)
    # (r12) nor is an encoder's copy of each element, as long as the element says
    for copied, want in (('mem[w + 32 len _7] = mem[_6 + 32 len _7]', None), ('mem[mem[64] + w len _7] = mem[_6 len _7]', None),
                         ('mem[w + 32 len 20] = mem[s + 12 len 20]', 1), ('mem[mem[_5 len 32] + w] = mem[s]', 1)):
        m = measure_text('def f(): # not payable\n  while idx < 3:\n      %s\n      w = w + 32\n      idx = idx + 1\n' % copied)['f']['n']
        assert m.get('copy_loops') == want, (copied, m)
    # (r12) nor one at a place the loop doesn't move, the scratch behind an array
    # (c00126); at one it sets, each time
    for copied, want in (('mem[32 * _ids.length + 160] = mem[32 * idx + 160]', None), ('mem[_4 + 160] = mem[32 * idx + 160]', None),
                         ('mem[32 * idx + 160] = mem[_4]', 1), ('mem[_5 + 160] = mem[32 * idx + 160]', 1), ('mem[mem[64] + 4] = mem[32 * idx + 160]', 1)):
        m = measure_text('def f(): # not payable\n  _4 = 7\n  while idx < 3:\n      _5 = 32 * idx\n      %s\n      idx = idx + 1\n      continue\n' % copied)['f']['n']
        assert m.get('copy_loops') == want, (copied, m)
    # (r12) nor one on the way out of a loop, a search's answer (c00491): it is made
    # once; before a test that may leave, it is made each time - where the body ends
    # by leaving too, past a line that went round
    found = 'def f(): # not payable\n  while s < 9:\n      %s\n      if mem[s] == _param1:\n          %s\n          %s\n      %s\n      %s\n'
    copied, on = 'mem[_1] = mem[s + 32]', ('s = s + 1', 'continue')
    for lines, want in ((('_1 = s', copied, 'return memory') + on, None), (('_1 = s', copied, 'break') + on, None), (('_1 = s', copied, '_3 = s') + on, 1),
                        ((copied, '_1 = s', 'return memory') + on, 1), ((copied, 's = s + 1', 'continue', '_1 = 0', 'break'), 1),
                        (('_1 = s', copied, 'continue', '_1 = 0', 'break'), 1), (('_1 = s', 's = s + 1', 'continue', copied, 'break'), None)):
        m = measure_text(found % lines)['f']['n']
        assert m.get('copy_loops') == want, (lines, m)
    # (r12) a word written at a constant place in it (hashed there) is no copy the loop makes
    m = measure_text('def f(): # not payable\n  while idx < 3:\n      mem[0] = mem[_5 + 32]\n      stor3[mem[0]] = idx\n'
                     '      idx = idx + 1\n')['f']['n']
    assert m.get('while') == 1 and 'copy_loops' not in m, m
    # (r10) a word of memory named for the one read of the line after
    for body, want in (
            ('_70 = mem[32 * _20 + 352]\n  mem[32 * _20 + 352] = SafeMath.mul(_70, balances[_20]) / 10**18', 1),
            ('_71 = mem[32 * i + 800]\n  _80 = mem[32 * i + 544]\n  mem[1792] = SafeMath.div(SafeMath.sub(_71, x), _80)', 2),
            ('_49 = mem[_27 + 256]\n  if call.value < SafeMath.add(ext_call.return_data[0], _49):\n      revert', 1),
            ('_109 = mem[32 * i + 416]\n  balances[i] = SafeMath.add(_109, _59)', 1),
            ('_5 = mem[q]\n  require _5 < 9', 1),
            # read twice, or by another line too; a line between them
            ('_92 = mem[32 * _28 + 800]\n  mem[1856] = SafeMath.sub(_92, SafeMath.div(SafeMath.mul(_92, _29), _50))', None),
            ('_33 = mem[1344]\n  mem[2016] = _33\n  mem[384] = _33', None),
            ('_2 = mem[448]\n  mem[896] = 480\n  mem[448] = _2 + 1', None),
            # in a place, in bytes the printer decodes, past an `and`
            ('_5 = mem[q]\n  mem[_5 + 4] = 7', None),
            ('_42 = mem[_38 + idx]\n  mem[_37 + idx] = _42', None),
            ('_42 = mem[_38 + idx]\n  stor5 = _42', 1),
            ('_5 = mem[q]\n  x = mem[_5 + 4]', None),
            ('_5 = mem[q]\n  stor[_5] = 7', None),
            ('_47 = mem[501]\n  _57 = sha3(Bytes(21, 0xff00), _47, 0xe34f)', None),
            ('_28 = mem[1280]\n  return SafeMath.div(_28, 3)', None),
            ('_5 = mem[q]\n  if x and _5 < 9:\n      revert', None),
            # more than a word; a name the place reads set between them
            ('_5 = mem[q len 4]\n  x = _5 + 1', None),
            ('_5 = mem[_6]\n  _6 = mem[0]\n  x = _5 + _6\n  y = _6', None)):
        m = measure_text('def f(): # not payable\n  %s\n' % body)['f']['n']
        assert m.get('word_once') == want, (body, m)
    # (r12) reads at a name that is 96 on one path, a buffer on the other
    arms = '  if not return_data.size:\n      _6 = 96\n  else:\n      mem[64] = ceil32(return_data.size) + 160\n' \
           '      mem[128] = return_data.size\n      _6 = 128\n'
    for body, want in (
            (arms + '  if mem[_6]:\n      require mem[_6] >= 32\n      _9 = mem[_6 + 32]', 3),
            (arms + '  revert with mem[_6 + 32 len mem[_6]]', 1),
            (arms + '  _7 = mem[mem[_6 + 32] + 4]', 1),
            (arms + '  mem[t] = mem[_6 + idx + 32]', 1),
            # both paths' bytes known; the place a line writes; a length; one buffer
            (arms + '  if return_data.size:\n      require ext_call.return_data[0]', None),
            (arms + '  mem[_6 + 32] = 5', None),
            (arms + '  log 0x5: mem[_7 len _6 + 4]', None),
            ('  _6 = 128\n  require mem[_6]', None),
            ('  _6 = 96\n  require mem[_6]', None)):
        m = measure_text('def f(): # not payable\n%s\n' % body)['f']['n']
        assert m.get('empty_place') == want, (body, m)
    # strings anywhere; overloads paired by their types; moved strings not lost
    o = {'x': measure_text("def f(uint256 _a): # not payable\n  return 1\n\n"
                           "def f(address _b): # not payable\n  while True:\n      stop\n\n"
                           "def g(): # not payable\n  revert with 'X'\n")}
    n = {'x': measure_text("def f(address _b): # not payable\n  while True:\n      stop\n\n"
                           "def f(uint256 _a): # not payable\n  return 1\n\n"
                           "def g(): # not payable\n  return SafeMath.mul(1, 2, 'Y')\n\n"
                           "def h(): # not payable\n  revert with 'X'\n")}
    assert n['x']['g']['s'] == {'strings': ['Y']}, n['x']['g']
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    del n['x']['h']
    assert [r[2] for r in compare(o, n, [])[0]] == ['lost_strings']
    # (r12) a string the text still shows within a longer one isn't lost; one
    # it shows nowhere is, and so is the empty string, which is in every one
    o = {'x': measure_text("def f(): # not payable\n  mem[160] = 'rocketVault', Bytes(21, 0)\n"
                           "  static call a.getAddress(bytes32 key) with:\n       args sha3('contract.addressrocketVault')\n")}
    n = {'x': measure_text("def f(): # not payable\n"
                           "  static call a.getAddress(bytes32 key) with:\n       args sha3('contract.addressrocketVault')\n")}
    assert 'rocketVault' in o['x']['f']['s']['strings'], o
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    n = {'x': measure_text("def f(): # not payable\n"
                           "  static call a.getAddress(bytes32 key) with:\n       args sha3('contract.address')\n")}
    assert [r[2] for r in compare(o, n, [])[0]] == ['lost_strings'], compare(o, n, [])[0]
    # a form is a kind, not a thing that moves: the `Array` another function
    # gained is not the one this function lost
    o = {'x': measure_text("def f(): # not payable\n  return Array(len=x, data=mem[128 len x])\n\n"
                           "def g(): # not payable\n  return mem[128 len 64]\n")}
    n = {'x': measure_text("def f(): # not payable\n  return mem[128 len 64]\n\n"
                           "def g(): # not payable\n  return Array(len=y, data=mem[128 len y])\n")}
    assert [(r[1], r[2]) for r in compare(o, n, [])[0] if r[2] == 'lost_forms'] == [('f', 'lost_forms')]
    # an Array in the data of an event whose signature declares static types
    # only is no decoded form (r5 02: Compound's Failure(9, 64, 0) - info 64
    # the place after a head of two words, detail 0 there): its words are no
    # loss; with a dynamic type declared, the Array may be the data's own
    o = {'x': measure_text("def f(): # not payable\n  log Failure(uint256 error, uint256 info, uint256 detail): "
                           "9, Array(len=0, data='')\n")}
    n = {'x': measure_text("def f(): # not payable\n  log Failure(\n        uint256 error=9,\n"
                           "        uint256 info=64,\n        uint256 detail=0)\n")}
    assert 'forms' not in o['x']['f']['s'] and not compare(o, n, [])[0], o['x']['f']
    m = measure_text("def f(): # not payable\n  log Message(uint256 code, bytes data): 9, Array(len=0, data='')\n"
                     "  log Data(bytes32 h): Array(len=0, data='')\n  log Ids(uint256[] ids): 0, Array(len=0, data='')\n")
    assert m['f']['s'].get('forms') == ['Array'] and static_event("log Data(bytes32 h): Array(len=0, data='')"), m
    assert not static_event("log Ids(uint256[] ids): 0, Array(len=0, data='')")
    # a function finished now (its old text had paths cut, the new one none):
    # its counts are those of more of it, not compared; what it shows is
    o = {'x': measure_text("def f(): # not payable\n  if x:\n      ...  # Decompilation aborted, sorry: "
                           "(\"decompilation didn't finish\",)\n  revert with 'A'\n")}
    n = {'x': measure_text("def f(): # not payable\n  if x:\n      revert with mem[128 len 64]\n"
                           "  revert with mem[128 len 32]\n")}
    assert [r[2] for r in compare(o, n, [])[0]] == ['lost_strings'], compare(o, n, [])[0]
    # the allow file pruned: a line no regression needs dropped, a count
    # lowered with its comment, the items lost named again; the rest as it is
    regs = [('x', 'f', 'rounded', 3, 5, True), ('x', 'g', 'lost_errors', 3, ['A', 'B'], True)]
    kept, dropped, lowered = prune_allow(['# why', 'x f rounded 9  # 3 -> 9', 'x h long 4  # 1 -> 4', '',
                                          'x g lost_errors 3  # A, B, C', 'x * lost_*  # any'], regs)
    assert (kept, dropped, lowered) == (['# why', 'x f rounded 5  # 3 -> 5', '', 'x g lost_errors 2  # A, B',
                                         'x * lost_*  # any'], 1, 2), (kept, dropped, lowered)
    # a rotated loop, or one left by labelled jumps, now `while True`: no
    # regression; a loop with a plain test now `while True` whose first
    # statement is that test, or `while True` now rotated or labelled: one
    def loops(*heads):
        t = "def f(): # not payable\n"
        for h in heads:
            if h == 'while True:':   # (the test lost: the loop's first statement)
                h += "\n      if x >= 3:\n          break"
            t += "  %s\n      x = x + 1\n%s" % (h, "      continue loop1\n" if h.startswith('loop1') else '')
        return {'x': measure_text(t)}
    plain, true, rot, lab = (loops(h) for h in ('while x < 3:', 'while True:', 'while _5 + 1 != 3:',
                                                 'loop1: while x < 3:'))
    assert (rot['x']['f']['n'].get('rotated'), lab['x']['f']['n'].get('labels')) == (1, 1), (rot, lab)
    assert not compare(rot, true, [])[0] and not compare(lab, true, [])[0], (compare(rot, true, [])[0],
                                                                             compare(lab, true, [])[0])
    assert [r[2] for r in compare(plain, true, [])[0]] == ['while_head']
    # (r9) the `while True` loops whose first statement is their exit test -
    # `if c: break`, `if c: ..; continue` then `break`, `if c: ..; break`
    # the only way out - each counted; not a loop-and-a-half (lines, then the
    # test: the source's `while (true)`, RRUtils.labelCount's assert first,
    # the TimelockController's emit before `++i < n`), a do-while (cETH's
    # copy, its test at the end), a check that reverts first, an exit whose
    # work isn't the loop's only way out (another break), an if with an else
    def heads(body):
        return measure_function('f', ['def f():', '  while True:'] + ['      ' + b for b in body]).get(
            'n', {}).get('while_head', 0)
    for body, want in ((['if x >= 3:', '    break', 'x = x + 1'], 1),
                       (['if x < 3:', '    x = x + 1', '    continue', 'break'], 1),
                       (['if x >= 3:', '    y = x', '    break', 'x = x + 1'], 1),
                       (['if x >= 3:', '    y = x', '    break', 'if x == y:', '    break', 'x = x + 1'], 0),
                       (['if t >= 3:', '    revert with Panic(1)  # assertion failed',
                         'if mem[t + 224 len 1]:', '    t = t + 1', '    continue', 'break'], 0),
                       (['assert s < mem[_1]', 'mem[_2 + s] = mem[_1 + s]', 'if s + 1 < mem[_1]:',
                         '    s = s + 1', '    continue', 'break'], 0),
                       (['log E(x)', 'if SafeMath.inc(d) >= n:', '    stop', 'd = d + 1'], 0),
                       (['if x >= 3:', '    break', 'else:', '    x = x + 1'], 0),
                       (['if x >= 3:', '    while y:', '        break', '    break', 'x = x + 1'], 1),
                       (['if x >= 3:', '    stop', 'x = x + 1'], 0)):
        assert heads(body) == want, (body, heads(body), want)
    # a break of a loop inside the block leaves that loop, not this one
    assert heads(['if x >= 3:', '    while y:', '        if z:', '            break', '    stop', 'x = x + 1']) == 0
    # (r9) `def storage`: a struct of one slot (or whose slots aren't said)
    # counted, not one of more; a mapping named after a hashed slot alone at
    # its slot counted, not the members of a namespace next to each other
    st = measure_function('storage', [
        'def storage:',
        '  stor9F87 is mapping of uint256 at storage 0x9f87a4216483719c1b95fcb67154cb8d225be5628205d3014abd2d784453661d',
        '  stor79B0 is mapping of struct of 7 slots at storage 0x79b068f9b079c00932ab348c89f00dce3855a0360decf75df1474e5e0fccf900',
        '  stor79B0_79b068f9 is mapping (slot first) of fixed array of struct of 1 slot at storage '
        '0x79b068f9b079c00932ab348c89f00dce3855a0360decf75df1474e5e0fccf901',
        '  stor79B0_79b068f9_4 is uint128 at storage 0x79b068f9b079c00932ab348c89f00dce3855a0360decf75df1474e5e0fccf904',
        '  stor6 is mapping of struct at storage 6',
        '  stor13 is mapping of struct of 3 slots at storage 13',
        '    stor13[key].field_256 is mapping of struct of 1 slot',
        '    stor13[key].field_512 is array of struct of 2 slots',
        '    stor13[key].total is uint128 at field_0',
        '  storA70A_root is mapping of uint256 at storage '
        '0x5161f6cf94df74b42d39d0ff43c42c426cfd5583f693d83fed36178f3de1b028  # sha3(0xa70a07de, Bytes(4, 0x978aab92))'])['n']
    assert (st.get('structs1'), st.get('hashed_lone'), st.get('members1'), st.get('members')) == (2, 1, 1, 3), st
    # (r12) a member's line that wasn't there is no regression; one that says a struct of one slot where it said two is
    none, one, two = ({'x': {'storage': measure_function('storage', [
        'def storage:', '  stor13 is mapping of struct of 3 slots at storage 13'] + ['    stor13[key].field_256 is mapping of ' + t for t in m])}}
                      for m in ([], ['struct of 1 slot'], ['struct of 2 slots']))
    assert not compare(none, one, [])[0] and not compare(one, two, [])[0], compare(none, one, [])[0]
    assert [r[2] for r in compare(two, one, [])[0]] == ['members1'], compare(two, one, [])[0]
    # ... nor is a variable at a slot that had none (raw before); one there is
    h4, h7 = '0x9f87a4216483719c1b95fcb67154cb8d225be5628205d3014abd2d784453661d', '0x79b068f9b079c00932ab348c89f00dce3855a0360decf75df1474e5e0fccf900'
    few, more, other = ({'x': {'storage': measure_function('storage', ['def storage:', '  stor0 is uint256 at storage 0'] + t)}} for t in (
        ['  stor9F87 is struct of 2 slots at storage ' + h4, '  ownerOf is mapping of struct of 2 slots at storage ' + h7],
        ['  stor9F87 is struct of 2 slots at storage ' + h4, '  ownerOf is mapping of struct of 2 slots at storage ' + h7,
         '  stor5 is mapping of struct of 1 slot at storage 5'],
        ['  stor9F87 is struct of 1 slot at storage ' + h4, '  stor79B0 is mapping of struct of 2 slots at storage ' + h7]))
    assert not compare(few, more, [])[0], compare(few, more, [])[0]
    assert sorted(r[2] for r in compare(few, other, [])[0]) == ['hashed_lone', 'structs1'], compare(few, other, [])[0]
    # ... nor the text of a slot's hash that its declaration says, nor the declarations' lines
    owner = '  return address(%s) == caller'
    raw, said, unsaid = ({'x': measure_text(d + 'def isOwner(): # not payable\n' + owner % s + '\n')} for d, s in (
        ('def storage:\n  stor0 is uint256 at storage 0\n\n', "stor[sha3('proxy.owner')]"),
        ('def storage:\n  stor0 is uint256 at storage 0\n  stor44F6 is address at storage 0x44f6e2e8  # sha3(\'proxy.owner\')\n\n', 'stor44F6'),
        ('def storage:\n  stor0 is uint256 at storage 0\n  stor44F6 is address at storage 0x44f6e2e8\n\n', 'stor44F6')))
    assert not compare(raw, said, [])[0], compare(raw, said, [])[0]
    assert [r[2] for r in compare(raw, unsaid, [])[0]] == ['lost_strings'], compare(raw, unsaid, [])[0]
    # (the best of two keeps what is declared, the newest's - an older baseline that didn't count it dropped it -: the
    # newer text is no regression of it, one with as many variables, more of them of one slot, is)
    uncounted = {'x': {'storage': {'n': {k: v for k, v in few['x']['storage']['n'].items() if k not in ('slots', 'members')},
                                   's': few['x']['storage']['s']}}}
    for sets in ([few, more], [uncounted, more]):
        m = best(sets)
        assert m['x']['storage']['n'].get('slots') == 4, m
        assert not compare(m, few if sets[0] is few else uncounted, [])[0], compare(m, few, [])[0]
        assert 'structs1' in [r[2] for r in compare(m, {'x': {'storage': measure_function('storage', [
            'def storage:'] + ['  stor%d is mapping of struct of 1 slot at storage %d' % (i, i) for i in range(4)])}}, [])[0]]
    assert not compare(best([few, more]), more, [])[0], compare(best([few, more]), more, [])[0]
    assert best([more, uncounted])['x']['storage']['n'].get('slots') == 4
    m = best([none, one])
    assert m['x']['storage']['n'].get('members') == 1 and not compare(m, one, [])[0], m
    m = best([two, one])
    assert [r[2] for r in compare(m, one, [])[0]] == ['members1'], compare(m, one, [])[0]
    wide = {'x': {'storage': measure_function('storage', ['def storage:'] + ['  stor%d is mapping of mapping of struct of 12 slots at storage %d' % (i, i)
                                                                              for i in range(60)])}}
    assert not compare(few, wide, [])[0], compare(few, wide, [])[0]
    assert not compare(best([few, wide]), wide, [])[0], compare(best([few, wide]), wide, [])[0]
    # a line that is long for the names of what it reads is none; one that is long without them is
    def long_line(name, member, pad):
        read = '%s[poolId][currentEpoch - 1].%s' % (name, member)
        return measure_text('def storage:\n  %s is mapping of mapping of struct of 3 slots at storage 21\n%s\ndef f(): # not payable\n  return %s\n' % (
            name, '' if member.startswith('field_') else '    %s[key][key].%s is uint64 at field_64\n' % (name, member), ' + '.join([read] * 5 + ['1' * pad])))
    for name, member in (('stor21', 'field_64'), ('poolStatsByEpoch', 'field_64'), ('poolStatsByEpoch', 'feesCollectedByPool')):
        assert (long_line(name, member, 1)['f']['n'].get('long'), long_line(name, member, 60)['f']['n'].get('long')) == (None, 1), (name, member)
    assert not compare({'x': long_line('stor21', 'field_64', 1)}, {'x': long_line('poolStatsByEpoch', 'feesCollectedByPool', 1)}, [])[0]
    # (a mapping whose name is its member's now)
    other['x']['storage'] = measure_function('storage', [
        'def storage:', '  stor79B0 is mapping of struct of 2 slots at storage ' + h7, '    stor79B0[key].ownerOf is address at field_256'])
    assert not other['x']['storage']['n'].get('hashed_lone'), other
    # (an old baseline's `structs`, `hashed_decl` or `while_true` - keys no
    # rule has - compared with nothing)
    old_keys = {'x': {'storage': {'n': {'structs': 0, 'hashed_decl': 0}, 's': {}},
                      'f': {'n': {'while_true': 0}, 's': {}}}}
    new_keys = {'x': {'storage': {'n': {'structs': 3, 'hashed_decl': 2, 'structs1': 1}, 's': {}},
                      'f': {'n': {'while_true': 2}, 's': {}}}}
    assert not compare(Measures(old_keys, measured=()), Measures(new_keys), [])[0]
    assert [r[2] for r in compare(true, rot, [])[0]] == ['rotated'], compare(true, rot, [])[0]
    assert [r[2] for r in compare(true, lab, [])[0]] == ['labels'], compare(true, lab, [])[0]
    # (the best of a rotated text and a `while True` one: either is no regression against it)
    for a, b in ((rot, true), (true, rot)):
        assert not compare(best([a, b]), true, [])[0], compare(best([a, b]), true, [])[0]
    # a raw revert become an Error is no regression; a decoded one become an Error is
    raw, err, dec = ({'x': {'f': measure_function('f', ['def f():', '  revert with ' + r])}}
                     for r in ('memory from mem[64] len 100', "Error(32, 3, 'abc', mem[_5 + 100 len 29])", "'abc'"))
    assert not compare(raw, err, [])[0] and [r[2] for r in compare(dec, err, [])[0]] == ['raw_error']

    # the mean nesting from 30 lines on either side, the old side's real value
    # (26 lines at 0.61 -> 33 at 0.69: within the slack, not 0 -> 0.69)
    def nest(n_lines, deep):
        return ['def f():'] + ['      x = 1'] * deep + ['  y = 2'] * (n_lines - 1 - deep)
    o, n = ({'x': {'f': measure_function('f', nest(k, d))}} for k, d in ((26, 16), (33, 23)))
    assert (o['x']['f']['n'].get('mean_depth'), n['x']['f']['n'].get('mean_depth')) == (61, 69)
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    o, n = ({'x': {'f': measure_function('f', nest(40, d))}} for d in (0, 39))
    assert [r[2] for r in compare(o, n, [])[0]] == ['mean_depth'], compare(o, n, [])[0]
    # the mean up because shallow lines left (60 raw writes decoded away),
    # the nested lines the same: the summed nesting didn't grow, no regression;
    # one nested line more, and it is one
    def shallow(top, deep):
        return ['def f():'] + ['  mem[x] = 1'] * top + ['  if a:', '      if b:'] + ['          y = 2'] * deep
    o, n, m = ({'x': {'f': measure_function('f', shallow(t, d))}} for t, d in ((80, 20), (20, 20), (20, 21)))
    assert (o['x']['f']['n']['mean_depth'], n['x']['f']['n']['mean_depth']) == (39, 95)
    assert not [r for r in compare(o, n, [])[0] if r[2] == 'mean_depth'], compare(o, n, [])[0]
    assert [r[2] for r in compare(o, m, [])[0] if r[2] == 'mean_depth'] == ['mean_depth'], compare(o, m, [])[0]
    # the best of two texts keeps the mean and the sum of one text: either
    # text compared with it is no regression
    assert best([o, n])['x']['f']['n']['depth_sum'] == best([n, o])['x']['f']['n']['depth_sum'] == 41
    assert not [r for r in compare(best([o, n]), n, [])[0] + compare(best([n, o]), o, [])[0] if r[2] == 'mean_depth']
    # a long line more where the raw memory forms fell by as many (the call's
    # arguments decoded, and long) is no regression; one more with none gone is
    def longer(raw, ls):
        return {'x': {'f': measure_function('f', ['def f():'] + raw + ['  x = %d' % (2 ** 800)] * ls)}}
    old, dec, same = longer(['  call a with:', '      args mem[_5 len 68]'] * 3, 0), \
        longer(['  call a with:', '      args 1, 2'], 3), longer(['  call a with:', '      args 1, 2'] * 3, 3)
    assert old['x']['f']['n'].get('raw_args') == 3 and dec['x']['f']['n'].get('long') == 3, (old, dec)
    assert not compare(old, dec, [])[0], compare(old, dec, [])[0]
    assert [r[2] for r in compare(longer([], 0), same, [])[0] if r[2] == 'long'] == ['long']
    # (r6 34) a GAS read the raw revert's buffer held, printed in the decoded
    # revert that reads it (c00601's 0x2882569d), is no inline_gas regression;
    # a read printed inline where no raw form went is one
    def gas_text(lines):
        return {'x': {'f': measure_function('f', ['def f():', '  _273 = gas_remaining', '  if _273 <= 0:'] + lines +
                                                 ['  stop'])}}
    raw_gas = gas_text(['      _274 = gas_remaining', '      mem[mem[64]] = 0x2882569d' + '0' * 56,
                        '      mem[mem[64] + 4] = _274 << 224', '      revert with memory', '        from mem[64]',
                        '         len 36'])
    dec_gas = gas_text(['      revert with 0x2882569d, gas_remaining << 224'])
    var_gas = gas_text(['      _274 = gas_remaining', '      revert with 0x2882569d, _274 << 224'])
    assert raw_gas['x']['f']['n'].get('raw_revert') == 1 and not raw_gas['x']['f']['n'].get('inline_gas'), raw_gas
    assert dec_gas['x']['f']['n'].get('inline_gas') == 1 and not dec_gas['x']['f']['n'].get('raw_revert'), dec_gas
    assert not compare(raw_gas, dec_gas, [])[0], compare(raw_gas, dec_gas, [])[0]
    assert [r[2] for r in compare(var_gas, dec_gas, [])[0]] == ['inline_gas'], compare(var_gas, dec_gas, [])[0]
    # (r6 37) a call's raw data printed as its args, `args mem[p len q - p']`,
    # now 4 bytes long and printed as its function, `a.mem[_75 len 4]`, is no
    # raw_fn regression (one raw call); a raw function more where no raw
    # args went is one; the best of the two texts keeps one text's sum
    def call_text(lines):
        return {'x': {'f': measure_function('f', ['def f():'] + lines + ['  stop'])}}
    args_call = call_text(['  static call a with:', '         gas gas_remaining', '        args mem[_61 len _9 - _8]'])
    fn_call = call_text(['  static call a.mem[_75 len 4] with:', '         gas gas_remaining'])
    both = call_text(['  static call a.mem[_75 len 4] with:', '         gas gas_remaining', '  static call a with:',
                      '         gas gas_remaining', '        args mem[_61 len _9 - _8]'])
    assert args_call['x']['f']['n'].get('raw_args') == 1 and not args_call['x']['f']['n'].get('raw_fn'), args_call
    assert fn_call['x']['f']['n'].get('raw_fn') == 1 and not fn_call['x']['f']['n'].get('raw_args'), fn_call
    assert not compare(args_call, fn_call, [])[0], compare(args_call, fn_call, [])[0]
    assert [r[2] for r in compare(args_call, both, [])[0]] == ['raw_fn'], compare(args_call, both, [])[0]
    assert not compare(best([args_call, fn_call]), fn_call, [])[0], best([args_call, fn_call])
    # (r8) the raw call printed with what is known of its buffer - its
    # function still a memory slice, raw memory among its arguments - is one
    # raw call, counted once: no regression where the old text printed the
    # buffer whole; a raw call more is one
    cut_call = call_text(['  static call a.mem[_75 len 4] with:', '         gas gas_remaining',
                          '        args mem[_75 + 4], _9, mem[_75 + 68 len 192 * _9 - 192], 1'])
    assert cut_call['x']['f']['n'].get('raw_fn') == 1 and not cut_call['x']['f']['n'].get('raw_args'), cut_call
    assert not compare(args_call, cut_call, [])[0], compare(args_call, cut_call, [])[0]
    two_calls = call_text(['  static call a.mem[_75 len 4] with:', '         gas gas_remaining',
                           '        args mem[_75 + 4], 1', '  static call a with:', '         gas gas_remaining',
                           '        args mem[_61 len _9 - _8]'])
    assert (two_calls['x']['f']['n'].get('raw_fn'), two_calls['x']['f']['n'].get('raw_args')) == (1, 1), two_calls
    assert [r[2] for r in compare(args_call, two_calls, [])[0]] == ['raw_fn'], compare(args_call, two_calls, [])[0]
    # (r6 50) a hash of raw memory whose data is now read as its parts, the
    # free pointer difference its raw length held printed in a part's length:
    # no ptr_diff2 regression (one hash); a difference more where no raw hash
    # went is one
    def hash_text(lines):
        return {'x': {'f': measure_function('f', ['def f():'] + lines + ['  stop'])}}
    raw_hash = hash_text(['  _60 = sha3(mem[_23 + 32 len -_23 + u - 32])'])
    hash_parts = hash_text(['  _60 = sha3(128, 32 * _5 + 160, mem[_23 + 192 len 32 * _6 - _23 + t - 160])'])
    assert raw_hash['x']['f']['n'].get('raw_stor') == 1 and not raw_hash['x']['f']['n'].get('ptr_diff2'), raw_hash
    assert hash_parts['x']['f']['n'].get('ptr_diff2') == 1 and not hash_parts['x']['f']['n'].get('raw_stor'), hash_parts
    assert not compare(raw_hash, hash_parts, [])[0], compare(raw_hash, hash_parts, [])[0]
    # (r12: nor a long line, the hash's parts where it had raw memory)
    long_parts = hash_text(['  _60 = sha3(128, 32 * _5 + 160, %s, mem[_23 + 192 len 32 * _6])' % ', '.join('stor7[%d].field_512' % k for k in range(14))])
    more_long = hash_text(['  _60 = sha3(128, 32 * _5 + 160, %s)' % ', '.join('stor7[%d].field_512' % k for k in range(14))] * 4)
    assert long_parts['x']['f']['n'].get('long') == 1 and not long_parts['x']['f']['n'].get('raw_stor'), long_parts
    assert not compare(raw_hash, long_parts, [])[0], compare(raw_hash, long_parts, [])[0]
    assert 'long' in [r[2] for r in compare(raw_hash, more_long, [])[0]], compare(raw_hash, more_long, [])[0]
    both_hashes = hash_text(['  _60 = sha3(mem[_23 + 32 len -_23 + u - 32])',
                             '  _61 = sha3(128, 32 * _5 + 160, mem[_23 + 192 len 32 * _6 - _23 + t - 160])'])
    assert [r[2] for r in compare(raw_hash, both_hashes, [])[0]] == ['ptr_diff2'], compare(raw_hash, both_hashes, [])[0]
    # (r10) a key hashed from a scratch word a name held, now the hash of the
    # word the scratch held: a hash of raw memory more for a reference to raw
    # memory fewer - no regression; a hash of raw memory more with as many
    # references or more is one
    named_key = hash_text(['  mem[32] = 0', '  _5 = mem[0]', '  if transient[sha3(_5, 0)] > transient[_9]:',
                           '      mem[64] = transient[sha3(_5, 0)]'])
    word_key = hash_text(['  _2 = sha3(mem[_186 + 32 * s + 32], 0)', '  if transient[_2] > transient[_9]:',
                          '      mem[64] = transient[_2]'])
    assert not named_key['x']['f']['n'].get('raw_stor') and word_key['x']['f']['n'].get('raw_stor') == 1, word_key
    assert not compare(named_key, word_key, [])[0], compare(named_key, word_key, [])[0]
    raw_key = hash_text(['  mem[32] = 0', '  _5 = mem[0]', '  if transient[sha3(mem[0], 0)] > transient[_9]:',
                         '      mem[64] = transient[sha3(mem[0], 0)]'])
    assert [r[2] for r in compare(named_key, raw_key, [])[0]] == ['raw_stor'], compare(named_key, raw_key, [])[0]
    m = best([named_key, word_key])
    assert not compare(m, word_key, [])[0] and not compare(m, named_key, [])[0], m
    # (with a pointer difference in both: the baseline keeps a count a text has)
    diff = ['  mem[0] = _7 - mem[64]']
    m = best([hash_text(diff + ['  mem[32] = 0', '  _5 = mem[0]', '  mem[64] = transient[sha3(_5, 0)]']),
              hash_text(diff + ['  mem[64] = transient[sha3(mem[_186 + 32 * s + 32], 0)]'])])
    assert m['x']['f']['n'].get('ptr_diff2') == 1, m
    assert not compare(m, hash_text(diff + ['  mem[64] = transient[sha3(mem[_186 + 32 * s + 32], 0)]']), [])[0], m
    assert 'raw_stor' in [r[2] for r in compare(m, raw_key, [])[0]], compare(m, raw_key, [])[0]
    # (r11) an argument of raw memory a name held - for the call and for a
    # write of the call's buffer - read in the call's line once the write is
    # dead: an args line of raw memory more for references fewer, no
    # regression; one more with as many references or more is one
    named_arg = call_text(['  _115 = mem[_226 + 36]', '  mem[_226 + 164 len 68] = Bytes(4, 0xa9059cbb), _115, _223',
                           '  call a.transfer(address to, uint256 tokens) with:', '       gas gas_remaining',
                           '      args _115, _223'])
    word_arg = call_text(['  call a.transfer(address to, uint256 tokens) with:', '       gas gas_remaining',
                          '      args mem[_107 + 36], _223'])
    assert not named_arg['x']['f']['n'].get('raw_args') and word_arg['x']['f']['n'].get('raw_args') == 1, word_arg
    assert (named_arg['x']['f']['n'].get('mem_refs'), word_arg['x']['f']['n'].get('mem_refs')) == (2, 1), named_arg
    assert not compare(named_arg, word_arg, [])[0], compare(named_arg, word_arg, [])[0]
    raw_arg = call_text(['  _115 = mem[_226 + 36]', '  mem[_226 + 164 len 68] = Bytes(4, 0xa9059cbb), _115, _223',
                         '  call a.transfer(address to, uint256 tokens) with:', '       gas gas_remaining',
                         '      args _115, mem[_226 + 68]'])
    assert [r[2] for r in compare(named_arg, raw_arg, [])[0]] == ['raw_args'], compare(named_arg, raw_arg, [])[0]
    m = best([named_arg, word_arg])
    assert not compare(m, word_arg, [])[0] and not compare(m, named_arg, [])[0], m
    two_args = call_text(2 * ['  call a.transfer(address to, uint256 tokens) with:', '       gas gas_remaining',
                              '      args mem[_107 + 36], _223'])
    assert [r[2] for r in compare(m, two_args, [])[0]] == ['raw_args'], compare(m, two_args, [])[0]
    # (r12) the same for the data of an event
    named_log = hash_text(['  _24 = mem[_514 + 128]', '  mem[_514 + 320] = uint128(_24)',
                           '  log Accrued(address user, uint256 shares): uint128(_24), indexed caller'])
    word_log = hash_text(['  log Accrued(address user, uint256 shares): uint128(mem[_514 + 144 len 16]), indexed caller'])
    assert not named_log['x']['f']['n'].get('raw_log') and word_log['x']['f']['n'].get('raw_log') == 1, word_log
    assert not compare(named_log, word_log, [])[0], compare(named_log, word_log, [])[0]
    raw_log = hash_text(['  _24 = mem[_514 + 128]', '  mem[_514 + 320] = uint128(_24)',
                         '  log Accrued(address user, uint256 shares): uint128(_24), indexed mem[_514 + 272]'])
    assert [r[2] for r in compare(named_log, raw_log, [])[0]] == ['raw_log'], compare(named_log, raw_log, [])[0]
    m = best([named_log, word_log])
    assert not compare(m, word_log, [])[0] and not compare(m, named_log, [])[0], m
    # (r12) a difference of sums of lengths is no pointers' - a call's data
    # decoded, where one line printed all of it as memory -; one of a name read
    # from memory, or set in a loop, is
    whole = hash_text(['  _17 = ceil32(cd[_param1 + 4]) + 32 * _9 + 644', '  _19 = ceil32(cd[_param1 + 4]) + 32 * _9', '  _9 = cd[36]',
                       '  delegate a.unknownfc21976b(?) with:', '       gas gas_remaining', '      args mem[224 len _17 - 192]'])
    parts = hash_text(['  _17 = ceil32(cd[_param1 + 4]) + 32 * _9 + 644', '  _19 = ceil32(cd[_param1 + 4]) + 32 * _9', '  _9 = cd[36]',
                       '  delegate a.unknownfc21976b(?) with:', '       gas gas_remaining', '      args 160, 7, mem[_19 + 644 len _17 - _19 - 644]'])
    assert not parts['x']['f']['n'].get('ptr_diff2') and not compare(whole, parts, [])[0], compare(whole, parts, [])[0]
    for line in ('_9 = mem[128]', '_9 = s + 32', '_9 = _9 + 1'):
        p = hash_text(['  _17 = ceil32(cd[_param1 + 4]) + 32 * _9 + 644', '  _19 = ceil32(cd[_param1 + 4]) + 32 * _9', '  ' + line,
                       '  return mem[_19 + 644 len _17 - _19 - 644]'])
        assert p['x']['f']['n'].get('ptr_diff2') == 1, (line, p)
    # - and a function read in the place of a call's data isn't the one it calls
    slice_fn = hash_text(['  call address(_10).mem[_4 + floor32(ext_code.size(this.address) - 14) + 32 len 4] with:', '       gas gas_remaining'])
    named_fn = hash_text(['  call mem[_4 + 44 len 20].acceptOwnership() with:', '       gas gas_remaining'])
    assert not slice_fn['x']['f']['s'].get('calls') and named_fn['x']['f']['s'].get('calls'), (slice_fn, named_fn)
    assert not compare(slice_fn, named_fn, [])[0], compare(slice_fn, named_fn, [])[0]
    # (r12) and for the top bytes of a word: a bytes4 of an event, read in its
    # line once the word is read by nothing else
    named_top = hash_text(['  _592 = mem[_183 + 32]', '  mem[_514 + 320] = _592', '  log Done(bytes4 sig): Mask(32, 224, _592)'])
    word_top = hash_text(['  log Done(bytes4 sig): mem[_183 + 32 len 4] << 224'])
    assert not named_top['x']['f']['n'].get('slice_check3') and word_top['x']['f']['n'].get('slice_check3') == 1, word_top
    assert not compare(named_top, word_top, [])[0], compare(named_top, word_top, [])[0]
    raw_top = hash_text(['  _592 = mem[_183 + 32]', '  mem[_514 + 320] = _592', '  log Done(bytes4 sig): Mask(32, 224, _592)',
                         '  require mem[_183 + 32 len 4] << 224'])
    assert [r[2] for r in compare(named_top, raw_top, [])[0]] == ['slice_check3'], compare(named_top, raw_top, [])[0]
    # (the groups that share raw_args keep a count a text has: the raw call
    # of r6 37, its function or its arguments raw)
    m = best([args_call, fn_call, call_text(['  static call a with:', '         gas gas_remaining',
                                             '        args mem[_107 + 36], _223'])])
    assert all(v >= 0 for v in m['x']['f']['n'].values()), m
    assert not compare(m, fn_call, [])[0], compare(m, fn_call, [])[0]
    # (round 8) a name taken away is not the first of a difference: the
    # lengths off an end a loop moved aren't one read of the free pointer less
    # another (a read the buffer's parts are read with, or apart from)
    for line, want in (('args _13, mem[_13 + _35 + 644 len -_13 - _35 + t - 644]', 0),
                       ('args _3, mem[32 * _3 + _11 + 160 len -32 * _3 - _11 + v - 160]', 0),
                       ('args _3, mem[32 * _3 + _11 + 160 len v - 32 * _3 - _11 - 160]', 0),
                       ('args mem[_11 + 128 len -_11 + v - 128]', 0),
                       ('args mem[_75 + 384 len _64 - _75 - 384]', 1),
                       # (r12) the taken one first, as the names' numbers put them
                       ('args mem[_424 len -_424 + _960]', 1), ('args mem[_971 len _960 - _971]', 1),
                       ('mem[_9 + 32 len -_9 + 32 * _12] = 0', 1), ('args mem[_424 len -_424 + 68]', 0),
                       ('args mem[_75 + 384 len -_13 + _64 - _75 - 384]', 1),
                       ('args mem[_23 + 192 len 32 * _6 - _23 + t - 160]', 1),
                       ('args mem[_23 + 192 len idx * _6 - _23]', 1),
                       ('args mem[_23 + 192 len 32 * (_6 - _23)]', 1),
                       ('args mem[_5 len ceil32(_9) + _7 - _5]', 1),
                       ('mem[_5 + 4] = _7 - mem[64]', 1)):
        got = measure_function('f', ['def f():', '  ' + line, '  stop'])['n'].get('ptr_diff2', 0)
        assert got == want, (line, got)
    # (round 5, package 26) a call's args cut in lines, as the printer does past
    # a long line, are one line: the raw memory in a later line counted, the
    # lines of no more than 240 characters no long line, the form the same
    cut = measure_function('f', ['def f():', '  call a with:', '       gas 1', '      args ' + 'x' * 120 + ',',
                                 '           ' + 'y' * 120 + ',', '           mem[_5 len 4]', '  stop'])
    whole = measure_function('f', ['def f():', '  call a with:', '       gas 1',
                                   '      args ' + 'x' * 120 + ', ' + 'y' * 120 + ', mem[_5 len 4]', '  stop'])
    assert cut['n'].get('raw_args') == 1 and not cut['n'].get('long') and cut['n']['lines'] == 5, cut
    assert whole['n'].get('raw_args') == 1 and whole['n'].get('long') == 1 and whole['n']['lines'] == 5, whole
    assert cut['n']['depth_sum'] == whole['n']['depth_sum'] and cut['n']['chars'] == whole['n']['chars'], (cut, whole)
    # a wrapped statement's lines are no deeper than the statement: a revert's
    # arguments aligned past `revert with`, a raw revert's `from` and `len`
    def wrapped(args):
        return ['def f():', '  if a:', '      if b:', '          revert with 0x12345678, '] + \
               ['                      %s' % x for x in args] + ['  stop']
    o, n = ({'x': {'f': measure_function('f', t)}} for t in (
        ['def f():', '  if a:', '      if b:', '          revert with memory', '            from _1 + 32',
         '             len mem[_1]', '  stop'], wrapped(['0,', 'x * y,', 'z - 1'])))
    assert (o['x']['f']['n']['depth'], n['x']['f']['n']['depth']) == (2, 2), (o, n)
    assert n['x']['f']['n']['depth_sum'] == 1 + 2 * 4, n
    assert not [r for r in compare(o, n, [])[0] if r[2] in ('depth', 'mean_depth')], compare(o, n, [])[0]
    # (a block's lines are not its opener's continuation; a log's arguments are)
    t = measure_function('f', ['def f(): # not payable', '  while a:', '      if b:', '          x = 1',
                               '      log Transfer(', '            address from=x,', '            uint256 value=y)'])
    assert (t['n']['depth'], t['n']['depth_sum'], t['n']['lines']) == (2, 0 + 1 + 2 + 3 * 1, 7), t
    # a message now in the def of a helper the function calls isn't lost
    lib = ("def SafeMath:\n  def add(a, b):\n      if a + b < a:\n          revert with 'addition overflow'\n"
           "      return a + b\n\n")
    o = {'x': measure_text(lib + "def f(): # not payable\n  if x + y < y:\n      revert with 'addition overflow'\n"
                           "  return x + y\n")}
    n = {'x': measure_text(lib + "def f(): # not payable\n  return SafeMath.add(x, y)\n")}
    assert n['x']['f'].get('h') == ['SafeMath'] and not compare(o, n, [])[0], compare(o, n, [])[0]
    n = {'x': measure_text(lib + "def f(): # not payable\n  return x + y\n")}
    assert [r[2] for r in compare(o, n, [])[0]] == ['lost_strings'], compare(o, n, [])[0]
    # (round 12) an internal function printed as a def of its own is one: what
    # it shows, and what the ones it calls show, its callers do; one no call
    # of the function runs doesn't
    o = {'x': measure_text("def f(): # not payable\n  if a:\n      revert with 'A'\n  if b:\n      revert with 'B'\n  stop\n\n"
                           "def g(): # not payable\n  if b:\n      revert with 'B'\n  stop\n")}
    n = {'x': measure_text("def f(): # not payable\n  internal_0x10(x)\n  stop\n\n"
                           "def g(): # not payable\n  _1 = internal_0x2a(x)\n  stop\n\n"
                           "def internal_0x10(_param1):\n  if a:\n      revert with 'A'\n  _2 = internal_0x2a(b)\n  return\n\n"
                           "def internal_0x2a(_param1):\n  if _param1:\n      revert with 'B'\n  return 1\n")}
    assert n['x']['f'].get('h') == ['internal_0x10'] and not compare(o, n, [])[0], compare(o, n, [])[0]
    n['x']['f']['h'] = ['internal_0x2a']
    n['x']['z'] = n['x'].pop('internal_0x10')
    n['x']['z']['s'] = {}
    assert [(r[1], r[2], r[4]) for r in compare(o, n, [])[0]] == [('f', 'lost_strings', ['A'])], compare(o, n, [])[0]
    # and back: a message a helper's def no longer shows, shown again where it's
    # called - in a function that showed it already - isn't lost; gone from
    # the text, it is
    lib2 = "def SafeMath:\n  def sub(a, b):\n      if b > a:\n          revert with 'sub'\n      return a - b\n\n"
    f = "def f(): # not payable\n  if x + y < y:\n      revert with 'addition overflow'\n"
    o = {'x': measure_text(lib + lib2.replace('def SafeMath:\n', '') + f + "  return SafeMath.add(x, y)"
                           " + SafeMath.sub(x, y)\n")}
    n = {'x': measure_text(lib2 + f + "  if x + z < z:\n      revert with 'addition overflow'\n"
                           "  return x + z + SafeMath.sub(x, y)\n")}
    assert o['x']['SafeMath']['s']['strings'] == ['addition overflow', 'sub'], o['x']['SafeMath']
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    n = {'x': measure_text(lib2 + "def f(): # not payable\n  return x + y + SafeMath.sub(x, y)\n")}
    assert [(r[1], r[2]) for r in compare(o, n, [])[0]] == [('SafeMath', 'lost_strings'),
                                                             ('f', 'lost_strings')], compare(o, n, [])[0]
    # the best of several texts: each count its least, the items of all
    a = {'x': {'f': measure_function('f', ['def f():', "  revert with 'a'"] + ['  ' + 'x' * 250] * 3)}}
    b = {'x': {'f': measure_function('f', ['def f():', "  revert with 'b'"] + ['  ' + 'x' * 250] * 5)}}
    m = best([a, b])['x']['f']
    assert m['n']['long'] == 3 and m['s']['strings'] == ['a', 'b'], m
    assert sorted(r[2] for r in compare(best([a, b]), b, [])[0]) == ['long', 'lost_strings']
    assert not compare(best([a, b]), best([a, b]), [])[0]
    # (a raw revert in one, an Error with its message in the next: one revert, the message gained)
    raw1, err1 = ({'x': {'f': measure_function('f', ['def f():', '  revert with ' + x])}}
                  for x in ('memory from mem[64] len 100', "Error(32, 3, 'abc', mem[_5 + 100 len 29])"))
    assert not compare(best([raw1, err1]), err1, [])[0], compare(best([raw1, err1]), err1, [])[0]
    assert sorted(r[2] for r in compare(best([err1, raw1]), raw1, [])[0]) == ['lost_strings', 'raw_revert']
    # (r12) a name left with one read, the word's other read being decoded
    o, n = ({'x': {'f': measure_function('f', ['def f():', '  mem[_1 + 64] = %s' % x, '  _3 = mem[_1 + 32]', '  require _3', '  return %s' % y])}}
            for x, y in (('mem[_2]', '_3'), ('cd[4]', '1')))
    assert not o['x']['f']['n'].get('word_once') and n['x']['f']['n'].get('word_once') == 1, (o, n)
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    assert [r[2] for r in compare({'x': {'f': dict(n['x']['f'], n={k: v for k, v in n['x']['f']['n'].items() if k != 'word_once'})}}, n, [])[0]] == ['word_once']
    # (r12) a copy's place moves with the loop
    turn = ['def f():', '  while s < _2:', '      %s = mem[_32 + 32 * s]', '      s = s + 1', '      continue']
    assert measure_function('f', [x.replace('%s', 'mem[_4 + 32 * s]') for x in turn])['n'].get('copy_loops') == 1
    assert not measure_function('f', [x.replace('%s', 'mem[0]') for x in turn])['n'].get('copy_loops')
    # (r12) a call's raw arguments read as what they are: the text longer by
    # them is no regression, nor against the best of the two; as much text
    # more for no raw form fewer is one
    o, n, w = ({'x': {'f': measure_function('f', ['def f():', '  call a.g() with:', '       args ' + x] + y)}} for x, y in (
        ('mem[mem[64] len _7 + 992]', []), (', '.join('cd[%d]' % i for i in range(600)), []),
        ('mem[mem[64] len _7 + 992]', ['  _%d = 1' % i for i in range(600)])))
    assert o['x']['f']['n']['chars'] + 2000 < n['x']['f']['n']['chars'] < o['x']['f']['n']['chars'] + FORM_CHARS + 2000
    assert not [r for r in compare(o, n, [])[0] + compare(best([o, n]), n, [])[0] + compare(best([n, o]), n, [])[0] if r[2] == 'chars']
    assert 'chars' in [r[2] for r in compare(o, w, [])[0]], compare(o, w, [])[0]
    # - nor by a mapping's name and key in each line, where the old text hashed
    # raw memory for the slot
    o, n = ({'x': {'f': measure_function('f', ['def f():', '  _1 = ' + h] + ['  %s = %d' % (s, i) for i in range(90)])}} for h, s in (
        ('sha3(mem[32 * idx + 160 len 16] << 128, 10)', 'stor[_1]'), ('cd[32 * idx + _param2 + 36]', 'stor10[Mask(128, 128, _1)].field_0')))
    assert o['x']['f']['n'].get('raw_stor') == 1 and n['x']['f']['n']['chars'] > 2 * o['x']['f']['n']['chars'], (o, n)
    assert not [r for r in compare(o, n, [])[0] if r[2] == 'chars'], compare(o, n, [])[0]
    # a copy left as a loop that is now the one long write of what it copied
    # is no regression of the long lines nor of the rounded lengths; with the
    # loop as it was, the long line more is one. A raw revert more is one raw
    # revert, not also one of the Errors counted with them.
    loop = ['  idx = 0', '  while idx < n:', '      mem[idx + 192] = mem[idx + 320]', '      idx = idx + 32']
    wide = '  mem[192 len ceil32(n)] = ' + ', '.join('ceil32(cd[%d]) + %d' % (4 + 32 * i, 96 * i) for i in range(12))
    assert len(wide) > LONG and sum(wide.count(t) for t in ROUNDED) >= 4
    o, n, w = ({'x': {'f': measure_function('f', ['def f():'] + t + ['  stop'])}} for t in (
        loop * 3, [wide] * 3, loop * 3 + [wide] * 3))
    assert (o['x']['f']['n'].get('copy_loops'), n['x']['f']['n'].get('long'), n['x']['f']['n'].get('rounded')) == (3, 3, 3)
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    assert {'long', 'rounded'} <= {r[2] for r in compare(o, w, [])[0]}, compare(o, w, [])[0]
    # (the loops back: the copies left as loops, and their references to raw
    # memory - two a loop, `mem[i + 192] = mem[i + 320]`, one a write)
    assert [r[2] for r in compare(n, o, [])[0]] == ['copy_loops', 'mem_refs'], compare(n, o, [])[0]
    # (the best of the two: the least loops, and the text of long writes no
    # regression against it; the text of loops one of copy_loops, and of the
    # references)
    for sets in ([o, n], [n, o]):
        m = best(sets)
        assert 'copy_loops' not in m['x']['f']['n'] and m['x']['f']['n']['long'] == 3, m
        assert not compare(m, n, [])[0], compare(m, n, [])[0]
        assert [r[2] for r in compare(m, o, [])[0]] == ['copy_loops', 'mem_refs'], compare(m, o, [])[0]
    two = {'x': {'f': measure_function('f', ['def f():', '  if a:', '      revert with memory from mem[64] len 100',
                                             '  revert with memory from mem[64] len 68'])}}
    assert [r[2] for r in compare(raw, two, [])[0]] == ['raw_revert'], compare(raw, two, [])[0]
    # (round 8) a line of raw memory that now prints what the memory held is
    # no regression of the long lines; with the raw lines as they were, the
    # long lines more are one, and the raw lines back are one of theirs. A
    # baseline from before the rule compares the long lines alone, as it did,
    # until a set that measured the raw lines is its next.
    pad = ' + '.join('cd[%d]' % (4 + 32 * j) for j in range(22))
    raws = ['  _%d = %s + mem[_3 + %d]' % (i, pad, 32 * i) for i in range(6)]
    held = ['  _%d = %s + cd[_3 + %d] * cd[_4 + 68]' % (i, pad, 32 * i) for i in range(6)]
    assert all(len(r) <= LONG < len(h) for r, h in zip(raws, held)), (len(raws[0]), len(held[0]))
    o, n, w = ({'x': {'f': measure_function('f', ['def f():'] + t + ['  stop'])}} for t in (raws, held, raws + held))
    assert (o['x']['f']['n'].get('mem_refs'), n['x']['f']['n'].get('long'), n['x']['f']['n'].get('mem_refs')) == (6, 6, None)
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    assert [r[2] for r in compare(o, w, [])[0]] == ['long'], compare(o, w, [])[0]
    assert [r[2] for r in compare(n, o, [])[0]] == ['mem_refs'], compare(n, o, [])[0]
    # (round 12) and one of raw accesses of the storage that names them; with
    # the raw ones as they were, the long lines more are one
    pad = ' + '.join('uint112(cd[%d])' % (4 + 32 * j) for j in range(9))
    raws = ['  _%d = %s + uint112(stor[_%d].field_112) + uint112(stor[_%d])' % (i, pad, i + 90, i + 90) for i in range(6)]
    held = ['  _%d = %s + uint112(stor7[_300][_%d].field_112) + uint112(stor7[_300][_%d].field_0)' % (i, pad, i + 90, i + 90)
            for i in range(6)]
    assert all(len(r) <= LONG < len(h) for r, h in zip(raws, held)), (len(raws[0]), len(held[0]))
    slots, named, both = ({'x': {'f': measure_function('f', ['def f():'] + t + ['  stop'])}} for t in (raws, held, raws + held))
    assert (slots['x']['f']['n'].get('slot_vars'), named['x']['f']['n'].get('long'), named['x']['f']['n'].get('slot_vars')) == (12, 6, None)
    assert not compare(slots, named, [])[0], compare(slots, named, [])[0]
    assert [r[2] for r in compare(slots, both, [])[0]] == ['long'], compare(slots, both, [])[0]
    assert [r[2] for r in compare(named, slots, [])[0]] == ['slot_vars'], compare(named, slots, [])[0]
    # (a slot's hash, or its sum, named once for the accesses at it: as many raw
    # ones, no regression either way; one more of them is, of either)
    for at in ('sha3(caller, 5) + %d', '(caller << 96) + %d', '%d'):
        raws = ['  stor[%s] = stor[%s]' % (at % i, at % (i + 9)) for i in range(4)]
        held = ['  _7 = %s' % (at % 0)] + ['  stor[_7 + %d] = stor[_7 + %d]' % (i, i + 9) for i in range(4)]
        texts = [{'x': {'f': measure_function('f', ['def f():'] + t + ['  stop'])}} for t in (raws, held, held + ['  _8 = stor[_7 + 20]'])]
        assert [t['x']['f']['n'].get('slot_vars') for t in texts] == [None, 8, 9], texts
        for sets in (texts[:1], texts[1:2], texts[:2], texts[1::-1]):
            least = best(sets)
            assert sum(part_count(least['x']['f']['n'], p) for p in RAW_SLOTS) == 8, least
            got = [[r[2] for r in compare(least, t, [])[0]] for t in texts]
            assert got == [[], [], ['slot_vars']], (sets, got)
    # (the word of a slot of several variables, whole, is no raw access; its
    # bits, the word of another slot are)
    one = '  stor1 is address at storage 1\n'
    uses = '\ndef f(): # not payable\n  _1 = stor[1]\n  if stor[1] == _1 and not uint8(stor[1].field_168) and address(stor[1]) and stor[1] & 255:\n' \
           '      return stor[2]\n'
    for text, want in (('def storage:\n' + one + '  stor1_160 is uint8 at storage 1 offset 160\n' + uses, 4), ('def storage:\n' + one + uses, 6)):
        got = measure_text(text)['f']['n'].get('slot_consts')
        assert got == want, (text, got)
    before = Measures(o, measured=())
    assert [r[2] for r in compare(before, n, [])[0]] == ['long'], compare(before, n, [])[0]
    assert not compare(best([before, Measures(o)]), n, [])[0]
    for sets in ([o, n], [n, o]):
        m = best(sets)
        assert 'mem_refs' not in m['x']['f']['n'] and m['x']['f']['n']['long'] == 6, m
        assert not compare(m, n, [])[0], compare(m, n, [])[0]
        assert [r[2] for r in compare(m, o, [])[0]] == ['mem_refs'], compare(m, o, [])[0]
    # (the best of a set from before the rule and one that measured it: the
    # long lines the least of both, the raw lines those of the one that
    # counted them - the sum no text showed isn't made up)
    m = best([before, Measures(n)])['x']['f']['n']
    assert m.get('long', 0) == 0 and 'mem_refs' not in m, m
    # (every reference of a line counts: a word read three times in a line
    # that is now a variable set to it, read by name - a line more, two
    # references fewer - is no regression; the reads written out again are)
    thrice = {'x': {'f': measure_function('f', ['def f():', '  if mem[_3 + 64] and x != y * mem[_3 + 64] / mem[_3 + 64]:',
                                                '      stop'] * 2)}}
    named = {'x': {'f': measure_function('f', ['def f():', '  _7 = mem[_3 + 64]', '  if _7 and x != y * _7 / _7:',
                                               '      stop'] * 2)}}
    assert (thrice['x']['f']['n']['mem_refs'], named['x']['f']['n']['mem_refs']) == (6, 2), (thrice, named)
    assert not compare(thrice, named, [])[0], compare(thrice, named, [])[0]
    assert [r[2] for r in compare(named, thrice, [])[0]] == ['mem_refs'], compare(named, thrice, [])[0]
    # each pattern rule counts its line and not the other, where it looks
    for p, _ in PATTERNS:
        head = 'def storage:' if p.where == 'storage' else 'def f(): # not payable'
        for line, want in ((p.counts, 1), (p.ignores, 0)):
            lines = [line] if line.startswith('def ') else [head, '  ' + line]
            got = measure_function(lines[0].split()[1].split('(')[0].rstrip(':'), lines)['n'].get(p.key, 0)
            assert got == want, (p.key, line, got)
    # (round 5 w8) the lines that made rules sharper, each on its own: the
    # deep ones a rule must still see, the factored forms it must not take
    # for what it counts
    for key, counts, ignores in (
            ('mul_guard',
             ['if _22 != _22 * (_20 * _21 / 10**18) / (_20 * _21 / 10**18) and _5:', 'require 3 * fee / fee == 3 or not fee',
              'if _17 != 334000 * _17 / 334000:', 'if w + 5 != (3 * w + 15) / 3:', 'if _3 and _4 != _3 * _4 / _3:',
              'if uint24(5 * _7) / _7 != 5 and _7:'],
             ['if min(_4, _2 * _7 / 10**18) == 0:', 'if 10015 * _2 / 10000 == _2:', 'if _1 == stor3 * totalSupply / 10**18:',
              'if x / 8 | (byte(w, _511) % 128 << 7 * w) / 8 == 1:']),
            ('neg_test',
             ['require not -_214 - _1 or _74 > _5 + 3', 'if not -mem[_3 + 32] - (_4 + 2):'],
             ['require not -_214 - _1 + _2 >> 128 or _74 > -_214 - _1 + _2 >> 128', 'if -_1 + _2:']),
            ('lazy_safemath2',
             ['require (10**18 == 10**18 * (a + b * (c / d) - e * (f * (g / h)) / 10**18) / (x * (y / z)) or a == b) and '
              'c * (d - SafeMath.mul(e, f) / 10**18) / 10**18'],
             ['require (10**18 == SafeMath.mul(a, b) / a or c) and d * e']),
            ('xor_select2',
             ['_527 = (SafeMath.sub(10**18, SafeMath.div(10**18 * ((block.basefee - _26) * _25 * _30 / 10**18), m)) > _31)'
              ' * (SafeMath.sub(10**18, SafeMath.div(10**18 * ((block.basefee - _26) * _25 * _30 / 10**18), m)) ^ _31)'],
             ['mem[m] = ((SafeMath.mul2(m, _527 ^ _31) - 1) / 10**18 + 1) * bool(SafeMath.mul2(m, _527 ^ _31))',
              'if (a - b) * c + ((a - b) * c >>\u2032 255) ^ (a - b) * c >>\u2032 255 >= 7:']),
            ('abs_xor', ['if (a - b) * c + ((a - b) * c >>\u2032 255) ^ (a - b) * c >>\u2032 255 >= 7:'],
             ['_1 = (a < b) * (a ^ b)']),
            ('size_min', ['_103 = return_data.size', 'mem[64] = ceil32(min(32, return_data.size)) + 128'],
             ['if return_data.size < 64:', '_103 = min(64, _1)', '_103 = return_data.size - 4']),
            ('slice_check3',
             ['require x == 256 * mem[t len 31]', 'name = 2 * _1 | 256 * mem[ceil32(cd[cd[4] + 4]) + 640 len 31]', 'require mem[t] == mem[t len 16] << 128',
              'require 4294967296 * y == 4294967296 * mem[t + 32 len 28]',
              'stor[_277] = 2 * _381 | 256 * mem[mem[_275 + 224] + 32 len 31]',
              'mem[t] = mem[mem[32 * s + mem[_4 + 32]] len 16] << 128',
              'revert with 0x7a21bdf4, mem[mem[32 * idx + 224] + 32 len 4] << 224',
              'if mem[_5 + mem[cd[_param1 + cd[4]] + 32] len 4] << 224 != x:'],
             ['_1 = block.timestamp - 2 * mem[_17 + 528 len 16]', '_1 = _35 * mem[_17 + 560 len 16]',
              '_1 = 10**18 * mem[_17 + 560 len 16]'])):
        for lines, want in ((counts, 1), (ignores, 0)):
            for line in lines:
                got = measure_function('f', ['def f(): # not payable', '  ' + line])['n'].get(key, 0)
                assert got == want, (key, line, got)
    assert len(PATTERN_KEYS) == len(PATTERN_RULES) and not PATTERN_KEYS & {r[0] for r in RULES + STRUCT_RULES}, \
        'a key twice'
    selftest_cut()
    selftest_stale()
    selftest_results()
    selftest_memory()
    selftest_patterns()
    selftest_expect()
    selftest_cache()
    selftest_names()
    selftest_places()
    globals()['unset_names'] = unset_rule
    selftest_unset()
    selftest_proven()
    selftest_best_groups()
    print('readability selftest: ok')
    return 0


def selftest_names():
    """(package 18) a name the database gives a selector that a text now
    shows instead - the data passed can't be its params - isn't lost; nor is
    a name a call to a precompile had; a name that's another selector's is"""
    call = ('def f(): # not payable\n  call 0x1234.%s with:\n       gas gas_remaining\n      args 1, 2, 3, 4\n'
            '  revert with %s\n')
    o = {'x': measure_text(call % ('ROOT4146650865()', 'astroOwnerToIDIndex(address, uint256)'))}
    n = {'x': measure_text(call % ('unknown00000000(?)', '0xf4a986cb'))}
    assert n['x']['f']['s'] == {'calls': ['unknown00000000'], 'errors': ['0xf4a986cb']}, n['x']['f']['s']
    db = {0: 'ROOT4146650865', 0xf4a986cb: 'astroOwnerToIDIndex', 0x0f00ba12: 'other'}.get
    assert sorted(r[2] for r in compare(o, n, [])[0]) == ['lost_calls', 'lost_errors']
    assert not compare(o, n, [], db)[0], compare(o, n, [], db)[0]
    n = {'x': measure_text(call % ('unknown0f00ba12(?)', '0xf4a986cb'))}
    assert [(r[2], r[4]) for r in compare(o, n, [], db)[0]] == [('lost_calls', ['ROOT4146650865'])]
    # (r6 29) a baseline that is the best of several builds holds a function's
    # name and its selector both (c00796: ROOT4146650865 and unknown00000000;
    # 0x020_Staking moveStake: 0x84c8b7c9 and InsufficientBalanceError): NEW
    # showing either shows that function or error
    both = {'x': {'f': {'n': {}, 's': {'calls': ['ROOT4146650865', 'unknown00000000'],
                                       'errors': ['0xf4a986cb', 'astroOwnerToIDIndex']}}}}
    for c, e in (('unknown00000000(?)', '0xf4a986cb'), ('ROOT4146650865()', 'astroOwnerToIDIndex(address, uint256)')):
        n = {'x': measure_text(call % (c, e))}
        assert not compare(both, n, [], db)[0], (c, e, compare(both, n, [], db)[0])
    n = {'x': measure_text(call % ('unknown0f00ba12(?)', '0x0f00ba12'))}
    assert sorted((r[2], tuple(r[4])) for r in compare(both, n, [], db)[0]) == [
        ('lost_calls', ('ROOT4146650865', 'unknown00000000')), ('lost_errors', ('0xf4a986cb', 'astroOwnerToIDIndex'))]
    # (r6 29) a cast heading revert data is no error's name (0x020_Staking:
    # the selector packed with the argument's high bits); a baseline measured
    # before that held `uint128`: not lost where NEW shows the selector
    rv = 'def f(): # not payable\n  if owner != caller:\n      revert with %s\n'
    old_text = rv % 'uint128(caller >> 32) | 0x1de45ad100000000000000000000000000000000000000000000000000000000, '
    assert measure_text(old_text)['f']['s'] == {}, measure_text(old_text)['f']['s']
    o = {'x': {'f': {'n': {}, 's': {'errors': ['uint128']}}}}
    assert not compare(o, {'x': measure_text(rv % '0x1de45ad1, caller, owner')}, [], db)[0]
    assert [r[4] for r in compare({'x': {'f': {'n': {}, 's': {'errors': ['uint128', 'Fails']}}}},
                                  {'x': measure_text(rv % '0x1de45ad1, caller, owner')}, [], db)[0]] == [['Fails']]
    # (r6 46) a log without a topic: its data's forms and casts are no
    # event's name; a baseline measured before that held `Bytes`: not lost
    # where the data's word is now named (`log uint128(_124), ...`)
    lg = 'def f(): # not payable\n  log %s\n'
    for d in ('Bytes(16, 0), mem[_2413 + 208 len 16], Bytes(16, uint128(_5))', 'uint128(_124), Bytes(16, 7)',
              'sha3(0x49fa, _2238, _2188), Bytes(16, 7)'):
        assert 'events' not in measure_text(lg % d)['f']['s'], (d, measure_text(lg % d)['f']['s'])
    assert measure_text(lg % 'Transfer(\n        address indexed from=caller)')['f']['s'] == {'events': ['Transfer']}
    assert not compare({'x': {'f': {'n': {}, 's': {'events': ['Bytes', 'sha3']}}}},
                       {'x': measure_text(lg % 'uint128(_124), Bytes(16, 7)')}, [], db)[0]
    assert [r[4] for r in compare({'x': {'f': {'n': {}, 's': {'events': ['Bytes', 'Fired']}}}},
                                  {'x': measure_text(lg % 'uint128(_124), Bytes(16, 7)')}, [], db)[0]] == [['Fired']]
    # a precompile's call: no function; a name one had isn't lost (one a
    # precompile's call more), another call's is
    pre = '  static call 0x%s with:\n          gas gas_remaining\n         args 1, 2\n'
    o, n, m = ({'x': measure_text('def f(): # not payable\n' + ''.join(pre % h for h in hs))} for hs in (
        ('100', '100.unknownbb5a52f4(?)', '1234.f()'), ('100', '100', '1234.f()'), ('100', '100', '1234')))
    assert n['x']['f']['n'].get('pcalls') == 2 and n['x']['f']['s'] == {'calls': ['f']}, n['x']['f']
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    assert [(r[2], r[4]) for r in compare(o, m, [])[0]] == [('lost_calls', ['f'])], compare(o, m, [])[0]
    assert 'pcalls' not in measure_text('def f(): # not payable\n' + pre % '1234')['f']['n']   # (no precompile)
    # the database read as the CLI writes it (src/sigdb.cpp: version 2, 4
    # bucket bits): a function, an event (its topic before its name), an
    # unverified guess, a repaired entry
    import struct
    import tempfile
    recs, index = b'', b''
    for sel, head, nm in ((0x0000abcd, 0x01, b'f'), (0x00ffffff, 0x02, b'Ev'), (0x9c1b0423, 0x21, b'guess'),
                          (0xf4a986cb, 0x10, b'g')):
        index += struct.pack('<II', sel, len(recs))
        recs += bytes([head]) + (b'\0' * 32 if head & 7 == 2 else b'') + bytes([len(nm)]) + nm + b'\0'
    buckets = struct.pack('<17I', *([0] + [2] * 9 + [3] * 6 + [4]))   # (by the top 4 bits: 0, 9, 15)
    off_b, off_i = 192, 192 + 128
    off_r = off_i + 64
    head = b'PANSIGDB' + struct.pack('<II', 2, 136) + b'\0' * 56 + struct.pack('<II', 4, 4) + struct.pack(
        '<QQQ', off_b, off_i, off_r)
    blob = head.ljust(off_b, b'\0') + buckets.ljust(128, b'\0') + index.ljust(64, b'\0') + recs
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, 'sigdb2.bin')
        open(p, 'wb').write(blob)
        names = sigdb_names(p)
        assert [names(s) for s in (0xabcd, 0xffffff, 0x9c1b0423, 0xf4a986cb, 0x1234)] == [
            'f', 'Ev', None, 'g', None], [names(s) for s in (0xabcd, 0xffffff, 0x9c1b0423, 0xf4a986cb, 0x1234)]

def selftest_places():
    """(r12) a name in the place of a raw call's function is no function called;
    a word's range check is one reference in either of its forms; a loop with
    a checked operation tests what it copies"""
    call = ('def f(): # not payable\n  static call address(_85).mem[%s + 32 len 4] with:\n          gas gas_remaining\n'
            '         args mem[%s + 36]\n')
    long, short = '_86 + floor32(ext_code.size(this.address) - 14)', '_86 + _13'
    o, n = ({'x': measure_text(call % (p, p))} for p in (long, short))
    assert not o['x']['f']['s'].get('calls') and o['x']['f']['n']['raw_fn'] == 1, o
    # (a baseline that took the name of the place for a function's)
    o['x']['f']['s']['calls'] = ['size']
    assert not compare(o, n, [])[0], compare(o, n, [])[0]
    o['x']['f']['s']['calls'] = ['size', 'transfer']
    assert [(r[2], r[4]) for r in compare(o, n, [])[0]] == [('lost_calls', ['transfer'])]
    refs = [measure_function('f', ['def f():', '  require ' + t])['n'].get('mem_refs', 0)
            for t in ('not mem[_15 + 256 len 12]', 'mem[_15 + 256] == address(mem[_15 + 256])',
                      'mem[_15 + 256] == address(mem[_15 + 288])')]
    assert refs == [1, 1, 2], refs
    loop = ['def f():', '  while idx < _7:', '      _9 = %s', '      mem[_9 + 32] = mem[_8 + idx]', '      continue']
    copies = [measure_function('f', [x % v if '%s' in x else x for x in loop])['n'].get('copy_loops', 0)
              for v in ('_5 + idx', 'SafeMath.add(_5, idx)')]
    assert copies == [1, 0], copies


def selftest_unset():
    """(r12) a variable read and never set: not one set by another line, after
    a loop's end, two at a time, a parameter's, nor a string's words"""
    for body, want in (
            (['_38 = SafeMath.mul(_6, 7, concat(1, mem[_39 + 101 len 31]))', '_6 = 1'], 1),
            (['_6 = 1', '_38 = _6', 'stop'], None),
            (['_7, _8 = internal_0x105e(_9)', 'return _7, _8'], None),
            (["revert with 'the _12 of it'"], None),
            (['return _3  # _4 is another', '_3 = 0'], None)):
        got = measure_function('f', ['def f(_9):'] + ['  ' + l for l in body])['n'].get('unset_name')
        assert got == want, (body, got)


def selftest_cut():
    """the paths cut: as many whether a cut path falls through to the abort
    the folder shared or ends with its own (c00940)"""
    ab = '...  # Decompilation aborted, sorry: ("decompilation didn\'t finish",)'
    shared = ['def f():', '  if a:', '      x = 1', '      if b:', '          y = 2', '  else:', '      z = 3',
              '  ' + ab]
    guard = ['def f():', '  if a:', '      x = 1', '      if not b:', '          ' + ab, '      y = 2', '  else:',
             '      z = 3', '  ' + ab]
    one, two = ({'x': {'f': measure_function('f', t)}} for t in (shared, guard))
    assert one['x']['f']['n']['cut'] == 2 and one['x']['f']['n']['silent'] == 1, one
    assert two['x']['f']['n']['cut'] == 2 and 'silent' not in two['x']['f']['n'], two
    assert not compare(one, two, [])[0]
    # (a cut path that falls through again: silent)
    assert [r[2] for r in compare(two, one, [])[0]] == ['silent'], compare(two, one, [])[0]
    # a path more cut: a regression
    more = shared[:5] + ['          if c:', '              w = 4'] + shared[5:]
    three = {'x': {'f': measure_function('f', more)}}
    assert [r[2] for r in compare(one, three, [])[0]] == ['cut', 'silent'], compare(one, three, [])[0]
    # not cut: a test whose body ends, one a line follows, the other side of
    # an if-else, a loop's last test (its other side leaves the loop: a break)
    for body in (['  if a:', '      if b:', '          return 1', '  else:', '      z = 3'],
                 ['  if a:', '      if b:', '          y = 2', '      x = 1', '  else:', '      z = 3'],
                 ['  if a:', '      y = 2', '  else:', '      z = 3'],
                 ['  while a:', '      if b:', '          y = 2', '      break']):
        got = measure_function('f', ['def f():'] + body + ['  ' + ab])['n']
        assert got['cut'] == 1, (body, got)
    # (a name that begins like a statement that ends the run: an assignment)
    got = measure_function('f', ['def f():', '  if a:', '      if b:', '          stopTime = 2', '  else:', '      z = 3',
                                 '  ' + ab])['n']
    assert got['cut'] == 2 and got['silent'] == 1, got
    # (a call's arguments are no statements)
    got = measure_function('f', ['def f():', '  if a:', '      if b:', '          call x.f() with:',
                                 '               gas 1', '              args 2', '  else:', '      z = 3',
                                 '  ' + ab])['n']
    assert got['cut'] == 2, got
    # (r12) an else that only hands a value on: the path that skips the body,
    # one name for the two values or two; not one that does more
    for body, want in ((['          _2 = _1', '      else:', '          _2 = _1 / 2'], 2), (['          _2 = _1 / 2', '      else:', '          _2 = _1'], 2),
                       (['          _2 = _1 / 3', '      else:', '          _2 = _1 / 2'], 1),
                       (['          _2 = _1', '      else:', '          revert with 0'], 1)):
        got = measure_function('f', ['def f():', '  if a:', '      if b:'] + body + ['  else:', '      z = 3', '  ' + ab])['n']
        assert got['cut'] == want, (body, got)
    # a baseline from before the rule: cut not compared
    assert not compare(Measures(one, measured=()), three, [])[0]
    # a function the decompiler finishes now: longer, deeper, its counts not
    # compared (the old text showed a part of it), what it showed still is
    part = ['def f():', '  if a:', "      revert with 'x'", '  ' + ab]
    whole = ['def f():', '  if a:', "      revert with 'x'"] + ['  if b%d:' % k for k in range(1)] + \
        ['      mem[%d] = %d' % (32 * k, k) for k in range(60)] + ['  return 1']
    p, w = ({'x': {'f': measure_function('f', t)}} for t in (part, whole))
    assert not compare(p, w, [])[0], compare(p, w, [])[0]
    w2 = {'x': {'f': measure_function('f', [l.replace("'x'", "'y'") for l in whole])}}
    assert [r[2] for r in compare(p, w2, [])[0]] == ['lost_strings'], compare(p, w2, [])[0]
    b = best([p, w])
    assert b['x']['f']['n']['mem_writes'] == 60 and 'aborted' not in b['x']['f']['n'], b
    assert not compare(b, w, [])[0]
    # (and cut again: the cut paths compared)
    assert [r[2] for r in compare(w, p, [])[0]] == ['cut'], compare(w, p, [])[0]
    # (r12) the storage it declares then: a struct only the paths cut read a
    # second field of - no struct more of a text where nothing was cut
    decl = ['def storage:', '  stor203 is mapping of uint32 at storage 203']
    pair = ['def storage:', '  stor203 is mapping of struct of 1 slot at storage 203']
    p['x']['storage'], w['x']['storage'] = measure_function('storage', decl), measure_function('storage', pair)
    assert not compare(p, w, [])[0], compare(p, w, [])[0]
    p['x']['f'] = w['x']['f']
    assert [r[2] for r in compare(p, w, [])[0]] == ['structs1'], compare(p, w, [])[0]


def selftest_memory():
    """the objects of memory read as the memory they are (as_memory), by the rules, by an expectation"""
    names = {'_5', '_7', '_2', 'idx'}
    for said, want in (
            ('_5[idx] = _7[idx]', 'mem[_5 + 32 * idx + 32] = mem[_7 + 32 * idx + 32]'),
            ('while idx < _5.length:', 'while idx < mem[_5]:'),
            ('_7.field_256 += 1', 'mem[_7 + 32] += 1'),
            ('if uint32(_7.field_416) == 5:', 'if mem[_7 + 40 len 4] == 5:'),
            ('x = address(_5[idx + 1])', 'x = address(mem[_5 + 32 * idx + 64])'),
            ('x = _7.field_512[2 * idx - 1].length', 'x = mem[mem[mem[_7 + 64] + 64 * idx]]'),
            ('x = mem128[idx] + mem[576][_5.length]', 'x = mem[32 * idx + 160] + mem[mem[576] + 32 * mem[_5] + 32]'),
            # some of an array's words
            ('_5[0 len _7] = address[](_7[idx + 1 len _5.length - 1])',
             'mem[_5 + 32 len 32 * _7] = address[](mem[_7 + 32 * idx + 64 len 32 * mem[_5] - 32])'),
            ('mem128[0 len 3] = _7.field_256[idx len 2 * idx]', 'mem[160 len 96] = mem[mem[_7 + 32] + 32 * idx + 32 len 64 * idx]'),
            # some of the bytes after a length
            ('_5.data[0 len _7] = _7.field_256.data[idx + 4 len 1]', 'mem[_5 + 32 len _7] = mem[mem[_7 + 32] + idx + 36 len 1]'),
            ('mem128.data[0 len _7] = mem128[all]', 'mem[160 len _7] = mem[160 len mem[128]]'),
            ('_5.data[4] = address(_7.data[0]), call.data[4 len 32], code.data[_5 len 7]',
             'mem[_5 + 36] = address(mem[_7 + 32]), call.data[4 len 32], code.data[_5 len 7]'),
            # calldata's, the storage's, a call's bytes, text: as they are
            ("x = _param1[idx] + stor5[_param1.length].field_256, _4[0 len 32], stor7[0 len stor7.length], '_5[idx]'",
             "x = _param1[idx] + stor5[_param1.length].field_256, _4[0 len 32], stor7[0 len stor7.length], '_5[idx]'")):
        assert as_memory(said, names) == want, (said, as_memory(said, names), want)
    body = ['  _5 = mem[64]', '  _7 = _5', '  idx = 0', '  while idx < %s:', '      %s = %s', '      idx = idx + 1',
            '      continue']
    raw, said = [measure_function('f', ['def f():'] + [x % y if y else x for x, y in zip(body, (0, 0, 0, a, b, 0, 0))])['n']
                 for a, b in (('mem[_5]', ('mem[_7 + 32 * idx + 32]', 'mem[_5 + 32 * idx + 32]')), ('_5.length', ('_7[idx]', '_5[idx]')))]
    for rule in ('mem_refs', 'mem_writes', 'copy_loops', 'lines'):
        assert raw[rule] == said[rule], (rule, raw, said)
    assert (raw.get('raw_elements'), said.get('raw_elements')) == (1, None), (raw, said)
    # the check of a word's type is one reference, however it prints
    for line, want in (('require mem[_3 + 96] == uint128(mem[_3 + 96])', 1), ('require not mem[ceil32(_2) + 224 len 16]', 1),
                       ('if mem[mem[_3] + 32] != address(mem[mem[_3] + 32]):', 2), ('if mem[_3] == address(mem[_3 + 32]):', 2),
                       ('require _3.field_256 == Mask(32, 224, _3.field_256)', 1)):
        got = measure_function('f', ['def f():', '  _3 = 128', '  ' + line])['n'].get('mem_refs', 0)
        assert got == want, (line, got, want)
    # (a storage variable a function sets is no variable of its own)
    # (nor is one that holds a call's bytes a place)
    lines = ['def f():', '  _5 = mem[64]', '  _2 = ext_call.return_data[all]', '  name = 1', '  idx = 0', '  s, _7 = internal_0x40(_5)',
             '  _36 = uint7(name.field_1)']
    assert local_names(lines) == {'_5', 'idx', 's', '_7', '_36'}, local_names(lines)
    assert as_memory(lines[-1], local_names(lines)) == lines[-1]
    text = 'def f(): # not payable\n  _5 = mem[64]\n  x = _5[idx]\n'
    for pattern, ok in ((r'^x = mem\[_5 \+ 32 \* idx \+ 32\]$', True), (r'^x = _5\[idx\]$', True), (r'^x = mem\[_5\]$', False)):
        ex = [('1', 't', 'f', 'has', None, re.compile(pattern), '')]
        assert (not check_expect({'t': text}, ex)) == ok, pattern


def selftest_results():
    """the results of calls pancxx reports (`texts`)"""
    r = results_reported('RESULTS\tnamed\t0e40beec\t(returndata_bytes 1 tmp33 32)\t(setvar tmp1 5)\nnoise\n'
                         'RESULTS\tmisread\t00000000\t(returndatasize 2)\t(stop)\n')
    assert [x[0] for x in r] == ['named', 'misread'] and r[0][1] == '0e40beec' and r[1][2] == '(returndatasize 2)', r


def selftest_stale():
    """the reads of the last call's data at a place an earlier call's data gave"""
    call = ['  static call _param%d.version() with:', '          gas gas_remaining']
    dec = ['  _%d = ext_call.return_data[0]', '  _%d = mem[_90 + 512]']
    one = [call[0] % 1, call[1], dec[0] % 33, dec[1] % 34]
    two = [call[0] % 2, call[1], dec[0] % 36, dec[1] % 37]
    end = '  return ext_call.return_data[_36 + 32 len _37]'
    old = '  mem[_111 len _34] = ext_call.return_data[_33 + 32 len _34], mem[_34]'
    for body, want in (
            (one + [old], None),                              # its own call's
            (one + two + [old, end], 1),                      # another call's, then its own
            (one + two + ['  mem[_111 len _34] = _2[_33 + 32 len _34]', end], None),
            (one + two + ['  if sha3(ext_call.return_data[_33 + 32 len _34]) != 0:', '      stop'], 1),
            # in a call's arguments, a line of its own
            (one + two + ['  call _param3.set(bytes b) with:', '       gas gas_remaining',
                          '      args Array(len=_34, data=ext_call.return_data[_33 + 32 len _34])'], 1),
            # a place no data gave: the last call's own
            (one + ['  _197 = cd[4] % 2'] + two + ['  return ext_call.return_data[32 * _197]'], None),
            (one + ['  _38 = _33 + 32'] + two + ['  return ext_call.return_data[_38 len 32]'], 1),
            # a creation, a precompile between
            (one + ['  create contract with 0 wei', '                  code: 0', old], 1),
            (one + ['  hash = sha256hash(_5) # precompiled', old], 1),
            # a call in a block that ends, in one that goes on, in either branch
            (one + ['  if _param1:'] + ['    ' + x for x in two] + ['      revert', old], None),
            (one + ['  if _param1:'] + ['    ' + x for x in two] + [old], 1),
            (one + ['  if _param1:', '      revert', '  else:'] + ['    ' + x for x in two] + [old], 1),
            (one + ['  if _param1:', '      stor0 = 1', '  else:'] + ['    ' + x for x in two] + ['      stop', old], None),
            (one + ['  while idx < 3:'] + ['    ' + x for x in two] + ['      idx = idx + 1', old], 1),
            # the last call's bytes, as many as a limit read before it; a word of memory
            (['  _19 = mem[288]'] + two + ['  mem[_5 len _19] = ext_call.return_data[0 len min(return_data.size, _19)]'],
             None),
            (['  _75 = mem[64]'] + two + ['  return ext_call.return_data[32 len mem[_75 + 384]]'], None),
            # the last bytes of a buffer, padded: its place is the free pointer's, read before the call
            (['  _11 = mem[64]'] + two + ['  mem[_2 + 132 len floor32(-_11 + u - 1)] = 96, ext_call.return_data[0 len _11 - u + floor32(-_11 + u - 1) + 32]'],
             None)):
        got = measure_function('f', ['def f():'] + body)['n'].get('stale_data')
        assert got == want, (body, got, want)


def selftest_patterns():
    """a pattern rule is compared once both sides measured it, and the next
    baseline measures it from the texts"""
    global PATTERN_RULES, PATTERNS, PATTERN_KEYS, ALL_RULES
    saved = PATTERN_RULES

    def install(rules):
        global PATTERN_RULES, PATTERNS, PATTERN_KEYS, ALL_RULES
        PATTERN_RULES = rules
        PATTERNS = [(p, re.compile(p.pattern)) for p in rules]
        PATTERN_KEYS = frozenset(p.key for p in rules)
        ALL_RULES = RULES + STRUCT_RULES + [(p.key, p.slack, p.rel, p.what) for p in rules]

    install([Pattern('zz', 0, 0.0, 'zz lines', r'\bzz\b', 'code', 'x = zz', 'x = zzz')])
    try:
        one, two, three = ({'x': {'f': measure_function('f', ['def f():'] + ['  x = zz'] * k)}} for k in (1, 2, 3))
        assert [r[2] for r in compare(one, two, [])[0]] == ['zz'], compare(one, two, [])[0]
        old = Measures(one, measured=())     # a baseline from before the rule: zz not compared
        assert not compare(old, two, [])[0] and not compare(Measures(two), old, [])[0]
        b = best([old, Measures(two)])       # the next baseline: zz from the texts
        assert b.measured == {'zz'} | STRUCT_KEYS and b['x']['f']['n']['zz'] == 2, b
        assert not compare(b, two, [])[0] and [r[2] for r in compare(b, three, [])[0]] == ['zz']
        assert best([b, Measures(one)])['x']['f']['n']['zz'] == 1   # then the least
        assert best([Measures(two), old])['x']['f']['n']['zz'] == 2  # (whichever set comes last)
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            for data in (b, old):
                save(data, os.path.join(d, 'm.jsonl.xz'))
                back = load(os.path.join(d, 'm.jsonl.xz'))
                assert back.measured == data.measured and dict(back) == dict(data), (back, data)
            with opener(os.path.join(d, 'legacy.jsonl'), 'w') as f:   # (a file without the line)
                f.write(json.dumps({'name': 'x', 'functions': two['x']}) + '\n')
            assert load(os.path.join(d, 'legacy.jsonl')).measured == frozenset()
    finally:
        install(saved)


def selftest_expect():
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, 'e.txt')
        open(p, 'w').write('# why one\n# and more\nt execute has queueTransaction\n\n'
                           't execute lacks mem\\[64\\]\n# three\nt exec* most:1 revert with\n'
                           't execute least:2 revert with\nt nothere has x\nu * has x\n'
                           't storage has owner is address\n')
        ex = read_expect([p])
        assert [(x[0].rsplit(':', 1)[1], x[3], x[4], x[6]) for x in ex][:3] == [
            ('3', 'has', None, 'why one and more'), ('5', 'lacks', None, ''), ('7', 'most', 1, 'three')], ex
        fails = check_expect({'t': GOOD}, ex)
        assert [f[0].rsplit(':', 1)[1] for f in fails] == ['7', '9', '10'], fails
        fails = check_expect({'t': GOOD}, ex, present=True)
        assert [f[0].rsplit(':', 1)[1] for f in fails] == ['7', '9'], fails
        open(p, 'w').write('t f sometimes x\n')
        try:
            read_expect([p])
            assert False, 'a bad op read'
        except SystemExit:
            pass


def selftest_cache():
    """READABILITY_CACHE: the measures kept are the ones made again, a text changed has its own"""
    import tempfile
    was = os.environ.pop('READABILITY_CACHE', None)
    try:
        with tempfile.TemporaryDirectory() as d:
            t, c = os.path.join(d, 't.txt'), os.path.join(d, 'cache')
            with open(t, 'w') as f:
                f.write(GOOD)
            plain = json.loads(json.dumps(measure_file(t)))
            os.environ['READABILITY_CACHE'] = c
            assert measure_file(t) == plain and len(os.listdir(c)) == 1
            assert measure_file(t) == plain and len(os.listdir(c)) == 1
            with open(t, 'w') as f:
                f.write(GOOD + 'def g(): # not payable\n  mem[0] = 1\n')
            assert measure_file(t) != plain and len(os.listdir(c)) == 2
    finally:
        os.environ.pop('READABILITY_CACHE', None)
        if was is not None:
            os.environ['READABILITY_CACHE'] = was


def selftest_best_groups():
    """best writes no negative count where COMBINED groups share parts (c00733
    cancel: ptr_diff2 a group's key and a raw form of inline_gas's group)"""
    a = {'x': {'f': {'n': {'ptr_diff2': 0, 'raw_stor': 2, 'lines': 5}, 's': {}}}}
    b = {'x': {'f': {'n': {'ptr_diff2': 1, 'raw_stor': 1, 'lines': 5}, 's': {}}}}
    # (r12: a difference that came out of a call's raw data - some of its
    # arguments read, one raw still -; not beside it)
    raw = {'x': {'f': {'n': {'ptr_diff2': 0, 'raw_args': 1, 'mem_refs': 3, 'lines': 5}, 's': {}}}}
    read = {'x': {'f': {'n': {'ptr_diff2': 1, 'raw_args': 1, 'mem_refs': 2, 'lines': 5}, 's': {}}}}
    both = {'x': {'f': {'n': {'ptr_diff2': 1, 'raw_args': 1, 'mem_refs': 3, 'lines': 5}, 's': {}}}}
    assert not compare(raw, read, [])[0] and [r[2] for r in compare(raw, both, [])[0]] == ['ptr_diff2'], compare(raw, both, [])[0]
    m = best([Measures(a, ()), Measures(b, ())])
    assert all(v >= 0 for v in m['x']['f']['n'].values()), m['x']['f']['n']
    assert not compare(m, b, [])[0], compare(m, b, [])[0]
    # (r12) a group's key the older baseline didn't measure: the count the
    # newer one measured, not what its other parts leave of their sum
    a = Measures({'x': {'f': {'n': {'raw_stor': 1, 'lines': 5}, 's': {}}}}, ())
    b = Measures({'x': {'f': {'n': {'ptr_diff2': 2, 'raw_stor': 1, 'lines': 5}, 's': {}}}})
    m = best([a, b])
    assert m['x']['f']['n'].get('ptr_diff2') == 2 and not compare(m, b, [])[0], m['x']['f']['n']
    # (r12) a loop's writes once per trip, what they wrote read as its values: as
    # many references to raw memory (c00054); more of them, a regression
    def side(writes, refs):
        return Measures({'x': {'f': {'n': {'mem_writes': writes, 'mem_refs': refs, 'lines': 40}, 's': {}}}}, ('mem_refs',))
    assert not compare(side(14, 25), side(19, 25), [])[0]
    assert [r[2] for r in compare(side(14, 25), side(19, 31), [])[0]] == ['mem_writes', 'mem_refs']
    m = best([side(14, 25), side(19, 24)])
    assert m['x']['f']['n']['mem_writes'] == 14 and m['x']['f']['n']['mem_refs'] == 24, m['x']['f']['n']


def selftest_proven():
    """a proven line accepts a change only with the expectation that tests it"""
    import tempfile
    old = {'t': {'f': {'n': {'raw_args': 1, 'lines': 9}, 's': {'strings': ['dead', 'kept'], 'events': ['E']}}}}
    new = {'t': {'f': {'n': {'raw_args': 3, 'lines': 9}, 's': {'strings': ['kept']}}}}
    allow = parse_allow(['t f lost_strings 1', 't f lost_events 1', 't f raw_args 3'])
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, 'e.txt')
        open(p, 'w').write('t f lacks dead\nt f lacks unrelated\n')
        regs = compare(old, new, allow, None, read_expect([p]))[0]
        got = {r[2]: r[5] for r in regs}
        # the string pinned absent: accepted; the event, the count: no test, regressions
        assert got == {'lost_strings': True, 'lost_events': False, 'raw_args': False}, regs
        # (round 7) a dead path its `lacks` expectation proves needs no line;
        # a count still does
        got = {r[2]: r[5] for r in compare(old, new, [], None, read_expect([p]))[0]}
        assert got == {'lost_strings': True, 'lost_events': False, 'raw_args': False}, got
        assert not dead_path(read_expect([p]), ('t', 'f', 'raw_args', 1, 3, False))
        open(p, 'w').write('t f lacks dead\nt f lacks ^log E\\b|\\bE\\b\nt f* most:1 call\n')
        got = {r[2]: r[5] for r in compare(old, new, allow, None, read_expect([p]))[0]}
        assert got == {'lost_strings': True, 'lost_events': True, 'raw_args': True}, got
        # without expectations (the old way): the lines alone
        assert all(r[5] for r in compare(old, new, allow)[0])
        # a pattern that finds another item only doesn't prove this one
        open(p, 'w').write('t f lacks kept\n')
        assert not [r for r in compare(old, new, allow, None, read_expect([p]))[0] if r[2] == 'lost_strings'][0][5]
        # (r6 29) a string is found as printed too, quoted: the empty string
        # (Compound's Failure(9, 64, 0) read as `9, Array(len=0, data='')`)
        old2 = {'t': {'f': {'n': {'raw_args': 3, 'lines': 9}, 's': {'strings': ['', 'kept']}}}}
        allow2 = parse_allow(['t f lost_strings 1'])
        open(p, 'w').write("t f lacks ''\n")
        assert [r[5] for r in compare(old2, new, allow2, None, read_expect([p]))[0]] == [True]
        open(p, 'w').write("t f lacks ^$\n")   # (the bare pattern still finds it; the text has a blank line)
        assert [r[5] for r in compare(old2, new, allow2, None, read_expect([p]))[0]] == [True]
        open(p, 'w').write("t f lacks 'x'\n")
        assert [r[5] for r in compare(old2, new, allow2, None, read_expect([p]))[0]] == [False]
        # (round 7) a lost_ rule's allow line its expectation proves is one no
        # regression needs: --prune drops it, the count's line stays
        new_e = os.path.join(d, 'n.jsonl')
        save(new, new_e)
        old_e = os.path.join(d, 'o.jsonl')
        save(old, old_e)
        al = os.path.join(d, 'allow.txt')
        open(al, 'w').write('# why\nt f lost_strings 1  # dead\nt f raw_args 3  # proven\n')
        open(p, 'w').write('t f lacks dead\nt f lacks \\bE\\b\nt f most:3 call\n')
        rc = main(['compare', old_e, new_e, '--allow', al, '--expect', p, '--prune', '--report', os.path.join(d, 'r.md')])
        assert rc == 0, rc
        assert open(al).read().split('\n') == ['# why', 't f raw_args 3  # proven', ''], open(al).read()


def hex_list(spec):
    if os.path.isdir(spec):
        return sorted(os.path.join(spec, f) for f in os.listdir(spec) if f.endswith('.hex'))
    if spec.endswith('.hex'):
        return [spec]
    return [l.strip() for l in open(spec) if l.strip() and not l.startswith('#')]


def results_reported(stderr):
    """[(kind, function, read, line)] of the RESULTS lines pancxx writes with
    PANORAMIX_RESULTS=1 (src/output/returned.cpp): `named`, a result of a call
    read past another call, printed from a variable; `misread`, one the text
    would take for the last call's - a text that says what the contract
    doesn't do; `unchecked`, a function out of its limits before it was known"""
    rows = [line.split('\t') for line in stderr.splitlines() if line.startswith('RESULTS\t')]
    return [tuple(r[1:5]) for r in rows if len(r) == 5]


def texts(pancxx, sigdb, spec, out, jobs, timeout):
    """decompiles the contracts of SPEC into OUT, the results of calls each
    text names or misreads into OUT.results.tsv; the status: 2 when a
    contract wasn't decompiled, 3 when a text misreads one or a function
    wasn't checked"""
    os.makedirs(out, exist_ok=True)
    env = dict(os.environ, PANORAMIX_SIGDB=os.path.abspath(sigdb), PANORAMIX_LOG='error', PANORAMIX_RESULTS='1')
    # (the decompiler's time limits are wall-clock: a text must not depend on
    # how busy the machine is)
    env.setdefault('PANORAMIX_TIMEOUT', '4')
    paths = hex_list(spec)
    results = {}

    def one(hexp):
        name = os.path.basename(hexp)[:-4]
        try:
            r = subprocess.run([pancxx, 'decompile', hexp, '--no-color', '-j', '1'], env=env, capture_output=True,
                               text=True, timeout=timeout)
            text = r.stdout if r.stdout else '# decompile: rc %d %s\n' % (r.returncode, r.stderr[-300:])
            results[name] = results_reported(r.stderr)
        except subprocess.TimeoutExpired:
            text = '# decompile: timeout\n'
        with open(os.path.join(out, name + '.txt'), 'w') as f:
            f.write(text)
        return text.startswith('# decompile:')

    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        failed = sum(ex.map(one, paths))
    rows = [(name,) + r for name in sorted(results) for r in results[name]]
    with open(out.rstrip('/') + '.results.tsv', 'w') as f:
        f.writelines('\t'.join(r) + '\n' for r in rows)
    of = {kind: [r[0] for r in rows if r[1] == kind] for kind in ('named', 'misread', 'unchecked')}
    bad = sorted(set(of['misread'] + of['unchecked']))
    print('%d texts in %s%s, %d results of calls named (%d texts), %d misread, %d functions unchecked%s' % (
        len(paths), out, ', %d failed' % failed if failed else '', len(of['named']), len(set(of['named'])),
        len(of['misread']), len(of['unchecked']), ' (%s)' % ' '.join(bad) if bad else ''))
    return 2 if failed else 3 if bad else 0


def main(argv=None):
    if (sys.argv[1:] if argv is None else argv) == ['selftest']:
        return selftest()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    t = sub.add_parser('texts')
    t.add_argument('pancxx')
    t.add_argument('sigdb')
    t.add_argument('list')
    t.add_argument('out')
    t.add_argument('-j', type=int, default=2)
    t.add_argument('--timeout', type=int, default=900)
    m = sub.add_parser('measure')
    m.add_argument('dir')
    m.add_argument('out')
    b = sub.add_parser('best')
    b.add_argument('out')
    b.add_argument('sets', nargs='+')
    c = sub.add_parser('compare')
    c.add_argument('old')
    c.add_argument('new')
    c.add_argument('--allow', default='')
    c.add_argument('--report', default='')
    c.add_argument('--list', default='')
    c.add_argument('--top', type=int, default=30)
    c.add_argument('--sigdb', default='',
                   help="the signature database the texts were made with: a name it gives a selector NEW shows "
                        "instead isn't lost")
    c.add_argument('--prune', action='store_true',
                   help='rewrite the allow file: its useless lines dropped, its counts lowered')
    c.add_argument('--expect', nargs='*', default=None,
                   help='the expect files: a line of the allow (proven) file accepts a regression only when '
                        'an expectation tests it (proof_of)')
    e = sub.add_parser('expect')
    e.add_argument('--texts', action='append', required=True, help='a directory of NAME.txt texts (repeatable)')
    e.add_argument('--present', action='store_true',
                   help='the texts are a part of the corpora: the expectations on the others are left out')
    e.add_argument('files', nargs='+')
    a = ap.parse_args(argv)
    if a.cmd == 'texts':
        return texts(a.pancxx, a.sigdb, a.list, a.out, a.j, a.timeout)
    if a.cmd == 'expect':
        expects = read_expect(a.files)
        texts_of = {}
        for name in {x[1] for x in expects}:
            for d in a.texts:
                p = os.path.join(d, name + '.txt')
                if os.path.exists(p):
                    texts_of[name] = open(p, errors='replace').read()
                    break
        fails = check_expect(texts_of, expects, a.present)
        if a.present:
            expects = [x for x in expects if x[1] in texts_of]
        for where, name, fn, what, why in fails:
            print('FAIL %s: %s %s: %s\n     (%s)' % (where, name, fn, what, why))
        print('expect: %d expectations on %d texts, %d not met' % (len(expects), len(texts_of), len(fails)))
        return 1 if fails else 0
    if a.cmd == 'measure':
        data = measure_dir(a.dir)
        save(data, a.out)
        print('%d texts measured' % len(data))
        return 0
    if a.cmd == 'best':
        data = best([load(x) for x in a.sets])
        save(data, a.out)
        print('%d texts: the best of %d sets' % (len(data), len(a.sets)))
        return 0
    old, new = load(a.old), load(a.new)
    rules = read_allow(a.allow)
    names_of = sigdb_names(a.sigdb) if a.sigdb else None
    expects = read_expect(a.expect) if a.expect is not None else None
    regs0, tot_old, tot_new = compare_all(old, new, rules, names_of)
    regs = regs0 if expects is None else [r[:5] + (accepted(expects, r),) for r in regs0]
    # (accepted by a line, but no expectation tests it)
    untested = [r for r, r0 in zip(regs, regs0) if r0[5] and not r[5]]
    bad = [r for r in regs if not r[5]]
    # the allow lines no regression needs (a dead path its expectations prove
    # needs none), and those whose MOST is above what they allow now
    needing = [r for r in regs0 if not dead_path(expects, r)]
    top = collections.defaultdict(int)
    for name, fn, rule, o, n, ok in needing:
        if ok:
            for i, r in enumerate(rules):
                if allowed([r], name, fn, rule, n):
                    top[i] = max(top[i], len(n) if isinstance(n, list) else n)
    stale = [' '.join(r[:3]) for i, r in enumerate(rules) if i not in top]
    lower = ['%s %d -> %d' % (' '.join(r[:3]), r[3], top[i]) for i, r in enumerate(rules)
             if i in top and r[3] is not None and top[i] < r[3]]
    names = {r[0] for r in bad}
    what = dict((k, w) for k, _, _, w in ALL_RULES)
    what.update(('lost_' + k, w + ' no longer shown') for k, w in SETS)
    by_rule = collections.Counter(r[2] for r in bad)
    out = ['# Readability: %s -> %s' % (a.old, a.new), '',
           '%d texts compared (%d only in the old set, %d only in the new).' % (
               len(set(old) & set(new)), len(set(old) - set(new)), len(set(new) - set(old))),
           '%d regressions in %d texts%s.' % (len(bad), len(names),
                                              '; %d more allowed' % (len(regs) - len(bad)) if len(regs) > len(bad)
                                              else ''),
           '', '| rule | regressions | texts | total before | total after |', '|---|---|---|---|---|']
    for key in [k for k, _, _, _ in ALL_RULES] + ['lost_' + k for k, _ in SETS]:
        base = key[5:] if key.startswith('lost_') else key
        # (a sum of means is no total)
        summed = not key.startswith('lost_') and key != 'mean_depth'
        out.append('| %s (%s) | %d | %d | %s | %s |' % (
            key, what[key], by_rule[key], len({r[0] for r in bad if r[2] == key}),
            tot_old[base] if summed else '', tot_new[base] if summed else ''))
    out += ['', '| also | total before | total after |', '|---|---|---|']
    for key in ('lines', 'while'):
        out.append('| %s | %d | %d |' % (key, tot_old[key], tot_new[key]))
    per_text = collections.Counter(r[0] for r in bad)
    out += ['', '## The texts with the most regressions', '']
    for name, k in per_text.most_common(a.top):
        rules = collections.Counter(r[2] for r in bad if r[0] == name)
        out.append('- %s: %d (%s)' % (name, k, ', '.join('%s %d' % kv for kv in rules.most_common())))
    if untested:
        out += ['', '## Accepted by a line, but no expectation tests the change (proof_of)', ''] + [
            '- %s %s %s: %s -> %s' % (r[0], r[1], r[2], r[3], r[4]) for r in untested]
    if stale:
        out += ['', '## Allow lines no regression needs (delete them)', ''] + ['- ' + x for x in stale]
    if lower:
        out += ['', '## Allow lines whose count can go down', ''] + ['- ' + x for x in lower]
    out.insert(4, '%d allow lines no regression needs, %d whose count can go down%s.' % (
        len(stale), len(lower), ', %d regressions they accept untested' % len(untested) if untested else ''))
    text = '\n'.join(out) + '\n'
    if a.report:
        open(a.report, 'w').write(text)
    if a.list:
        with open(a.list, 'w') as f:
            for name, fn, rule, o, n, ok in regs:
                f.write(json.dumps({'name': name, 'function': fn, 'rule': rule, 'old': o, 'new': n,
                                    'allowed': ok}) + '\n')
    print(text if not a.report else '\n'.join(out[:5]))
    if a.prune and a.allow and not bad and (stale or lower):
        with open(a.allow) as f:
            kept, dropped, lowered = prune_allow(f.read().split('\n'), needing)
        with open(a.allow, 'w') as f:
            f.write('\n'.join(kept))
        print('%s: %d lines dropped, %d counts lowered' % (a.allow, dropped, lowered))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
